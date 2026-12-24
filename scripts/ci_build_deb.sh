#!/usr/bin/env bash
set -euo pipefail

: "${DISTRO:?DISTRO must be set (e.g. ubuntu or debian)}"
JOBS="${MAKE_JOBS:-$(nproc)}"
export DEBIAN_FRONTEND=noninteractive

HOST_UID_GID="$(stat -c '%u:%g' /src)"
cleanup() {
    for path in /src/opencv_static /src/dist; do
        if [[ -e "$path" ]]; then
            chown -R "$HOST_UID_GID" "$path" || true
        fi
    done
    rm -rf /tmp/opencv_build /tmp/pkg-src
}
trap cleanup EXIT

apt-get update
build_deps=(
    build-essential cmake libpam0g-dev nlohmann-json3-dev v4l-utils
    libgtest-dev libgmock-dev libudev-dev libhidapi-dev pkg-config
    devscripts debhelper pandoc python3 unzip wget ca-certificates git
)
case "$(dpkg --print-architecture)" in
    amd64|i386) build_deps+=(nasm) ;;
esac
apt-get install -y --no-install-recommends "${build_deps[@]}"

git config --global --add safe.directory '*'

if [[ ! -f /src/opencv_static/lib/cmake/opencv4/OpenCVConfig.cmake ]]; then
    mkdir -p /tmp/opencv_build
    cd /tmp/opencv_build
    opencv_src_dir=""
    if [[ -d /opencv-source/opencv-4.12.0 ]]; then
        opencv_src_dir="/opencv-source/opencv-4.12.0"
    fi
    SKIP_DEPS=1 OPENCV_PORTABLE=1 MAKE_JOBS="$JOBS" \
        INSTALL_DIR=/src/opencv_static \
        OPENCV_SOURCE_DIR="$opencv_src_dir" \
        /src/scripts/build_opencv.sh
fi

test -s /src/models/face_detection_yunet_2023mar.onnx
test -s /src/models/face_recognition_sface_2021dec.onnx
mkdir -p /usr/share/linuxcampam/models
cp /src/models/*.onnx /usr/share/linuxcampam/models/

rm -rf /tmp/pkg-src
mkdir -p /tmp/pkg-src
tar -C /src \
    --exclude='./opencv_static' \
    --exclude='./dist' \
    --exclude='./build' \
    --exclude='./build_*' \
    --exclude='./debian/.debhelper' \
    --exclude='./debian/linuxcampam' \
    --exclude='./debian/files' \
    --exclude='./debian/*.substvars' \
    --exclude='./debian/*.log' \
    -cf - . | tar -C /tmp/pkg-src -xf -
ln -s /src/opencv_static /tmp/pkg-src/opencv_static

cd /tmp/pkg-src
rm -f /tmp/linuxcampam_*.deb /tmp/linuxcampam_*.ddeb
TEST_IN_DOCKER=1 DEB_BUILD_OPTIONS="parallel=$JOBS" dpkg-buildpackage -b -uc -us

shopt -s nullglob
debs=(/tmp/linuxcampam_[0-9]*_*.deb)
shopt -u nullglob
if [[ "${#debs[@]}" -ne 1 ]]; then
    echo "ERROR: Expected exactly 1 package, found ${#debs[@]}: ${debs[*]}" >&2
    exit 1
fi
deb="${debs[0]}"

deps="$(dpkg-deb -f "$deb" Depends)"
echo "Package Depends: $deps"
if grep -Eq '(^|, )[[:space:]]*(libjpeg|libpng|libtiff|libwebp|libatlas|libgfortran|libv4l-0)' <<< "$deps"; then
    echo "ERROR: Non-portable runtime dependency detected in $deb: $deps" >&2
    exit 1
fi

pkg_ver="$(dpkg-deb -f "$deb" Version)"
pkg_arch="$(dpkg-deb -f "$deb" Architecture)"
mkdir -p /src/dist
out_deb="/src/dist/linuxcampam_${pkg_ver}_${DISTRO}_${pkg_arch}.deb"
cp "$deb" "$out_deb"
echo "Built portable package: $out_deb"

if [[ "${VALIDATE_CPACK:-0}" == "1" ]]; then
    obj_dir="$(find /tmp/pkg-src -maxdepth 1 -type d -name 'obj-*' -exec test -f '{}/CPackConfig.cmake' \; -print | head -n 1)"
    if [[ -z "$obj_dir" ]]; then
        echo "ERROR: Unable to locate debhelper build directory containing CPackConfig.cmake" >&2
        exit 1
    fi
    /src/tests/test_debian_lifecycle.sh --metadata "$obj_dir"
    mkdir -p /src/dist/cpack
    cp "$obj_dir"/linuxcampam-*.deb /src/dist/cpack/
fi
