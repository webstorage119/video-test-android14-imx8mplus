#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/videodev2.h>
#include <signal.h>
#include <dirent.h>

// DRM/KMS headers
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

static volatile int running = 1;

void signal_handler(int sig) {
    running = 0;
}

// DRM display context
struct drm_display {
    int fd;
    uint32_t conn_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint8_t *framebuffer;
    size_t fb_size;
    drmModeModeInfo mode;
    uint32_t old_fb_id;
    int initialized;
};

struct bmp_header {
    unsigned char header[54];
};

void write_bmp_header(struct bmp_header *hdr, int width, int height) {
    memset(hdr, 0, sizeof(*hdr));
    hdr->header[0] = 'B';
    hdr->header[1] = 'M';
    int row_size = (width * 3 + 3) & ~3;
    int file_size = 54 + row_size * height;
    *(int*)&hdr->header[2] = file_size;
    *(int*)&hdr->header[10] = 54;
    *(int*)&hdr->header[14] = 40;
    *(int*)&hdr->header[18] = width;
    *(int*)&hdr->header[22] = -height;
    *(short*)&hdr->header[26] = 1;
    *(short*)&hdr->header[28] = 24;
}

void yuyv_to_rgb(unsigned char *yuyv, unsigned char *rgb, int width, int height) {
    for (int i = 0; i < width * height / 2; i++) {
        int y0 = yuyv[i * 4 + 0];
        int u  = yuyv[i * 4 + 1];
        int y1 = yuyv[i * 4 + 2];
        int v  = yuyv[i * 4 + 3];

        int c = y0 - 16;
        int d = u - 128;
        int e = v - 128;

        int r = (298 * c + 409 * e + 128) >> 8;
        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        int b = (298 * c + 516 * d + 128) >> 8;

        rgb[i * 6 + 0] = b < 0 ? 0 : (b > 255 ? 255 : b);
        rgb[i * 6 + 1] = g < 0 ? 0 : (g > 255 ? 255 : g);
        rgb[i * 6 + 2] = r < 0 ? 0 : (r > 255 ? 255 : r);

        c = y1 - 16;
        r = (298 * c + 409 * e + 128) >> 8;
        g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        b = (298 * c + 516 * d + 128) >> 8;

        rgb[i * 6 + 3] = b < 0 ? 0 : (b > 255 ? 255 : b);
        rgb[i * 6 + 4] = g < 0 ? 0 : (g > 255 ? 255 : g);
        rgb[i * 6 + 5] = r < 0 ? 0 : (r > 255 ? 255 : r);
    }
}

// Convert YUYV to XRGB8888 (32-bit) for DRM framebuffer
void yuyv_to_xrgb8888(unsigned char *yuyv, uint32_t *xrgb, int width, int height) {
    for (int i = 0; i < width * height / 2; i++) {
        int y0 = yuyv[i * 4 + 0];
        int u  = yuyv[i * 4 + 1];
        int y1 = yuyv[i * 4 + 2];
        int v  = yuyv[i * 4 + 3];

        int c = y0 - 16;
        int d = u - 128;
        int e = v - 128;

        int r = (298 * c + 409 * e + 128) >> 8;
        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        int b = (298 * c + 516 * d + 128) >> 8;

        r = r < 0 ? 0 : (r > 255 ? 255 : r);
        g = g < 0 ? 0 : (g > 255 ? 255 : g);
        b = b < 0 ? 0 : (b > 255 ? 255 : b);
        xrgb[i * 2] = (0xFF << 24) | (r << 16) | (g << 8) | b;

        c = y1 - 16;
        r = (298 * c + 409 * e + 128) >> 8;
        g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        b = (298 * c + 516 * d + 128) >> 8;

        r = r < 0 ? 0 : (r > 255 ? 255 : r);
        g = g < 0 ? 0 : (g > 255 ? 255 : g);
        b = b < 0 ? 0 : (b > 255 ? 255 : b);
        xrgb[i * 2 + 1] = (0xFF << 24) | (r << 16) | (g << 8) | b;
    }
}

