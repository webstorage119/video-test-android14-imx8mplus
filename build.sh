#!/bin/bash

# Android NDK toolchain
NDK=/home/hwang/Android/Sdk/ndk/25.2.9519653
TOOLCHAIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64
CC=$TOOLCHAIN/bin/aarch64-linux-android33-clang++

# libdrm paths
LIBDRM_INC=/home/hwang/android_14/android_build/external/libdrm
LIBDRM_DRM_INC=/home/hwang/android_14/android_build/external/libdrm/include/drm
LIBJPEG_INC=/home/hwang/android_14/android_build/prebuilts/vndk/v31/arm64/include/external/libjpeg-turbo

# Libraries pulled from device (run: adb pull /vendor/lib64/libdrm_android.so /tmp/)
LIBS_DIR=/tmp

# Build all targets
echo "Building main..."
$CC -o main main.cpp

echo "Building main1..."
$CC -o main1 main1.cpp

echo "Building main2..."
$CC -o main2 main2.cpp

echo "Building main3..."
$CC -o main3 main3.cpp

echo "Building main4 (DRM LCD)..."
$CC -O3 -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main4 main4.cpp -l:libdrm_android.so

echo "Building main5 (DRM + NEON YUYV)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main5 main5.cpp -l:libdrm_android.so

echo "Building main6 (MJPG 30fps)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -I$LIBJPEG_INC -L$LIBS_DIR -static-libstdc++ \
    -o main6 main6.cpp -l:libdrm_android.so -l:libjpeg.so

echo "Building main7 (H.264 + VPU decode)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main7 main7.cpp -l:libdrm_android.so

echo "Building drm_info..."
$CC -O2 -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o drm_info drm_info.cpp -l:libdrm_android.so

echo "Building main8 (ISI M2M experiment)..."
$CC -O3 -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main8 main8.cpp -l:libdrm_android.so

echo "Building main9 (multi-thread NEON)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main9 main9.cpp -l:libdrm_android.so

echo "Building main10 (G2D hardware CSC with dlopen)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -L$LIBS_DIR -static-libstdc++ \
    -o main10 main10.cpp -l:libdrm_android.so -ldl

echo "Building main11 (positioned video display)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -I$LIBJPEG_INC -L$LIBS_DIR -static-libstdc++ \
    -o main11 main11.cpp -l:libdrm_android.so -l:libjpeg.so

echo "Building main12 (multi-threaded pipeline MJPG)..."
$CC -O3 -march=armv8-a+simd -I$LIBDRM_INC -I$LIBDRM_DRM_INC -I$LIBJPEG_INC -L$LIBS_DIR -static-libstdc++ \
    -o main12 main12.cpp -l:libdrm_android.so -l:libjpeg.so -pthread

echo "Building discover (V4L2 device discovery)..."
$CC -O2 -static-libstdc++ -o discover discover.cpp

echo ""
echo "Done! Binaries:"
ls -la main main1 main2 main3 main4 main5 main6 main7 main8 main9 main10 main11 main12 drm_info discover

echo ""
echo "Before building, pull libraries from device:"
echo "  adb pull /vendor/lib64/libdrm_android.so /tmp/"
echo "  adb pull /vendor/lib64/libjpeg.so /tmp/"
