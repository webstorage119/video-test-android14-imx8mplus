// main10.cpp - V4L2 H.264 capture with VPU decode + G2D hardware color conversion
// Pipeline: AI2CAM (H.264) -> VPU decoder (NV12) -> G2D (XRGB) -> DRM display
// G2D provides hardware-accelerated NV12->XRGB conversion to achieve 30fps LCD
// Uses dlopen to load G2D library at runtime to avoid Android framework linking issues
// Usage: main10 [device] [resolution] [--lcd]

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
#include <dlfcn.h>

// DRM headers
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

// G2D type definitions (from g2d.h)
enum g2d_format {
    G2D_RGB565 = 0,
    G2D_RGBA8888 = 1,
    G2D_RGBX8888 = 2,
    G2D_BGRA8888 = 3,
    G2D_BGRX8888 = 4,
    G2D_BGR565 = 5,
    G2D_ARGB8888 = 6,
    G2D_ABGR8888 = 7,
    G2D_XRGB8888 = 8,
    G2D_XBGR8888 = 9,
    G2D_NV12 = 20,
    G2D_I420 = 21,
    G2D_YV12 = 22,
    G2D_NV21 = 23,
    G2D_YUYV = 24,
};

enum g2d_rotation {
    G2D_ROTATION_0 = 0,
    G2D_ROTATION_90 = 1,
    G2D_ROTATION_180 = 2,
    G2D_ROTATION_270 = 3,
};

enum g2d_blend_func {
    G2D_ZERO = 0,
    G2D_ONE = 1,
};

typedef unsigned int g2d_phys_addr_t;

struct g2d_surface {
    enum g2d_format format;
    g2d_phys_addr_t planes[3];
    int left;
    int top;
    int right;
    int bottom;
    int stride;
    int width;
    int height;
    enum g2d_blend_func blendfunc;
    int global_alpha;
    int clrcolor;
    enum g2d_rotation rot;
};

struct g2d_buf {
    void *buf_handle;
    void *buf_vaddr;
    g2d_phys_addr_t buf_paddr;
    int buf_size;
};

// G2D function pointers
typedef int (*g2d_open_fn)(void **handle);
typedef int (*g2d_close_fn)(void *handle);
typedef int (*g2d_blit_fn)(void *handle, struct g2d_surface *src, struct g2d_surface *dst);
typedef int (*g2d_finish_fn)(void *handle);
typedef struct g2d_buf* (*g2d_alloc_fn)(int size, int cacheable);
typedef int (*g2d_free_fn)(struct g2d_buf *buf);

static g2d_open_fn p_g2d_open = NULL;
static g2d_close_fn p_g2d_close = NULL;
static g2d_blit_fn p_g2d_blit = NULL;
static g2d_finish_fn p_g2d_finish = NULL;
static g2d_alloc_fn p_g2d_alloc = NULL;
static g2d_free_fn p_g2d_free = NULL;
static void *g2d_lib_handle = NULL;

// NEON for fast NV12->XRGB conversion (fallback)
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

static volatile int running = 1;

void signal_handler(int sig) {
    (void)sig;
    running = 0;
}

// Load G2D library dynamically
int load_g2d_library() {
    const char *libs[] = {
        "/vendor/lib64/libg2d-viv.so",
        "/vendor/lib64/libg2d-opencl.so",
        "/vendor/lib64/libg2d.so",
        NULL
    };

    for (int i = 0; libs[i]; i++) {
        g2d_lib_handle = dlopen(libs[i], RTLD_NOW);
        if (g2d_lib_handle) {
            printf("G2D: Loaded %s\n", libs[i]);
            break;
        }
        printf("G2D: Failed to load %s: %s\n", libs[i], dlerror());
    }

    if (!g2d_lib_handle) {
        printf("G2D: No library available\n");
        return -1;
    }

    p_g2d_open = (g2d_open_fn)dlsym(g2d_lib_handle, "g2d_open");
    p_g2d_close = (g2d_close_fn)dlsym(g2d_lib_handle, "g2d_close");
    p_g2d_blit = (g2d_blit_fn)dlsym(g2d_lib_handle, "g2d_blit");
    p_g2d_finish = (g2d_finish_fn)dlsym(g2d_lib_handle, "g2d_finish");
    p_g2d_alloc = (g2d_alloc_fn)dlsym(g2d_lib_handle, "g2d_alloc");
    p_g2d_free = (g2d_free_fn)dlsym(g2d_lib_handle, "g2d_free");

    if (!p_g2d_open || !p_g2d_close || !p_g2d_blit || !p_g2d_finish ||
        !p_g2d_alloc || !p_g2d_free) {
        printf("G2D: Missing symbols\n");
        dlclose(g2d_lib_handle);
        g2d_lib_handle = NULL;
        return -1;
    }

    printf("G2D: All symbols loaded\n");
    return 0;
}

