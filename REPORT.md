# V4L2 Video Capture Test Report

## System Information

| Item | Value |
|------|-------|
| Platform | i.MX8 (Android 14) |
| Kernel | 6.6.98 |
| Display | 800x1280 @ 60Hz (MIPI-DSI LCD) |
| Camera | AI2CAM (USB UVC) |

---

## Video Devices Discovered

| Device | Name | Driver | Type |
|--------|------|--------|------|
| /dev/video0 | mxc-isi-m2m_v1 | mxc-isi-m2m_v1 | ISI M2M Scaler |
| /dev/video1 | AI2CAM | uvcvideo | USB Camera (main) |
| /dev/video2 | AI2CAM | uvcvideo | USB Camera (metadata) |
| /dev/video3 | vsi_v4l2enc | vsi_v4l2 | VPU Encoder |
| /dev/video4 | vsi_v4l2dec | vsi_v4l2 | VPU Decoder |

---

## AI2CAM Specifications

### Supported Formats and Resolutions

| Format | Resolution | Frame Rate | Notes |
|--------|------------|------------|-------|
| MJPG | 1088x1920 | 30 fps | Compressed JPEG |
| MJPG | 544x960 | 30 fps | Compressed JPEG |
| H264 | 1088x1920 | 30 fps | Compressed H.264 |
| H264 | 544x960 | 30 fps | Compressed H.264 |
| YUYV | 480x640 | 30 fps | Raw YUV 4:2:2 |
| YUYV | 240x320 | 30 fps | Raw YUV 4:2:2 |

### Controls

| Control | Range | Default | Current |
|---------|-------|---------|---------|
| Brightness | 0-100 | 50 | 50 |
| Contrast | 0-100 | 50 | 50 |
| Saturation | 0-100 | 50 | 50 |

### Important Notes
- **NO NV12 support** - NV12 comes from VPU decoder, not camera
- **NO 800x1280 resolution** - Cannot match LCD natively
- Crop capability: 1088x1920 full frame

---

## Test Programs Summary

| Program | Format | Features | Dependencies |
|---------|--------|----------|--------------|
| main | - | Device capability query | None |
| main1 | YUYV | Simple frame capture | None |
| main2 | YUYV/MJPG | FPS measurement | None |
| main3 | MJPG | HTTP MJPEG streaming (port 8080) | None |
| main4 | YUYV | DRM LCD display | libdrm |
| main5 | YUYV | Double-buffer + NEON YUYV→XRGB | libdrm |
| main6 | MJPG | libjpeg decode + DRM LCD | libdrm, libjpeg |
| main7 | H264 | VPU decode + NEON NV12→XRGB + LCD | libdrm |
| main8 | - | ISI M2M experiment | libdrm |
| main9 | H264 | Multi-thread NEON conversion | libdrm |
| main10 | H264 | G2D hardware CSC (with NEON fallback) | libdrm, dlopen |
| main11 | MJPG | Positioned video display (--pos X,Y --size WxH) | libdrm, libjpeg |
| main12 | MJPG | Multi-threaded pipeline (29 FPS at 1088x1920) | libdrm, libjpeg, pthread |
| drm_info | - | DRM plane format query | libdrm |
| discover | - | V4L2 device discovery tool | None |

---

## Performance Test Results

### Test Conditions
- Camera: AI2CAM
- LCD: 800x1280 @ 60Hz
- All tests with LCD rendering enabled (`--lcd` flag)

### Results at 1088x1920 Resolution

| Program | Format | Decode | Conversion | FPS (no LCD) | FPS (with LCD) |
|---------|--------|--------|------------|--------------|----------------|
| main6 | MJPG | libjpeg (SW) | RGB→XRGB | ~30 | **~20** |
| main7 | H264 | VPU (HW) | NV12→XRGB (NEON) | ~30 | **~10-11** |
| main9 | H264 | VPU (HW) | NV12→XRGB (multi-thread) | ~30 | **~10-11** |
| main10 | H264 | VPU (HW) | G2D failed, NEON fallback | ~30 | **~10-11** |
| main12 | MJPG | libjpeg (SW) | RGB→XRGB (pipelined) | ~30 | **~29** |

### Results at 544x960 Resolution

| Program | Format | FPS (with LCD) | Notes |
|---------|--------|----------------|-------|
| main6 | MJPG | **~30** | Good performance |

### CPU and Memory Usage (main6)

| Resolution | CPU Usage | Memory (RSS) | Measured FPS | Notes |
|------------|-----------|--------------|--------------|-------|
| 544x960 | ~70-75% | ~11 MB | ~29.8 fps | Stable (1373 frames, 0 errors) |
| 1088x1920 | ~85-90% | ~34 MB | ~19.9 fps | Stable (3336 frames, 0 errors) |

**Notes:**
- CPU usage is for single core (of 4 cores total)
- Virtual memory (~10GB) is DRM framebuffer mmap, not actual RAM usage
- Single-threaded operation

**Visual Perception Note:** Even at 30fps measured, motion may appear less smooth due to:
- Frame scaling (544x960 → 800x1280 LCD)
- DRM page flip latency
- MJPG compression artifacts
- 30fps inherently looks choppier than 60fps

### HTTP Streaming (main3)

| Resolution | Format | Browser FPS | Notes |
|------------|--------|-------------|-------|
| 1088x1920 | MJPG | **~30** | PC browser does decoding |
| 544x960 | MJPG | **~30** | PC browser does decoding |

---

## Bottleneck Analysis

### main6 (MJPG) at 1088x1920 (~20 FPS)

```
Bottleneck: libjpeg software decode

Camera (MJPG 30fps) → libjpeg decode (SLOW) → RGB → XRGB → LCD
                      ~~~~~~~~~~~~~~~~
                      ~50ms per frame
```

**libjpeg Decode Overhead by Resolution:**

| Resolution | MJPG Size | Decoded RGB Size | Decode Time | Max FPS |
|------------|-----------|------------------|-------------|---------|
| 1088x1920 | ~100-200KB | ~6.3MB | ~50ms | ~20 fps |
| 544x960 | ~25-50KB | ~1.6MB | ~15-20ms | ~30 fps |

**Potential Solutions for 30fps at Full Resolution:**
1. Hardware JPEG decoder (if available on i.MX8)
2. H264 + VPU decode (but NV12→XRGB conversion becomes bottleneck)
3. libjpeg-turbo with SIMD optimizations (may already be enabled)
4. Multi-threaded pipelined decode (software optimization)

