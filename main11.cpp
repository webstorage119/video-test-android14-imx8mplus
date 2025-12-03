// main11.cpp - Draw AI2CAM video at specific position on screen
// Usage: main11 --pos X,Y --size WxH
// Example: main11 --pos 100,200 --size 400x300

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <jpeglib.h>
#include <signal.h>
#include <time.h>

static volatile bool running = true;

void signal_handler(int sig) {
    running = false;
}

// Find AI2CAM device
const char* find_camera() {
    for (int i = 0; i < 10; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            if (strstr((char*)cap.card, "AI2CAM") &&
                (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE)) {
                close(fd);
                static char found[32];
                strcpy(found, path);
                return found;
            }
        }
        close(fd);
    }
    return "/dev/video1";
}

// DRM structures
struct DrmDisplay {
    int fd;
    uint32_t crtc_id;
    uint32_t connector_id;
    drmModeModeInfo mode;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
    uint8_t* map;
    int width;
    int height;
};

bool init_drm(DrmDisplay& drm) {
    drm.fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drm.fd < 0) {
        perror("open /dev/dri/card0");
        return false;
    }

    if (drmSetMaster(drm.fd) < 0) {
        fprintf(stderr, "DRM: drmSetMaster failed: %s\n", strerror(errno));
        close(drm.fd);
        return false;
    }

    drmModeRes* res = drmModeGetResources(drm.fd);
    if (!res) {
        perror("drmModeGetResources");
        close(drm.fd);
        return false;
    }

    // Find connected connector
    drmModeConnector* conn = nullptr;
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(drm.fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            break;
        }
        if (conn) drmModeFreeConnector(conn);
        conn = nullptr;
    }

    if (!conn) {
        fprintf(stderr, "No connected display\n");
        drmModeFreeResources(res);
        close(drm.fd);
        return false;
    }

    drm.connector_id = conn->connector_id;
    drm.mode = conn->modes[0];
    drm.width = drm.mode.hdisplay;
    drm.height = drm.mode.vdisplay;

    // Find encoder and CRTC
    drmModeEncoder* enc = drmModeGetEncoder(drm.fd, conn->encoder_id);
    if (!enc) {
        for (int i = 0; i < res->count_encoders; i++) {
            enc = drmModeGetEncoder(drm.fd, res->encoders[i]);
            if (enc) break;
        }
    }

    if (!enc) {
        fprintf(stderr, "No encoder\n");
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        close(drm.fd);
        return false;
    }

    drm.crtc_id = enc->crtc_id ? enc->crtc_id : res->crtcs[0];

    drmModeFreeEncoder(enc);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    // Create dumb buffer
    struct drm_mode_create_dumb create = {};
    create.width = drm.width;
    create.height = drm.height;
    create.bpp = 32;

    if (drmIoctl(drm.fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        close(drm.fd);
        return false;
    }

    drm.handle = create.handle;
    drm.pitch = create.pitch;
    drm.size = create.size;

    // Create framebuffer
    if (drmModeAddFB(drm.fd, drm.width, drm.height, 24, 32, drm.pitch, drm.handle, &drm.fb_id) < 0) {
        perror("drmModeAddFB");
        close(drm.fd);
        return false;
    }

    // Map buffer
    struct drm_mode_map_dumb map = {};
    map.handle = drm.handle;

    if (drmIoctl(drm.fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        close(drm.fd);
        return false;
    }

    drm.map = (uint8_t*)mmap(0, drm.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm.fd, map.offset);
    if (drm.map == MAP_FAILED) {
        perror("mmap");
        close(drm.fd);
        return false;
    }

    // Clear to black
    memset(drm.map, 0, drm.size);

    // Set mode
    if (drmModeSetCrtc(drm.fd, drm.crtc_id, drm.fb_id, 0, 0, &drm.connector_id, 1, &drm.mode) < 0) {
        perror("drmModeSetCrtc");
        close(drm.fd);
        return false;
    }

    printf("DRM: %dx%d initialized\n", drm.width, drm.height);
    return true;
}

void cleanup_drm(DrmDisplay& drm) {
    if (drm.map) munmap(drm.map, drm.size);
    if (drm.fb_id) drmModeRmFB(drm.fd, drm.fb_id);
    if (drm.handle) {
        struct drm_mode_destroy_dumb destroy = { .handle = drm.handle };
        drmIoctl(drm.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    drmDropMaster(drm.fd);
    close(drm.fd);
}

// Decode MJPEG to RGB
bool decode_jpeg(uint8_t* jpeg_data, size_t jpeg_size, uint8_t* rgb_out, int* width, int* height) {
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, jpeg_data, jpeg_size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    *width = cinfo.output_width;
    *height = cinfo.output_height;

    int row_stride = cinfo.output_width * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t* row = rgb_out + cinfo.output_scanline * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

// Draw RGB image at position (dst_x, dst_y) on screen
void draw_at_position(DrmDisplay& drm, uint8_t* rgb, int img_w, int img_h,
                      int dst_x, int dst_y, int dst_w, int dst_h) {
    // Calculate scaling factors
    float scale_x = (float)img_w / dst_w;
    float scale_y = (float)img_h / dst_h;

    for (int y = 0; y < dst_h; y++) {
        int screen_y = dst_y + y;
        if (screen_y < 0 || screen_y >= drm.height) continue;

        int src_y = (int)(y * scale_y);
        if (src_y >= img_h) src_y = img_h - 1;

        uint8_t* dst_row = drm.map + screen_y * drm.pitch + dst_x * 4;
        uint8_t* src_row = rgb + src_y * img_w * 3;

        for (int x = 0; x < dst_w; x++) {
            int screen_x = dst_x + x;
            if (screen_x < 0 || screen_x >= drm.width) continue;

            int src_x = (int)(x * scale_x);
            if (src_x >= img_w) src_x = img_w - 1;

            uint8_t* src = src_row + src_x * 3;
            uint8_t* dst = dst_row + x * 4;

            // RGB to XRGB (BGRX in memory)
            dst[0] = src[2];  // B
            dst[1] = src[1];  // G
            dst[2] = src[0];  // R
            dst[3] = 0xFF;    // X
        }
    }
}

void print_usage(const char* prog) {
    printf("Usage: %s --pos X,Y --size WxH\n", prog);
    printf("Example: %s --pos 100,200 --size 400x300\n", prog);
    printf("\n");
    printf("Options:\n");
    printf("  --pos X,Y      Position on screen (default: 0,0)\n");
    printf("  --size WxH     Size of video area (default: 400x300)\n");
    printf("  --cam WxH      Camera resolution (default: 544x960)\n");
    printf("\n");
    printf("Screen: 800x1280, Camera: AI2CAM MJPG\n");
}

int main(int argc, char** argv) {
    // Default values
    int pos_x = 0, pos_y = 0;
    int size_w = 400, size_h = 300;
    int cam_w = 544, cam_h = 960;

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pos") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%d,%d", &pos_x, &pos_y);
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%dx%d", &size_w, &size_h);
        } else if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%dx%d", &cam_w, &cam_h);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    printf("Position: (%d, %d)\n", pos_x, pos_y);
    printf("Size: %dx%d\n", size_w, size_h);
    printf("Camera: %dx%d MJPG\n", cam_w, cam_h);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    // Find camera
    const char* dev = find_camera();
    printf("Camera: %s\n", dev);

    // Open camera
    int cam_fd = open(dev, O_RDWR);
    if (cam_fd < 0) {
        perror("open camera");
        return 1;
    }

    // Set format
    struct v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = cam_w;
    fmt.fmt.pix.height = cam_h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (ioctl(cam_fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(cam_fd);
        return 1;
    }

    printf("Camera format: %dx%d MJPG\n", fmt.fmt.pix.width, fmt.fmt.pix.height);

    // Request buffers
    struct v4l2_requestbuffers req = {};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(cam_fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(cam_fd);
        return 1;
    }

    // Map buffers
    struct Buffer {
        void* start;
        size_t length;
    };
    Buffer* buffers = new Buffer[req.count];

    for (unsigned i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(cam_fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF");
            close(cam_fd);
            return 1;
        }

        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                                MAP_SHARED, cam_fd, buf.m.offset);

        if (buffers[i].start == MAP_FAILED) {
            perror("mmap");
            close(cam_fd);
            return 1;
        }
    }

    // Queue buffers
    for (unsigned i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(cam_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            close(cam_fd);
            return 1;
        }
    }

    // Start streaming
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(cam_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        close(cam_fd);
        return 1;
    }

    // Initialize DRM
    DrmDisplay drm = {};
    if (!init_drm(drm)) {
        fprintf(stderr, "Failed to init DRM\n");
        close(cam_fd);
        return 1;
    }

    // Allocate RGB buffer
    uint8_t* rgb_buf = new uint8_t[cam_w * cam_h * 3];

    printf("Streaming... Press Ctrl+C to stop\n");

    int frame_count = 0;
    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    while (running) {
        // Dequeue buffer
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(cam_fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        // Decode JPEG
        int img_w, img_h;
        if (decode_jpeg((uint8_t*)buffers[buf.index].start, buf.bytesused,
                        rgb_buf, &img_w, &img_h)) {
            // Draw at position
            draw_at_position(drm, rgb_buf, img_w, img_h, pos_x, pos_y, size_w, size_h);
            frame_count++;
        }

        // Re-queue buffer
        if (ioctl(cam_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            break;
        }

        // Print FPS every second
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) +
                         (now.tv_nsec - start_time.tv_nsec) / 1e9;
        if (elapsed >= 1.0) {
            printf("FPS: %.1f\n", frame_count / elapsed);
            frame_count = 0;
            start_time = now;
        }
    }

    printf("\nStopping...\n");

    // Cleanup
    delete[] rgb_buf;

    ioctl(cam_fd, VIDIOC_STREAMOFF, &type);
    for (unsigned i = 0; i < req.count; i++) {
        munmap(buffers[i].start, buffers[i].length);
    }
    delete[] buffers;
    close(cam_fd);

    cleanup_drm(drm);

    printf("Done\n");
    return 0;
}