// Simple JPEG decoder for MJPEG frames - outputs XRGB8888
// Note: This is a minimal decoder. For production, use libjpeg-turbo
int decode_jpeg_to_xrgb8888(unsigned char *jpeg_data, size_t jpeg_size,
                            uint32_t *output, int out_width, int out_height) {
    // Find JPEG markers and extract basic info
    // For now, return failure to indicate external decoder needed
    // In production, link against libjpeg-turbo
    (void)jpeg_data;
    (void)jpeg_size;
    (void)output;
    (void)out_width;
    (void)out_height;
    return -1; // Not implemented - use YUYV for LCD display
}

// Auto-detect DRM device
int drm_open_device() {
    char path[64];
    int fd = -1;

    // Try /dev/dri/card0 through card3
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            // Check if this device has display capability
            drmModeRes *res = drmModeGetResources(fd);
            if (res && res->count_connectors > 0 && res->count_crtcs > 0) {
                printf("DRM: Using %s\n", path);

                // Try to become DRM master
                if (drmSetMaster(fd) < 0) {
                    printf("DRM: Warning - drmSetMaster failed: %s\n", strerror(errno));
                    printf("DRM: Trying to drop master from other processes...\n");
                    // Continue anyway, might work with some operations
                } else {
                    printf("DRM: Acquired DRM master\n");
                }

                drmModeFreeResources(res);
                return fd;
            }
            if (res) drmModeFreeResources(res);
            close(fd);
        }
    }

    return -1;
}

// Find a connected display and suitable CRTC
int drm_find_display(struct drm_display *disp) {
    drmModeRes *res = drmModeGetResources(disp->fd);
    if (!res) {
        perror("drmModeGetResources");
        return -1;
    }

    drmModeConnector *conn = NULL;

    // Find a connected connector
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(disp->fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            disp->conn_id = conn->connector_id;
            break;
        }
        if (conn) drmModeFreeConnector(conn);
        conn = NULL;
    }

    if (!conn) {
        printf("DRM: No connected display found\n");
        drmModeFreeResources(res);
        return -1;
    }

    // Use the first (preferred) mode
    disp->mode = conn->modes[0];
    disp->width = disp->mode.hdisplay;
    disp->height = disp->mode.vdisplay;

    printf("DRM: Display %dx%d @ %dHz\n", disp->width, disp->height, disp->mode.vrefresh);

    // Find encoder and CRTC
    drmModeEncoder *enc = NULL;
    if (conn->encoder_id) {
        enc = drmModeGetEncoder(disp->fd, conn->encoder_id);
    }

    if (enc && enc->crtc_id) {
        disp->crtc_id = enc->crtc_id;
    } else {
        // Find a suitable CRTC
        for (int i = 0; i < res->count_crtcs; i++) {
            disp->crtc_id = res->crtcs[i];
            break;
        }
    }

    if (enc) drmModeFreeEncoder(enc);

    // Save old framebuffer for restoration
    drmModeCrtc *crtc = drmModeGetCrtc(disp->fd, disp->crtc_id);
    if (crtc) {
        disp->old_fb_id = crtc->buffer_id;
        drmModeFreeCrtc(crtc);
    }

    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    return 0;
}