### Hardware JPEG Decode Investigation

**Purpose:** Check if i.MX8MP Hantro VPU supports hardware JPEG decode to improve MJPG performance.

#### Test Tool: check_vpu_jpeg.cpp

```cpp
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
```

#### Build Command

```bash
NDK=/home/hwang/Android/Sdk/ndk/25.2.9519653
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++
$CC -O2 -static-libstdc++ -o /tmp/check_vpu_jpeg /tmp/check_vpu_jpeg.cpp
```

#### Deploy and Run Commands

```bash
# Push to device
adb push /tmp/check_vpu_jpeg /system/bin/

# Set permissions and run
adb shell "chmod 755 /system/bin/check_vpu_jpeg && /system/bin/check_vpu_jpeg"
```

#### Test Output

```
=== /dev/video3: vsi_v4l2enc ===
Driver: vsi_v4l2
Capabilities: 0x84208000
M2M MPLANE supported

OUTPUT formats (compressed input):
  NV12: Y/CbCr 4:2:0
  NM12: Y/CbCr 4:2:0 (N-C)
  YU12: Planar YUV 4:2:0
  YUYV: YUYV 4:2:2
  RGB2: 16-bit RGB 5-6-5
  RGBA: 32-bit RGBA 8-8-8-8
  BGRA: 32-bit BGRA 8-8-8-8

CAPTURE formats (decoded output):
  H264: H.264
  HEVC: HEVC

=== /dev/video4: vsi_v4l2dec ===
Driver: vsi_v4l2
Capabilities: 0x84208000
M2M MPLANE supported

OUTPUT formats (compressed input):
  H264: H.264
  HEVC: HEVC
  VP80: VP8
  VP90: VP9

CAPTURE formats (decoded output):
  NV12: Y/CbCr 4:2:0
  NM12: Y/CbCr 4:2:0 (N-C)
  P010: Y/CbCr 4:2:0 (10-bit)
```

#### Analysis

**VPU Devices Found:**
| Device | Name | Driver | Function |
|--------|------|--------|----------|
| /dev/video3 | vsi_v4l2enc | vsi_v4l2 | H.264/HEVC Encoder |
| /dev/video4 | vsi_v4l2dec | vsi_v4l2 | H.264/HEVC Decoder |
| /dev/mxc_hantro | - | - | Hantro VPU core |

**Encoder (video3) Supported Formats:**
- Input: NV12, NM12, YU12, YUYV, RGB16, RGBA, BGRA
- Output: **H.264, HEVC only** (no JPEG)

**Decoder (video4) Supported Formats:**
- Input: H.264, HEVC, VP8, VP9
- Output: NV12, NM12, P010
- **NO JPEG/MJPEG support**

**Other Hardware Checked:**
| Hardware | JPEG Decode | Notes |
|----------|-------------|-------|
| Hantro VPU | **NO** | Only H.264/HEVC/VP8/VP9 |
| G2D | **NO** | Color conversion only |
| ISI M2M | **NO** | Scaling only |

#### Conclusion

**Hardware JPEG decode is NOT available on i.MX8MP.**

The Hantro VPU only supports:
- Encode: H.264, HEVC
- Decode: H.264, HEVC, VP8, VP9

Software optimization (multi-threaded pipeline) is the only viable path to improve MJPG decode performance at full resolution (1088x1920).

### main7 (H264) at 1088x1920 (~10-11 FPS)

```
Bottleneck: NV12→XRGB color space conversion

Camera (H264 30fps) → VPU decode (fast) → NV12 → XRGB (SLOW) → LCD
                                          ~~~~~~~~~~~~~~~~~~~
                                          ~90ms per frame
```

### Data Size Comparison

| Resolution | Format | Frame Size | Notes |
|------------|--------|------------|-------|
| 1088x1920 | MJPG | ~100-200KB | Compressed |
| 1088x1920 | NV12 | ~3.1MB | 1.5 bytes/pixel |
| 1088x1920 | XRGB | ~8.3MB | 4 bytes/pixel |
| 800x1280 | XRGB | ~4.1MB | LCD framebuffer |

---

## Optimization Attempts

### 1. NEON SIMD (main5, main7)
- **Result**: Improved but not enough
- YUYV→XRGB: ~10 FPS at 1088x1920
- NV12→XRGB: ~10-11 FPS at 1088x1920

### 2. Multi-threaded NEON (main9)
- **Result**: No significant improvement
- Thread overhead and memory bandwidth limited gains
- Still ~10-11 FPS

### 3. G2D Hardware Accelerator (main10)
- **Result**: Failed - Android binder dependencies
- Error: `cannot locate symbol` from libbinder_ndk.so
- Falls back to NEON, same ~10-11 FPS

### 4. ISI M2M Scaler (main8)
- **Result**: Experimental, not fully tested
- Potential for hardware color conversion

---

## Conclusions

### What Works Well
1. **HTTP streaming (main3)** at 1088x1920: ~30 FPS to browser
2. **MJPG + LCD (main6)** at 544x960: ~30 FPS
3. **MJPG + LCD (main6)** at 1088x1920: ~20 FPS (acceptable)

### Current Limitations
1. No hardware-accelerated YUV→RGB conversion available (G2D blocked by Android deps)
2. VPU decoder outputs NV12, requiring software conversion
3. Full resolution (1088x1920) limited to ~20 FPS max on LCD

### Recommendations

| Use Case | Recommended Solution | Expected FPS |
|----------|---------------------|--------------|
| Full resolution 30fps preview | **main12 (MJPG 1088x1920, pipelined)** | **~29 FPS** |
| Full resolution preview (simple) | main6 (MJPG 1088x1920) | ~20 FPS |
| Smooth 30fps preview | main6 (MJPG 544x960) | ~30 FPS |
| Remote viewing | main3 (HTTP streaming) | ~30 FPS |
| Recording/Processing | H264 without LCD display | ~30 FPS |

### Future Improvements
1. Build as Android APK to access G2D properly
2. Use GPU/OpenGL ES for color conversion
3. Use DRM overlay planes with native YUV support (if available)
4. Crop 1088x1920 to 800x1280 to reduce conversion work

---

## Build Instructions

```bash
# Pull required libraries from device
adb pull /vendor/lib64/libdrm_android.so /tmp/
adb pull /vendor/lib64/libjpeg.so /tmp/

# Build all programs
./build.sh

# Push to device
adb push main6 /system/bin/
adb shell chmod 755 /system/bin/main6
```

---

## Run Commands

### main6 (MJPG + LCD) - Best Performance

