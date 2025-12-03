// main9.cpp - V4L2 H.264 + VPU decode + Multi-threaded NEON conversion for 30fps LCD
// Pipeline: AI2CAM (H.264) -> VPU decoder (NV12) -> 4-thread NEON -> DRM display
// Optimizations:
// 1. 4-thread parallel NV12->XRGB conversion
// 2. Direct write to DRM framebuffer (no intermediate buffer)
// 3. Async page flip
// Usage: main9 [resolution] [--lcd]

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
#include <pthread.h>

// DRM headers
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#ifndef DRM_CONNECTED
#define DRM_CONNECTED 1
#endif

// NEON for fast NV12->XRGB conversion
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define NUM_THREADS 4

static volatile int running = 1;

void signal_handler(int sig) {
    (void)sig;
    running = 0;
}

// Thread work structure
struct convert_work {
    const uint8_t *y_plane;
    const uint8_t *uv_plane;
    uint32_t *dst;
    int width;
    int src_height;
    int dst_width;
    int dst_height;
    int y_start;
    int y_end;
    int scale_x;  // Fixed point 16.16
    int scale_y;
};

// Thread pool
struct thread_pool {
    pthread_t threads[NUM_THREADS];
    struct convert_work work[NUM_THREADS];
    pthread_mutex_t mutex;
    pthread_cond_t start_cond;
    pthread_cond_t done_cond;
    int work_ready;
    int work_done_count;
    int shutdown;
};

static struct thread_pool pool;

