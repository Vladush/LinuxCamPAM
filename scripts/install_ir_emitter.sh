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

# True if the directory and every directory above it belongs to root, and no
# other user can write to it.
root_only_tree() {
    local dir info owner group mode
    dir=$(readlink -f -- "$1") || return 1
    while :; do
        info=$(stat -c '%u %g %a' -- "$dir" 2>/dev/null) || return 1
        read -r owner group mode <<< "$info"
        [ "$owner" = 0 ] || return 1
        (( (8#$mode & 8#002) == 0 )) || return 1
        # The group may write only if it is the group of root.
        [ "$group" = 0 ] || (( (8#$mode & 8#020) == 0 )) || return 1
        [ "$dir" != / ] || return 0
        dir=${dir%/*}
        dir=${dir:-/}
    done
}

# All build state lives in a private, root-owned directory. Fixed /tmp paths
# would let another local user plant files or binaries that root then runs.
#
# The directory is not below /tmp or /var/tmp either. Cargo reads
# .cargo/config.toml from the build directory and from every directory above
# it, and such a file can name a program that cargo then runs. Any local user
# can create /tmp/.cargo/config.toml. So no directory above the build may be
# writable by another user.
WANTED_PARENT="${LINUXCAMPAM_BUILD_PARENT:-/root}"
# The resolved path is checked and then used. A link in the given path could be
# changed after the check, and a relative path would not be found again from
# inside the build.
BUILD_PARENT=$(readlink -f -- "$WANTED_PARENT") || BUILD_PARENT=""
if [ -z "$BUILD_PARENT" ] || ! root_only_tree "$BUILD_PARENT"; then
    echo "Error: $WANTED_PARENT is missing, or it or a directory above it can be written by another user." >&2
    echo "The build runs as root and must not read build settings that another user wrote." >&2
    echo "Set LINUXCAMPAM_BUILD_PARENT to a directory that only root can write to." >&2
    exit 1
fi
WORK_DIR=$(mktemp -d -p "$BUILD_PARENT" linuxcampam-ir-emitter.XXXXXX) || {
    echo "Error: cannot create a build directory in $BUILD_PARENT." >&2
    exit 1
}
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