```bash
# 544x960 @ ~30fps (recommended)
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; \
  LD_LIBRARY_PATH=/vendor/lib64 /system/bin/main6 544x960 --lcd"

# 1088x1920 @ ~20fps (full resolution)
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; \
  LD_LIBRARY_PATH=/vendor/lib64 /system/bin/main6 1088x1920 --lcd"
```

### main3 (HTTP MJPEG Streaming)

```bash
# Stream to browser at http://<device-ip>:8080
adb shell "/system/bin/main3 /dev/video1 544x960 MJPG --stream"
```

### main7 (H264 + VPU + LCD)

```bash
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; \
  LD_LIBRARY_PATH=/vendor/lib64 /system/bin/main7 1088x1920 --lcd"
```

### main11 (Positioned Video Display)

```bash
# Display video at position (100,200) with size 400x300
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; \
  LD_LIBRARY_PATH=/vendor/lib64 /system/bin/main11 --pos 100,200 --size 400x300 --cam 544x960"

# Display video at center of screen (200,490) with size 400x300
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; \
  LD_LIBRARY_PATH=/vendor/lib64 /system/bin/main11 --pos 200,490 --size 400x300"
```

### Stop Running Program

```bash
# Stop main6/main7/main11 safely (Ctrl+C or from another terminal)
adb shell "pkill main6"
adb shell "pkill main7"
adb shell "pkill main11"
```

### Restore Android Display

```bash
# Normal restore
adb shell "start vendor.hwcomposer-3; start surfaceflinger"

# Alternative if normal restore doesn't work
adb shell "stop vendor.hwcomposer-3; stop surfaceflinger; sleep 2; start vendor.hwcomposer-3; start surfaceflinger"

# If still not working, reboot device
adb reboot
```

### Important: Why Android Display May Not Restore

**Problem:** After stopping main11, Android screen remains black even after restore commands.

**Reason:**
1. When using `pkill -9` (SIGKILL), the process dies immediately without cleanup
2. DRM resources (framebuffer, CRTC mode) remain in stale state
3. hwcomposer cannot properly reclaim the display pipeline

**Solution - Use SIGTERM for graceful shutdown:**
```bash
# Step 1: Stop with SIGTERM (allows cleanup)
adb shell "pkill main11"    # NOT pkill -9

# Step 2: Wait for cleanup
sleep 3

# Step 3: Restore services
adb shell "start vendor.hwcomposer-3; start surfaceflinger"
```

**Note:** The cleanup_drm() function calls drmDropMaster() to release DRM control, but this only works if the process exits gracefully (SIGTERM/SIGINT), not when killed forcefully (SIGKILL).

**Limitation of Option B (Direct DRM):**
- Bypasses Android display system completely
- Recovery may be unreliable on some hardware
- For reliable Android UI coexistence, use Option C (Android Framework overlay) which requires APK development

**Boot Logo Appears After Exit:**
If boot logo appears instead of Android UI after stopping main11:
1. `drmDropMaster()` releases DRM control
2. Kernel DRM driver resets and shows boot logo (stored in kernel/bootloader)
3. hwcomposer tries to start but fails because display pipeline is in unexpected state
4. i.MX8 hwcomposer HAL expects to be first to initialize DRM after boot
5. **Solution:** `adb reboot` is required to fully restore Android display

---

## File List

| File | Description |
|------|-------------|
| main.cpp | Basic device capability query |
| main1.cpp | Simple frame capture |
| main2.cpp | FPS measurement |
| main3.cpp | HTTP MJPEG streaming |
| main4.cpp | DRM LCD display (YUYV) |
| main5.cpp | Double-buffer + NEON YUYV |
| main6.cpp | MJPG decode + LCD |
| main7.cpp | H264 VPU decode + LCD |
| main8.cpp | ISI M2M experiment |
| main9.cpp | Multi-thread NEON |
| main10.cpp | G2D hardware CSC attempt |
| main11.cpp | Positioned video display |
| main12.cpp | Multi-threaded pipeline MJPG (29 FPS) |
| drm_info.cpp | DRM plane format query |
| discover.cpp | V4L2 device discovery |
| build.sh | Build script for all targets |

---

## Appendix: Double Buffering

Double buffering prevents screen tearing but does NOT increase FPS:

| Benefit | At Low FPS (<30) | At High FPS (>60) |
|---------|------------------|-------------------|
| Prevents tearing | Yes | Yes |
| Increases FPS | No | No |
| Smoother motion | No (still choppy) | Yes |

At 20 FPS, double buffering ensures complete frames are displayed without tearing artifacts, but the video still appears choppy due to the low frame rate.

---

*Report generated: 2024*
*Test platform: i.MX8 Android 14*

---

## USB 2.0 + libcamera Camera Performance Considerations

### Current Test Camera: AI2CAM
- **Interface**: USB 3.0 (SuperSpeed, ~5 Gbps)
- **Driver**: uvcvideo (generic UVC)
- **libcamera**: Not supported

### Expected Performance with USB 2.0 + libcamera Camera

| Factor | AI2CAM (USB 3.0 + UVC) | USB 2.0 + libcamera |
|--------|------------------------|---------------------|
| **USB Bandwidth** | ~5 Gbps | ~480 Mbps (10x slower) |
| **Max MJPG throughput** | ~30 fps @ 1088x1920 | May be limited to ~15-20 fps |
| **Raw YUYV** | Only 480x640 @ 30fps | Likely limited to lower resolution |
| **Driver** | uvcvideo (generic) | libcamera (platform-specific) |
| **V4L2 interface** | Standard | May differ (controls, formats) |
| **CPU decode** | Same (libjpeg) | Same (libjpeg) |

### USB Bandwidth Analysis

**USB 2.0 High-Speed**: ~480 Mbps = ~60 MB/s theoretical max

| Format | Resolution | Frame Size | @ 30fps | USB 2.0 Feasible? |
|--------|------------|------------|---------|-------------------|
| MJPG | 1088x1920 | 100-200 KB | 3-6 MB/s | Yes |
| MJPG | 544x960 | 25-50 KB | 0.75-1.5 MB/s | Yes |
| YUYV | 1088x1920 | 4.2 MB | 126 MB/s | **No** (exceeds USB 2.0) |
| YUYV | 640x480 | 614 KB | 18.4 MB/s | Yes |
| YUYV | 320x240 | 154 KB | 4.6 MB/s | Yes |

### Key Bottleneck Changes with USB 2.0

