// main8.cpp - V4L2 H.264 capture + VPU decode + ISI M2M color conversion for 30fps LCD
// Pipeline: AI2CAM (H.264) -> VPU decoder (NV12) -> ISI M2M (XRGB) -> DRM display
// Usage: main8 [resolution] [--lcd]

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <linux/videodev2.h>
#include <signal.h>

// DRM headers
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#ifndef DRM_CONNECTED
#define DRM_CONNECTED 1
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

// V4L2 buffer info
struct v4l2_buffer_info {
    void *start;
    size_t length;
    int fd;  // For DMABUF
};

// VPU M2M decoder context
struct vpu_decoder {
    int fd;
    int width;
    int height;

    // Output buffers (H.264 input to decoder)
    struct v4l2_buffer_info output_buffers[4];
    int output_buf_count;

    // Capture buffers (decoded NV12 output)
    struct v4l2_buffer_info capture_buffers[4];
    int capture_buf_count;

    int streaming;
    int initialized;
};

// ISI M2M color converter context
struct isi_converter {
    int fd;
    int src_width, src_height;
    int dst_width, dst_height;

    // Output buffers (NV12 input)
    struct v4l2_buffer_info output_buffers[4];
    int output_buf_count;

    // Capture buffers (XRGB output)
    struct v4l2_buffer_info capture_buffers[4];
    int capture_buf_count;

    int streaming;
    int initialized;
};

// Find AI2CAM device
const char* find_camera_device() {
    static char device[32];
    for (int i = 0; i < 10; i++) {
        snprintf(device, sizeof(device), "/dev/video%d", i);
        int fd = open(device, O_RDWR);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            if (strstr((char*)cap.card, "AI2CAM")) {
                close(fd);
                printf("Auto-detected: %s (AI2CAM)\n", device);
                return device;
            }
        }
        close(fd);
    }
    return "/dev/video1";
}

// Find VPU decoder device
const char* find_vpu_decoder() {
    static char device[32];
    for (int i = 3; i < 10; i++) {
        snprintf(device, sizeof(device), "/dev/video%d", i);
        int fd = open(device, O_RDWR);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            if (cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) {
                printf("Found VPU decoder: %s (%s)\n", device, cap.driver);
                close(fd);
                return device;
            }
        }
        close(fd);
    }
    return NULL;
}

