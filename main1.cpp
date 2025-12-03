#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

int main() {
    char dev_name[20];
    int fd;
    struct v4l2_capability cap;

    // Try first 10 devices: /dev/video0 ... /dev/video9
    for (int i = 0; i < 10; i++) {
        snprintf(dev_name, sizeof(dev_name), "/dev/video%d", i);

        fd = open(dev_name, O_RDWR);
        if (fd == -1) {
            // Device not present, skip
            continue;
        }

        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) {
            perror("Querying capabilities");
            close(fd);
            continue;
        }

        printf("Found device: %s\n", dev_name);
        printf("  Driver: %s\n", cap.driver);
        printf("  Card: %s\n", cap.card);
        printf("  Bus info: %s\n", cap.bus_info);
        printf("  Version: %u.%u.%u\n",
               (cap.version >> 16) & 0xFF,
               (cap.version >> 8) & 0xFF,
               cap.version & 0xFF);
        printf("\n");

        close(fd);
    }

    return 0;
}

