// Check if VPU decoder supports MJPEG
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>
#include <string.h>

int main() {
    const char* devices[] = {"/dev/video3", "/dev/video4", NULL};

    for (int i = 0; devices[i]; i++) {
        int fd = open(devices[i], O_RDWR);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            printf("\n=== %s: %s ===\n", devices[i], cap.card);
            printf("Driver: %s\n", cap.driver);
            printf("Capabilities: 0x%08x\n", cap.capabilities);

            if (cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) {
                printf("M2M MPLANE supported\n");
            }
        }

        // Check OUTPUT formats (compressed input)
        printf("\nOUTPUT formats (compressed input):\n");
        struct v4l2_fmtdesc fmt;
        memset(&fmt, 0, sizeof(fmt));
        fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;

        while (ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0) {
            char fourcc[5] = {0};
            fourcc[0] = fmt.pixelformat & 0xff;
            fourcc[1] = (fmt.pixelformat >> 8) & 0xff;
            fourcc[2] = (fmt.pixelformat >> 16) & 0xff;
            fourcc[3] = (fmt.pixelformat >> 24) & 0xff;

            printf("  %s: %s", fourcc, fmt.description);
            if (fmt.pixelformat == V4L2_PIX_FMT_MJPEG ||
                fmt.pixelformat == V4L2_PIX_FMT_JPEG) {
                printf(" <-- JPEG SUPPORTED!");
            }
            printf("\n");
            fmt.index++;
        }

        // Check CAPTURE formats (decoded output)
        printf("\nCAPTURE formats (decoded output):\n");
        memset(&fmt, 0, sizeof(fmt));
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

        while (ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0) {
            char fourcc[5] = {0};
            fourcc[0] = fmt.pixelformat & 0xff;
            fourcc[1] = (fmt.pixelformat >> 8) & 0xff;
            fourcc[2] = (fmt.pixelformat >> 16) & 0xff;
            fourcc[3] = (fmt.pixelformat >> 24) & 0xff;
            printf("  %s: %s\n", fourcc, fmt.description);
            fmt.index++;
        }

        close(fd);
    }

    return 0;
}
