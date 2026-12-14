#!/bin/bash
set -euo pipefail

if [ "$EUID" -ne 0 ]; then
    echo "Error: This script must be run with sudo or as root."
    exit 1
fi

# Pin the upstream release tag; callers may supply an exact commit SHA.
DEFAULT_VERSION="6.1.2"
TARGET_VERSION="${1:-$DEFAULT_VERSION}"
UPSTREAM_URL="https://github.com/EmixamPP/linux-enable-ir-emitter.git"

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y git pkg-config libssl-dev libclang-dev libv4l-dev \
    libopencv-dev meson ninja-build libgtk-3-dev libyaml-cpp-dev \
    libargparse-dev cargo

WORKDIR="$(mktemp -d /tmp/linuxcampam-ir.XXXXXX)"
chmod 0700 "$WORKDIR"
cleanup() {
    rm -rf "$WORKDIR"
}
trap cleanup EXIT

cd "$WORKDIR"
git clone --depth 1 --branch "$TARGET_VERSION" "$UPSTREAM_URL" src
cd src

if [ -f Cargo.toml ]; then
    echo "=== Building Rust-based linux-enable-ir-emitter ==="
    cargo build --release
    install -m 0755 target/release/linux-enable-ir-emitter \
        /usr/local/bin/linux-enable-ir-emitter
else
    echo "=== Building Meson-based linux-enable-ir-emitter ==="
    meson setup build --prefix=/usr/local
    ninja -C build
    ninja -C build install
fi

IRE_VERSION=$(linux-enable-ir-emitter -V 2>/dev/null || true)
if [ -n "$IRE_VERSION" ]; then
    echo "=== Installation Complete ($IRE_VERSION) ==="
else
    echo "=== Installation Complete ==="
fi