void unload_g2d_library() {
    if (g2d_lib_handle) {
        dlclose(g2d_lib_handle);
        g2d_lib_handle = NULL;
    }
}

// G2D context for hardware color conversion
struct g2d_context {
    void *handle;
    struct g2d_buf *src_buf;
    struct g2d_buf *dst_buf;
    int width;
    int height;
    int initialized;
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

// NV12 to XRGB8888 software conversion (fallback)
#ifdef __ARM_NEON
void nv12_to_xrgb8888_neon(const uint8_t *y_plane, const uint8_t *uv_plane,
                           uint32_t *xrgb, int width, int height) {
    for (int y = 0; y < height; y++) {
        const uint8_t *y_row = y_plane + y * width;
        const uint8_t *uv_row = uv_plane + (y / 2) * width;
        uint32_t *dst_row = xrgb + y * width;

        int x = 0;
        for (; x <= width - 8; x += 8) {
            uint8x8_t y_vals = vld1_u8(y_row + x);
            uint8x8_t uv_vals = vld1_u8(uv_row + (x & ~1));

            uint8x8x2_t uv_sep = vuzp_u8(uv_vals, uv_vals);
            uint8x8_t u_vals = uv_sep.val[0];
            uint8x8_t v_vals = uv_sep.val[1];

            uint8x8_t u_dup = vzip_u8(u_vals, u_vals).val[0];
            uint8x8_t v_dup = vzip_u8(v_vals, v_vals).val[0];

            int16x8_t y16 = vreinterpretq_s16_u16(vmovl_u8(y_vals));
            int16x8_t u16 = vreinterpretq_s16_u16(vmovl_u8(u_dup));
            int16x8_t v16 = vreinterpretq_s16_u16(vmovl_u8(v_dup));

            int16x8_t c = vsubq_s16(y16, vdupq_n_s16(16));
            int16x8_t d = vsubq_s16(u16, vdupq_n_s16(128));
            int16x8_t e = vsubq_s16(v16, vdupq_n_s16(128));

            int16x8_t r = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(e, 409)), vdupq_n_s16(128)), 8);
            int16x8_t g = vshrq_n_s16(vaddq_s16(vsubq_s16(vsubq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(d, 100)), vmulq_n_s16(e, 208)), vdupq_n_s16(128)), 8);
            int16x8_t b = vshrq_n_s16(vaddq_s16(vaddq_s16(vmulq_n_s16(c, 298), vmulq_n_s16(d, 516)), vdupq_n_s16(128)), 8);

            uint8x8_t r8 = vqmovun_s16(r);
            uint8x8_t g8 = vqmovun_s16(g);
            uint8x8_t b8 = vqmovun_s16(b);
            uint8x8_t a8 = vdup_n_u8(255);

            uint8x8x4_t bgrx;
            bgrx.val[0] = b8;
            bgrx.val[1] = g8;
            bgrx.val[2] = r8;
            bgrx.val[3] = a8;

            vst4_u8((uint8_t*)(dst_row + x), bgrx);
        }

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

void nv12_to_xrgb8888(const uint8_t *y_plane, const uint8_t *uv_plane,
                       uint32_t *xrgb, int width, int height) {
#ifdef __ARM_NEON
    nv12_to_xrgb8888_neon(y_plane, uv_plane, xrgb, width, height);
#else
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
#endif
}

// Initialize G2D for NV12->XRGB conversion
int g2d_context_init(struct g2d_context *ctx, int width, int height) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->width = width;
    ctx->height = height;

    if (!g2d_lib_handle) {
        if (load_g2d_library() < 0) {
            return -1;
        }
    }

    if (p_g2d_open(&ctx->handle) != 0) {
        printf("G2D: Failed to open\n");
        return -1;
    }

    int nv12_size = width * height * 3 / 2;
    ctx->src_buf = p_g2d_alloc(nv12_size, 0);
    if (!ctx->src_buf) {
        printf("G2D: Failed to alloc source buffer\n");
        p_g2d_close(ctx->handle);
        return -1;
    }

    int xrgb_size = width * height * 4;
    ctx->dst_buf = p_g2d_alloc(xrgb_size, 0);
    if (!ctx->dst_buf) {
        printf("G2D: Failed to alloc dest buffer\n");
        p_g2d_free(ctx->src_buf);
        p_g2d_close(ctx->handle);
        return -1;
    }

    printf("G2D: Initialized %dx%d, src=%p dst=%p\n",
           width, height, ctx->src_buf->buf_vaddr, ctx->dst_buf->buf_vaddr);

    ctx->initialized = 1;
    return 0;
}

