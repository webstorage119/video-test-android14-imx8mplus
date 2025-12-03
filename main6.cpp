// main6.cpp - V4L2 MJPG capture with libjpeg decoding for 30fps LCD rendering
// Supports: MJPG input -> libjpeg decode -> XRGB8888 -> DRM display
// Usage: main6 [device] [resolution] [--lcd]

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <signal.h>

// DRM headers
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

// JPEG decoding
#include <jpeglib.h>
#include <setjmp.h>

// NEON for fast RGB->XRGB conversion
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

static volatile int running = 1;

void signal_handler(int sig) {
    (void)sig;
    running = 0;
}

// Double-buffered DRM display
struct drm_display {
    int fd;
    uint32_t crtc_id;
    uint32_t conn_id;
    drmModeModeInfo mode;
    drmModeCrtc *saved_crtc;

    struct {
        uint32_t fb_id;
        uint32_t handle;
        uint32_t pitch;
        uint32_t size;
        uint8_t *map;
    } buffers[2];
    int front_buffer;

    int width;
    int height;
    int initialized;
};

// JPEG error handling
struct jpeg_error_mgr_custom {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void jpeg_error_exit(j_common_ptr cinfo) {
    struct jpeg_error_mgr_custom *err = (struct jpeg_error_mgr_custom *)cinfo->err;
    longjmp(err->setjmp_buffer, 1);
}

// Decode MJPEG frame to RGB888
int decode_mjpeg_to_rgb(const uint8_t *jpeg_data, size_t jpeg_size,
                        uint8_t *rgb_out, int expected_width, int expected_height) {
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr_custom jerr;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_error_exit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, jpeg_data, jpeg_size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;  // Fast DCT for speed

    jpeg_start_decompress(&cinfo);

    if ((int)cinfo.output_width != expected_width ||
        (int)cinfo.output_height != expected_height) {
        // Dimension mismatch - still decode but may truncate
    }

    int row_stride = cinfo.output_width * 3;
    JSAMPARRAY buffer = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo, JPOOL_IMAGE, row_stride, 1);