1. **Capture thread may become bottleneck** instead of decode thread
2. USB overhead and other devices may reduce effective bandwidth
3. libcamera driver may have different buffer management

### libcamera vs UVC Driver Differences

| Aspect | UVC (uvcvideo) | libcamera |
|--------|----------------|-----------|
| Kernel driver | Generic USB Video Class | Platform-specific ISP pipeline |
| V4L2 buffers | Standard | May use DMA-BUF / media-controller |
| Color processing | Camera-side | Can use ISP (Image Signal Processor) |
| Controls | UVC standard controls | Platform-specific controls |
| Format support | Camera-determined | ISP can convert formats |

### Recommendations for USB 2.0 Camera

1. **Use MJPG format** - compressed format fits USB 2.0 bandwidth
2. **Avoid raw YUYV** at high resolutions - exceeds bandwidth
3. **Test actual FPS** with `main2` before using pipeline programs
4. **main12 should work** but capture FPS may be lower
5. **Monitor capture_fps** vs decode_fps in main12 output

### Testing Commands for New Camera

```bash
# Discover camera device and capabilities
adb shell "LD_LIBRARY_PATH=/vendor/lib64 discover"

# Test capture FPS without decode/display overhead
adb shell "LD_LIBRARY_PATH=/vendor/lib64 main2 /dev/videoX WIDTHxHEIGHT MJPG"

# Full pipeline test
adb shell "pkill hwcomposer; pkill surfaceflinger; sleep 2; \
    LD_LIBRARY_PATH=/vendor/lib64 main12 /dev/videoX WIDTHxHEIGHT --lcd"
```

If capture FPS is lower than decode FPS, USB bandwidth is the bottleneck, not CPU.

---

## Latency Comparison: Direct DRM vs Android App

### Current Implementation (Option B - Direct DRM)

```
Camera → MJPG → libjpeg decode → DRM framebuffer → LCD
         └── Total latency: ~50-60ms (2-3 frames)
```

### Projected Latency with Android App (Option C)

```
Camera → MJPG → libjpeg decode → SurfaceView/ANativeWindow → SurfaceFlinger → HWComposer → LCD
                                 └── Additional latency ──────────────────┘
```

| Component | Added Latency |
|-----------|---------------|
| SurfaceFlinger composition | +16-33ms (1-2 vsync) |
| Buffer queue (triple buffering) | +16-33ms (1-2 frames) |
| HWComposer scheduling | +5-10ms |
| **Total additional** | **~40-80ms** |

### Summary

| Method | Total Latency | Frame Delay |
|--------|---------------|-------------|
| Direct DRM (Option B) | ~50-60ms | 2-3 frames |
| Android App (Option C) | ~100-140ms | 3-5 frames |

**Impact:**
- Video preview will feel ~2-3 frames more "laggy" with Android App
- For real-time applications (AR, gesture control), this may be noticeable
- For general camera preview, acceptable for most use cases

---

## main12: Multi-Threaded Pipeline MJPG (30 FPS Achievement)

### Overview

main12 implements a 3-thread pipelined architecture to achieve **29 FPS at 1088x1920** MJPG with LCD display - a significant improvement over main6's ~20 FPS single-threaded approach.

### Architecture

```
Thread 1 (Capture)     Thread 2 (Decode)      Thread 3 (Display)
┌─────────────┐       ┌─────────────┐        ┌─────────────┐
│ V4L2 MJPG   │──────▶│ libjpeg     │───────▶│ DRM/KMS     │
│ Capture     │ Queue │ RGB decode  │ Queue  │ Page flip   │
└─────────────┘       └─────────────┘        └─────────────┘
      │                     │                      │
      ▼                     ▼                      ▼
   Ring Buffer          Ring Buffer          Double Buffer
   (MJPG frames)       (XRGB frames)        (Framebuffer)
```

### Key Features

| Feature | Description |
|---------|-------------|
| Thread Count | 4 (main + 3 worker threads) |
| Queue Sizes | 4 MJPG frames, 2 XRGB frames |
| Synchronization | pthread mutex + condition variables |
| Decode | libjpeg (software) |
| Color Conversion | NEON SIMD RGB→XRGB |
| Display | DRM double-buffered page flip |

### Build Command

```bash
# From build.sh:
NDK=/home/hwang/Android/Sdk/ndk/25.2.9519653
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++
LIBDRM_INC=/home/hwang/android_14/android_build/external/libdrm
LIBDRM_DRM_INC=/home/hwang/android_14/android_build/external/libdrm/include/drm
LIBJPEG_INC=/home/hwang/android_14/android_build/prebuilts/vndk/v31/arm64/include/external/libjpeg-turbo
LIBS_DIR=/tmp

$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -I$LIBJPEG_INC -L$LIBS_DIR -static-libstdc++ \
    -o main12 main12.cpp -l:libdrm_android.so -l:libjpeg.so -pthread
```

Or use the build script:
```bash
./build.sh
```

### Deploy Commands

```bash
# Pull required libraries (one-time setup)
adb pull /vendor/lib64/libdrm_android.so /tmp/
adb pull /vendor/lib64/libjpeg.so /tmp/

# Push binary to device
adb push main12 /system/bin/
adb shell "chmod 755 /system/bin/main12"
```

### Run Commands

```bash
# Show help
adb shell "LD_LIBRARY_PATH=/vendor/lib64 main12 --help"

# Run without LCD (measure max capture/decode FPS)
adb shell "LD_LIBRARY_PATH=/vendor/lib64 main12 1088x1920"

# Run with LCD display (full pipeline)
adb shell "pkill hwcomposer; pkill surfaceflinger; sleep 2; \
    LD_LIBRARY_PATH=/vendor/lib64 main12 1088x1920 --lcd"

# Stop
adb shell "pkill main12"

# Restore Android display
adb shell "start vendor.hwcomposer-3; start surfaceflinger"
```

### Test Results

#### Test Conditions
- Camera: AI2CAM (USB UVC)
- Resolution: 1088x1920 MJPG
- LCD: 800x1280 @ 60Hz
- Duration: 90+ seconds continuous

#### Performance Metrics

| Metric | Value |
|--------|-------|
| Capture FPS | 29-30 |
| Decode FPS | 29 |
| Display FPS | 29 |
| Total Frames | 2625 (90 seconds) |
| Decode Errors | 0 |

#### CPU and Memory Usage

| Metric | Value | Notes |
|--------|-------|-------|
| CPU Usage | **133%** | ~33% per core (4 threads) |
| Memory RSS | **54 MB** | Actual RAM usage |
| Memory VSZ | ~11 GB | Virtual (includes DRM mmap) |
| Thread Count | 4 | main + capture + decode + display |

