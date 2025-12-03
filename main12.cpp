// main12.cpp - Multi-threaded pipelined MJPG capture + decode + LCD display
// Pipeline: Capture Thread -> Decode Thread -> Display Thread
// Goal: Achieve ~30fps at 1088x1920 by parallelizing capture, decode, and display
//
// Usage: main12 [device] [resolution] [--lcd]

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <linux/videodev2.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>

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

// Pipeline configuration
#define MJPG_QUEUE_SIZE 4
#define XRGB_QUEUE_SIZE 3
#define MAX_MJPG_SIZE (2 * 1024 * 1024)  // 2MB max MJPG frame

static volatile int g_running = 1;
static volatile int capture_fps_val = 0;
static volatile int decode_fps_val = 0;
static volatile int display_fps_val = 0;
static volatile int total_frames_val = 0;
static volatile int decode_errors_val = 0;

// Per-thread CPU time tracking (in milliseconds)
static volatile long capture_cpu_ms = 0;
static volatile long decode_cpu_ms = 0;
static volatile long display_cpu_ms = 0;

// Get thread CPU time in milliseconds
static long get_thread_cpu_ms() {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    }
    return 0;
}

void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

// Lock-free ring buffer for MJPG frames
struct mjpg_frame {
    uint8_t *data;
    size_t size;
    bool valid;
};

struct mjpg_queue {
    mjpg_frame frames[MJPG_QUEUE_SIZE];
    volatile int write_idx;
    volatile int read_idx;
    int width;
    int height;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
};

// Ring buffer for decoded XRGB frames
struct xrgb_frame {
    uint32_t *data;
    bool valid;
};

struct xrgb_queue {
    xrgb_frame frames[XRGB_QUEUE_SIZE];
    volatile int write_idx;
    volatile int read_idx;
    int width;
    int height;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
};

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

// Thread arguments
struct capture_args {
    int fd;
    int buf_type;
    int is_mplane;
    void **buffers;
    size_t *buffer_lengths;
    int buffer_count;
    mjpg_queue *queue;
};

struct decode_args {
    mjpg_queue *mjpg_q;
    xrgb_queue *xrgb_q;
};

struct display_args {
    xrgb_queue *queue;
    drm_display *drm;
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

    for (; i <= total_pixels - 8; i += 8) {
        uint8x8x3_t rgb_data = vld3_u8(rgb + i * 3);
        uint8x8x4_t xrgb_data;
        xrgb_data.val[0] = rgb_data.val[2];  // B
        xrgb_data.val[1] = rgb_data.val[1];  // G
        xrgb_data.val[2] = rgb_data.val[0];  // R
        xrgb_data.val[3] = vdup_n_u8(255);   // A
        vst4_u8((uint8_t *)(xrgb + i), xrgb_data);
    }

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

// Queue operations
void mjpg_queue_init(mjpg_queue *q, int width, int height) {
    memset(q, 0, sizeof(*q));
    q->write_idx = 0;
    q->read_idx = 0;
    q->width = width;
    q->height = height;
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);

    for (int i = 0; i < MJPG_QUEUE_SIZE; i++) {
        q->frames[i].data = (uint8_t *)malloc(MAX_MJPG_SIZE);
        q->frames[i].size = 0;
        q->frames[i].valid = false;
    }
}

void mjpg_queue_destroy(mjpg_queue *q) {
    for (int i = 0; i < MJPG_QUEUE_SIZE; i++) {
        free(q->frames[i].data);
    }
    pthread_mutex_destroy(&q->mutex);
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
}

void xrgb_queue_init(xrgb_queue *q, int width, int height) {
    memset(q, 0, sizeof(*q));
    q->write_idx = 0;
    q->read_idx = 0;
    q->width = width;
    q->height = height;
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);

    for (int i = 0; i < XRGB_QUEUE_SIZE; i++) {
        q->frames[i].data = (uint32_t *)malloc(width * height * sizeof(uint32_t));
        q->frames[i].valid = false;
    }
}

void xrgb_queue_destroy(xrgb_queue *q) {
    for (int i = 0; i < XRGB_QUEUE_SIZE; i++) {
        free(q->frames[i].data);
    }
    pthread_mutex_destroy(&q->mutex);
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
}