// Optimized NV12 to XRGB8888 NEON conversion for a row range
#ifdef __ARM_NEON
static inline void convert_nv12_slice_neon(const uint8_t *y_plane, const uint8_t *uv_plane,
                                            uint32_t *dst, int src_width, int dst_width,
                                            int y_start, int y_end, int scale_x, int scale_y,
                                            int src_height) {
    // BT.601 coefficients in fixed point (scaled by 256)
    const int16x8_t coef_y = vdupq_n_s16(298);
    const int16x8_t coef_rv = vdupq_n_s16(409);
    const int16x8_t coef_gu = vdupq_n_s16(100);
    const int16x8_t coef_gv = vdupq_n_s16(208);
    const int16x8_t coef_bu = vdupq_n_s16(516);
    const int16x8_t offset_y = vdupq_n_s16(16);
    const int16x8_t offset_uv = vdupq_n_s16(128);

    for (int dst_y = y_start; dst_y < y_end; dst_y++) {
        // Map destination Y to source Y with scaling
        int src_y = (dst_y * scale_y) >> 16;
        if (src_y >= src_height) src_y = src_height - 1;

        const uint8_t *y_row = y_plane + src_y * src_width;
        const uint8_t *uv_row = uv_plane + (src_y / 2) * src_width;
        uint32_t *dst_row = dst + dst_y * dst_width;

        int dst_x = 0;

        // Process 8 pixels at a time
        for (; dst_x <= dst_width - 8; dst_x += 8) {
            // Calculate source X positions for 8 destination pixels
            int sx0 = (dst_x * scale_x) >> 16;
            int sx1 = ((dst_x + 1) * scale_x) >> 16;
            int sx2 = ((dst_x + 2) * scale_x) >> 16;
            int sx3 = ((dst_x + 3) * scale_x) >> 16;
            int sx4 = ((dst_x + 4) * scale_x) >> 16;
            int sx5 = ((dst_x + 5) * scale_x) >> 16;
            int sx6 = ((dst_x + 6) * scale_x) >> 16;
            int sx7 = ((dst_x + 7) * scale_x) >> 16;

            // Clamp to source bounds
            if (sx0 >= src_width) sx0 = src_width - 1;
            if (sx1 >= src_width) sx1 = src_width - 1;
            if (sx2 >= src_width) sx2 = src_width - 1;
            if (sx3 >= src_width) sx3 = src_width - 1;
            if (sx4 >= src_width) sx4 = src_width - 1;
            if (sx5 >= src_width) sx5 = src_width - 1;
            if (sx6 >= src_width) sx6 = src_width - 1;
            if (sx7 >= src_width) sx7 = src_width - 1;

            // Gather Y values
            uint8_t y_arr[8] = {
                y_row[sx0], y_row[sx1], y_row[sx2], y_row[sx3],
                y_row[sx4], y_row[sx5], y_row[sx6], y_row[sx7]
            };
            uint8x8_t y_vals = vld1_u8(y_arr);

            // Gather UV values (NV12: interleaved UV)
            uint8_t u_arr[8] = {
                uv_row[(sx0 & ~1)], uv_row[(sx1 & ~1)], uv_row[(sx2 & ~1)], uv_row[(sx3 & ~1)],
                uv_row[(sx4 & ~1)], uv_row[(sx5 & ~1)], uv_row[(sx6 & ~1)], uv_row[(sx7 & ~1)]
            };
            uint8_t v_arr[8] = {
                uv_row[(sx0 & ~1) + 1], uv_row[(sx1 & ~1) + 1], uv_row[(sx2 & ~1) + 1], uv_row[(sx3 & ~1) + 1],
                uv_row[(sx4 & ~1) + 1], uv_row[(sx5 & ~1) + 1], uv_row[(sx6 & ~1) + 1], uv_row[(sx7 & ~1) + 1]
            };
            uint8x8_t u_vals = vld1_u8(u_arr);
            uint8x8_t v_vals = vld1_u8(v_arr);

            // Convert to 16-bit
            int16x8_t y16 = vreinterpretq_s16_u16(vmovl_u8(y_vals));
            int16x8_t u16 = vreinterpretq_s16_u16(vmovl_u8(u_vals));
            int16x8_t v16 = vreinterpretq_s16_u16(vmovl_u8(v_vals));

            // YUV to RGB: BT.601
            // C = Y - 16, D = U - 128, E = V - 128
            int16x8_t c = vsubq_s16(y16, offset_y);
            int16x8_t d = vsubq_s16(u16, offset_uv);
            int16x8_t e = vsubq_s16(v16, offset_uv);

            // R = (298*C + 409*E + 128) >> 8
            int16x8_t r = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_s16(c, coef_y), vmulq_s16(e, coef_rv)), vdupq_n_s16(128)), 8);
            // G = (298*C - 100*D - 208*E + 128) >> 8
            int16x8_t g = vshrq_n_s16(vaddq_s16(vsubq_s16(vsubq_s16(vmulq_s16(c, coef_y), vmulq_s16(d, coef_gu)), vmulq_s16(e, coef_gv)), vdupq_n_s16(128)), 8);
            // B = (298*C + 516*D + 128) >> 8
            int16x8_t b = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_s16(c, coef_y), vmulq_s16(d, coef_bu)), vdupq_n_s16(128)), 8);

            // Clamp and convert to 8-bit
            uint8x8_t r8 = vqmovun_s16(r);
            uint8x8_t g8 = vqmovun_s16(g);
            uint8x8_t b8 = vqmovun_s16(b);
            uint8x8_t a8 = vdup_n_u8(255);

            // Interleave to BGRX (DRM format is typically XRGB which is BGRX in memory)
            uint8x8x4_t bgrx;
            bgrx.val[0] = b8;
            bgrx.val[1] = g8;
            bgrx.val[2] = r8;
            bgrx.val[3] = a8;

            vst4_u8((uint8_t*)(dst_row + dst_x), bgrx);
        }

        // Handle remaining pixels
        for (; dst_x < dst_width; dst_x++) {
            int src_x = (dst_x * scale_x) >> 16;
            if (src_x >= src_width) src_x = src_width - 1;

            int y_val = y_row[src_x];
            int u_val = uv_row[(src_x & ~1)];
            int v_val = uv_row[(src_x & ~1) + 1];

            int c = y_val - 16;
            int d = u_val - 128;
            int e = v_val - 128;

            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;

            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);

            dst_row[dst_x] = (255 << 24) | (r << 16) | (g << 8) | b;
        }
    }
}
#endif