    int y = 0;
    while (cinfo.output_scanline < cinfo.output_height && y < expected_height) {
        jpeg_read_scanlines(&cinfo, buffer, 1);
        memcpy(rgb_out + y * expected_width * 3, buffer[0],
               (cinfo.output_width < (unsigned)expected_width ? cinfo.output_width : expected_width) * 3);
        y++;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    return 0;
}

// Fast RGB888 to XRGB8888 conversion with NEON
#ifdef __ARM_NEON
void rgb888_to_xrgb8888_neon(const uint8_t *rgb, uint32_t *xrgb, int width, int height) {
    int total_pixels = width * height;
    int i = 0;

    // Process 8 pixels at a time
    for (; i <= total_pixels - 8; i += 8) {
        // Load 24 bytes = 8 RGB pixels
        uint8x8x3_t rgb_data = vld3_u8(rgb + i * 3);

        // Create XRGB output (BGRX in memory for little endian DRM)
        uint8x8x4_t xrgb_data;
        xrgb_data.val[0] = rgb_data.val[2];  // B
        xrgb_data.val[1] = rgb_data.val[1];  // G
        xrgb_data.val[2] = rgb_data.val[0];  // R
        xrgb_data.val[3] = vdup_n_u8(255);   // A

        vst4_u8((uint8_t *)(xrgb + i), xrgb_data);
    }

    // Handle remaining pixels
    for (; i < total_pixels; i++) {
        uint8_t r = rgb[i * 3 + 0];
        uint8_t g = rgb[i * 3 + 1];
        uint8_t b = rgb[i * 3 + 2];
        xrgb[i] = (255 << 24) | (r << 16) | (g << 8) | b;
    }
}
#endif

void rgb888_to_xrgb8888_scalar(const uint8_t *rgb, uint32_t *xrgb, int width, int height) {
    int total_pixels = width * height;
    for (int i = 0; i < total_pixels; i++) {
        uint8_t r = rgb[i * 3 + 0];
        uint8_t g = rgb[i * 3 + 1];
        uint8_t b = rgb[i * 3 + 2];
        xrgb[i] = (255 << 24) | (r << 16) | (g << 8) | b;
    }
}

void rgb888_to_xrgb8888(const uint8_t *rgb, uint32_t *xrgb, int width, int height) {
#ifdef __ARM_NEON
    rgb888_to_xrgb8888_neon(rgb, xrgb, width, height);
#else
    rgb888_to_xrgb8888_scalar(rgb, xrgb, width, height);
#endif
}

// Create DRM dumb buffer
static int create_dumb_buffer(struct drm_display *disp, int idx) {
    struct drm_mode_create_dumb create = {};
    create.width = disp->width;
    create.height = disp->height;
    create.bpp = 32;

    if (drmIoctl(disp->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        return -1;
    }

    disp->buffers[idx].handle = create.handle;
    disp->buffers[idx].pitch = create.pitch;
    disp->buffers[idx].size = create.size;

    if (drmModeAddFB(disp->fd, disp->width, disp->height, 24, 32,
                     disp->buffers[idx].pitch, disp->buffers[idx].handle,
                     &disp->buffers[idx].fb_id) < 0) {
        perror("drmModeAddFB");
        return -1;
    }

    struct drm_mode_map_dumb map = {};
    map.handle = disp->buffers[idx].handle;

    if (drmIoctl(disp->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        return -1;
    }

    disp->buffers[idx].map = (uint8_t *)mmap(NULL, disp->buffers[idx].size,
                                              PROT_READ | PROT_WRITE, MAP_SHARED,
                                              disp->fd, map.offset);
    if (disp->buffers[idx].map == MAP_FAILED) {
        perror("mmap");
        return -1;
    }

    memset(disp->buffers[idx].map, 0, disp->buffers[idx].size);
    return 0;
}

static void destroy_dumb_buffer(struct drm_display *disp, int idx) {
    if (disp->buffers[idx].map && disp->buffers[idx].map != MAP_FAILED) {
        munmap(disp->buffers[idx].map, disp->buffers[idx].size);
    }
    if (disp->buffers[idx].fb_id) {
        drmModeRmFB(disp->fd, disp->buffers[idx].fb_id);
    }
    if (disp->buffers[idx].handle) {
        struct drm_mode_destroy_dumb destroy = {};
        destroy.handle = disp->buffers[idx].handle;
        drmIoctl(disp->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
}

int drm_display_init(struct drm_display *disp) {
    memset(disp, 0, sizeof(*disp));

    disp->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (disp->fd < 0) {
        perror("open /dev/dri/card0");
        return -1;
    }

    if (drmSetMaster(disp->fd) < 0) {
        printf("DRM: drmSetMaster failed: %s\n", strerror(errno));
        close(disp->fd);
        return -1;
    }
    printf("DRM: Acquired master\n");

    drmModeRes *res = drmModeGetResources(disp->fd);
    if (!res) {
        perror("drmModeGetResources");
        close(disp->fd);
        return -1;
    }

    drmModeConnector *conn = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(disp->fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            break;
        }
        if (conn) drmModeFreeConnector(conn);
        conn = NULL;
    }

    if (!conn) {
        printf("DRM: No connected display\n");
        drmModeFreeResources(res);
        close(disp->fd);
        return -1;
    }

    disp->conn_id = conn->connector_id;
    disp->mode = conn->modes[0];
    disp->width = disp->mode.hdisplay;
    disp->height = disp->mode.vdisplay;

    printf("DRM: Display %dx%d @ %dHz\n", disp->width, disp->height, disp->mode.vrefresh);

    drmModeEncoder *enc = NULL;
    if (conn->encoder_id) {
        enc = drmModeGetEncoder(disp->fd, conn->encoder_id);
    }
    if (enc && enc->crtc_id) {
        disp->crtc_id = enc->crtc_id;
    } else {
        disp->crtc_id = res->crtcs[0];
    }
    if (enc) drmModeFreeEncoder(enc);

    disp->saved_crtc = drmModeGetCrtc(disp->fd, disp->crtc_id);

    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    if (create_dumb_buffer(disp, 0) < 0 || create_dumb_buffer(disp, 1) < 0) {
        destroy_dumb_buffer(disp, 0);
        destroy_dumb_buffer(disp, 1);
        close(disp->fd);
        return -1;
    }

    disp->front_buffer = 0;

    if (drmModeSetCrtc(disp->fd, disp->crtc_id, disp->buffers[0].fb_id, 0, 0,
                       &disp->conn_id, 1, &disp->mode) < 0) {
        perror("drmModeSetCrtc");
        destroy_dumb_buffer(disp, 0);
        destroy_dumb_buffer(disp, 1);
        close(disp->fd);
        return -1;
    }

    disp->initialized = 1;
    printf("DRM: Double-buffered display initialized\n");
    return 0;
}

void drm_display_cleanup(struct drm_display *disp) {
    if (!disp->initialized) return;

    if (disp->saved_crtc) {
        drmModeSetCrtc(disp->fd, disp->saved_crtc->crtc_id,
                       disp->saved_crtc->buffer_id,
                       disp->saved_crtc->x, disp->saved_crtc->y,
                       &disp->conn_id, 1, &disp->saved_crtc->mode);
        drmModeFreeCrtc(disp->saved_crtc);
    }

    destroy_dumb_buffer(disp, 0);
    destroy_dumb_buffer(disp, 1);

    drmDropMaster(disp->fd);
    close(disp->fd);

    disp->initialized = 0;
}

// Render with scaling
void drm_display_render(struct drm_display *disp, const uint32_t *pixels,
                        int img_width, int img_height) {
    if (!disp->initialized) return;

    int back = 1 - disp->front_buffer;
    uint32_t *fb = (uint32_t *)disp->buffers[back].map;
    int fb_pitch = disp->buffers[back].pitch / 4;

    float scale_x = (float)disp->width / img_width;
    float scale_y = (float)disp->height / img_height;
    float scale = (scale_x < scale_y) ? scale_x : scale_y;

    int scaled_width = (int)(img_width * scale);
    int scaled_height = (int)(img_height * scale);
    int offset_x = (disp->width - scaled_width) / 2;
    int offset_y = (disp->height - scaled_height) / 2;

    if (offset_x > 0 || offset_y > 0) {
        memset(disp->buffers[back].map, 0, disp->buffers[back].size);
    }

    for (int y = 0; y < scaled_height; y++) {
        int src_y = (int)(y / scale);
        if (src_y >= img_height) src_y = img_height - 1;
        const uint32_t *src_row = pixels + src_y * img_width;
        uint32_t *dst_row = fb + (offset_y + y) * fb_pitch + offset_x;

        if (scale >= 0.99f && scale <= 1.01f) {
            memcpy(dst_row, src_row, img_width * sizeof(uint32_t));
        } else {
            for (int x = 0; x < scaled_width; x++) {
                int src_x = (int)(x / scale);
                if (src_x >= img_width) src_x = img_width - 1;
                dst_row[x] = src_row[src_x];
            }
        }
    }

    drmModeSetCrtc(disp->fd, disp->crtc_id, disp->buffers[back].fb_id, 0, 0,
                   &disp->conn_id, 1, &disp->mode);

    disp->front_buffer = back;
}

// Auto-detect video capture device
const char* find_capture_device() {
    static char device_path[32];
    struct v4l2_capability cap;

    for (int i = 0; i < 10; i++) {
        snprintf(device_path, sizeof(device_path), "/dev/video%d", i);
        int fd = open(device_path, O_RDWR);
        if (fd < 0) continue;

        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            int is_capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
                            (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE);
            if (is_capture) {
                printf("Auto-detected: %s (%s)\n", device_path, cap.card);
                close(fd);
                return device_path;
            }
        }
        close(fd);
    }
    return NULL;
}

void print_usage(const char *prog) {
    printf("Usage: %s [device] [resolution] [--lcd]\n", prog);
    printf("  device: /dev/video0, /dev/video1, etc. (default: auto-detect)\n");
    printf("  resolution: 480x640, 544x960, 1088x1920 (default: 544x960)\n");
    printf("  --lcd: Display video on LCD (double-buffered + NEON)\n");
    printf("\nThis program captures MJPG at 30fps and decodes for LCD display.\n");
    printf("\nExamples:\n");
    printf("  %s --lcd\n", prog);
    printf("  %s /dev/video1 1088x1920 --lcd\n", prog);
}

int main(int argc, char *argv[]) {
    const char *device = NULL;
    int req_width = 544;
    int req_height = 960;
    int lcd_mode = 0;

    signal(SIGINT, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--lcd") == 0) {
            lcd_mode = 1;
        } else if (strncmp(argv[i], "/dev/", 5) == 0) {
            device = argv[i];
        } else if (strcmp(argv[i], "480x640") == 0) {
            req_width = 480; req_height = 640;
        } else if (strcmp(argv[i], "544x960") == 0) {
            req_width = 544; req_height = 960;
        } else if (strcmp(argv[i], "1088x1920") == 0) {
            req_width = 1088; req_height = 1920;
        } else {
            printf("Unknown: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (device == NULL) {
        device = find_capture_device();
        if (device == NULL) {
            printf("Error: No video capture device!\n");
            return 1;
        }
    }

    printf("Device: %s\n", device);
    printf("Requested: %dx%d MJPG\n", req_width, req_height);

#ifdef __ARM_NEON
    printf("NEON: Enabled\n");
#else
    printf("NEON: Disabled\n");
#endif

    // Initialize display
    struct drm_display drm_disp;
    if (lcd_mode) {
        if (drm_display_init(&drm_disp) < 0) {
            printf("Failed to init DRM display\n");
            return 1;
        }
    }

    // Open video device
    int fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("Cannot open video device");
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    // Query capabilities
    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    printf("Driver: %s, Card: %s\n", cap.driver, cap.card);

    int is_mplane = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    int is_capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) != 0;

    if (!is_mplane && !is_capture) {
        printf("Not a capture device\n");
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    int buf_type = is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    // Set MJPG format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = buf_type;

    if (is_mplane) {
        fmt.fmt.pix_mp.width = req_width;
        fmt.fmt.pix_mp.height = req_height;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_MJPEG;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    } else {
        fmt.fmt.pix.width = req_width;
        fmt.fmt.pix.height = req_height;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
    }

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    int width, height;
    if (is_mplane) {
        width = fmt.fmt.pix_mp.width;
        height = fmt.fmt.pix_mp.height;
    } else {
        width = fmt.fmt.pix.width;
        height = fmt.fmt.pix.height;
    }

    printf("Format: MJPG %dx%d\n", width, height);

    // Allocate decode buffers
    uint8_t *rgb_buffer = (uint8_t *)malloc(width * height * 3);
    uint32_t *xrgb_buffer = (uint32_t *)malloc(width * height * sizeof(uint32_t));
    if (!rgb_buffer || !xrgb_buffer) {
        printf("Failed to allocate decode buffers\n");
        free(rgb_buffer);
        free(xrgb_buffer);
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    // Request buffers (more for smoother capture)
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        free(rgb_buffer);
        free(xrgb_buffer);
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    // Map buffers
    void *buffers[4];
    size_t buffer_lengths[4];
    struct v4l2_plane planes[VIDEO_MAX_PLANES];

    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (is_mplane) {
            buf.m.planes = planes;
            buf.length = VIDEO_MAX_PLANES;
        }

        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF");
            free(rgb_buffer);
            free(xrgb_buffer);
            close(fd);
            if (lcd_mode) drm_display_cleanup(&drm_disp);
            return 1;
        }

        if (is_mplane) {
            buffer_lengths[i] = planes[0].length;
            buffers[i] = mmap(NULL, buffer_lengths[i], PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, planes[0].m.mem_offset);
        } else {
            buffer_lengths[i] = buf.length;
            buffers[i] = mmap(NULL, buffer_lengths[i], PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, buf.m.offset);
        }

        if (buffers[i] == MAP_FAILED) {
            perror("mmap");
            free(rgb_buffer);
            free(xrgb_buffer);
            close(fd);
            if (lcd_mode) drm_display_cleanup(&drm_disp);
            return 1;
        }
    }

    // Queue all buffers
    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (is_mplane) {
            buf.m.planes = planes;
            buf.length = 1;
        }

        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            free(rgb_buffer);
            free(xrgb_buffer);
            close(fd);
            if (lcd_mode) drm_display_cleanup(&drm_disp);
            return 1;
        }
    }

    // Start streaming
    if (ioctl(fd, VIDIOC_STREAMON, &buf_type) < 0) {
        perror("VIDIOC_STREAMON");
        free(rgb_buffer);
        free(xrgb_buffer);
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    printf("\nCapturing MJPG at 30fps (Ctrl+C to stop)...\n");

    struct timeval start_time, current_time;
    gettimeofday(&start_time, NULL);

    int frame_count = 0;
    int total_frames = 0;
    int decode_errors = 0;
    double last_fps_time = 0;

    while (running) {
        // Dequeue buffer
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        if (is_mplane) {
            buf.m.planes = planes;
            buf.length = 1;
        }

        if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        size_t bytesused = is_mplane ? planes[0].bytesused : buf.bytesused;
        frame_count++;
        total_frames++;

        // Decode MJPEG and render to LCD
        if (lcd_mode) {
            if (decode_mjpeg_to_rgb((uint8_t *)buffers[buf.index], bytesused,
                                    rgb_buffer, width, height) == 0) {
                rgb888_to_xrgb8888(rgb_buffer, xrgb_buffer, width, height);
                drm_display_render(&drm_disp, xrgb_buffer, width, height);
            } else {
                decode_errors++;
            }
        }

        // Re-queue buffer
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            break;
        }

        // FPS display
        gettimeofday(&current_time, NULL);
        double elapsed = (current_time.tv_sec - start_time.tv_sec) +
                        (current_time.tv_usec - start_time.tv_usec) / 1000000.0;

        if (elapsed - last_fps_time >= 1.0) {
            double fps = frame_count / (elapsed - last_fps_time);
            double avg_fps = total_frames / elapsed;
            printf("\rFPS: %.2f (avg: %.2f) | Frames: %d | Errors: %d    ",
                   fps, avg_fps, total_frames, decode_errors);
            fflush(stdout);
            frame_count = 0;
            last_fps_time = elapsed;
        }
    }

    printf("\n");

    // Cleanup
    ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    for (unsigned int i = 0; i < req.count; i++) {
        munmap(buffers[i], buffer_lengths[i]);
    }
    close(fd);

    free(rgb_buffer);
    free(xrgb_buffer);

    if (lcd_mode) {
        drm_display_cleanup(&drm_disp);
    }

    return 0;
}