// DRM functions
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

// Capture thread - captures MJPG frames from camera
void *capture_thread(void *arg) {
    capture_args *args = (capture_args *)arg;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    int frame_count = 0;
    struct timeval last_time;
    gettimeofday(&last_time, NULL);

    printf("Capture thread started\n");

    while (g_running) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = args->buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        if (args->is_mplane) {
            buf.m.planes = planes;
            buf.length = 1;
        }

        if (ioctl(args->fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            if (g_running) perror("Capture: VIDIOC_DQBUF");
            break;
        }

        size_t bytesused = args->is_mplane ? planes[0].bytesused : buf.bytesused;

        // Put frame in queue
        pthread_mutex_lock(&args->queue->mutex);

        // Wait until queue has space
        int next_write = (args->queue->write_idx + 1) % MJPG_QUEUE_SIZE;
        while (next_write == args->queue->read_idx && g_running) {
            pthread_cond_wait(&args->queue->not_full, &args->queue->mutex);
        }

        if (g_running) {
            int idx = args->queue->write_idx;
            memcpy(args->queue->frames[idx].data, args->buffers[buf.index], bytesused);
            args->queue->frames[idx].size = bytesused;
            args->queue->frames[idx].valid = true;
            args->queue->write_idx = next_write;
            frame_count++;
            total_frames_val++;

            pthread_cond_signal(&args->queue->not_empty);
        }

        pthread_mutex_unlock(&args->queue->mutex);

        // Re-queue buffer
        if (ioctl(args->fd, VIDIOC_QBUF, &buf) < 0) {
            if (g_running) perror("Capture: VIDIOC_QBUF");
            break;
        }

        // Update FPS
        struct timeval now;
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - last_time.tv_sec) +
                        (now.tv_usec - last_time.tv_usec) / 1000000.0;
        if (elapsed >= 1.0) {
            capture_fps_val = (int)(frame_count / elapsed);
            frame_count = 0;
            last_time = now;
        }
    }

    // Signal threads waiting on queue
    pthread_mutex_lock(&args->queue->mutex);
    pthread_cond_broadcast(&args->queue->not_empty);
    pthread_mutex_unlock(&args->queue->mutex);

    capture_cpu_ms = get_thread_cpu_ms();
    printf("Capture thread finished (CPU: %ld ms)\n", capture_cpu_ms);
    return NULL;
}

