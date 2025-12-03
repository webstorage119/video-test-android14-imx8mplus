/*
 * discover.cpp - V4L2 Video Device Discovery Tool
 *
 * Discovers and displays all information about V4L2 video devices:
 * - Device capabilities
 * - Supported formats (MJPG, H264, YUYV, NV12, etc.)
 * - Supported resolutions per format
 * - Supported frame rates per resolution
 * - Input/output information
 * - Control parameters (brightness, contrast, etc.)
 *
 * Usage: discover [options] [device]
 *        discover              # Show all devices, detail for /dev/video1
 *        discover --all        # Show full details for ALL devices
 *        discover /dev/video0  # Show details for specific device
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

// Convert fourcc to string
void fourcc_to_str(__u32 fourcc, char *str) {
    str[0] = fourcc & 0xFF;
    str[1] = (fourcc >> 8) & 0xFF;
    str[2] = (fourcc >> 16) & 0xFF;
    str[3] = (fourcc >> 24) & 0xFF;
    str[4] = '\0';
}

// Print capability flags
void print_capabilities(__u32 caps) {
    printf("  Capabilities:\n");
    if (caps & V4L2_CAP_VIDEO_CAPTURE)        printf("    - Video Capture\n");
    if (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) printf("    - Video Capture (Multi-plane)\n");
    if (caps & V4L2_CAP_VIDEO_OUTPUT)         printf("    - Video Output\n");
    if (caps & V4L2_CAP_VIDEO_OUTPUT_MPLANE)  printf("    - Video Output (Multi-plane)\n");
    if (caps & V4L2_CAP_VIDEO_M2M)            printf("    - Video Memory-to-Memory\n");
    if (caps & V4L2_CAP_VIDEO_M2M_MPLANE)     printf("    - Video M2M (Multi-plane)\n");
    if (caps & V4L2_CAP_VIDEO_OVERLAY)        printf("    - Video Overlay\n");
    if (caps & V4L2_CAP_VBI_CAPTURE)          printf("    - VBI Capture\n");
    if (caps & V4L2_CAP_VBI_OUTPUT)           printf("    - VBI Output\n");
    if (caps & V4L2_CAP_SLICED_VBI_CAPTURE)   printf("    - Sliced VBI Capture\n");
    if (caps & V4L2_CAP_SLICED_VBI_OUTPUT)    printf("    - Sliced VBI Output\n");
    if (caps & V4L2_CAP_RDS_CAPTURE)          printf("    - RDS Capture\n");
    if (caps & V4L2_CAP_TUNER)                printf("    - Tuner\n");
    if (caps & V4L2_CAP_AUDIO)                printf("    - Audio\n");
    if (caps & V4L2_CAP_RADIO)                printf("    - Radio\n");
    if (caps & V4L2_CAP_MODULATOR)            printf("    - Modulator\n");
    if (caps & V4L2_CAP_SDR_CAPTURE)          printf("    - SDR Capture\n");
    if (caps & V4L2_CAP_EXT_PIX_FORMAT)       printf("    - Extended Pixel Format\n");
    if (caps & V4L2_CAP_SDR_OUTPUT)           printf("    - SDR Output\n");
    if (caps & V4L2_CAP_META_CAPTURE)         printf("    - Metadata Capture\n");
    if (caps & V4L2_CAP_READWRITE)            printf("    - Read/Write I/O\n");
    if (caps & V4L2_CAP_ASYNCIO)              printf("    - Async I/O\n");
    if (caps & V4L2_CAP_STREAMING)            printf("    - Streaming I/O\n");
    if (caps & V4L2_CAP_META_OUTPUT)          printf("    - Metadata Output\n");
    if (caps & V4L2_CAP_TOUCH)                printf("    - Touch Device\n");
    if (caps & V4L2_CAP_DEVICE_CAPS)          printf("    - Device Capabilities\n");
}

// Print frame intervals (frame rates)
void print_frame_intervals(int fd, __u32 pixfmt, __u32 width, __u32 height) {
    struct v4l2_frmivalenum frmival;
    memset(&frmival, 0, sizeof(frmival));
    frmival.pixel_format = pixfmt;
    frmival.width = width;
    frmival.height = height;
    frmival.index = 0;

    printf("        Frame rates: ");
    int first = 1;

    while (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &frmival) == 0) {
        if (!first) printf(", ");
        first = 0;

        if (frmival.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
            double fps = (double)frmival.discrete.denominator / frmival.discrete.numerator;
            printf("%.2f fps", fps);
        } else if (frmival.type == V4L2_FRMIVAL_TYPE_STEPWISE ||
                   frmival.type == V4L2_FRMIVAL_TYPE_CONTINUOUS) {
            double min_fps = (double)frmival.stepwise.max.denominator / frmival.stepwise.max.numerator;
            double max_fps = (double)frmival.stepwise.min.denominator / frmival.stepwise.min.numerator;
            printf("%.2f-%.2f fps", min_fps, max_fps);
            break;
        }
        frmival.index++;
    }

    if (first) {
        printf("(unknown)");
    }
    printf("\n");
}

// Print frame sizes for a format
void print_frame_sizes(int fd, __u32 pixfmt) {
    struct v4l2_frmsizeenum frmsize;
    memset(&frmsize, 0, sizeof(frmsize));
    frmsize.pixel_format = pixfmt;
    frmsize.index = 0;

    while (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &frmsize) == 0) {
        if (frmsize.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
            printf("      [%d] %dx%d\n", frmsize.index,
                   frmsize.discrete.width, frmsize.discrete.height);
            print_frame_intervals(fd, pixfmt, frmsize.discrete.width, frmsize.discrete.height);
        } else if (frmsize.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
            printf("      [%d] %d-%d x %d-%d (step: %dx%d)\n", frmsize.index,
                   frmsize.stepwise.min_width, frmsize.stepwise.max_width,
                   frmsize.stepwise.min_height, frmsize.stepwise.max_height,
                   frmsize.stepwise.step_width, frmsize.stepwise.step_height);
        } else if (frmsize.type == V4L2_FRMSIZE_TYPE_CONTINUOUS) {
            printf("      [%d] %d-%d x %d-%d (continuous)\n", frmsize.index,
                   frmsize.stepwise.min_width, frmsize.stepwise.max_width,
                   frmsize.stepwise.min_height, frmsize.stepwise.max_height);
        }
        frmsize.index++;
    }
}

// Print supported formats
void print_formats(int fd, enum v4l2_buf_type type, const char *type_name) {
    struct v4l2_fmtdesc fmtdesc;
    memset(&fmtdesc, 0, sizeof(fmtdesc));
    fmtdesc.type = type;
    fmtdesc.index = 0;

    printf("\n  %s Formats:\n", type_name);

    int found = 0;
    while (ioctl(fd, VIDIOC_ENUM_FMT, &fmtdesc) == 0) {
        found = 1;
        char fourcc[5];
        fourcc_to_str(fmtdesc.pixelformat, fourcc);

        printf("    [%d] %s - %s", fmtdesc.index, fourcc, fmtdesc.description);
        if (fmtdesc.flags & V4L2_FMT_FLAG_COMPRESSED)
            printf(" (compressed)");
        if (fmtdesc.flags & V4L2_FMT_FLAG_EMULATED)
            printf(" (emulated)");
        printf("\n");

        // Print supported resolutions for this format
        print_frame_sizes(fd, fmtdesc.pixelformat);

        fmtdesc.index++;
    }

    if (!found) {
        printf("    (none)\n");
    }
}

// Print current format
void print_current_format(int fd, enum v4l2_buf_type type, const char *type_name) {
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = type;

    if (ioctl(fd, VIDIOC_G_FMT, &fmt) == 0) {
        printf("\n  Current %s Format:\n", type_name);

        if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE || type == V4L2_BUF_TYPE_VIDEO_OUTPUT) {
            char fourcc[5];
            fourcc_to_str(fmt.fmt.pix.pixelformat, fourcc);
            printf("    Resolution: %dx%d\n", fmt.fmt.pix.width, fmt.fmt.pix.height);
            printf("    Pixel Format: %s\n", fourcc);
            printf("    Bytes per Line: %d\n", fmt.fmt.pix.bytesperline);
            printf("    Size Image: %d bytes\n", fmt.fmt.pix.sizeimage);
            printf("    Colorspace: %d\n", fmt.fmt.pix.colorspace);
            printf("    Field: %d\n", fmt.fmt.pix.field);
        } else if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ||
                   type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            char fourcc[5];
            fourcc_to_str(fmt.fmt.pix_mp.pixelformat, fourcc);
            printf("    Resolution: %dx%d\n", fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height);
            printf("    Pixel Format: %s\n", fourcc);
            printf("    Num Planes: %d\n", fmt.fmt.pix_mp.num_planes);
            printf("    Colorspace: %d\n", fmt.fmt.pix_mp.colorspace);
            printf("    Field: %d\n", fmt.fmt.pix_mp.field);
            for (unsigned int i = 0; i < fmt.fmt.pix_mp.num_planes; i++) {
                printf("    Plane[%d]: bytesperline=%d, sizeimage=%d\n", i,
                       fmt.fmt.pix_mp.plane_fmt[i].bytesperline,
                       fmt.fmt.pix_mp.plane_fmt[i].sizeimage);
            }
        }
    }
}

// Print video inputs
void print_inputs(int fd) {
    struct v4l2_input input;
    memset(&input, 0, sizeof(input));
    input.index = 0;

    printf("\n  Video Inputs:\n");

    int found = 0;
    while (ioctl(fd, VIDIOC_ENUMINPUT, &input) == 0) {
        found = 1;
        printf("    [%d] %s\n", input.index, input.name);
        printf("        Type: %s\n",
               input.type == V4L2_INPUT_TYPE_TUNER ? "Tuner" :
               input.type == V4L2_INPUT_TYPE_CAMERA ? "Camera" :
               input.type == V4L2_INPUT_TYPE_TOUCH ? "Touch" : "Unknown");
        printf("        Status: 0x%08x", input.status);
        if (input.status == 0) printf(" (OK)");
        if (input.status & V4L2_IN_ST_NO_POWER) printf(" NO_POWER");
        if (input.status & V4L2_IN_ST_NO_SIGNAL) printf(" NO_SIGNAL");
        if (input.status & V4L2_IN_ST_NO_COLOR) printf(" NO_COLOR");
        printf("\n");

        input.index++;
    }

    if (!found) {
        printf("    (none)\n");
    }
}

// Print streaming parameters
void print_stream_params(int fd, enum v4l2_buf_type type, const char *type_name) {
    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = type;

    if (ioctl(fd, VIDIOC_G_PARM, &parm) == 0) {
        printf("\n  %s Stream Parameters:\n", type_name);

        if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE || type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            printf("    Capability: 0x%08x\n", parm.parm.capture.capability);
            if (parm.parm.capture.capability & V4L2_CAP_TIMEPERFRAME)
                printf("      - Time per frame supported\n");
            printf("    Capture Mode: %d\n", parm.parm.capture.capturemode);
            printf("    Time per Frame: %d/%d sec",
                   parm.parm.capture.timeperframe.numerator,
                   parm.parm.capture.timeperframe.denominator);
            if (parm.parm.capture.timeperframe.numerator > 0) {
                double fps = (double)parm.parm.capture.timeperframe.denominator /
                            parm.parm.capture.timeperframe.numerator;
                printf(" (%.2f fps)", fps);
            }
            printf("\n");
            printf("    Read Buffers: %d\n", parm.parm.capture.readbuffers);
        }
    }
}

// Print control information
void print_controls(int fd) {
    printf("\n  Controls:\n");

    struct v4l2_queryctrl queryctrl;
    memset(&queryctrl, 0, sizeof(queryctrl));

    // Query standard controls
    queryctrl.id = V4L2_CTRL_FLAG_NEXT_CTRL;

    int found = 0;
    while (ioctl(fd, VIDIOC_QUERYCTRL, &queryctrl) == 0) {
        if (queryctrl.flags & V4L2_CTRL_FLAG_DISABLED) {
            queryctrl.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
            continue;
        }

        found = 1;
        printf("    %s (id=0x%08x)\n", queryctrl.name, queryctrl.id);

        const char *type_str = "Unknown";
        switch (queryctrl.type) {
            case V4L2_CTRL_TYPE_INTEGER: type_str = "Integer"; break;
            case V4L2_CTRL_TYPE_BOOLEAN: type_str = "Boolean"; break;
            case V4L2_CTRL_TYPE_MENU: type_str = "Menu"; break;
            case V4L2_CTRL_TYPE_BUTTON: type_str = "Button"; break;
            case V4L2_CTRL_TYPE_INTEGER64: type_str = "Integer64"; break;
            case V4L2_CTRL_TYPE_CTRL_CLASS: type_str = "Control Class"; break;
            case V4L2_CTRL_TYPE_STRING: type_str = "String"; break;
            case V4L2_CTRL_TYPE_BITMASK: type_str = "Bitmask"; break;
            case V4L2_CTRL_TYPE_INTEGER_MENU: type_str = "Integer Menu"; break;
        }
        printf("        Type: %s\n", type_str);

        if (queryctrl.type == V4L2_CTRL_TYPE_INTEGER ||
            queryctrl.type == V4L2_CTRL_TYPE_INTEGER64) {
            printf("        Range: %d to %d (step: %d, default: %d)\n",
                   queryctrl.minimum, queryctrl.maximum,
                   queryctrl.step, queryctrl.default_value);
        }

        // Get current value
        struct v4l2_control ctrl;
        ctrl.id = queryctrl.id;
        if (ioctl(fd, VIDIOC_G_CTRL, &ctrl) == 0) {
            printf("        Current: %d\n", ctrl.value);
        }

        // Print menu items if applicable
        if (queryctrl.type == V4L2_CTRL_TYPE_MENU ||
            queryctrl.type == V4L2_CTRL_TYPE_INTEGER_MENU) {
            struct v4l2_querymenu querymenu;
            memset(&querymenu, 0, sizeof(querymenu));
            querymenu.id = queryctrl.id;

            printf("        Menu items:\n");
            for (querymenu.index = queryctrl.minimum;
                 querymenu.index <= (__u32)queryctrl.maximum;
                 querymenu.index++) {
                if (ioctl(fd, VIDIOC_QUERYMENU, &querymenu) == 0) {
                    if (queryctrl.type == V4L2_CTRL_TYPE_MENU)
                        printf("          [%d] %s\n", querymenu.index, querymenu.name);
                    else
                        printf("          [%d] %lld\n", querymenu.index, querymenu.value);
                }
            }
        }

        queryctrl.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }

    if (!found) {
        printf("    (none or not supported)\n");
    }
}

// Print crop capabilities
void print_crop_caps(int fd, enum v4l2_buf_type type, const char *type_name) {
    struct v4l2_cropcap cropcap;
    memset(&cropcap, 0, sizeof(cropcap));
    cropcap.type = type;

    if (ioctl(fd, VIDIOC_CROPCAP, &cropcap) == 0) {
        printf("\n  %s Crop Capabilities:\n", type_name);
        printf("    Bounds: %dx%d at (%d,%d)\n",
               cropcap.bounds.width, cropcap.bounds.height,
               cropcap.bounds.left, cropcap.bounds.top);
        printf("    Default: %dx%d at (%d,%d)\n",
               cropcap.defrect.width, cropcap.defrect.height,
               cropcap.defrect.left, cropcap.defrect.top);
        printf("    Pixel Aspect: %d/%d\n",
               cropcap.pixelaspect.numerator, cropcap.pixelaspect.denominator);
    }
}

// Discover detailed info for a single device
int discover_device(const char *device) {
    printf("\n");
    printf("================================================================================\n");
    printf("=== %s ===\n", device);
    printf("================================================================================\n");

    int fd = open(device, O_RDWR);
    if (fd < 0) {
        printf("  Cannot open device: %s\n", strerror(errno));
        return -1;
    }

    // Query basic capabilities
    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        printf("  Cannot query capabilities: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    printf("\n  Device Information:\n");
    printf("    Driver: %s\n", cap.driver);
    printf("    Card: %s\n", cap.card);
    printf("    Bus Info: %s\n", cap.bus_info);
    printf("    Version: %d.%d.%d\n",
           (cap.version >> 16) & 0xFF,
           (cap.version >> 8) & 0xFF,
           cap.version & 0xFF);

    // Print capabilities
    printf("\n");
    print_capabilities(cap.capabilities);

    if (cap.capabilities & V4L2_CAP_DEVICE_CAPS) {
        printf("\n  Device-Specific Capabilities:\n");
        print_capabilities(cap.device_caps);
    }

    // Print inputs
    print_inputs(fd);

    // Check and print formats based on capabilities
    if (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, "Video Capture");
        print_current_format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, "Capture");
        print_stream_params(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, "Capture");
        print_crop_caps(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, "Capture");
    }

    if (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "Video Capture (Multi-plane)");
        print_current_format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "Capture (MP)");
        print_stream_params(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "Capture (MP)");
    }

    if (cap.capabilities & V4L2_CAP_VIDEO_OUTPUT) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, "Video Output");
        print_current_format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, "Output");
    }

    if (cap.capabilities & V4L2_CAP_VIDEO_OUTPUT_MPLANE) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, "Video Output (Multi-plane)");
        print_current_format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, "Output (MP)");
    }

    // Check M2M devices
    if (cap.capabilities & V4L2_CAP_VIDEO_M2M) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, "M2M Output (Input)");
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, "M2M Capture (Output)");
    }

    if (cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) {
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, "M2M Output (Input, MP)");
        print_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "M2M Capture (Output, MP)");
    }

    // Print controls
    print_controls(fd);

    close(fd);
    return 0;
}

// Enumerate all video devices (summary only)
void list_all_devices() {
    printf("=== Available Video Devices ===\n\n");

    char device[32];
    int found = 0;
    for (int i = 0; i < 20; i++) {
        snprintf(device, sizeof(device), "/dev/video%d", i);
        int fd = open(device, O_RDWR);
        if (fd >= 0) {
            struct v4l2_capability cap;
            if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
                found++;
                printf("  %-14s %s (%s)\n", device, cap.card, cap.driver);
            }
            close(fd);
        }
    }

    if (!found) {
        printf("  No video devices found.\n");
    }
    printf("\n");
}

// Discover ALL video devices with full details
void discover_all_devices() {
    char device[32];
    for (int i = 0; i < 20; i++) {
        snprintf(device, sizeof(device), "/dev/video%d", i);
        int fd = open(device, O_RDWR);
        if (fd >= 0) {
            close(fd);
            discover_device(device);
        }
    }
}

int main(int argc, char *argv[]) {
    int show_all = 0;
    const char *device = NULL;

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [options] [device]\n\n", argv[0]);
            printf("Options:\n");
            printf("  --all, -a    Show full details for ALL video devices\n");
            printf("  --help, -h   Show this help message\n");
            printf("\n");
            printf("Arguments:\n");
            printf("  device       Specific device to query (e.g., /dev/video0)\n");
            printf("\n");
            printf("Examples:\n");
            printf("  %s              # List devices, show details for /dev/video1\n", argv[0]);
            printf("  %s --all        # Show full details for ALL devices\n", argv[0]);
            printf("  %s /dev/video0  # Show details for /dev/video0\n", argv[0]);
            printf("  %s /dev/video4  # Show details for VPU decoder\n", argv[0]);
            printf("\n");
            printf("Information shown:\n");
            printf("  - Device capabilities (capture, output, M2M, streaming, etc.)\n");
            printf("  - Supported pixel formats (MJPG, H264, YUYV, NV12, etc.)\n");
            printf("  - Supported resolutions per format\n");
            printf("  - Supported frame rates per resolution\n");
            printf("  - Video inputs\n");
            printf("  - Current format settings\n");
            printf("  - Stream parameters\n");
            printf("  - Control parameters (brightness, contrast, etc.)\n");
            return 0;
        } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
            show_all = 1;
        } else if (argv[i][0] == '/') {
            device = argv[i];
        } else {
            printf("Unknown option: %s\n", argv[i]);
            printf("Use --help for usage information.\n");
            return 1;
        }
    }

    if (show_all) {
        // Show full details for ALL devices
        list_all_devices();
        discover_all_devices();
        printf("\n=== Discovery Complete (All Devices) ===\n");
    } else if (device) {
        // Show details for specific device
        list_all_devices();
        discover_device(device);
        printf("\n=== Discovery Complete ===\n");
    } else {
        // Default: list all, show details for /dev/video1
        list_all_devices();
        discover_device("/dev/video1");
        printf("\n=== Discovery Complete ===\n");
        printf("\nTip: Use '--all' to see full details for ALL devices.\n");
    }

    return 0;
}