void g2d_context_cleanup(struct g2d_context *ctx) {
    if (!ctx->initialized) return;

    if (ctx->dst_buf) p_g2d_free(ctx->dst_buf);
    if (ctx->src_buf) p_g2d_free(ctx->src_buf);
    if (ctx->handle) p_g2d_close(ctx->handle);

    ctx->initialized = 0;
}

// Convert NV12 to XRGB using G2D hardware
int g2d_convert_nv12_to_xrgb(struct g2d_context *ctx,
                              const uint8_t *nv12_data,
                              uint32_t **xrgb_out) {
    if (!ctx->initialized) return -1;

    int nv12_size = ctx->width * ctx->height * 3 / 2;
    memcpy(ctx->src_buf->buf_vaddr, nv12_data, nv12_size);

    struct g2d_surface src;
    memset(&src, 0, sizeof(src));
    src.format = G2D_NV12;
    src.planes[0] = ctx->src_buf->buf_paddr;
    src.planes[1] = ctx->src_buf->buf_paddr + ctx->width * ctx->height;
    src.left = 0;
    src.top = 0;
    src.right = ctx->width;
    src.bottom = ctx->height;
    src.stride = ctx->width;
    src.width = ctx->width;
    src.height = ctx->height;
    src.rot = G2D_ROTATION_0;

    struct g2d_surface dst;
    memset(&dst, 0, sizeof(dst));
    dst.format = G2D_BGRX8888;
    dst.planes[0] = ctx->dst_buf->buf_paddr;
    dst.left = 0;
    dst.top = 0;
    dst.right = ctx->width;
    dst.bottom = ctx->height;
    dst.stride = ctx->width;
    dst.width = ctx->width;
    dst.height = ctx->height;
    dst.rot = G2D_ROTATION_0;

    if (p_g2d_blit(ctx->handle, &src, &dst) != 0) {
        return -1;
    }

    p_g2d_finish(ctx->handle);

    *xrgb_out = (uint32_t *)ctx->dst_buf->buf_vaddr;
    return 0;
}