// Initialize DRM display
int init_drm(struct drm_display *disp) {
    disp->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (disp->fd < 0) {
        perror("Failed to open DRM device");
        return -1;
    }

    if (drmSetMaster(disp->fd) < 0) {
        fprintf(stderr, "DRM: drmSetMaster failed: %s\n", strerror(errno));
        close(disp->fd);
        return -1;
    }

    drmModeRes *res = drmModeGetResources(disp->fd);
    if (!res) {
        perror("drmModeGetResources failed");
        close(disp->fd);
        return -1;
    }

    drmModeConnector *conn = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(disp->fd, res->connectors[i]);
        if (conn && conn->connection == DRM_CONNECTED && conn->count_modes > 0) {
            break;
        }
        if (conn) drmModeFreeConnector(conn);
        conn = NULL;
    }

    if (!conn) {
        fprintf(stderr, "No connected display found\n");
        drmModeFreeResources(res);
        close(disp->fd);
        return -1;
    }

    disp->conn_id = conn->connector_id;
    disp->mode = conn->modes[0];
    disp->width = disp->mode.hdisplay;
    disp->height = disp->mode.vdisplay;

    drmModeEncoder *enc = drmModeGetEncoder(disp->fd, conn->encoder_id);
    if (!enc) {
        for (int i = 0; i < conn->count_encoders; i++) {
            enc = drmModeGetEncoder(disp->fd, conn->encoders[i]);
            if (enc) break;
        }
    }

    if (!enc) {
        fprintf(stderr, "No encoder found\n");
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        close(disp->fd);
        return -1;
    }

    disp->crtc_id = enc->crtc_id;
    if (!disp->crtc_id) {
        for (int i = 0; i < res->count_crtcs; i++) {
            if (enc->possible_crtcs & (1 << i)) {
                disp->crtc_id = res->crtcs[i];
                break;
            }
        }
    }

    disp->saved_crtc = drmModeGetCrtc(disp->fd, disp->crtc_id);

    // Create double buffers
    for (int i = 0; i < 2; i++) {
        struct drm_mode_create_dumb create = {};
        create.width = disp->width;
        create.height = disp->height;
        create.bpp = 32;

        if (drmIoctl(disp->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) {
            perror("DRM_IOCTL_MODE_CREATE_DUMB failed");
            return -1;
        }

        disp->buffers[i].handle = create.handle;
        disp->buffers[i].pitch = create.pitch;
        disp->buffers[i].size = create.size;

        if (drmModeAddFB(disp->fd, disp->width, disp->height, 24, 32,
                         disp->buffers[i].pitch, disp->buffers[i].handle,
                         &disp->buffers[i].fb_id) < 0) {
            perror("drmModeAddFB failed");
            return -1;
        }

        struct drm_mode_map_dumb map = {};
        map.handle = disp->buffers[i].handle;
        if (drmIoctl(disp->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
            perror("DRM_IOCTL_MODE_MAP_DUMB failed");
            return -1;
        }

        disp->buffers[i].map = (uint8_t*)mmap(0, disp->buffers[i].size,
                                               PROT_READ | PROT_WRITE, MAP_SHARED,
                                               disp->fd, map.offset);
        if (disp->buffers[i].map == MAP_FAILED) {
            perror("mmap failed");
            return -1;
        }
        memset(disp->buffers[i].map, 0, disp->buffers[i].size);
    }

    disp->front_buffer = 0;
    drmModeSetCrtc(disp->fd, disp->crtc_id, disp->buffers[0].fb_id, 0, 0,
                   &disp->conn_id, 1, &disp->mode);

    printf("DRM: Display %dx%d @ %dHz\n", disp->width, disp->height, disp->mode.vrefresh);

    drmModeFreeEncoder(enc);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    disp->initialized = 1;
    return 0;
}

void cleanup_drm(struct drm_display *disp) {
    if (!disp->initialized) return;

    if (disp->saved_crtc) {
        drmModeSetCrtc(disp->fd, disp->saved_crtc->crtc_id, disp->saved_crtc->buffer_id,
                       disp->saved_crtc->x, disp->saved_crtc->y, &disp->conn_id, 1,
                       &disp->saved_crtc->mode);
        drmModeFreeCrtc(disp->saved_crtc);
    }

    for (int i = 0; i < 2; i++) {
        if (disp->buffers[i].map)
            munmap(disp->buffers[i].map, disp->buffers[i].size);
        if (disp->buffers[i].fb_id)
            drmModeRmFB(disp->fd, disp->buffers[i].fb_id);
        if (disp->buffers[i].handle) {
            struct drm_mode_destroy_dumb destroy = { .handle = disp->buffers[i].handle };
            drmIoctl(disp->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        }
    }

    drmDropMaster(disp->fd);
    close(disp->fd);
}

// Initialize ISI M2M converter
int init_isi(struct isi_converter *isi, int src_w, int src_h, int dst_w, int dst_h) {
    isi->fd = open("/dev/video0", O_RDWR);
    if (isi->fd < 0) {
        perror("Failed to open ISI M2M device");
        return -1;
    }

    struct v4l2_capability cap;
    if (ioctl(isi->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("ISI VIDIOC_QUERYCAP failed");
        close(isi->fd);
        return -1;
    }
    printf("ISI: %s, caps=0x%x\n", cap.driver, cap.capabilities);

    isi->src_width = src_w;
    isi->src_height = src_h;
    isi->dst_width = dst_w;
    isi->dst_height = dst_h;

    // Set output format (NV12 input to ISI)
    struct v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.width = src_w;
    fmt.fmt.pix_mp.height = src_h;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = src_w * src_h * 3 / 2;
    fmt.fmt.pix_mp.plane_fmt[0].bytesperline = src_w;

    if (ioctl(isi->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("ISI set output format failed");
        close(isi->fd);
        return -1;
    }
    printf("ISI: Output format set: NV12 %dx%d\n", src_w, src_h);

    // Set capture format (XRGB output from ISI)
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = dst_w;
    fmt.fmt.pix_mp.height = dst_h;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_XBGR32;  // XRGB8888
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = dst_w * dst_h * 4;
    fmt.fmt.pix_mp.plane_fmt[0].bytesperline = dst_w * 4;

    if (ioctl(isi->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("ISI set capture format failed");
        close(isi->fd);
        return -1;
    }
    printf("ISI: Capture format set: XRGB %dx%d\n", dst_w, dst_h);

    // Request output buffers
    struct v4l2_requestbuffers req = {};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(isi->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("ISI request output buffers failed");
        close(isi->fd);
        return -1;
    }
    isi->output_buf_count = req.count;

    // Map output buffers
    for (int i = 0; i < isi->output_buf_count; i++) {
        struct v4l2_buffer buf = {};
        struct v4l2_plane planes[1] = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (ioctl(isi->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("ISI query output buffer failed");
            return -1;
        }

        isi->output_buffers[i].length = planes[0].length;
        isi->output_buffers[i].start = mmap(NULL, planes[0].length,
                                             PROT_READ | PROT_WRITE, MAP_SHARED,
                                             isi->fd, planes[0].m.mem_offset);
        if (isi->output_buffers[i].start == MAP_FAILED) {
            perror("ISI mmap output buffer failed");
            return -1;
        }
    }
    printf("ISI: Allocated %d output buffers\n", isi->output_buf_count);

    // Request capture buffers
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(isi->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("ISI request capture buffers failed");
        return -1;
    }
    isi->capture_buf_count = req.count;

    // Map capture buffers and queue them
    for (int i = 0; i < isi->capture_buf_count; i++) {
        struct v4l2_buffer buf = {};
        struct v4l2_plane planes[1] = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (ioctl(isi->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("ISI query capture buffer failed");
            return -1;
        }

        isi->capture_buffers[i].length = planes[0].length;
        isi->capture_buffers[i].start = mmap(NULL, planes[0].length,
                                              PROT_READ | PROT_WRITE, MAP_SHARED,
                                              isi->fd, planes[0].m.mem_offset);
        if (isi->capture_buffers[i].start == MAP_FAILED) {
            perror("ISI mmap capture buffer failed");
            return -1;
        }

        // Queue capture buffer
        if (ioctl(isi->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("ISI queue capture buffer failed");
            return -1;
        }
    }
    printf("ISI: Allocated %d capture buffers\n", isi->capture_buf_count);

    // Start streaming
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (ioctl(isi->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("ISI start output streaming failed");
        return -1;
    }

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(isi->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("ISI start capture streaming failed");
        return -1;
    }

    isi->streaming = 1;
    isi->initialized = 1;
    printf("ISI: M2M converter initialized\n");
    return 0;
}

void cleanup_isi(struct isi_converter *isi) {
    if (!isi->initialized) return;

    if (isi->streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        ioctl(isi->fd, VIDIOC_STREAMOFF, &type);
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(isi->fd, VIDIOC_STREAMOFF, &type);
    }

    for (int i = 0; i < isi->output_buf_count; i++) {
        if (isi->output_buffers[i].start)
            munmap(isi->output_buffers[i].start, isi->output_buffers[i].length);
    }
    for (int i = 0; i < isi->capture_buf_count; i++) {
        if (isi->capture_buffers[i].start)
            munmap(isi->capture_buffers[i].start, isi->capture_buffers[i].length);
    }

    close(isi->fd);
}

// Initialize VPU decoder (simplified from main7)
int init_vpu(struct vpu_decoder *vpu, int width, int height) {
    const char *vpu_dev = find_vpu_decoder();
    if (!vpu_dev) {
        fprintf(stderr, "No VPU decoder found\n");
        return -1;
    }

    vpu->fd = open(vpu_dev, O_RDWR);
    if (vpu->fd < 0) {
        perror("Failed to open VPU device");
        return -1;
    }

    struct v4l2_capability cap;
    if (ioctl(vpu->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VPU VIDIOC_QUERYCAP failed");
        close(vpu->fd);
        return -1;
    }
    printf("VPU: %s, caps=0x%x\n", cap.driver, cap.capabilities);

    vpu->width = width;
    vpu->height = height;

    // Set output format (H.264 input)
    struct v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = width * height;

    if (ioctl(vpu->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VPU set output format failed");
        close(vpu->fd);
        return -1;
    }
    printf("VPU: Output format set: H.264 %dx%d\n", width, height);

    // Set capture format (NV12 output)
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.num_planes = 1;

    if (ioctl(vpu->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VPU set capture format failed");
        close(vpu->fd);
        return -1;
    }
    printf("VPU: Capture format set: NV12 %dx%d\n", width, height);

    // Request output buffers
    struct v4l2_requestbuffers req = {};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(vpu->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VPU request output buffers failed");
        close(vpu->fd);
        return -1;
    }
    vpu->output_buf_count = req.count;

    // Map output buffers
    for (int i = 0; i < vpu->output_buf_count; i++) {
        struct v4l2_buffer buf = {};
        struct v4l2_plane planes[1] = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (ioctl(vpu->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VPU query output buffer failed");
            return -1;
        }

        vpu->output_buffers[i].length = planes[0].length;
        vpu->output_buffers[i].start = mmap(NULL, planes[0].length,
                                             PROT_READ | PROT_WRITE, MAP_SHARED,
                                             vpu->fd, planes[0].m.mem_offset);
        if (vpu->output_buffers[i].start == MAP_FAILED) {
            perror("VPU mmap output buffer failed");
            return -1;
        }
    }
    printf("VPU: Allocated %d output buffers\n", vpu->output_buf_count);

    // Request capture buffers
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(vpu->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VPU request capture buffers failed");
        return -1;
    }
    vpu->capture_buf_count = req.count;

    // Map capture buffers and queue them
    for (int i = 0; i < vpu->capture_buf_count; i++) {
        struct v4l2_buffer buf = {};
        struct v4l2_plane planes[1] = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (ioctl(vpu->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VPU query capture buffer failed");
            return -1;
        }

        vpu->capture_buffers[i].length = planes[0].length;
        vpu->capture_buffers[i].start = mmap(NULL, planes[0].length,
                                              PROT_READ | PROT_WRITE, MAP_SHARED,
                                              vpu->fd, planes[0].m.mem_offset);
        if (vpu->capture_buffers[i].start == MAP_FAILED) {
            perror("VPU mmap capture buffer failed");
            return -1;
        }

        // Queue capture buffer
        if (ioctl(vpu->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VPU queue capture buffer failed");
            return -1;
        }
    }
    printf("VPU: Allocated %d capture buffers\n", vpu->capture_buf_count);

    // Start streaming
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (ioctl(vpu->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VPU start output streaming failed");
        return -1;
    }

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(vpu->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VPU start capture streaming failed");
        return -1;
    }

    vpu->streaming = 1;
    vpu->initialized = 1;
    printf("VPU: Decoder initialized\n");
    return 0;
}

void cleanup_vpu(struct vpu_decoder *vpu) {
    if (!vpu->initialized) return;

    if (vpu->streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        ioctl(vpu->fd, VIDIOC_STREAMOFF, &type);
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(vpu->fd, VIDIOC_STREAMOFF, &type);
    }

    for (int i = 0; i < vpu->output_buf_count; i++) {
        if (vpu->output_buffers[i].start)
            munmap(vpu->output_buffers[i].start, vpu->output_buffers[i].length);
    }
    for (int i = 0; i < vpu->capture_buf_count; i++) {
        if (vpu->capture_buffers[i].start)
            munmap(vpu->capture_buffers[i].start, vpu->capture_buffers[i].length);
    }

    close(vpu->fd);
}

int main(int argc, char *argv[]) {
    int width = 1088, height = 1920;
    int use_lcd = 0;

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--lcd") == 0) {
            use_lcd = 1;
        } else if (strchr(argv[i], 'x')) {
            sscanf(argv[i], "%dx%d", &width, &height);
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    const char *cam_dev = find_camera_device();
    printf("Device: %s\n", cam_dev);
    printf("Requested: %dx%d H.264 + ISI CSC\n", width, height);

    // Open camera
    int cam_fd = open(cam_dev, O_RDWR);
    if (cam_fd < 0) {
        perror("Failed to open camera");
        return 1;
    }

    struct v4l2_capability cap;
    if (ioctl(cam_fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP failed");
        close(cam_fd);
        return 1;
    }
    printf("Driver: %s, Card: %s\n", cap.driver, cap.card);

    // Set H.264 format
    struct v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (ioctl(cam_fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT failed for H.264");
        close(cam_fd);
        return 1;
    }
    printf("Format: H.264 %dx%d\n", fmt.fmt.pix.width, fmt.fmt.pix.height);

    // Request camera buffers
    struct v4l2_requestbuffers req = {};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(cam_fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS failed");
        close(cam_fd);
        return 1;
    }

    struct v4l2_buffer_info cam_buffers[4];
    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(cam_fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF failed");
            close(cam_fd);
            return 1;
        }

        cam_buffers[i].length = buf.length;
        cam_buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, cam_fd, buf.m.offset);
        if (cam_buffers[i].start == MAP_FAILED) {
            perror("mmap failed");
            close(cam_fd);
            return 1;
        }
    }

    // Queue camera buffers
    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(cam_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF failed");
            return 1;
        }
    }

    // Initialize VPU decoder
    struct vpu_decoder vpu = {};
    if (init_vpu(&vpu, width, height) < 0) {
        fprintf(stderr, "Failed to init VPU decoder\n");
        close(cam_fd);
        return 1;
    }

    // Initialize ISI M2M converter
    struct isi_converter isi = {};
    struct drm_display disp = {};

    if (use_lcd) {
        if (init_drm(&disp) < 0) {
            fprintf(stderr, "Failed to init DRM\n");
            cleanup_vpu(&vpu);
            close(cam_fd);
            return 1;
        }

        if (init_isi(&isi, width, height, disp.width, disp.height) < 0) {
            fprintf(stderr, "Failed to init ISI M2M\n");
            cleanup_drm(&disp);
            cleanup_vpu(&vpu);
            close(cam_fd);
            return 1;
        }
    }

    // Start camera streaming
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(cam_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON failed");
        return 1;
    }

    printf("\nCapturing H.264 + VPU + ISI (Ctrl+C to stop)...\n");

    struct timeval start_time, now;
    gettimeofday(&start_time, NULL);
    int frame_count = 0;
    int decoded_count = 0;
    int vpu_out_idx = 0;
    int isi_out_idx = 0;

    while (running) {
        // Capture H.264 frame from camera
        struct v4l2_buffer cam_buf = {};
        cam_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        cam_buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(cam_fd, VIDIOC_DQBUF, &cam_buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("Camera DQBUF failed");
            break;
        }

        frame_count++;

        // Send H.264 to VPU decoder
        struct v4l2_buffer vpu_out_buf = {};
        struct v4l2_plane vpu_out_planes[1] = {};
        vpu_out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        vpu_out_buf.memory = V4L2_MEMORY_MMAP;
        vpu_out_buf.index = vpu_out_idx;
        vpu_out_buf.length = 1;
        vpu_out_buf.m.planes = vpu_out_planes;

        memcpy(vpu.output_buffers[vpu_out_idx].start, cam_buffers[cam_buf.index].start, cam_buf.bytesused);
        vpu_out_planes[0].bytesused = cam_buf.bytesused;

        if (ioctl(vpu.fd, VIDIOC_QBUF, &vpu_out_buf) < 0) {
            perror("VPU output QBUF failed");
        }

        vpu_out_idx = (vpu_out_idx + 1) % vpu.output_buf_count;

        // Re-queue camera buffer
        if (ioctl(cam_fd, VIDIOC_QBUF, &cam_buf) < 0) {
            perror("Camera QBUF failed");
        }

        // Try to dequeue decoded NV12 from VPU
        struct v4l2_buffer vpu_cap_buf = {};
        struct v4l2_plane vpu_cap_planes[1] = {};
        vpu_cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        vpu_cap_buf.memory = V4L2_MEMORY_MMAP;
        vpu_cap_buf.length = 1;
        vpu_cap_buf.m.planes = vpu_cap_planes;

        if (ioctl(vpu.fd, VIDIOC_DQBUF, &vpu_cap_buf) == 0) {
            decoded_count++;

            // Dequeue used VPU output buffer
            struct v4l2_buffer vpu_out_done = {};
            struct v4l2_plane vpu_out_done_planes[1] = {};
            vpu_out_done.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            vpu_out_done.memory = V4L2_MEMORY_MMAP;
            vpu_out_done.length = 1;
            vpu_out_done.m.planes = vpu_out_done_planes;
            ioctl(vpu.fd, VIDIOC_DQBUF, &vpu_out_done);

            if (use_lcd && isi.initialized) {
                // Send NV12 to ISI for color conversion
                struct v4l2_buffer isi_out_buf = {};
                struct v4l2_plane isi_out_planes[1] = {};
                isi_out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                isi_out_buf.memory = V4L2_MEMORY_MMAP;
                isi_out_buf.index = isi_out_idx;
                isi_out_buf.length = 1;
                isi_out_buf.m.planes = isi_out_planes;

                size_t nv12_size = width * height * 3 / 2;
                memcpy(isi.output_buffers[isi_out_idx].start,
                       vpu.capture_buffers[vpu_cap_buf.index].start,
                       nv12_size);
                isi_out_planes[0].bytesused = nv12_size;

                if (ioctl(isi.fd, VIDIOC_QBUF, &isi_out_buf) < 0) {
                    perror("ISI output QBUF failed");
                }

                isi_out_idx = (isi_out_idx + 1) % isi.output_buf_count;

                // Try to get converted XRGB from ISI
                struct v4l2_buffer isi_cap_buf = {};
                struct v4l2_plane isi_cap_planes[1] = {};
                isi_cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                isi_cap_buf.memory = V4L2_MEMORY_MMAP;
                isi_cap_buf.length = 1;
                isi_cap_buf.m.planes = isi_cap_planes;

                if (ioctl(isi.fd, VIDIOC_DQBUF, &isi_cap_buf) == 0) {
                    // Copy to DRM framebuffer
                    int back = 1 - disp.front_buffer;
                    memcpy(disp.buffers[back].map,
                           isi.capture_buffers[isi_cap_buf.index].start,
                           disp.width * disp.height * 4);

                    // Flip
                    drmModePageFlip(disp.fd, disp.crtc_id, disp.buffers[back].fb_id,
                                    0, NULL);
                    disp.front_buffer = back;

                    // Re-queue ISI capture buffer
                    ioctl(isi.fd, VIDIOC_QBUF, &isi_cap_buf);

                    // Dequeue ISI output buffer
                    struct v4l2_buffer isi_out_done = {};
                    struct v4l2_plane isi_out_done_planes[1] = {};
                    isi_out_done.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                    isi_out_done.memory = V4L2_MEMORY_MMAP;
                    isi_out_done.length = 1;
                    isi_out_done.m.planes = isi_out_done_planes;
                    ioctl(isi.fd, VIDIOC_DQBUF, &isi_out_done);
                }
            }

            // Re-queue VPU capture buffer
            ioctl(vpu.fd, VIDIOC_QBUF, &vpu_cap_buf);
        }

        // Print FPS
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - start_time.tv_sec) +
                         (now.tv_usec - start_time.tv_usec) / 1000000.0;
        if (elapsed >= 1.0) {
            double fps = decoded_count / elapsed;
            printf("\rFPS: %.2f | Frames: %d | Decoded: %d    ",
                   fps, frame_count, decoded_count);
            fflush(stdout);
            gettimeofday(&start_time, NULL);
            frame_count = 0;
            decoded_count = 0;
        }
    }

    printf("\n\nCleaning up...\n");

    // Stop camera
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(cam_fd, VIDIOC_STREAMOFF, &type);

    for (unsigned int i = 0; i < req.count; i++) {
        munmap(cam_buffers[i].start, cam_buffers[i].length);
    }
    close(cam_fd);

    cleanup_isi(&isi);
    cleanup_vpu(&vpu);
    cleanup_drm(&disp);

    printf("Done.\n");
    return 0;
}
