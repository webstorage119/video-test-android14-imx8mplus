// main7.cpp - V4L2 H.264 capture with VPU hardware decode for 30fps LCD rendering
// Pipeline: AI2CAM (H.264) -> VPU decoder -> DRM display
// Usage: main7 [device] [resolution] [--lcd]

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

// NEON for fast NV12->XRGB conversion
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

// V4L2 buffer info
struct v4l2_buffer_info {
    void *start;
    size_t length;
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

// NV12 to XRGB8888 conversion (VPU outputs NV12)
#ifdef __ARM_NEON
void nv12_to_xrgb8888_neon(const uint8_t *y_plane, const uint8_t *uv_plane,
                           uint32_t *xrgb, int width, int height) {
    for (int y = 0; y < height; y++) {
        const uint8_t *y_row = y_plane + y * width;
        const uint8_t *uv_row = uv_plane + (y / 2) * width;
        uint32_t *dst_row = xrgb + y * width;

        int x = 0;
        for (; x <= width - 8; x += 8) {
            // Load 8 Y values
            uint8x8_t y_vals = vld1_u8(y_row + x);

            // Load 4 UV pairs (8 bytes, interleaved U,V)
            uint8x8_t uv_vals = vld1_u8(uv_row + (x & ~1));

            // Deinterleave UV
            uint8x8x2_t uv_sep = vuzp_u8(uv_vals, uv_vals);
            uint8x8_t u_vals = uv_sep.val[0];
            uint8x8_t v_vals = uv_sep.val[1];

            // Duplicate U,V for each pair of pixels
            uint8x8_t u_dup = vzip_u8(u_vals, u_vals).val[0];
            uint8x8_t v_dup = vzip_u8(v_vals, v_vals).val[0];

            // Convert to 16-bit
            int16x8_t y16 = vreinterpretq_s16_u16(vmovl_u8(y_vals));
            int16x8_t u16 = vreinterpretq_s16_u16(vmovl_u8(u_dup));
            int16x8_t v16 = vreinterpretq_s16_u16(vmovl_u8(v_dup));

            // BT.601 conversion
            int16x8_t c = vsubq_s16(y16, vdupq_n_s16(16));
            int16x8_t d = vsubq_s16(u16, vdupq_n_s16(128));
            int16x8_t e = vsubq_s16(v16, vdupq_n_s16(128));

            // R = 298*C + 409*E
            int16x8_t r = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(e, 409)), vdupq_n_s16(128)), 8);
            // G = 298*C - 100*D - 208*E
            int16x8_t g = vshrq_n_s16(vaddq_s16(vsubq_s16(vsubq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(d, 100)), vmulq_n_s16(e, 208)), vdupq_n_s16(128)), 8);
            // B = 298*C + 516*D
            int16x8_t b = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(d, 516)), vdupq_n_s16(128)), 8);

            // Clamp and convert to 8-bit
            uint8x8_t r8 = vqmovun_s16(r);
            uint8x8_t g8 = vqmovun_s16(g);
            uint8x8_t b8 = vqmovun_s16(b);
            uint8x8_t a8 = vdup_n_u8(255);

            // Interleave to BGRX
            uint8x8x4_t bgrx;
            bgrx.val[0] = b8;
            bgrx.val[1] = g8;
            bgrx.val[2] = r8;
            bgrx.val[3] = a8;

            vst4_u8((uint8_t*)(dst_row + x), bgrx);
        }

        // Handle remaining pixels
        for (; x < width; x++) {
            int y_val = y_row[x];
            int u_val = uv_row[(x & ~1)];
            int v_val = uv_row[(x & ~1) + 1];

            int c = y_val - 16;
            int d = u_val - 128;
            int e = v_val - 128;

            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;

            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);

            dst_row[x] = (255 << 24) | (r << 16) | (g << 8) | b;
        }
    }
}
#endif