// Create a dumb buffer for the framebuffer
int drm_create_fb(struct drm_display *disp) {
    struct drm_mode_create_dumb create = {};
    create.width = disp->width;
    create.height = disp->height;
    create.bpp = 32;

    if (drmIoctl(disp->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        return -1;
    }

    disp->handle = create.handle;
    disp->pitch = create.pitch;
    disp->fb_size = create.size;

    // Create framebuffer object
    if (drmModeAddFB(disp->fd, disp->width, disp->height, 24, 32,
                     disp->pitch, disp->handle, &disp->fb_id) < 0) {
        perror("drmModeAddFB");
        return -1;
    }

    // Map the buffer
    struct drm_mode_map_dumb map = {};
    map.handle = disp->handle;

    if (drmIoctl(disp->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        return -1;
    }

    disp->framebuffer = (uint8_t *)mmap(NULL, disp->fb_size,
                                        PROT_READ | PROT_WRITE, MAP_SHARED,
                                        disp->fd, map.offset);

    if (disp->framebuffer == MAP_FAILED) {
        perror("mmap framebuffer");
        return -1;
    }

    // Clear to black
    memset(disp->framebuffer, 0, disp->fb_size);

    return 0;
}

// Set the display mode
int drm_set_mode(struct drm_display *disp) {
    if (drmModeSetCrtc(disp->fd, disp->crtc_id, disp->fb_id, 0, 0,
                       &disp->conn_id, 1, &disp->mode) < 0) {
        perror("drmModeSetCrtc");
        return -1;
    }
    return 0;
}

// Initialize DRM display
int drm_init(struct drm_display *disp) {
    memset(disp, 0, sizeof(*disp));

    disp->fd = drm_open_device();
    if (disp->fd < 0) {
        printf("DRM: Failed to open DRM device\n");
        return -1;
    }

    if (drm_find_display(disp) < 0) {
        close(disp->fd);
        return -1;
    }

    if (drm_create_fb(disp) < 0) {
        close(disp->fd);
        return -1;
    }

    if (drm_set_mode(disp) < 0) {
        munmap(disp->framebuffer, disp->fb_size);
        close(disp->fd);
        return -1;
    }

    disp->initialized = 1;
    printf("DRM: Initialized successfully\n");
    return 0;
}

// Cleanup DRM
void drm_cleanup(struct drm_display *disp) {
    if (!disp->initialized) return;

    // Restore old framebuffer if any
    if (disp->old_fb_id) {
        drmModeSetCrtc(disp->fd, disp->crtc_id, disp->old_fb_id, 0, 0,
                       &disp->conn_id, 1, &disp->mode);
    }

    if (disp->framebuffer && disp->framebuffer != MAP_FAILED) {
        munmap(disp->framebuffer, disp->fb_size);
    }

    if (disp->fb_id) {
        drmModeRmFB(disp->fd, disp->fb_id);
    }

    if (disp->handle) {
        struct drm_mode_destroy_dumb destroy = {};
        destroy.handle = disp->handle;
        drmIoctl(disp->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }

    if (disp->fd >= 0) {
        close(disp->fd);
    }

    disp->initialized = 0;
}

// Draw frame to LCD - scales/centers the image
void drm_draw_frame(struct drm_display *disp, uint32_t *pixels,
                    int img_width, int img_height) {
    if (!disp->initialized) return;

    uint32_t *fb = (uint32_t *)disp->framebuffer;
    int fb_width = disp->width;
    int fb_height = disp->height;
    int fb_pitch = disp->pitch / 4;  // pitch in pixels

    // Calculate scaling to fit display while maintaining aspect ratio
    float scale_x = (float)fb_width / img_width;
    float scale_y = (float)fb_height / img_height;
    float scale = (scale_x < scale_y) ? scale_x : scale_y;

    int scaled_width = (int)(img_width * scale);
    int scaled_height = (int)(img_height * scale);

    // Center on display
    int offset_x = (fb_width - scaled_width) / 2;
    int offset_y = (fb_height - scaled_height) / 2;

    // Clear framebuffer (black bars)
    memset(disp->framebuffer, 0, disp->fb_size);

    // Scale and copy image using nearest-neighbor
    for (int y = 0; y < scaled_height; y++) {
        int src_y = (int)(y / scale);
        if (src_y >= img_height) src_y = img_height - 1;

        for (int x = 0; x < scaled_width; x++) {
            int src_x = (int)(x / scale);
            if (src_x >= img_width) src_x = img_width - 1;

            int dst_idx = (offset_y + y) * fb_pitch + (offset_x + x);
            int src_idx = src_y * img_width + src_x;

            fb[dst_idx] = pixels[src_idx];
        }
    }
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
                printf("Auto-detected capture device: %s (%s)\n", device_path, cap.card);
                close(fd);
                return device_path;
            }
        }
        close(fd);
    }
    return NULL;
}

void print_usage(const char *prog) {
    printf("Usage: %s [device] [resolution] [format] [mode options]\n", prog);
    printf("  device: /dev/video0, /dev/video1, etc. (default: auto-detect)\n");
    printf("  resolution: 480x640, 544x960, 1088x1920 (default: 480x640)\n");
    printf("  format: YUYV, MJPG, H264 (default: YUYV)\n");
    printf("\nMode options (can be combined):\n");
    printf("  --save    Save one frame to /data/local/tmp/frame.* and exit\n");
    printf("  --stream  Start HTTP MJPEG server on port 8080\n");
    printf("  --lcd     Display video on LCD via DRM/KMS\n");
    printf("\nExamples:\n");
    printf("  %s                                      # FPS mode, auto-detect device\n", prog);
    printf("  %s /dev/video1 480x640 YUYV --lcd      # Display on LCD\n", prog);
    printf("  %s /dev/video1 544x960 MJPG --stream   # HTTP streaming\n", prog);
    printf("  %s /dev/video1 480x640 YUYV --lcd --stream  # LCD + HTTP\n", prog);
    printf("\nVLC: Open http://<device-ip>:8080 to view stream\n");
}

