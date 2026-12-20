#!/usr/bin/env bash
# Статическая OpenCV с тем же компилятором, что у помощника. Только обработка пикселей и математика.
set -euo pipefail
cd "${1:?pose dependency directory}"
jobs=${2:?build jobs}
if compgen -G "cv/lib/libopencv_imgproc*.a" >/dev/null && compgen -G "cv/lib/libopencv_core*.a" >/dev/null; then exit 0; fi
if [[ ! -s opencv.tar.gz ]]; then
    curl -fsSL --retry 3 https://codeload.github.com/opencv/opencv/tar.gz/refs/tags/4.12.0 -o opencv.tar.gz.part
    mv opencv.tar.gz.part opencv.tar.gz
fi
echo '44c106d5bb47efec04e531fd93008b3fcd1d27138985c5baf4eafac0e1ec9e9d  opencv.tar.gz' | sha256sum -c -
if [[ ! -f opencv-4.12.0/CMakeLists.txt ]]; then tar xzf opencv.tar.gz; fi
cmake -S opencv-4.12.0 -B cv-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PWD/cv" \
    -DOPENCV_LIB_INSTALL_PATH=lib -DOPENCV_INCLUDE_INSTALL_PATH=include -DBUILD_LIST=core,imgproc \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_opencv_apps=OFF \
    -DWITH_IPP=OFF -DWITH_ITT=OFF -DWITH_OPENCL=OFF -DWITH_PROTOBUF=OFF -DWITH_LAPACK=OFF -DWITH_EIGEN=OFF \
    -DWITH_FFMPEG=OFF -DWITH_GSTREAMER=OFF -DWITH_GTK=OFF -DWITH_OPENEXR=OFF -DWITH_OPENJPEG=OFF -DWITH_WEBP=OFF \
    -DWITH_TIFF=OFF -DWITH_JPEG=OFF -DWITH_PNG=OFF -DCPU_DISPATCH= -DOPENCV_GENERATE_SETUPVARS=OFF
cmake --build cv-build --target install --parallel "$jobs"
