#!/usr/bin/env bash
set -euo pipefail

if [[ -z "${CROSS_ARCH:-}" && "$(dpkg --print-architecture)" == "i386" && "$(uname -m)" != i*86 ]]; then
    if command -v linux32 >/dev/null 2>&1; then
        exec linux32 "$0" "$@"
    fi
fi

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

if [[ -n "${CROSS_ARCH:-}" ]]; then
    if [[ ! "$CROSS_ARCH" =~ ^[a-z0-9]+$ ]]; then
        echo "ERROR: Invalid CROSS_ARCH: $CROSS_ARCH" >&2
        exit 1
    fi
    dpkg --add-architecture "$CROSS_ARCH"
    apt-get update
    build_deps=(
        build-essential
        "crossbuild-essential-${CROSS_ARCH}"
        cmake debhelper dpkg-dev pandoc python3 unzip wget ca-certificates git
        nlohmann-json3-dev v4l-utils
        "pkgconf:${CROSS_ARCH}"
        "libc6:${CROSS_ARCH}"
        "libstdc++6:${CROSS_ARCH}"
        "libgcc-s1:${CROSS_ARCH}"
        "libatomic1:${CROSS_ARCH}"
        "libpam0g-dev:${CROSS_ARCH}"
        "libpam-modules:${CROSS_ARCH}"
        "libhidapi-dev:${CROSS_ARCH}"
        "libudev-dev:${CROSS_ARCH}"
        "libgtest-dev:${CROSS_ARCH}"
        "libgmock-dev:${CROSS_ARCH}"
    )
    case "$CROSS_ARCH" in
        amd64|i386) build_deps+=(nasm) ;;
    esac
else
    apt-get update
    build_deps=(
        build-essential cmake libpam0g-dev nlohmann-json3-dev v4l-utils
        libgtest-dev libgmock-dev libudev-dev libhidapi-dev pkg-config
        dpkg-dev debhelper pandoc python3 unzip wget ca-certificates git
    )
    case "$(dpkg --print-architecture)" in
        amd64|i386) build_deps+=(nasm) ;;
    esac
fi
apt-get install -y --no-install-recommends "${build_deps[@]}"

git config --global --add safe.directory '*'

if [[ ! -f /src/opencv_static/lib/cmake/opencv4/OpenCVConfig.cmake ]]; then
    mkdir -p /tmp/opencv_build
    cd /tmp/opencv_build
    opencv_src_dir=""
    if [[ -d /opencv-source/opencv-4.12.0 ]]; then
        opencv_src_dir="/opencv-source/opencv-4.12.0"
    fi
    opencv_cmake_args=()
    if [[ -n "${CROSS_ARCH:-}" ]]; then
        host_gnu_type="$(dpkg-architecture -a"$CROSS_ARCH" -qDEB_HOST_GNU_TYPE)"
        host_gnu_cpu="$(dpkg-architecture -a"$CROSS_ARCH" -qDEB_HOST_GNU_CPU)"
        opencv_cmake_args=(
            -D CMAKE_SYSTEM_NAME=Linux
            -D "CMAKE_SYSTEM_PROCESSOR=${host_gnu_cpu}"
            -D "CMAKE_C_COMPILER=${host_gnu_type}-gcc"
            -D "CMAKE_CXX_COMPILER=${host_gnu_type}-g++"
        )
    fi
    SKIP_DEPS=1 OPENCV_PORTABLE=1 MAKE_JOBS="$JOBS" \
        INSTALL_DIR=/src/opencv_static \
        OPENCV_SOURCE_DIR="$opencv_src_dir" \
        /src/scripts/build_opencv.sh "${opencv_cmake_args[@]}"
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
dpkg_args=(-b -uc -us)
if [[ -n "${CROSS_ARCH:-}" ]]; then
    dpkg_args+=(-a "$CROSS_ARCH")
fi
TEST_IN_DOCKER=1 DEB_BUILD_OPTIONS="parallel=$JOBS noddebs" \
    dpkg-buildpackage "${dpkg_args[@]}"

if [[ -n "${CROSS_ARCH:-}" ]]; then
    # debhelper skips dh_auto_test when cross-building; run the full suite
    # explicitly (target binaries execute via host binfmt_misc QEMU).
    obj_dir="$(find /tmp/pkg-src -maxdepth 1 -type d -name 'obj-*' -exec test -f '{}/CTestTestfile.cmake' \; -print | head -n 1)"
    if [[ -z "$obj_dir" ]]; then
        echo "ERROR: Unable to locate debhelper build directory containing CTestTestfile.cmake" >&2
        exit 1
    fi
    TEST_IN_DOCKER=1 ctest --test-dir "$obj_dir" --output-on-failure -j"$JOBS"
fi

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
