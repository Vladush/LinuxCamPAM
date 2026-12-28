#!/bin/bash
set -e

OPENCV_VER="${OPENCV_VER:-4.12.0}"
OPENCV_DEFAULT_SHA256="fa3faf7581f1fa943c9e670cf57dd6ba1c5b4178f363a188a2c8bff1eb28b7e4"
# Install to a local directory for static linking
# This ensures we don't pollute /usr/local and makes packaging predictable
INSTALL_DIR="${INSTALL_DIR:-$(pwd)/opencv_static}"
CORES="${MAKE_JOBS:-$(nproc)}"

verify_opencv_sha256() {
    local archive="$1"
    local expected="${OPENCV_SHA256:-}"
    if [[ -z "$expected" ]]; then
        if [[ "$OPENCV_VER" == "4.12.0" ]]; then
            expected="$OPENCV_DEFAULT_SHA256"
        else
            echo "ERROR: set OPENCV_SHA256 for OpenCV $OPENCV_VER" >&2
            return 1
        fi
    fi
    printf '%s  %s\n' "$expected" "$archive" | sha256sum -c --status
}

download_opencv_archive() {
    local url="$1"
    local dest="$2"
    local max_attempts="${OPENCV_DOWNLOAD_RETRIES:-5}"
    local delay="${OPENCV_DOWNLOAD_BACKOFF_SEC:-5}"
    local max_backoff="${OPENCV_DOWNLOAD_MAX_BACKOFF_SEC:-120}"
    local tmp_file="${dest}.part"
    if ! [[ "$max_attempts" =~ ^[1-9][0-9]*$ ]]; then
        echo "ERROR: OPENCV_DOWNLOAD_RETRIES must be a positive integer" >&2
        return 1
    fi
    local err_log
    err_log="$(mktemp)"

    for ((attempt = 1; attempt <= max_attempts; attempt++)); do
        local status=0
        set +e
        wget --https-only --timeout=30 --tries=1 --server-response --progress=dot:giga \
            -O "$tmp_file" "$url" 2>"$err_log"
        status=$?
        set -e
        cat "$err_log" >&2

        if [[ "$status" -eq 0 ]]; then
            mv -f "$tmp_file" "$dest"
            rm -f "$err_log"
            return 0
        fi

        if [[ "$status" -ne 4 ]] && ! grep -Eq 'ERROR (429|5[0-9]{2}):|HTTP/[0-9.]+ (429|5[0-9]{2})([^0-9]|$)' "$err_log"; then
            rm -f "$tmp_file" "$err_log"
            return "$status"
        fi

        if [[ "$attempt" -eq "$max_attempts" ]]; then
            rm -f "$tmp_file" "$err_log"
            return "$status"
        fi

        local retry_after
        retry_after="$(awk '{line = tolower($0); sub(/\r$/, "", line)}
            line ~ /^[[:space:]]*retry-after:[[:space:]]*[0-9]+[[:space:]]*$/ {
                sub(/^[^:]*:/, "", line); gsub(/[^0-9]/, "", line); val = line
            } END {print val}' "$err_log")"
        local sleep_sec="$delay"
        if [[ -n "$retry_after" ]] && (( 10#$retry_after > 0 && 10#$retry_after > sleep_sec )); then
            sleep_sec=$((10#$retry_after))
        fi
        if [[ "$sleep_sec" -gt "$max_backoff" ]]; then
            sleep_sec="$max_backoff"
        fi

        echo "Download failed (attempt $attempt/$max_attempts, exit $status); retrying in ${sleep_sec}s..." >&2
        rm -f "$tmp_file"
        sleep "$sleep_sec"
        delay=$((delay * 2))
        if [[ "$delay" -gt "$max_backoff" ]]; then
            delay="$max_backoff"
        fi
    done
}

ensure_opencv_archive() {
    local dest="$1"
    mkdir -p "$(dirname "$dest")"
    if [ -f "$dest" ] && verify_opencv_sha256 "$dest"; then
        echo "OpenCV $OPENCV_VER archive verified: $dest"
        return 0
    fi
    rm -f "$dest"
    download_opencv_archive "https://github.com/opencv/opencv/archive/refs/tags/$OPENCV_VER.zip" "$dest"
    if ! verify_opencv_sha256 "$dest"; then
        echo "ERROR: SHA-256 verification failed for OpenCV $OPENCV_VER archive: $dest" >&2
        rm -f "$dest"
        return 1
    fi
    echo "OpenCV $OPENCV_VER archive verified: $dest"
}

if [[ -n "${OPENCV_DOWNLOAD_ARCHIVE:-}" ]]; then
    ensure_opencv_archive "$OPENCV_DOWNLOAD_ARCHIVE"
    exit 0
fi
# Packagers can supply an already verified, extracted OpenCV source tree.
if [[ -n "${OPENCV_SOURCE_DIR:-}" ]]; then
    OPENCV_SOURCE_DIR="$(cd "$OPENCV_SOURCE_DIR" && pwd)"
    test -f "$OPENCV_SOURCE_DIR/CMakeLists.txt"
fi

# Keep the established Debian/Ubuntu defaults. Arch's OpenBLAS linkage needs
# a separate configuration; callers may override these flags with CMake args.
OPENCV_PLATFORM_FLAGS=(-D WITH_OPENMP=OFF -D WITH_LAPACK=ON)
if [ -f /etc/arch-release ]; then
    OPENCV_PLATFORM_FLAGS=(-D WITH_OPENMP=ON -D WITH_LAPACK=OFF)
fi

OPENCV_PORTABLE_FLAGS=()
if [[ "${OPENCV_PORTABLE:-0}" == "1" ]]; then
    OPENCV_PLATFORM_FLAGS=(-D WITH_OPENMP=OFF -D WITH_LAPACK=OFF)
    # Bundle codecs statically and avoid libv4l so binaries only need stable core libs.
    OPENCV_PORTABLE_FLAGS=(
        -D BUILD_JPEG=ON
        -D BUILD_PNG=ON
        -D BUILD_ZLIB=ON
        -D WITH_LIBV4L=OFF
        -D WITH_TIFF=OFF
        -D WITH_WEBP=OFF
        -D WITH_OPENJPEG=OFF
        -D WITH_AVIF=OFF
        -D WITH_JASPER=OFF
        -D WITH_GDCM=OFF
        -D WITH_1394=OFF
        -D WITH_GPHOTO2=OFF
        -D WITH_VA=OFF
        -D WITH_IPP=OFF
        -D WITH_ITT=OFF
        -D WITH_TBB=OFF
        -D "BUILD_LIST=core,videoio,imgproc,dnn,objdetect,photo"
    )
fi

# Hardening for the static libraries, which are linked into the root daemon.
# dpkg-buildpackage flags never reach this build. Flags of the caller (makepkg)
# are kept, and so is its FORTIFY level. FORTIFY needs optimisation; -O2 is for
# the configure checks, and the -O3 of the Release build comes later and wins.
OPENCV_HARDENING_FLAGS="-fstack-protector-strong"
if [[ "${CFLAGS:-} ${CXXFLAGS:-}" != *_FORTIFY_SOURCE* ]]; then
    OPENCV_HARDENING_FLAGS+=" -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2"
fi

echo "=== Building OpenCV $OPENCV_VER (Static) from Source ==="
echo "Target: $INSTALL_DIR"

# Install Deps (Minimal for Headless Service)
if [[ -z "${SKIP_DEPS:-}" ]]; then
    echo "Installing Dependencies..."
    SUDO=""
    if [ "$EUID" -ne 0 ] && command -v sudo >/dev/null; then
        SUDO="sudo"
    fi

    if [ -f /etc/arch-release ]; then
        echo "Arch users: run a full system upgrade (pacman -Syu) before installing dependencies."
        $SUDO pacman -S --needed base-devel cmake git pkgconf \
            libjpeg-turbo libpng libtiff \
            v4l-utils python unzip wget
    elif command -v apt-get >/dev/null 2>&1; then
        $SUDO apt-get update
        if [[ "${OPENCV_PORTABLE:-0}" == "1" ]]; then
            apt_pkgs=(build-essential cmake git pkg-config unzip wget)
            case "$(uname -m)" in
                x86_64|i?86) apt_pkgs+=(nasm) ;;
            esac
            $SUDO apt-get install -y "${apt_pkgs[@]}"
        else
            # Note: libgtk-3-dev removed as we are building headless
            # libatlas-base-dev for linear algebra optimizations
            $SUDO apt-get install -y build-essential cmake git pkg-config \
                libjpeg-dev libpng-dev libtiff-dev \
                libavcodec-dev libavformat-dev libswscale-dev libv4l-dev \
                libxvidcore-dev libx264-dev \
                libatlas-base-dev gfortran python3-dev unzip wget
        fi
    else
        echo "Unsupported package manager. Please install dependencies manually."
        exit 1
    fi
fi

# Workspace
mkdir -p opencv_build
cd opencv_build

# Download
if [[ -n "${OPENCV_SOURCE_DIR:-}" ]]; then
    SOURCE_DIR="$OPENCV_SOURCE_DIR"
else
    SOURCE_DIR="$(pwd)/opencv-$OPENCV_VER"
    if [ ! -d "$SOURCE_DIR" ]; then
        echo "Downloading OpenCV..."
        ensure_opencv_archive "$(pwd)/opencv.zip"
        unzip -q opencv.zip
    fi
fi

# Build
mkdir -p build
cd build

echo "Configuring CMake..."
# Key flags for Static Headless Build:
# - BUILD_SHARED_LIBS=OFF: Static libraries (.a)
# - BUILD_opencv_highgui=OFF: No GUI window support needed
# - WITH_GTK=OFF: No GTK dependency
# - WITH_V4L=ON: Camera support is essential
# - WITH_FFMPEG=OFF: Capture directly through V4L2 without FFmpeg
cmake -D CMAKE_BUILD_TYPE=Release \
    -D CMAKE_INSTALL_PREFIX="$INSTALL_DIR" \
    -D CMAKE_INSTALL_LIBDIR=lib \
    -D OPENCV_DOWNLOAD_PATH="$(pwd)/.cache" \
    -D BUILD_SHARED_LIBS=OFF \
    -D CMAKE_C_FLAGS="${CFLAGS:-} $OPENCV_HARDENING_FLAGS" \
    -D CMAKE_CXX_FLAGS="${CXXFLAGS:-} $OPENCV_HARDENING_FLAGS" \
    -D OPENCV_GENERATE_PKGCONFIG=ON \
    -D WITH_FFMPEG=OFF \
    -D WITH_V4L=ON \
    -D WITH_GTK=OFF \
    -D WITH_QT=OFF \
    -D WITH_GSTREAMER=OFF \
    -D WITH_ADE=OFF \
    -D WITH_EIGEN=OFF \
    -D WITH_OPENEXR=OFF \
    -D BUILD_EXAMPLES=OFF \
    "${OPENCV_PLATFORM_FLAGS[@]}" \
    "${OPENCV_PORTABLE_FLAGS[@]}" \
    -D BUILD_TESTS=OFF \
    -D BUILD_PERF_TESTS=OFF \
    -D BUILD_JAVA=OFF \
    -D BUILD_PYTHON3=OFF \
    -D BUILD_opencv_python3=OFF \
    -D BUILD_opencv_apps=OFF \
    -D BUILD_opencv_gapi=OFF \
    -D BUILD_opencv_highgui=OFF \
    -D BUILD_opencv_stitching=OFF \
    -D BUILD_opencv_ts=OFF \
    -D BUILD_opencv_python_bindings_generator=OFF \
    -D BUILD_opencv_ml=OFF \
    -D BUILD_opencv_video=OFF \
    -D OPENCV_DNN_OPENCL=ON \
    "$@" \
    "$SOURCE_DIR"

echo "Compiling with $CORES cores..."
make -j"$CORES"

echo "Installing to $INSTALL_DIR..."
make install

echo "OpenCV $OPENCV_VER Static Build Complete."
echo "Artifacts are in: $INSTALL_DIR"