// Worker thread function
void* worker_thread(void* arg) {
    int thread_id = (int)(intptr_t)arg;

    while (1) {
        pthread_mutex_lock(&pool.mutex);
        while (!pool.work_ready && !pool.shutdown) {
            pthread_cond_wait(&pool.start_cond, &pool.mutex);
        }

        if (pool.shutdown) {
            pthread_mutex_unlock(&pool.mutex);
            break;
        }
        pthread_mutex_unlock(&pool.mutex);

        // Do the work
        struct convert_work *w = &pool.work[thread_id];
#ifdef __ARM_NEON
        convert_nv12_slice_neon(w->y_plane, w->uv_plane, w->dst,
                                 w->width, w->dst_width,
                                 w->y_start, w->y_end,
                                 w->scale_x, w->scale_y, w->src_height);
#endif

        // Signal completion
        pthread_mutex_lock(&pool.mutex);
        pool.work_done_count++;
        if (pool.work_done_count == NUM_THREADS) {
            pool.work_ready = 0;
            pthread_cond_signal(&pool.done_cond);
        }
        pthread_mutex_unlock(&pool.mutex);
    }

    return NULL;
}

// Initialize thread pool
void init_thread_pool() {
    pthread_mutex_init(&pool.mutex, NULL);
    pthread_cond_init(&pool.start_cond, NULL);
    pthread_cond_init(&pool.done_cond, NULL);
    pool.work_ready = 0;
    pool.work_done_count = 0;
    pool.shutdown = 0;

    for (int i = 0; i < NUM_THREADS; i++) {
        pthread_create(&pool.threads[i], NULL, worker_thread, (void*)(intptr_t)i);
    }
}

// Shutdown thread pool
void shutdown_thread_pool() {
    pthread_mutex_lock(&pool.mutex);
    pool.shutdown = 1;
    pthread_cond_broadcast(&pool.start_cond);
    pthread_mutex_unlock(&pool.mutex);

    for (int i = 0; i < NUM_THREADS; i++) {
        pthread_join(pool.threads[i], NULL);
    }

    pthread_mutex_destroy(&pool.mutex);
    pthread_cond_destroy(&pool.start_cond);
    pthread_cond_destroy(&pool.done_cond);
}