// Decode thread - decodes MJPG to XRGB
void *decode_thread(void *arg) {
    decode_args *args = (decode_args *)arg;
    int width = args->mjpg_q->width;
    int height = args->mjpg_q->height;

    uint8_t *rgb_buffer = (uint8_t *)malloc(width * height * 3);
    if (!rgb_buffer) {
        printf("Decode: Failed to allocate RGB buffer\n");
        return NULL;
    }

    int frame_count = 0;
    struct timeval last_time;
    gettimeofday(&last_time, NULL);

    printf("Decode thread started\n");

    while (g_running) {
        // Get frame from MJPG queue
        pthread_mutex_lock(&args->mjpg_q->mutex);

        while (args->mjpg_q->read_idx == args->mjpg_q->write_idx && g_running) {
            pthread_cond_wait(&args->mjpg_q->not_empty, &args->mjpg_q->mutex);
        }

        if (!g_running) {
            pthread_mutex_unlock(&args->mjpg_q->mutex);
            break;
        }

        int mjpg_idx = args->mjpg_q->read_idx;
        uint8_t *mjpg_data = args->mjpg_q->frames[mjpg_idx].data;
        size_t mjpg_size = args->mjpg_q->frames[mjpg_idx].size;

        // Decode in place while holding lock (short operation, just copy data)
        uint8_t *local_mjpg = (uint8_t *)malloc(mjpg_size);
        if (!local_mjpg) {
            decode_errors_val++;
            continue;
        }
        memcpy(local_mjpg, mjpg_data, mjpg_size);

        args->mjpg_q->read_idx = (args->mjpg_q->read_idx + 1) % MJPG_QUEUE_SIZE;
        pthread_cond_signal(&args->mjpg_q->not_full);
        pthread_mutex_unlock(&args->mjpg_q->mutex);

        // Decode MJPEG (outside lock)
        int decode_result = decode_mjpeg_to_rgb(local_mjpg, mjpg_size, rgb_buffer, width, height);
        free(local_mjpg);
        if (decode_result != 0) {
            decode_errors_val++;
            continue;
        }

        // Put decoded frame in XRGB queue
        pthread_mutex_lock(&args->xrgb_q->mutex);

        int next_write = (args->xrgb_q->write_idx + 1) % XRGB_QUEUE_SIZE;
        while (next_write == args->xrgb_q->read_idx && g_running) {
            pthread_cond_wait(&args->xrgb_q->not_full, &args->xrgb_q->mutex);
        }

        if (g_running) {
            int idx = args->xrgb_q->write_idx;
            rgb888_to_xrgb8888(rgb_buffer, args->xrgb_q->frames[idx].data, width, height);
            args->xrgb_q->frames[idx].valid = true;
            args->xrgb_q->write_idx = next_write;
            frame_count++;

            pthread_cond_signal(&args->xrgb_q->not_empty);
        }

        pthread_mutex_unlock(&args->xrgb_q->mutex);

        // Update FPS
        struct timeval now;
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - last_time.tv_sec) +
                        (now.tv_usec - last_time.tv_usec) / 1000000.0;
        if (elapsed >= 1.0) {
            decode_fps_val = (int)(frame_count / elapsed);
            frame_count = 0;
            last_time = now;
        }
    }

    free(rgb_buffer);

    // Signal threads waiting on queue
    pthread_mutex_lock(&args->xrgb_q->mutex);
    pthread_cond_broadcast(&args->xrgb_q->not_empty);
    pthread_mutex_unlock(&args->xrgb_q->mutex);

    decode_cpu_ms = get_thread_cpu_ms();
    printf("Decode thread finished (CPU: %ld ms)\n", decode_cpu_ms);
    return NULL;
}