// Find VPU decoder device
const char* find_vpu_decoder() {
    const char *devices[] = {"/dev/video3", "/dev/video4", NULL};

    for (int i = 0; devices[i]; i++) {
        int fd = open(devices[i], O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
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

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(dec->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VPU: VIDIOC_STREAMON CAPTURE");
        close(dec->fd);
        return -1;
    }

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

int vpu_decode_frame(struct vpu_decoder *dec, const void *h264_data, size_t h264_size,
                     void **nv12_data, size_t *nv12_size) {
    if (!dec->initialized) return -1;

    static int output_idx = 0;

    if (h264_size > dec->output_buffers[output_idx].length) {
        return -1;
    }
    memcpy(dec->output_buffers[output_idx].start, h264_data, h264_size);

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
        return -1;
    }

    output_idx = (output_idx + 1) % dec->output_buf_count;

    struct pollfd pfd;
    pfd.fd = dec->fd;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, 100);
    if (ret <= 0) {
        return -1;
    }

    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = 1;

    if (ioctl(dec->fd, VIDIOC_DQBUF, &buf) < 0) {
        return -1;
    }

    *nv12_data = dec->capture_buffers[buf.index].start;
    *nv12_size = planes[0].bytesused;

    int cap_idx = buf.index;
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = cap_idx;
    buf.m.planes = planes;
    buf.length = 1;

    ioctl(dec->fd, VIDIOC_QBUF, &buf);

    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = 1;

    ioctl(dec->fd, VIDIOC_DQBUF, &buf);

    return 0;
}

// DRM display functions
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

#ifndef DRM_MODE_CONNECTED
#define DRM_MODE_CONNECTED 1
#endif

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
    printf("  --lcd: Display video on LCD using G2D hardware CSC (with NEON fallback)\n");
    printf("\nThis program uses G2D hardware for NV12->XRGB conversion to achieve 30fps LCD.\n");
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

    // Try to initialize G2D for hardware color conversion
    struct g2d_context g2d_ctx;
    memset(&g2d_ctx, 0, sizeof(g2d_ctx));
    int use_g2d = 0;

    if (lcd_mode) {
        if (g2d_context_init(&g2d_ctx, req_width, req_height) == 0) {
            use_g2d = 1;
            printf("Using G2D hardware for NV12->XRGB conversion\n");
        } else {
            printf("G2D not available, using NEON software conversion\n");
        }
    }

    // Allocate software conversion buffer (fallback)
    uint32_t *xrgb_buffer = NULL;
    if (lcd_mode && !use_g2d) {
        xrgb_buffer = (uint32_t *)malloc(req_width * req_height * sizeof(uint32_t));
    }

    // Open capture device
    int fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("open capture");
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        if (g2d_ctx.initialized) g2d_context_cleanup(&g2d_ctx);
        if (xrgb_buffer) free(xrgb_buffer);
        return 1;
    }

    struct v4l2_capability cap;
    ioctl(fd, VIDIOC_QUERYCAP, &cap);
    printf("Driver: %s, Card: %s\n", cap.driver, cap.card);

    int is_mplane = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    int buf_type = is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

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
        if (g2d_ctx.initialized) g2d_context_cleanup(&g2d_ctx);
        if (xrgb_buffer) free(xrgb_buffer);
        return 1;
    }

    int width = is_mplane ? fmt.fmt.pix_mp.width : fmt.fmt.pix.width;
    int height = is_mplane ? fmt.fmt.pix_mp.height : fmt.fmt.pix.height;
    printf("Format: H.264 %dx%d\n", width, height);

    // Initialize VPU decoder
    struct vpu_decoder vpu;
    if (vpu_decoder_init(&vpu, width, height) < 0) {
        printf("Failed to init VPU decoder\n");
        close(fd);
        if (lcd_mode) drm_display_cleanup(&drm_disp);
        if (g2d_ctx.initialized) g2d_context_cleanup(&g2d_ctx);
        if (xrgb_buffer) free(xrgb_buffer);
        return 1;
    }

    // Request capture buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;
    ioctl(fd, VIDIOC_REQBUFS, &req);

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

    printf("\nCapturing H.264 + VPU + %s (Ctrl+C to stop)...\n",
           use_g2d ? "G2D" : "NEON");

    struct timeval start_time, current_time;
    gettimeofday(&start_time, NULL);

    int frame_count = 0, total_frames = 0, decode_ok = 0, csc_ok = 0;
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

        void *nv12_data = NULL;
        size_t nv12_size = 0;

        if (vpu_decode_frame(&vpu, buffers[buf.index], bytesused, &nv12_data, &nv12_size) == 0) {
            decode_ok++;

            if (lcd_mode && nv12_data) {
                uint32_t *xrgb_data = NULL;

                if (use_g2d && g2d_convert_nv12_to_xrgb(&g2d_ctx, (uint8_t*)nv12_data, &xrgb_data) == 0) {
                    csc_ok++;
                    drm_display_render(&drm_disp, xrgb_data, width, height);
                } else if (!use_g2d) {
                    // Software NEON fallback
                    const uint8_t *y_plane = (uint8_t *)nv12_data;
                    const uint8_t *uv_plane = y_plane + width * height;
                    nv12_to_xrgb8888(y_plane, uv_plane, xrgb_buffer, width, height);
                    csc_ok++;
                    drm_display_render(&drm_disp, xrgb_buffer, width, height);
                }
            }
        }

        ioctl(fd, VIDIOC_QBUF, &buf);

        gettimeofday(&current_time, NULL);
        double elapsed = (current_time.tv_sec - start_time.tv_sec) +
                        (current_time.tv_usec - start_time.tv_usec) / 1000000.0;

        if (elapsed - last_fps_time >= 1.0) {
            double fps = frame_count / (elapsed - last_fps_time);
            printf("\rFPS: %.2f | Frames: %d | VPU: %d | %s: %d    ",
                   fps, total_frames, decode_ok, use_g2d ? "G2D" : "NEON", csc_ok);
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
    if (g2d_ctx.initialized) g2d_context_cleanup(&g2d_ctx);
    if (xrgb_buffer) free(xrgb_buffer);
    if (lcd_mode) drm_display_cleanup(&drm_disp);
    unload_g2d_library();

    return 0;
}
