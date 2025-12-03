#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

const char* fourcc_to_str(uint32_t fourcc) {
    static char buf[5];
    buf[0] = fourcc & 0xFF;
    buf[1] = (fourcc >> 8) & 0xFF;
    buf[2] = (fourcc >> 16) & 0xFF;
    buf[3] = (fourcc >> 24) & 0xFF;
    buf[4] = 0;
    return buf;
}

int main() {
    int fd = open("/dev/dri/card0", O_RDWR);
    if (fd < 0) {
        perror("open /dev/dri/card0");
        return 1;
    }

    drmSetMaster(fd);

    // Enable universal planes to see overlay planes
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);

    drmModeRes *res = drmModeGetResources(fd);
    if (!res) {
        perror("drmModeGetResources");
        close(fd);
        return 1;
    }

    printf("=== DRM Resources ===\n");
    printf("CRTCs: %d, Connectors: %d, Encoders: %d\n",
           res->count_crtcs, res->count_connectors, res->count_encoders);

    // Get planes
    drmModePlaneRes *plane_res = drmModeGetPlaneResources(fd);
    if (!plane_res) {
        perror("drmModeGetPlaneResources");
        drmModeFreeResources(res);
        close(fd);
        return 1;
    }

    printf("\n=== Planes: %d ===\n", plane_res->count_planes);

    for (uint32_t i = 0; i < plane_res->count_planes; i++) {
        drmModePlane *plane = drmModeGetPlane(fd, plane_res->planes[i]);
        if (!plane) continue;

        printf("\nPlane %d (id=%d):\n", i, plane->plane_id);
        printf("  CRTC: %d, FB: %d\n", plane->crtc_id, plane->fb_id);
        printf("  Possible CRTCs: 0x%x\n", plane->possible_crtcs);
        printf("  Formats (%d):\n", plane->count_formats);

        int has_yuyv = 0, has_nv12 = 0;
        for (uint32_t j = 0; j < plane->count_formats; j++) {
            printf("    %s (0x%08x)\n", fourcc_to_str(plane->formats[j]), plane->formats[j]);
            if (plane->formats[j] == DRM_FORMAT_YUYV) has_yuyv = 1;
            if (plane->formats[j] == DRM_FORMAT_NV12) has_nv12 = 1;
        }

        if (has_yuyv) printf("  *** SUPPORTS YUYV ***\n");
        if (has_nv12) printf("  *** SUPPORTS NV12 ***\n");

        drmModeFreePlane(plane);
    }

    drmModeFreePlaneResources(plane_res);
    drmModeFreeResources(res);
    drmDropMaster(fd);
    close(fd);
    return 0;
}