// Display thread - renders decoded frames to LCD
void *display_thread(void *arg) {
    display_args *args = (display_args *)arg;
    int width = args->queue->width;
    int height = args->queue->height;

    int frame_count = 0;
    struct timeval last_time;
    gettimeofday(&last_time, NULL);

    printf("Display thread started\n");

    while (g_running) {
        pthread_mutex_lock(&args->queue->mutex);

        while (args->queue->read_idx == args->queue->write_idx && g_running) {
            pthread_cond_wait(&args->queue->not_empty, &args->queue->mutex);
        }

        if (!g_running) {
            pthread_mutex_unlock(&args->queue->mutex);
            break;
        }

        int idx = args->queue->read_idx;
        uint32_t *xrgb_data = args->queue->frames[idx].data;

        // Render to LCD
        drm_display_render(args->drm, xrgb_data, width, height);

        args->queue->read_idx = (args->queue->read_idx + 1) % XRGB_QUEUE_SIZE;
        frame_count++;

        pthread_cond_signal(&args->queue->not_full);
        pthread_mutex_unlock(&args->queue->mutex);

        // Update FPS
        struct timeval now;
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - last_time.tv_sec) +
                        (now.tv_usec - last_time.tv_usec) / 1000000.0;
        if (elapsed >= 1.0) {
            display_fps_val = (int)(frame_count / elapsed);
            frame_count = 0;
            last_time = now;
        }
    }

    display_cpu_ms = get_thread_cpu_ms();
    printf("Display thread finished (CPU: %ld ms)\n", display_cpu_ms);
    return NULL;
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
    printf("  --lcd: Display video on LCD (multi-threaded pipeline)\n");
    printf("\nThis program captures MJPG and uses a 3-thread pipeline:\n");
    printf("  Thread 1: Capture MJPG frames from camera\n");
    printf("  Thread 2: Decode MJPG to RGB, convert to XRGB\n");
    printf("  Thread 3: Render XRGB to LCD\n");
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
    signal(SIGTERM, signal_handler);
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

    printf("=== Multi-Threaded Pipeline MJPG ===\n");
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

    // Request buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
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
            close(fd);
            if (lcd_mode) drm_display_cleanup(&drm_disp);
            return 1;
        }
    }

    // Initialize queues
    mjpg_queue mjpg_q;
    xrgb_queue xrgb_q;
    mjpg_queue_init(&mjpg_q, width, height);
    xrgb_queue_init(&xrgb_q, width, height);

    // Start streaming
    if (ioctl(fd, VIDIOC_STREAMON, &buf_type) < 0) {
        perror("VIDIOC_STREAMON");
        mjpg_queue_destroy(&mjpg_q);
        xrgb_queue_destroy(&xrgb_q);
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        return 1;
    }

    printf("\nPipeline started (Ctrl+C to stop)...\n");
    printf("  Capture -> Decode -> Display\n\n");

    // Create threads
    pthread_t capture_tid, decode_tid, display_tid;

    capture_args cap_args = {fd, buf_type, is_mplane, buffers, buffer_lengths, (int)req.count, &mjpg_q};
    decode_args dec_args = {&mjpg_q, &xrgb_q};
    display_args disp_args = {&xrgb_q, &drm_disp};

    pthread_create(&capture_tid, NULL, capture_thread, &cap_args);
    pthread_create(&decode_tid, NULL, decode_thread, &dec_args);
    if (lcd_mode) {
        pthread_create(&display_tid, NULL, display_thread, &disp_args);
    }

    // Monitor loop
    struct timeval start_time;
    gettimeofday(&start_time, NULL);

    while (g_running) {
        usleep(500000);  // 0.5 second update

        struct timeval now;
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - start_time.tv_sec) +
                        (now.tv_usec - start_time.tv_usec) / 1000000.0;

        printf("\rCapture: %2d fps | Decode: %2d fps | Display: %2d fps | "
               "Total: %d frames (%.1fs) | Errors: %d    ",
               capture_fps_val, decode_fps_val, display_fps_val,
               total_frames_val, elapsed, decode_errors_val);
        fflush(stdout);
    }

    printf("\n\nStopping pipeline...\n");

    // Stop threads
    g_running = 0;

    // Wake up waiting threads
    pthread_mutex_lock(&mjpg_q.mutex);
    pthread_cond_broadcast(&mjpg_q.not_empty);
    pthread_cond_broadcast(&mjpg_q.not_full);
    pthread_mutex_unlock(&mjpg_q.mutex);

    pthread_mutex_lock(&xrgb_q.mutex);
    pthread_cond_broadcast(&xrgb_q.not_empty);
    pthread_cond_broadcast(&xrgb_q.not_full);
    pthread_mutex_unlock(&xrgb_q.mutex);

    // Wait for threads
    pthread_join(capture_tid, NULL);
    pthread_join(decode_tid, NULL);
    if (lcd_mode) {
        pthread_join(display_tid, NULL);
    }

    // Cleanup
    ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    for (unsigned int i = 0; i < req.count; i++) {
        munmap(buffers[i], buffer_lengths[i]);
    }
    close(fd);

    mjpg_queue_destroy(&mjpg_q);
    xrgb_queue_destroy(&xrgb_q);

    if (lcd_mode) {
        drm_display_cleanup(&drm_disp);
    }

    // Print CPU time summary
    long total_cpu = capture_cpu_ms + decode_cpu_ms + display_cpu_ms;
    printf("\n=== CPU Time Summary ===\n");
    printf("Capture:  %6ld ms (%5.1f%%)\n", capture_cpu_ms,
           total_cpu > 0 ? 100.0 * capture_cpu_ms / total_cpu : 0);
    printf("Decode:   %6ld ms (%5.1f%%) <-- CPU bottleneck (libjpeg)\n", decode_cpu_ms,
           total_cpu > 0 ? 100.0 * decode_cpu_ms / total_cpu : 0);
    printf("Display:  %6ld ms (%5.1f%%)\n", display_cpu_ms,
           total_cpu > 0 ? 100.0 * display_cpu_ms / total_cpu : 0);
    printf("Total:    %6ld ms\n", total_cpu);

    printf("\nPipeline stopped.\n");
    return 0;
}