int main(int argc, char *argv[]) {
    const char *device = NULL;  // Will auto-detect if not specified
    int req_width = 480;
    int req_height = 640;
    __u32 req_pixfmt = V4L2_PIX_FMT_YUYV;
    const char *fmt_name = "YUYV";
    int save_frame = 0;
    int stream_mode = 0;
    int lcd_mode = 0;

    signal(SIGINT, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--save") == 0) {
            save_frame = 1;
        } else if (strcmp(argv[i], "--stream") == 0) {
            stream_mode = 1;
        } else if (strcmp(argv[i], "--lcd") == 0) {
            lcd_mode = 1;
        } else if (strncmp(argv[i], "/dev/", 5) == 0) {
            device = argv[i];
        } else if (strcmp(argv[i], "480x640") == 0) {
            req_width = 480;
            req_height = 640;
        } else if (strcmp(argv[i], "544x960") == 0) {
            req_width = 544;
            req_height = 960;
        } else if (strcmp(argv[i], "1088x1920") == 0) {
            req_width = 1088;
            req_height = 1920;
        } else if (strcmp(argv[i], "YUYV") == 0) {
            req_pixfmt = V4L2_PIX_FMT_YUYV;
            fmt_name = "YUYV";
        } else if (strcmp(argv[i], "MJPG") == 0) {
            req_pixfmt = V4L2_PIX_FMT_MJPEG;
            fmt_name = "MJPG";
        } else if (strcmp(argv[i], "H264") == 0) {
            req_pixfmt = V4L2_PIX_FMT_H264;
            fmt_name = "H264";
        } else {
            printf("Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    // LCD mode requires YUYV format (we have converter for it)
    if (lcd_mode && req_pixfmt != V4L2_PIX_FMT_YUYV) {
        printf("Warning: LCD mode works best with YUYV format. Switching to YUYV.\n");
        req_pixfmt = V4L2_PIX_FMT_YUYV;
        fmt_name = "YUYV";
    }

    // Auto-detect capture device if not specified
    if (device == NULL) {
        device = find_capture_device();
        if (device == NULL) {
            printf("Error: No video capture device found!\n");
            return 1;
        }
    }

    printf("Device: %s\n", device);
    printf("Requested: %dx%d %s\n", req_width, req_height, fmt_name);
    printf("Modes: %s%s%s%s\n",
           save_frame ? "save " : "",
           stream_mode ? "stream " : "",
           lcd_mode ? "lcd " : "",
           (!save_frame && !stream_mode && !lcd_mode) ? "FPS" : "");

    // Initialize DRM display if LCD mode requested
    struct drm_display drm_disp;
    uint32_t *lcd_buffer = NULL;

    if (lcd_mode) {
        if (drm_init(&drm_disp) < 0) {
            printf("Failed to initialize DRM display. Continuing without LCD.\n");
            lcd_mode = 0;
        } else {
            // Allocate conversion buffer
            lcd_buffer = (uint32_t *)malloc(req_width * req_height * sizeof(uint32_t));
            if (!lcd_buffer) {
                printf("Failed to allocate LCD buffer\n");
                drm_cleanup(&drm_disp);
                lcd_mode = 0;
            }
        }
    }

    // Open video device
    int fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("Cannot open video device");
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // Query capabilities
    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    printf("Driver: %s\n", cap.driver);
    printf("Card: %s\n", cap.card);

    int is_mplane = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    int is_capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) != 0;

    if (!is_mplane && !is_capture) {
        printf("Device does not support video capture\n");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    int buf_type = is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    // Get current format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = buf_type;

    if (ioctl(fd, VIDIOC_G_FMT, &fmt) < 0) {
        perror("VIDIOC_G_FMT");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    int width, height;
    __u32 pixfmt;

    // Set requested resolution and format
    if (is_mplane) {
        fmt.fmt.pix_mp.width = req_width;
        fmt.fmt.pix_mp.height = req_height;
        fmt.fmt.pix_mp.pixelformat = req_pixfmt;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    } else {
        fmt.fmt.pix.width = req_width;
        fmt.fmt.pix.height = req_height;
        fmt.fmt.pix.pixelformat = req_pixfmt;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
    }

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    if (is_mplane) {
        width = fmt.fmt.pix_mp.width;
        height = fmt.fmt.pix_mp.height;
        pixfmt = fmt.fmt.pix_mp.pixelformat;
    } else {
        width = fmt.fmt.pix.width;
        height = fmt.fmt.pix.height;
        pixfmt = fmt.fmt.pix.pixelformat;
    }

    printf("Set format: %c%c%c%c %dx%d\n",
           pixfmt & 0xFF, (pixfmt >> 8) & 0xFF,
           (pixfmt >> 16) & 0xFF, (pixfmt >> 24) & 0xFF,
           width, height);

    // Request buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 1;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // Query buffer
    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = buf_type;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = 0;
    if (is_mplane) {
        buf.m.planes = planes;
        buf.length = VIDEO_MAX_PLANES;
    }

    if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
        perror("VIDIOC_QUERYBUF");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // mmap buffer
    void *buffer;
    size_t buffer_length;
    if (is_mplane) {
        buffer_length = planes[0].length;
        buffer = mmap(NULL, buffer_length, PROT_READ | PROT_WRITE, MAP_SHARED,
                      fd, planes[0].m.mem_offset);
    } else {
        buffer_length = buf.length;
        buffer = mmap(NULL, buffer_length, PROT_READ | PROT_WRITE, MAP_SHARED,
                      fd, buf.m.offset);
    }

    if (buffer == MAP_FAILED) {
        perror("mmap");
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // Queue buffer
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = buf_type;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = 0;
    if (is_mplane) {
        buf.m.planes = planes;
        buf.length = 1;
    }

    if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
        perror("VIDIOC_QBUF");
        munmap(buffer, buffer_length);
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // Start streaming
    if (ioctl(fd, VIDIOC_STREAMON, &buf_type) < 0) {
        perror("VIDIOC_STREAMON");
        munmap(buffer, buffer_length);
        close(fd);
        if (lcd_mode) {
            free(lcd_buffer);
            drm_cleanup(&drm_disp);
        }
        return 1;
    }

    // HTTP server setup for streaming mode
    int server_fd = -1;
    if (stream_mode) {
        server_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (server_fd < 0) {
            perror("socket");
            stream_mode = 0;
        } else {
            int opt = 1;
            setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = htons(8080);

            if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
                perror("bind");
                close(server_fd);
                stream_mode = 0;
            } else if (listen(server_fd, 1) < 0) {
                perror("listen");
                close(server_fd);
                stream_mode = 0;
            } else {
                printf("\n=== HTTP MJPEG Server started on port 8080 ===\n");
                printf("Open VLC and connect to: http://<device-ip>:8080\n");
            }
        }
    }

    if (save_frame) {
        // Save one frame mode
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        if (is_mplane) {
            buf.m.planes = planes;
            buf.length = 1;
        }

        if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            perror("VIDIOC_DQBUF");
        } else {
            size_t bytesused = is_mplane ? planes[0].bytesused : buf.bytesused;
            printf("Captured %zu bytes\n", bytesused);

            // Display on LCD if enabled
            if (lcd_mode && pixfmt == V4L2_PIX_FMT_YUYV) {
                yuyv_to_xrgb8888((unsigned char *)buffer, lcd_buffer, width, height);
                drm_draw_frame(&drm_disp, lcd_buffer, width, height);
                printf("Displayed on LCD\n");
            }

            if (pixfmt == V4L2_PIX_FMT_YUYV) {
                unsigned char *rgb = (unsigned char *)malloc(width * height * 3);
                if (rgb) {
                    yuyv_to_rgb((unsigned char *)buffer, rgb, width, height);
                    FILE *f = fopen("/data/local/tmp/frame.bmp", "wb");
                    if (f) {
                        struct bmp_header hdr;
                        write_bmp_header(&hdr, width, height);
                        fwrite(hdr.header, sizeof(hdr.header), 1, f);
                        fwrite(rgb, width * height * 3, 1, f);
                        fclose(f);
                        printf("Saved /data/local/tmp/frame.bmp\n");
                    }
                    free(rgb);
                }
            } else {
                const char *ext = (pixfmt == V4L2_PIX_FMT_MJPEG) ? "jpg" : "h264";
                char filename[64];
                snprintf(filename, sizeof(filename), "/data/local/tmp/frame.%s", ext);
                FILE *f = fopen(filename, "wb");
                if (f) {
                    fwrite(buffer, bytesused, 1, f);
                    fclose(f);
                    printf("Saved %s\n", filename);
                }
            }
        }
    } else {
        // Continuous capture loop (FPS, LCD, and/or streaming)
        printf("\nCapturing (press Ctrl+C to stop)...\n");

        struct timeval start_time, current_time;
        gettimeofday(&start_time, NULL);

        int frame_count = 0;
        int total_frames = 0;
        double last_fps_time = 0;

        int client_fd = -1;

        while (running) {
            // Accept new client for streaming if needed
            if (stream_mode && client_fd < 0) {
                fd_set read_fds;
                struct timeval tv = {0, 0};  // Non-blocking check
                FD_ZERO(&read_fds);
                FD_SET(server_fd, &read_fds);

                if (select(server_fd + 1, &read_fds, NULL, NULL, &tv) > 0) {
                    struct sockaddr_in client_addr;
                    socklen_t client_len = sizeof(client_addr);
                    client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);

                    if (client_fd >= 0) {
                        printf("Client connected: %s\n", inet_ntoa(client_addr.sin_addr));

                        // Read HTTP request (discard)
                        char req_buf[1024];
                        read(client_fd, req_buf, sizeof(req_buf));

                        // Send HTTP header
                        const char *http_header =
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
                            "Cache-Control: no-cache\r\n"
                            "Connection: close\r\n"
                            "\r\n";

                        if (write(client_fd, http_header, strlen(http_header)) < 0) {
                            close(client_fd);
                            client_fd = -1;
                        }
                    }
                }
            }

            // Dequeue buffer
            memset(&buf, 0, sizeof(buf));
            memset(planes, 0, sizeof(planes));
            buf.type = buf_type;
            buf.memory = V4L2_MEMORY_MMAP;
            if (is_mplane) {
                buf.m.planes = planes;
                buf.length = 1;
            }

            if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
                perror("VIDIOC_DQBUF");
                break;
            }

            size_t bytesused = is_mplane ? planes[0].bytesused : buf.bytesused;
            frame_count++;
            total_frames++;

            // Display on LCD
            if (lcd_mode && pixfmt == V4L2_PIX_FMT_YUYV) {
                yuyv_to_xrgb8888((unsigned char *)buffer, lcd_buffer, width, height);
                drm_draw_frame(&drm_disp, lcd_buffer, width, height);
            }

            // Stream to client
            if (client_fd >= 0 && pixfmt == V4L2_PIX_FMT_MJPEG) {
                char frame_header[128];
                int header_len = snprintf(frame_header, sizeof(frame_header),
                    "--frame\r\n"
                    "Content-Type: image/jpeg\r\n"
                    "Content-Length: %zu\r\n"
                    "\r\n", bytesused);

                int send_failed = 0;
                if (write(client_fd, frame_header, header_len) < 0) send_failed = 1;
                if (!send_failed && write(client_fd, buffer, bytesused) < 0) send_failed = 1;
                if (!send_failed && write(client_fd, "\r\n", 2) < 0) send_failed = 1;

                if (send_failed) {
                    printf("Client disconnected\n");
                    close(client_fd);
                    client_fd = -1;
                }
            }

            // Re-queue buffer
            memset(&buf, 0, sizeof(buf));
            memset(planes, 0, sizeof(planes));
            buf.type = buf_type;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = 0;
            if (is_mplane) {
                buf.m.planes = planes;
                buf.length = 1;
            }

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
                printf("\rFPS: %.2f (avg: %.2f) | Frames: %d    ", fps, avg_fps, total_frames);
                fflush(stdout);
                frame_count = 0;
                last_fps_time = elapsed;
            }
        }

        printf("\n");

        if (client_fd >= 0) close(client_fd);
    }

    // Cleanup
    if (server_fd >= 0) close(server_fd);

    ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    munmap(buffer, buffer_length);
    close(fd);

    if (lcd_mode) {
        free(lcd_buffer);
        drm_cleanup(&drm_disp);
    }

    return 0;
}