**Top output:**
```
  PID USER         PR  NI VIRT  RES  SHR S %CPU %MEM     TIME+ COMMAND
 2064 root         20   0  11G  54M  19M S  133   1.6   0:10.41 main12 1088x1920
```

#### How to Check CPU/Memory Usage

```bash
# Method 1: Using top (real-time monitoring)
adb shell "top | grep main12"

# Method 2: One-shot top measurement
adb shell "top -n 1 | grep main12"

# Method 3: Using ps for detailed info
adb shell "ps -o PID,NLWP,VSZ,RSS,NAME -p \$(pidof main12)"

# Method 4: Check /proc directly
adb shell "cat /proc/\$(pidof main12)/status | grep -E 'VmRSS|VmSize|Threads'"
```

**Key metrics explained:**
| Metric | Description |
|--------|-------------|
| %CPU | CPU usage (100% = 1 core, 400% = 4 cores) |
| RSS | Resident Set Size - actual RAM used |
| VSZ | Virtual memory size (includes mmap'd memory) |
| NLWP | Number of threads |

#### CPU/Memory Breakdown by Thread (Measured)

**Actual CPU Time Profiling (14.3 seconds, 385 frames):**

| Thread | Function | CPU Time | Percentage | Description |
|--------|----------|----------|------------|-------------|
| **Decode** | `decode_thread()` | **10884 ms** | **64.2%** | libjpeg MJPG decompress (CPU bottleneck) |
| Display | `display_thread()` | 5996 ms | 35.4% | NEON RGB→XRGB + DRM scaling + page flip |
| Capture | `capture_thread()` | 72 ms | 0.4% | V4L2 DQBUF/QBUF (mostly I/O wait) |
| **Total** | | **16952 ms** | 100% | |

**Profiling Output from main12:**
```
=== CPU Time Summary ===
Capture:      72 ms (  0.4%)
Decode:    10884 ms ( 64.2%) <-- CPU bottleneck (libjpeg)
Display:    5996 ms ( 35.4%)
Total:     16952 ms
```

| Thread | Function | CPU Usage | Memory Usage | Description |
|--------|----------|-----------|--------------|-------------|
| **Decode** | `decode_thread()` | **~64%** | ~6.3 MB/frame | libjpeg MJPG decompress (CPU bottleneck) |
| Display | `display_thread()` | ~35% | ~8.3 MB/frame | NEON RGB→XRGB + DRM page flip |
| Capture | `capture_thread()` | ~0.4% | ~200 KB/frame | V4L2 DQBUF/QBUF (mostly I/O wait) |
| Main | `main()` | ~1% | - | Signal handling, monitoring |

**Memory Allocation Breakdown:**

| Component | Size | Count | Total |
|-----------|------|-------|-------|
| MJPG queue buffers | 2 MB | 4 | ~8 MB |
| XRGB queue buffers | 8.3 MB | 2 | ~16.6 MB |
| RGB decode buffer | 6.3 MB | 1 | ~6.3 MB |
| DRM framebuffers | 4.1 MB | 2 | ~8.2 MB |
| Stack + overhead | - | - | ~15 MB |
| **Total** | | | **~54 MB** |

**Key Insight:** The decode thread (libjpeg) is the CPU bottleneck. To further optimize:
- Use libjpeg-turbo with SIMD (may already be enabled)
- Hardware JPEG decoder (not available on i.MX8MP)
- Lower resolution reduces decode time proportionally

### Comparison with Single-Threaded (main6)

| Program | Architecture | FPS (1088x1920) | CPU Usage | Memory (RSS) |
|---------|--------------|-----------------|-----------|--------------|
| main6 | Single-threaded | ~20 | ~85-90% | ~34 MB |
| main12 | 3-thread pipeline | **~29** | ~133% | ~54 MB |

**Improvement: 45% higher FPS (20 → 29 FPS)**

### Technical Notes

#### Android NDK Compatibility Fixes

The initial implementation used `std::atomic` which caused segmentation faults on Android due to static initialization issues. Fixed by using `volatile`:

```cpp
// Before (crashed):
static std::atomic<int> capture_fps(0);
static std::atomic<bool> running(true);

// After (works):
static volatile int capture_fps_val = 0;
static volatile int g_running = 1;
```

#### Stack Overflow Prevention

Thread stack size is limited. Large buffers must be heap-allocated:

```cpp
// Before (stack overflow):
uint8_t local_mjpg[MAX_MJPG_SIZE];  // 2MB on stack!

// After (works):
uint8_t *local_mjpg = (uint8_t *)malloc(mjpg_size);
// ... use buffer ...
free(local_mjpg);
```

#### Queue Synchronization

Uses pthread mutex and condition variables for thread-safe producer-consumer pattern:

```cpp
struct mjpg_queue {
    mjpg_frame frames[MJPG_QUEUE_SIZE];
    volatile int write_idx;
    volatile int read_idx;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
};
```

### Conclusion

main12 successfully achieves near-camera-rate performance (29 FPS) at full resolution (1088x1920) by:
1. Decoupling capture, decode, and display into separate threads
2. Using ring buffers to absorb timing variations
3. Overlapping CPU-intensive decode with I/O operations
4. Using NEON SIMD for RGB→XRGB conversion

This represents the optimal software-only solution for MJPG display on i.MX8MP without hardware JPEG decoder.

---

## USB 3.0 vs USB 2.0: FPS vs CPU/Memory Analysis

### Key Insight

**USB speed affects FPS, but NOT CPU/Memory usage per frame.**

| Metric | USB 2.0 (480 Mbps) | USB 3.0 (5 Gbps) | Reason |
|--------|-------------------|------------------|--------|
| **Max FPS** | Limited (~15-20 fps @ 1080p MJPG) | **30+ fps** | More bandwidth |
| **CPU usage** | ~133% | **~133%** | Same decode work per frame |
| **Memory usage** | ~54 MB | **~54 MB** | Same buffer sizes |

### Why CPU/Memory Stays the Same

1. **CPU bottleneck is libjpeg decode (64.2%)** - This doesn't change with USB speed. Each frame still requires the same CPU cycles to decode MJPG → RGB.

2. **Memory is for buffers** - Ring buffers, decode buffers, DRM framebuffers are the same size regardless of USB speed.

3. **USB transfer is NOT the bottleneck** - The capture thread only uses 0.4% CPU. USB 3.0 means frames arrive faster, but processing cost per frame is identical.

### Per-Frame Cost Analysis

| Operation | Time per Frame | CPU Cost | Changes with USB Speed? |
|-----------|---------------|----------|------------------------|
| USB transfer | ~1-5 ms | Minimal (DMA) | Yes (faster with USB 3.0) |
| libjpeg decode | ~35 ms | High | **No** |
| RGB→XRGB conversion | ~15 ms | Medium | **No** |
| DRM page flip | ~5 ms | Low | **No** |

### Summary

```
USB 3.0 gives you:  ✓ Higher FPS (more frames per second)
                    ✗ Same CPU% per frame (decode cost unchanged)
                    ✗ Same Memory (buffer sizes unchanged)
```

### To Reduce CPU/Memory Usage

| Method | CPU Reduction | Memory Reduction | Available on i.MX8MP? |
|--------|--------------|------------------|----------------------|
| Hardware JPEG decoder (VPU) | ~60% | No | **NO** (VPU only supports H.264/HEVC) |
| Hardware color conversion (G2D) | ~35% | No | Blocked (Android binder deps) |
| Lower resolution (544x960) | ~75% | ~50% | **Yes** |
| GPU/OpenGL ES decode | Variable | No | Requires Android app |

---

## Motion Latency Perception Analysis

### Observation

**Preview looks realistic when moving slowly, but shows visible delay when moving fast.**

This is expected behavior due to the ~100ms system latency.

### Why Slow Motion Looks Realistic

| Motion Speed | Object Movement/Frame | Human Perception |
|--------------|----------------------|------------------|
| **Slow** (hand wave) | ~5-10 pixels | Smooth - brain interpolates between frames |
| **Fast** (quick turn) | ~50-100 pixels | Laggy - brain notices position mismatch |

### Total System Latency (main12)

```
Camera capture:     ~33 ms (1 frame @ 30fps)
USB transfer:       ~5 ms
libjpeg decode:     ~35 ms
RGB→XRGB + scale:   ~15 ms
DRM page flip:      ~16 ms (vsync)
─────────────────────────────
Total:              ~100-120 ms (3-4 frames behind reality)
```

### Visual Explanation

```
Slow motion:  Reality ──●──●──●──●──●──
              Display  ──────●──●──●──●──●
              Gap: Small (unnoticeable)

Fast motion:  Reality ──●────●────●────●────●
              Display  ──────●────●────●────●
              Gap: Large (visible "lag")
```

### Latency Comparison with Other Systems

| System | Latency | Fast Motion Feel |
|--------|---------|------------------|
| Human eye (direct) | 0 ms | Perfect |
| Professional camera monitor | 20-40 ms | Very responsive |
| **main12 (current)** | **~100 ms** | Slight delay during fast motion |
| Android camera app | 150-200 ms | More delay |
| Video call (Zoom/Teams) | 200-500 ms | Obvious delay |

### Possible Latency Reduction Methods

| Method | Latency Saved | Trade-off | Feasible? |
|--------|---------------|-----------|-----------|
| Skip decode queue (drop frames) | ~33 ms | May cause stuttering | Yes |
| Hardware JPEG decode | ~35 ms | - | **No** (i.MX8MP VPU doesn't support JPEG) |
| Lower resolution (544x960) | ~20 ms | Reduced quality | Yes |
| Higher FPS (60 fps) | Halves per-frame delay | Camera limited to 30fps | No |
| Zero-copy buffer sharing | ~5-10 ms | Complex implementation | Maybe |

### Human Perception Threshold

| Latency | Perception |
|---------|------------|
| < 40 ms | Imperceptible (professional monitors) |
| 40-60 ms | Barely noticeable |
| 60-100 ms | Noticeable during fast motion |
| > 100 ms | Obviously delayed |

### Best Option for Low Latency on i.MX8MP

**Use 544x960 resolution** for near-unnoticeable latency:

```bash
adb shell "pkill hwcomposer; pkill surfaceflinger; sleep 2; \
    LD_LIBRARY_PATH=/vendor/lib64 main12 544x960 --lcd"
```

Expected improvement at 544x960:
- Decode time: 35ms → ~10ms
- Total latency: ~100ms → **~60-70ms** (near perception threshold)
- FPS: Still 30 fps

### Why Hardware Limits Sub-50ms Latency

| Component | Current | Needed for <50ms | Available? |
|-----------|---------|------------------|------------|
| JPEG decode | Software (35ms) | Hardware (<5ms) | **No** |
| Color convert | NEON (15ms) | G2D (<2ms) | Blocked by Android deps |
| Camera | 30 fps (33ms/frame) | 60+ fps | No |

### Summary

The ~100ms latency is:
- **Invisible** during slow motion (brain compensates)
- **Noticeable** during fast motion (large position difference reveals delay)

This is normal for software-decoded video pipelines. Professional low-latency systems use hardware decoders and dedicated video paths to achieve <50ms latency.

---

## G2D Hardware Accelerator Analysis

### G2D Status on i.MX8MP

#### Hardware Components

| Component | Status | Path/Info |
|-----------|--------|-----------|
| GPU device node | **Available** | `/dev/galcore` |
| galcore kernel module | **Loaded** | 544KB, 49 users |
| libGAL.so | **Available** | `/vendor/lib64/libGAL.so` |
| libg2d-viv.so | **Available** | `/vendor/lib64/libg2d-viv.so` |
| libg2d-opencl.so | **Available** | `/vendor/lib64/libg2d-opencl.so` |

#### How to Check G2D Availability

```bash
# Check G2D device node
adb shell "ls -la /dev/galcore"

# Check G2D libraries
adb shell "ls -la /vendor/lib64/*g2d*"

# Check loaded kernel module
adb shell "cat /proc/modules | grep galcore"

# Check G2D library dependencies
adb shell "readelf -d /vendor/lib64/libg2d-viv.so | grep NEEDED"

# Check if SurfaceFlinger uses GPU
adb shell "cat /proc/\$(pidof surfaceflinger)/maps | grep -E 'g2d|GAL'"
```

#### libg2d-viv.so Dependencies

```
libutils.so      - Android framework utilities
liblog.so        - Android logging
libGAL.so        - Vivante GPU driver
libEGL.so        - OpenGL ES
libcutils.so     - Android C utilities
libc++.so        - C++ runtime
```

#### Who Uses G2D

| Process | Uses G2D/GPU | Library |
|---------|--------------|---------|
| **SurfaceFlinger** | **Yes** | libGAL.so (GPU for composition) |
| HWComposer | Indirectly | Through SurfaceFlinger |
| main10 | **Failed** | Blocked by Android dependencies |

#### Why G2D Cannot Be Used from Native Binary

The G2D library requires Android framework dependencies:

1. **libGAL.so** - Vivante GPU driver requires Android context
2. **libEGL.so** - OpenGL ES needs Android window/surface
3. **libutils.so/libcutils.so** - Require Android binder service

When main10 tried to use G2D via dlopen:
```
Error: cannot locate symbol "..." referenced by "libbinder_ndk.so"
```

#### Solution for G2D Access

To use G2D for video color conversion:

| Method | Complexity | Can Use G2D? |
|--------|------------|--------------|
| Native binary (current) | Easy | **No** (blocked) |
| Android NDK app with ANativeWindow | Medium | **Yes** |
| Android Java app with SurfaceView | Medium | **Yes** |
| System app with gralloc access | Hard | **Yes** |

Building an Android app is required to properly access G2D hardware acceleration.

### G2D Implementation Analysis: What You Get vs What You Lose

#### If You Apply G2D: Development Effort

**Option 1: Build an Android App (Recommended for G2D)**

| Step | Work Required |
|------|---------------|
| 1 | Create Android Studio project |
| 2 | Implement Camera2 API for video capture |
| 3 | Use SurfaceTexture + OpenGL ES for GPU rendering |
| 4 | GPU does YUV→RGB conversion automatically |
| 5 | Render to SurfaceView or TextureView |

**Development Time:** 1-2 weeks for experienced Android developer

#### Performance Comparison: Current vs G2D Android App

| Metric | Current (main12) | With G2D (Android App) | Difference |
|--------|------------------|------------------------|------------|
| **JPEG Decode** | libjpeg CPU (35ms) | libjpeg CPU (35ms) | Same* |
| **Color Convert** | NEON CPU (15ms) | **G2D GPU (<2ms)** | **-13ms** |
| **Display Path** | DRM direct | SurfaceFlinger | **+40ms** |
| **Total Latency** | ~100ms | **~130ms** | **+30ms (worse)** |
| **CPU Usage** | 133% | **~70-80%** | **-50% (better)** |

*Note: G2D does NOT decode JPEG. Only color conversion is accelerated.

#### The Trade-off Problem

```
G2D saves:        ~13ms (color conversion offload to GPU)
Android adds:     ~40ms (SurfaceFlinger triple buffering)
────────────────────────────────────────────────────────
Net result:       +27ms latency (WORSE for real-time!)
```

#### What G2D Can and Cannot Do

| Task | G2D Can Help? | Current Solution |
|------|---------------|------------------|
| **JPEG decode** | **NO** | libjpeg (CPU) - bottleneck |
| **YUV→RGB conversion** | **YES** | NEON SIMD (CPU) |
| **Scaling** | **YES** | DRM hardware (already used) |
| **Rotation** | **YES** | Not needed |
| **Blending/Overlay** | **YES** | Not needed |

#### When G2D Makes Sense

G2D/Android App approach is beneficial when:

| Scenario | G2D Worth It? | Reason |
|----------|---------------|--------|
| Need other CPU tasks while video runs | **Yes** | Frees ~50% CPU |
| Building Android app anyway | **Yes** | Marginal extra effort |
| Need Android UI integration | **Yes** | Required anyway |
| Need lowest possible latency | **No** | Direct DRM is faster |
| Simple deployment (push binary) | **No** | APK more complex |

#### Recommendation Summary

| Goal | Best Approach |
|------|---------------|
| **Lowest latency** | **main12** (native binary + direct DRM) |
| **Lowest CPU usage** | Android app with G2D |
| **Android UI overlay** | Android app (required) |
| **Simplest deployment** | main12 (just adb push) |

#### Getting G2D Without SurfaceFlinger Latency

The only way to use G2D **without** SurfaceFlinger overhead:
1. Modify Android AOSP to create custom HAL with G2D + direct DRM
2. Requires deep Android framework knowledge
3. Very complex, not recommended for most use cases

#### Conclusion

**For camera preview with lowest latency on i.MX8MP, main12 is already the optimal solution.**

G2D would only make the latency **worse** due to SurfaceFlinger overhead, even though it reduces CPU usage. The current approach (libjpeg + NEON + direct DRM) provides the best latency possible without hardware JPEG decoder.

---

## Project Context and Constraints

### Project Overview

| Aspect | Details |
|--------|---------|
| **Platform** | i.MX8MP with Android 14 AOSP |
| **Development Environment** | Full AOSP source + BSP |
| **Camera** | AI2CAM (USB 2.0 UVC) |
| **Target Resolution** | High resolution @ 30fps |
| **Application** | Face recognition Android app |
| **App Developer** | Separate developer (not camera/platform work) |

### Critical Constraint: AI2CAM Does NOT Support Camera2 API

**AI2CAM camera does NOT support:**
- Android Camera2 API
- Android Camera API (deprecated)
- Standard Android camera framework

This is a **critical limitation** that affects the Android app developer's approach.

### Why AI2CAM Doesn't Support Camera2 API

| Reason | Explanation |
|--------|-------------|
| **USB UVC camera** | Generic USB camera, not Android CameraHAL integrated |
| **No Camera HAL** | Camera2 API requires vendor Camera HAL implementation |
| **No android.hardware.camera2** | System doesn't recognize AI2CAM as Android camera device |

### Verification Commands

```bash
# Check if camera is recognized by Camera2 API
adb shell "dumpsys media.camera"
# If AI2CAM not listed, it's not available to Camera2 API

# Check V4L2 devices (where AI2CAM appears)
adb shell "ls -la /dev/video*"
# AI2CAM appears here but NOT in Camera2

# Verify with app
adb shell "pm list features | grep camera"
# Shows camera features but AI2CAM won't be accessible via Camera2
```

### Options for Android App Developer

Since Camera2 API is not available, the app developer has these options:

#### Option 1: Direct V4L2 from Android NDK (Recommended)

| Aspect | Details |
|--------|---------|
| **Method** | Use V4L2 API via JNI/NDK in Android app |
| **Complexity** | Medium-High |
| **Performance** | Best possible |
| **Integration** | Can render to SurfaceTexture/SurfaceView |

**Implementation Steps:**
1. Create JNI wrapper for V4L2 capture code
2. Allocate shared memory (gralloc/AHardwareBuffer)
3. Capture MJPG frames via V4L2
4. Decode with libjpeg-turbo
5. Upload to OpenGL texture or ANativeWindow
6. Render to SurfaceView in Android app

**Sample Architecture:**
```
Android App (Java/Kotlin)
    │
    ├── SurfaceView (display)
    │
    └── JNI Native Library (C++)
            │
            ├── V4L2 capture (/dev/video1)
            ├── libjpeg-turbo decode
            └── ANativeWindow rendering
```

#### Option 2: UVC Library for Android

| Library | Description |
|---------|-------------|
| **libuvc** | Pure C library for USB Video Class |
| **UVCCamera (saki4510t)** | Android wrapper for libuvc |
| **AndroidUSBCamera** | Another UVC Android library |

```bash
# GitHub repositories:
# https://github.com/saki4510t/UVCCamera
# https://github.com/jiangdongguo/AndroidUSBCamera
```

**Pros:**
- Ready-made Android library
- Handles USB permissions
- SurfaceView integration included

**Cons:**
- May need customization for high resolution
- Performance may be lower than direct V4L2

#### Option 3: Use main12 as Background Service

| Aspect | Details |
|--------|---------|
| **Method** | Run main12 as native daemon, share frames via shared memory |
| **Complexity** | Hard |
| **Latency** | Best (direct DRM possible) |
| **Integration** | Complex IPC needed |

Not recommended due to complexity.

### Recommended Solution for Face Recognition App

Given the constraints:

| Requirement | Recommended Approach |
|-------------|---------------------|
| **Camera Access** | V4L2 via JNI (not Camera2) |
| **MJPG Decode** | libjpeg-turbo in native code |
| **Display** | SurfaceView + ANativeWindow |
| **Face Recognition** | Use decoded RGB frames from JNI |

**Architecture for Face Recognition App:**

```
┌─────────────────────────────────────────────────────────┐
│                    Android App (Java)                    │
├─────────────────────────────────────────────────────────┤
│  SurfaceView    │    FaceRecognition    │   UI Logic    │
│  (preview)      │    (ML model)         │               │
└────────┬────────┴──────────┬────────────┴───────────────┘
         │                   │
         │  JNI              │  Frame callback
         ▼                   ▼
┌─────────────────────────────────────────────────────────┐
│              Native Library (C++ JNI)                    │
├─────────────────────────────────────────────────────────┤
│  V4L2 Capture  │  libjpeg Decode  │  ANativeWindow      │
│  (/dev/video1) │  (MJPG→RGB)      │  (to SurfaceView)   │
└────────────────┴─────────────────┴──────────────────────┘
         │
         ▼
┌─────────────────────────┐
│   AI2CAM (USB UVC)      │
│   1088x1920 MJPG 30fps  │
└─────────────────────────┘
```

### Code Reference: V4L2 Capture Core

The app developer can reference main12.cpp for V4L2 capture implementation:

| Function | Location | Purpose |
|----------|----------|---------|
| `init_camera()` | main12.cpp | V4L2 device open, format setup, buffer allocation |
| `capture_thread()` | main12.cpp | Frame capture loop (DQBUF/QBUF) |
| `decode_frame()` | main12.cpp | libjpeg MJPG→RGB decode |

### Performance Expectations for Android App

| Metric | Direct DRM (main12) | Android App (V4L2+JNI) |
|--------|---------------------|------------------------|
| **FPS** | ~29 | ~25-28 (SurfaceFlinger overhead) |
| **Latency** | ~100ms | ~130-150ms |
| **CPU Usage** | 133% | ~120-140% |
| **Face Recognition** | Not included | Additional ~30-50% CPU |

### Key Files for App Developer Reference

| File | Purpose | Relevant Code |
|------|---------|---------------|
| `main12.cpp` | Multi-threaded V4L2 capture | Lines 1-400 |
| `main6.cpp` | Simple MJPG decode | libjpeg usage example |
| `discover.cpp` | Device enumeration | V4L2 capability query |

### Summary for App Developer

1. **Cannot use Camera2 API** - AI2CAM is UVC camera, not Android CameraHAL
2. **Must use V4L2 directly** - Via JNI in Android NDK
3. **Reference main12.cpp** - Working V4L2 + libjpeg implementation
4. **Consider UVCCamera library** - May simplify development
5. **Expect ~130-150ms latency** - SurfaceFlinger adds overhead vs direct DRM

### Quick Reference: Options Comparison

| Option | Description | Recommendation |
|--------|-------------|----------------|
| **Option 1: V4L2 + JNI** | Use V4L2 API via JNI in Android app | **Recommended** - Best performance |
| **Option 2: UVCCamera library** | Use existing Android UVC libraries (saki4510t/UVCCamera) | Easier but may need customization |
| **Option 3: main12 as daemon** | Run native binary as service | Too complex |

### Face Recognition App Architecture Diagram

```
Android App (Java) → JNI (C++) → V4L2 (/dev/video1) → AI2CAM
                  → libjpeg decode
                  → ANativeWindow → SurfaceView
                  → Frame callback → Face Recognition
```

### Expected Performance for Android App

| Metric | Direct DRM (main12) | Android App (V4L2+JNI) |
|--------|---------------------|------------------------|
| **FPS** | ~29 | ~25-28 (SurfaceFlinger overhead) |
| **Latency** | ~100ms | ~130-150ms |
| **CPU Usage** | 133% | ~120-140% |
| **Face Recognition** | Not included | Additional ~30-50% CPU |

---

## Future Work: Android Framework Overlay (Option C)

To draw video overlay on top of Android UI without stopping services:

### Android Display Architecture

```
App (Java/Kotlin or NDK C++)
        │ SurfaceControl / ANativeWindow
        ▼
SurfaceFlinger (Android Display Compositor)
        │
        ▼
HWComposer (HAL) - android.hardware.graphics.composer3
        │
        ▼
DRM/KMS Kernel - /dev/dri/card0
```

### Possible Methods

| Method | Language | Complexity | Can Overlay Android UI? |
|--------|----------|------------|------------------------|
| Android App with SurfaceView | Java/Kotlin | Medium | Yes |
| NDK ANativeWindow | C/C++ | Medium | Yes (with Surface from Java) |
| SurfaceControl API | C++ (NDK 29+) | Hard | Yes |
| System Overlay (TYPE_APPLICATION_OVERLAY) | Java | Easy | Yes (needs permission) |

### Notes
- Current approach (Option B) requires stopping Android display services
- Option C would allow camera preview while Android UI remains visible
- Requires Android Studio and APK development for proper implementation
