#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <linux/videodev2.h>
#include <sys/mman.h>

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

void print_usage(const char *prog) {
    printf("Usage: %s [device] [resolution] [format] [--save]\n", prog);
    printf("  device: /dev/video0, /dev/video1, etc. (default: /dev/video1)\n");
    printf("  resolution: 480x640, 544x960, 1088x1920 (default: 480x640)\n");
    printf("  format: YUYV, MJPG, H264 (default: YUYV)\n");
    printf("  --save: Save one frame to /data/local/tmp/frame.bmp and exit\n");
    printf("\nExamples:\n");
    printf("  %s\n", prog);
    printf("  %s /dev/video1\n", prog);
    printf("  %s /dev/video1 544x960\n", prog);
    printf("  %s /dev/video1 1088x1920 MJPG\n", prog);
    printf("  %s /dev/video1 544x960 YUYV --save\n", prog);
}

int main(int argc, char *argv[]) {
    const char *device = "/dev/video1";
    int req_width = 480;
    int req_height = 640;
    __u32 req_pixfmt = V4L2_PIX_FMT_YUYV;
    const char *fmt_name = "YUYV";

    if (argc > 1) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        device = argv[1];
    }

    if (argc > 2) {
        if (strcmp(argv[2], "480x640") == 0) {
            req_width = 480;
            req_height = 640;
        } else if (strcmp(argv[2], "544x960") == 0) {
            req_width = 544;
            req_height = 960;
        } else if (strcmp(argv[2], "1088x1920") == 0) {
            req_width = 1088;
            req_height = 1920;
        } else {
            printf("Invalid resolution: %s\n", argv[2]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (argc > 3) {
        if (strcmp(argv[3], "YUYV") == 0) {
            req_pixfmt = V4L2_PIX_FMT_YUYV;
            fmt_name = "YUYV";
        } else if (strcmp(argv[3], "MJPG") == 0) {
            req_pixfmt = V4L2_PIX_FMT_MJPEG;
            fmt_name = "MJPG";
        } else if (strcmp(argv[3], "H264") == 0) {
            req_pixfmt = V4L2_PIX_FMT_H264;
            fmt_name = "H264";
        } else {
            printf("Invalid format: %s\n", argv[3]);
            print_usage(argv[0]);
            return 1;
        }
    }

    int save_frame = 0;
    if (argc > 4 && strcmp(argv[4], "--save") == 0) {
        save_frame = 1;
    }

    printf("Requested: %dx%d %s%s\n", req_width, req_height, fmt_name,
           save_frame ? " (save mode)" : " (FPS mode)");

    int fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("Cannot open video device");
        return 1;
    }

    // Query capabilities
    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        close(fd);
        return 1;
    }

    printf("Driver: %s\n", cap.driver);
    printf("Card: %s\n", cap.card);
    printf("Capabilities: 0x%08x\n", cap.capabilities);

    // Check if multiplanar or single-planar
    int is_mplane = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    int is_capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) != 0;

    printf("Multiplanar: %s\n", is_mplane ? "yes" : "no");
    printf("Single-planar capture: %s\n", is_capture ? "yes" : "no");

    if (!is_mplane && !is_capture) {
        printf("Device does not support video capture\n");
        close(fd);
        return 1;
    }

    int buf_type = is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    // Enumerate formats
    printf("\nSupported formats:\n");
    struct v4l2_fmtdesc fmtdesc;
    memset(&fmtdesc, 0, sizeof(fmtdesc));
    fmtdesc.type = buf_type;
    while (ioctl(fd, VIDIOC_ENUM_FMT, &fmtdesc) == 0) {
        printf("  %d: %s (%c%c%c%c)\n", fmtdesc.index, fmtdesc.description,
               fmtdesc.pixelformat & 0xFF,
               (fmtdesc.pixelformat >> 8) & 0xFF,
               (fmtdesc.pixelformat >> 16) & 0xFF,
               (fmtdesc.pixelformat >> 24) & 0xFF);
        fmtdesc.index++;
    }

    // Get current format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = buf_type;

    if (ioctl(fd, VIDIOC_G_FMT, &fmt) < 0) {
        perror("VIDIOC_G_FMT");
        close(fd);
        return 1;
    }

    int width, height;
    __u32 pixfmt;

    if (is_mplane) {
        width = fmt.fmt.pix_mp.width;
        height = fmt.fmt.pix_mp.height;
        pixfmt = fmt.fmt.pix_mp.pixelformat;
        printf("\nCurrent format (mplane): %c%c%c%c %dx%d, planes=%d\n",
               pixfmt & 0xFF, (pixfmt >> 8) & 0xFF,
               (pixfmt >> 16) & 0xFF, (pixfmt >> 24) & 0xFF,
               width, height, fmt.fmt.pix_mp.num_planes);
    } else {
        width = fmt.fmt.pix.width;
        height = fmt.fmt.pix.height;
        pixfmt = fmt.fmt.pix.pixelformat;
        printf("\nCurrent format: %c%c%c%c %dx%d\n",
               pixfmt & 0xFF, (pixfmt >> 8) & 0xFF,
               (pixfmt >> 16) & 0xFF, (pixfmt >> 24) & 0xFF,
               width, height);
    }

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
        return 1;
    }

    if (is_mplane) {
        width = fmt.fmt.pix_mp.width;
        height = fmt.fmt.pix_mp.height;
        pixfmt = fmt.fmt.pix_mp.pixelformat;
        printf("Set format (mplane): %c%c%c%c %dx%d\n",
               pixfmt & 0xFF, (pixfmt >> 8) & 0xFF,
               (pixfmt >> 16) & 0xFF, (pixfmt >> 24) & 0xFF,
               width, height);
    } else {
        width = fmt.fmt.pix.width;
        height = fmt.fmt.pix.height;
        pixfmt = fmt.fmt.pix.pixelformat;
        printf("Set format: %c%c%c%c %dx%d\n",
               pixfmt & 0xFF, (pixfmt >> 8) & 0xFF,
               (pixfmt >> 16) & 0xFF, (pixfmt >> 24) & 0xFF,
               width, height);
    }

    // Request buffers
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 1;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(fd);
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
        return 1;
    }

    // Start streaming
    if (ioctl(fd, VIDIOC_STREAMON, &buf_type) < 0) {
        perror("VIDIOC_STREAMON");
        munmap(buffer, buffer_length);
        close(fd);
        return 1;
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
            ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
            munmap(buffer, buffer_length);
            close(fd);
            return 1;
        }

        size_t bytesused = is_mplane ? planes[0].bytesused : buf.bytesused;
        printf("Captured %zu bytes\n", bytesused);

        // Only save BMP for YUYV format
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
                } else {
                    perror("fopen");
                }
                free(rgb);
            }
        } else {
            // Save raw data for MJPG/H264
            const char *ext = (pixfmt == V4L2_PIX_FMT_MJPEG) ? "jpg" : "h264";
            char filename[64];
            snprintf(filename, sizeof(filename), "/data/local/tmp/frame.%s", ext);
            FILE *f = fopen(filename, "wb");
            if (f) {
                fwrite(buffer, bytesused, 1, f);
                fclose(f);
                printf("Saved %s\n", filename);
            } else {
                perror("fopen");
            }
        }
    } else {
        // FPS measurement loop
        printf("\nMeasuring FPS (press Ctrl+C to stop)...\n");

        struct timeval start_time, current_time;
        gettimeofday(&start_time, NULL);

        int frame_count = 0;
        int total_frames = 0;
        double last_fps_time = 0;

        while (1) {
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

            frame_count++;
            total_frames++;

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

            // Calculate and display FPS every second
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
    }

    ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    munmap(buffer, buffer_length);
    close(fd);

    return 0;
}
