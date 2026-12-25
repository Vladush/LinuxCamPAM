#!/bin/bash
set -euo pipefail

if [ "$EUID" -ne 0 ]; then
    echo "Error: This script must be run with sudo or as root."
    exit 1
fi

# linux-enable-ir-emitter 6.1.2. The commit is pinned, not the tag: a tag can
# be moved, and what is fetched here is built and installed as root. A caller
# may pass another full commit SHA of the same repository.
DEFAULT_COMMIT="676a65bca12dc84af83679afd2470cf0a345c91f"
TARGET_COMMIT="${1:-$DEFAULT_COMMIT}"
UPSTREAM_URL="https://github.com/EmixamPP/linux-enable-ir-emitter.git"

if ! [[ "$TARGET_COMMIT" =~ ^[0-9a-f]{40}$ ]]; then
    echo "Error: the version must be a full commit SHA (40 lowercase hex digits)."
    echo "A tag or a branch name can be moved and is not accepted: $TARGET_COMMIT"
    exit 1
fi

# Fetches exactly one commit into a new directory and refuses anything else.
fetch_pinned_source() {
    local url="$1" commit="$2" dir="$3"
    local fetched
    git init --quiet "$dir"
    git -C "$dir" remote add origin "$url"
    git -C "$dir" fetch --quiet --depth 1 origin "$commit"
    git -C "$dir" checkout --quiet --detach FETCH_HEAD
    fetched=$(git -C "$dir" rev-parse HEAD)
    if [ "$fetched" != "$commit" ]; then
        echo "Error: fetched commit $fetched is not the pinned commit $commit" >&2
        return 1
    fi
}

# All build state lives in a private, root-owned directory. Fixed /tmp paths
# would let another local user plant files or binaries that root then runs.
WORK_DIR=$(mktemp -d)
chmod 0700 "$WORK_DIR"
trap 'rm -rf -- "$WORK_DIR"' EXIT

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y git pkg-config libssl-dev libclang-dev libv4l-dev \
    libopencv-dev meson ninja-build libgtk-3-dev libyaml-cpp-dev \
    libargparse-dev cargo

cd "$WORK_DIR"
fetch_pinned_source "$UPSTREAM_URL" "$TARGET_COMMIT" src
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
