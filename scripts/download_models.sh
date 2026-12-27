#!/bin/bash
set -euo pipefail

MODEL_DIR="${MODEL_DIR:-$(dirname "$0")/../models}"
mkdir -p "$MODEL_DIR"

MODELS_REV="47534e27c9851bb1128ccc0102f1145e27f23f98"
YUNET_URL="https://media.githubusercontent.com/media/opencv/opencv_zoo/${MODELS_REV}/models/face_detection_yunet/face_detection_yunet_2023mar.onnx"
YUNET_SHA256="8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"
SFACE_URL="https://media.githubusercontent.com/media/opencv/opencv_zoo/${MODELS_REV}/models/face_recognition_sface/face_recognition_sface_2021dec.onnx"
SFACE_SHA256="0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79"

verify_sha256() {
    local file=$1 expected=$2
    printf '%s  %s\n' "$expected" "$file" | sha256sum -c --status
}

ensure_verified_model() {
    local url=$1 dest=$2 sha=$3
    if [ -f "$dest" ] && verify_sha256 "$dest" "$sha"; then
        echo "$(basename "$dest") verified"
        return 0
    fi
    local tmp
    tmp="$(mktemp "${dest}.tmp.XXXXXX")"
    trap 'rm -f "$tmp"' RETURN
    echo "Downloading $(basename "$dest")..."
    # Inside "if", a failure does not end the script at once, so the RETURN
    # trap still removes the partial file. --no-verbose keeps the reason.
    if ! wget --no-verbose --https-only --timeout=30 --tries=3 -O "$tmp" "$url"; then
        echo "ERROR: download failed for $(basename "$dest")" >&2
        return 1
    fi
    if ! verify_sha256 "$tmp" "$sha"; then
        echo "ERROR: SHA-256 mismatch for $(basename "$dest")" >&2
        return 1
    fi
    chmod 0644 "$tmp"
    mv -f "$tmp" "$dest"
    echo "$(basename "$dest") verified and installed"
}

ensure_verified_model "$YUNET_URL" "$MODEL_DIR/face_detection_yunet_2023mar.onnx" "$YUNET_SHA256"
ensure_verified_model "$SFACE_URL" "$MODEL_DIR/face_recognition_sface_2021dec.onnx" "$SFACE_SHA256"

echo "Models verified in $MODEL_DIR"