void nv12_to_xrgb8888_scalar(const uint8_t *y_plane, const uint8_t *uv_plane,
                              uint32_t *xrgb, int width, int height) {
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int y_val = y_plane[y * width + x];
            int uv_idx = (y / 2) * width + (x & ~1);
            int u_val = uv_plane[uv_idx];
            int v_val = uv_plane[uv_idx + 1];

            int c = y_val - 16;
            int d = u_val - 128;
            int e = v_val - 128;

            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;

            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);

            xrgb[y * width + x] = (255 << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

void nv12_to_xrgb8888(const uint8_t *y_plane, const uint8_t *uv_plane,
                       uint32_t *xrgb, int width, int height) {
#ifdef __ARM_NEON
    nv12_to_xrgb8888_neon(y_plane, uv_plane, xrgb, width, height);
#else
    nv12_to_xrgb8888_scalar(y_plane, uv_plane, xrgb, width, height);
#endif
}

// Find VPU decoder device
const char* find_vpu_decoder() {
    // Check video3 and video4 for VPU
    const char *devices[] = {"/dev/video3", "/dev/video4", NULL};

    for (int i = 0; devices[i]; i++) {
        int fd = open(devices[i], O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            // Check for M2M capability (decoder)
            if ((cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) ||
                (cap.capabilities & V4L2_CAP_VIDEO_M2M)) {
                printf("Found VPU decoder: %s (%s)\n", devices[i], cap.card);
                close(fd);
                return devices[i];
            }
        }
        close(fd);
    }
    return NULL;
}

// Initialize VPU decoder for H.264 -> NV12
int vpu_decoder_init(struct vpu_decoder *dec, int width, int height) {
    memset(dec, 0, sizeof(*dec));
    dec->width = width;
    dec->height = height;

    const char *dev = find_vpu_decoder();
    if (!dev) {
        printf("VPU: No decoder device found\n");
        return -1;
    }

    dec->fd = open(dev, O_RDWR | O_NONBLOCK);
    if (dec->fd < 0) {
        perror("VPU: open");
        return -1;
    }

    struct v4l2_capability cap;
    if (ioctl(dec->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VPU: VIDIOC_QUERYCAP");
        close(dec->fd);
        return -1;
    }

    printf("VPU: %s, caps=0x%x\n", cap.card, cap.capabilities);

    // Set output format (H.264 input)
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = width * height * 2;

    if (ioctl(dec->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VPU: VIDIOC_S_FMT OUTPUT");
        close(dec->fd);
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

    if (ioctl(dec->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VPU: VIDIOC_S_FMT CAPTURE");
        close(dec->fd);
        return -1;
    }

    printf("VPU: Capture format set: NV12 %dx%d\n",
           fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height);

    // Request output buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(dec->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VPU: VIDIOC_REQBUFS OUTPUT");
        close(dec->fd);
        return -1;
    }
    dec->output_buf_count = req.count;
    printf("VPU: Allocated %d output buffers\n", req.count);

    // Map output buffers
    for (int i = 0; i < dec->output_buf_count; i++) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = 1;

        if (ioctl(dec->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VPU: VIDIOC_QUERYBUF OUTPUT");
            close(dec->fd);
            return -1;
        }

        dec->output_buffers[i].length = planes[0].length;
        dec->output_buffers[i].start = mmap(NULL, planes[0].length,
                                            PROT_READ | PROT_WRITE, MAP_SHARED,
                                            dec->fd, planes[0].m.mem_offset);
        if (dec->output_buffers[i].start == MAP_FAILED) {
            perror("VPU: mmap OUTPUT");
            close(dec->fd);
            return -1;
        }
    }

    // Request capture buffers
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(dec->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VPU: VIDIOC_REQBUFS CAPTURE");
        close(dec->fd);
        return -1;
    }
    dec->capture_buf_count = req.count;
    printf("VPU: Allocated %d capture buffers\n", req.count);

    // Map capture buffers and queue them
    for (int i = 0; i < dec->capture_buf_count; i++) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = 1;

        if (ioctl(dec->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VPU: VIDIOC_QUERYBUF CAPTURE");
            close(dec->fd);
            return -1;
        }

        dec->capture_buffers[i].length = planes[0].length;
        dec->capture_buffers[i].start = mmap(NULL, planes[0].length,
                                              PROT_READ | PROT_WRITE, MAP_SHARED,
                                              dec->fd, planes[0].m.mem_offset);
        if (dec->capture_buffers[i].start == MAP_FAILED) {
            perror("VPU: mmap CAPTURE");
            close(dec->fd);
            return -1;
        }

        // Queue capture buffer
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = 1;

        if (ioctl(dec->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VPU: VIDIOC_QBUF CAPTURE");
            close(dec->fd);
            return -1;
        }
    }

    // Start streaming on capture
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(dec->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VPU: VIDIOC_STREAMON CAPTURE");
        close(dec->fd);
        return -1;
    }

    // Start streaming on output
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (ioctl(dec->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VPU: VIDIOC_STREAMON OUTPUT");
        close(dec->fd);
        return -1;
    }

    dec->streaming = 1;
    dec->initialized = 1;
    printf("VPU: Decoder initialized\n");
    return 0;
}

void vpu_decoder_cleanup(struct vpu_decoder *dec) {
    if (!dec->initialized) return;

    if (dec->streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        ioctl(dec->fd, VIDIOC_STREAMOFF, &type);
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(dec->fd, VIDIOC_STREAMOFF, &type);
    }

    for (int i = 0; i < dec->output_buf_count; i++) {
        if (dec->output_buffers[i].start && dec->output_buffers[i].start != MAP_FAILED) {
            munmap(dec->output_buffers[i].start, dec->output_buffers[i].length);
        }
    }

    for (int i = 0; i < dec->capture_buf_count; i++) {
        if (dec->capture_buffers[i].start && dec->capture_buffers[i].start != MAP_FAILED) {
            munmap(dec->capture_buffers[i].start, dec->capture_buffers[i].length);
        }
    }

    close(dec->fd);
    dec->initialized = 0;
}

// Submit H.264 frame to decoder and get decoded NV12
int vpu_decode_frame(struct vpu_decoder *dec, const void *h264_data, size_t h264_size,
                     void **nv12_data, size_t *nv12_size) {
    if (!dec->initialized) return -1;

    static int output_idx = 0;

    // Copy H.264 data to output buffer
    if (h264_size > dec->output_buffers[output_idx].length) {
        printf("VPU: H.264 frame too large: %zu > %zu\n", h264_size, dec->output_buffers[output_idx].length);
        return -1;
    }
    memcpy(dec->output_buffers[output_idx].start, h264_data, h264_size);

    // Queue output buffer with H.264 data
    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = output_idx;
    buf.m.planes = planes;
    buf.length = 1;
    planes[0].bytesused = h264_size;

    if (ioctl(dec->fd, VIDIOC_QBUF, &buf) < 0) {
        perror("VPU: VIDIOC_QBUF OUTPUT");
        return -1;
    }

    output_idx = (output_idx + 1) % dec->output_buf_count;

    // Poll for decoded frame
    struct pollfd pfd;
    pfd.fd = dec->fd;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, 100);  // 100ms timeout
    if (ret <= 0) {
        return -1;  // Timeout or error
    }

    // Dequeue decoded frame
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = 1;

    if (ioctl(dec->fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno != EAGAIN) perror("VPU: VIDIOC_DQBUF CAPTURE");
        return -1;
    }

    *nv12_data = dec->capture_buffers[buf.index].start;
    *nv12_size = planes[0].bytesused;

    // Re-queue capture buffer
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = buf.index;
    buf.m.planes = planes;
    buf.length = 1;

    ioctl(dec->fd, VIDIOC_QBUF, &buf);

    // Also dequeue the output buffer we used
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = 1;

    ioctl(dec->fd, VIDIOC_DQBUF, &buf);

    return 0;
}

// DRM display functions (same as main6)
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
        drmModeFreeResources(res);
        close(disp->fd);
        return -1;
    }

    disp->conn_id = conn->connector_id;
    disp->mode = conn->modes[0];
    disp->width = disp->mode.hdisplay;
    disp->height = disp->mode.vdisplay;

    printf("DRM: Display %dx%d @ %dHz\n", disp->width, disp->height, disp->mode.vrefresh);

    drmModeEncoder *enc = drmModeGetEncoder(disp->fd, conn->encoder_id);
    disp->crtc_id = enc ? enc->crtc_id : res->crtcs[0];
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
        destroy_dumb_buffer(disp, 0);
        destroy_dumb_buffer(disp, 1);
        close(disp->fd);
        return -1;
    }

    disp->initialized = 1;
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
    printf("  resolution: 544x960, 1088x1920 (default: 1088x1920)\n");
    printf("  --lcd: Display video on LCD\n");
    printf("\nThis program captures H.264 and decodes via VPU for 30fps LCD.\n");
}

int main(int argc, char *argv[]) {
    const char *device = NULL;
    int req_width = 1088;
    int req_height = 1920;
    int lcd_mode = 0;

    signal(SIGINT, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--lcd") == 0) {
            lcd_mode = 1;
        } else if (strncmp(argv[i], "/dev/", 5) == 0) {
            device = argv[i];
        } else if (strcmp(argv[i], "544x960") == 0) {
            req_width = 544; req_height = 960;
        } else if (strcmp(argv[i], "1088x1920") == 0) {
            req_width = 1088; req_height = 1920;
        }
    }

    if (!device) {
        device = find_capture_device();
        if (!device) {
            printf("Error: No capture device\n");
            return 1;
        }
    }

    printf("Device: %s\nRequested: %dx%d H.264\n", device, req_width, req_height);

    // Initialize DRM display
    struct drm_display drm_disp;
    if (lcd_mode && drm_display_init(&drm_disp) < 0) {
        printf("Failed to init DRM\n");
        return 1;
    }

    // Open capture device
    int fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("open capture");
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    struct v4l2_capability cap;
    ioctl(fd, VIDIOC_QUERYCAP, &cap);
    printf("Driver: %s, Card: %s\n", cap.driver, cap.card);

    int is_mplane = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    int buf_type = is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    // Set H.264 format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = buf_type;
    if (is_mplane) {
        fmt.fmt.pix_mp.width = req_width;
        fmt.fmt.pix_mp.height = req_height;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    } else {
        fmt.fmt.pix.width = req_width;
        fmt.fmt.pix.height = req_height;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
    }

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    int width = is_mplane ? fmt.fmt.pix_mp.width : fmt.fmt.pix.width;
    int height = is_mplane ? fmt.fmt.pix_mp.height : fmt.fmt.pix.height;
    printf("Format: H.264 %dx%d\n", width, height);

    // Initialize VPU decoder
    struct vpu_decoder vpu;
    if (vpu_decoder_init(&vpu, width, height) < 0) {
        printf("Failed to init VPU decoder, falling back to software\n");
        // Could fall back to software H.264 decode here
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    // Allocate conversion buffer
    uint32_t *xrgb_buffer = (uint32_t *)malloc(width * height * sizeof(uint32_t));

    // Request capture buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;
    ioctl(fd, VIDIOC_REQBUFS, &req);

    // Map and queue capture buffers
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
        ioctl(fd, VIDIOC_QUERYBUF, &buf);

        if (is_mplane) {
            buffer_lengths[i] = planes[0].length;
            buffers[i] = mmap(NULL, buffer_lengths[i], PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, planes[0].m.mem_offset);
        } else {
            buffer_lengths[i] = buf.length;
            buffers[i] = mmap(NULL, buffer_lengths[i], PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, buf.m.offset);
        }

        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (is_mplane) {
            buf.m.planes = planes;
            buf.length = 1;
        }
        ioctl(fd, VIDIOC_QBUF, &buf);
    }

    ioctl(fd, VIDIOC_STREAMON, &buf_type);

    printf("\nCapturing H.264 + VPU decode (Ctrl+C to stop)...\n");

    struct timeval start_time, current_time;
    gettimeofday(&start_time, NULL);

    int frame_count = 0, total_frames = 0, decode_ok = 0;
    double last_fps_time = 0;

    while (running) {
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
            break;
        }

        size_t bytesused = is_mplane ? planes[0].bytesused : buf.bytesused;
        frame_count++;
        total_frames++;

        // Decode H.264 via VPU
        void *nv12_data = NULL;
        size_t nv12_size = 0;

        if (vpu_decode_frame(&vpu, buffers[buf.index], bytesused, &nv12_data, &nv12_size) == 0) {
            decode_ok++;

            if (lcd_mode && nv12_data) {
                // Convert NV12 to XRGB and display
                const uint8_t *y_plane = (uint8_t *)nv12_data;
                const uint8_t *uv_plane = y_plane + width * height;
                nv12_to_xrgb8888(y_plane, uv_plane, xrgb_buffer, width, height);
                drm_display_render(&drm_disp, xrgb_buffer, width, height);
            }
        }

        ioctl(fd, VIDIOC_QBUF, &buf);

        gettimeofday(&current_time, NULL);
        double elapsed = (current_time.tv_sec - start_time.tv_sec) +
                        (current_time.tv_usec - start_time.tv_usec) / 1000000.0;

        if (elapsed - last_fps_time >= 1.0) {
            double fps = frame_count / (elapsed - last_fps_time);
            printf("\rFPS: %.2f | Frames: %d | Decoded: %d    ", fps, total_frames, decode_ok);
            fflush(stdout);
            frame_count = 0;
            last_fps_time = elapsed;
        }
    }

    printf("\n");

    ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    for (unsigned int i = 0; i < req.count; i++) {
        munmap(buffers[i], buffer_lengths[i]);
    }
    close(fd);

    vpu_decoder_cleanup(&vpu);
    free(xrgb_buffer);

    if (lcd_mode) drm_display_cleanup(&drm_disp);

    return 0;
}