// Convert NV12 to XRGB using thread pool with scaling
void nv12_to_xrgb_threaded(const uint8_t *y_plane, const uint8_t *uv_plane,
                            uint32_t *dst, int src_width, int src_height,
                            int dst_width, int dst_height) {
    int rows_per_thread = dst_height / NUM_THREADS;
    int scale_x = (src_width << 16) / dst_width;
    int scale_y = (src_height << 16) / dst_height;

    pthread_mutex_lock(&pool.mutex);

    for (int i = 0; i < NUM_THREADS; i++) {
        pool.work[i].y_plane = y_plane;
        pool.work[i].uv_plane = uv_plane;
        pool.work[i].dst = dst;
        pool.work[i].width = src_width;
        pool.work[i].src_height = src_height;
        pool.work[i].dst_width = dst_width;
        pool.work[i].dst_height = dst_height;
        pool.work[i].y_start = i * rows_per_thread;
        pool.work[i].y_end = (i == NUM_THREADS - 1) ? dst_height : (i + 1) * rows_per_thread;
        pool.work[i].scale_x = scale_x;
        pool.work[i].scale_y = scale_y;
    }

    pool.work_done_count = 0;
    pool.work_ready = 1;
    pthread_cond_broadcast(&pool.start_cond);

    // Wait for all threads to complete
    while (pool.work_done_count < NUM_THREADS) {
        pthread_cond_wait(&pool.done_cond, &pool.mutex);
    }

    pthread_mutex_unlock(&pool.mutex);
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

    struct v4l2_buffer_info output_buffers[4];
    int output_buf_count;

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

// Initialize VPU decoder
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
    printf("Requested: %dx%d H.264 + %d-thread NEON\n", width, height, NUM_THREADS);

    // Initialize thread pool
    init_thread_pool();
    printf("Thread pool: %d threads initialized\n", NUM_THREADS);

    // Open camera
    int cam_fd = open(cam_dev, O_RDWR);
    if (cam_fd < 0) {
        perror("Failed to open camera");
        shutdown_thread_pool();
        return 1;
    }

    struct v4l2_capability cap;
    if (ioctl(cam_fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP failed");
        close(cam_fd);
        shutdown_thread_pool();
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
        shutdown_thread_pool();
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
        shutdown_thread_pool();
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
            shutdown_thread_pool();
            return 1;
        }

        cam_buffers[i].length = buf.length;
        cam_buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, cam_fd, buf.m.offset);
    }

    // Queue camera buffers
    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        ioctl(cam_fd, VIDIOC_QBUF, &buf);
    }

    // Initialize VPU decoder
    struct vpu_decoder vpu = {};
    if (init_vpu(&vpu, width, height) < 0) {
        fprintf(stderr, "Failed to init VPU\n");
        close(cam_fd);
        shutdown_thread_pool();
        return 1;
    }

    // Initialize DRM
    struct drm_display disp = {};
    if (use_lcd) {
        if (init_drm(&disp) < 0) {
            fprintf(stderr, "Failed to init DRM\n");
            cleanup_vpu(&vpu);
            close(cam_fd);
            shutdown_thread_pool();
            return 1;
        }
    }

    // Start camera streaming
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(cam_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON failed");
        cleanup_drm(&disp);
        cleanup_vpu(&vpu);
        close(cam_fd);
        shutdown_thread_pool();
        return 1;
    }

    printf("\nCapturing H.264 + VPU + %d-thread NEON (Ctrl+C to stop)...\n", NUM_THREADS);

    struct timeval start_time, now;
    gettimeofday(&start_time, NULL);
    int frame_count = 0;
    int decoded_count = 0;
    int vpu_out_idx = 0;

    while (running) {
        // Capture H.264 frame
        struct v4l2_buffer cam_buf = {};
        cam_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        cam_buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(cam_fd, VIDIOC_DQBUF, &cam_buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("Camera DQBUF failed");
            break;
        }

        frame_count++;

        // Send to VPU
        struct v4l2_buffer vpu_out_buf = {};
        struct v4l2_plane vpu_out_planes[1] = {};
        vpu_out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        vpu_out_buf.memory = V4L2_MEMORY_MMAP;
        vpu_out_buf.index = vpu_out_idx;
        vpu_out_buf.length = 1;
        vpu_out_buf.m.planes = vpu_out_planes;

        memcpy(vpu.output_buffers[vpu_out_idx].start, cam_buffers[cam_buf.index].start, cam_buf.bytesused);
        vpu_out_planes[0].bytesused = cam_buf.bytesused;

        ioctl(vpu.fd, VIDIOC_QBUF, &vpu_out_buf);
        vpu_out_idx = (vpu_out_idx + 1) % vpu.output_buf_count;

        ioctl(cam_fd, VIDIOC_QBUF, &cam_buf);

        // Get decoded frame from VPU
        struct v4l2_buffer vpu_cap_buf = {};
        struct v4l2_plane vpu_cap_planes[1] = {};
        vpu_cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        vpu_cap_buf.memory = V4L2_MEMORY_MMAP;
        vpu_cap_buf.length = 1;
        vpu_cap_buf.m.planes = vpu_cap_planes;

        if (ioctl(vpu.fd, VIDIOC_DQBUF, &vpu_cap_buf) == 0) {
            decoded_count++;

            // Dequeue VPU output buffer
            struct v4l2_buffer vpu_out_done = {};
            struct v4l2_plane vpu_out_done_planes[1] = {};
            vpu_out_done.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            vpu_out_done.memory = V4L2_MEMORY_MMAP;
            vpu_out_done.length = 1;
            vpu_out_done.m.planes = vpu_out_done_planes;
            ioctl(vpu.fd, VIDIOC_DQBUF, &vpu_out_done);

            if (use_lcd && disp.initialized) {
                // Multi-threaded NV12 to XRGB conversion directly to DRM buffer
                int back = 1 - disp.front_buffer;
                const uint8_t *nv12 = (const uint8_t*)vpu.capture_buffers[vpu_cap_buf.index].start;
                const uint8_t *y_plane = nv12;
                const uint8_t *uv_plane = nv12 + width * height;

                nv12_to_xrgb_threaded(y_plane, uv_plane,
                                       (uint32_t*)disp.buffers[back].map,
                                       width, height,
                                       disp.width, disp.height);

                // Page flip
                drmModePageFlip(disp.fd, disp.crtc_id, disp.buffers[back].fb_id, 0, NULL);
                disp.front_buffer = back;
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

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(cam_fd, VIDIOC_STREAMOFF, &type);

    for (unsigned int i = 0; i < req.count; i++) {
        munmap(cam_buffers[i].start, cam_buffers[i].length);
    }
    close(cam_fd);

    cleanup_vpu(&vpu);
    cleanup_drm(&disp);
    shutdown_thread_pool();

    printf("Done.\n");
    return 0;
}
