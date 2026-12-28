#pragma once

#include <cstddef>
#include <sys/types.h>

// Shared constants for LinuxCamPAM
namespace linuxcampam {
inline constexpr const char *SOCKET_PATH = "/run/linuxcampam/socket";
inline constexpr const char *CONFIG_PATH = "/etc/linuxcampam/config.ini";
inline constexpr const char *USERS_DIR = "/etc/linuxcampam/users";
inline constexpr const char *MODELS_DIR = "/usr/share/linuxcampam/models";
inline constexpr const char *DETECTOR_MODEL_FILE =
    "face_detection_yunet_2023mar.onnx";
inline constexpr const char *RECOGNIZER_MODEL_FILE =
    "face_recognition_sface_2021dec.onnx";
inline constexpr const char *IR_EMITTER_PATH =
    "/usr/local/bin/linux-enable-ir-emitter";

inline constexpr size_t MAX_USERNAME_LENGTH = 32;
inline constexpr size_t MAX_LABEL_LENGTH = 32;
inline constexpr size_t SFACE_EMBEDDING_DIM = 128;
inline constexpr int YUNET_FACE_SCORE_INDEX = 14;
inline constexpr int IR_EMITTER_VERSION_TIMEOUT_MS = 2000;
inline constexpr int IR_EMITTER_TRIGGER_TIMEOUT_MS = 5000;
inline constexpr int LOCK_COMMAND_TIMEOUT_MS = 10000;
// A failed lock command is run again while the user is away. The wait doubles
// from the first value up to the highest one. The tries include the first run.
inline constexpr int LOCK_RETRY_FIRST_DELAY_MS = 1000;
inline constexpr int LOCK_RETRY_MAX_DELAY_MS = 60000;
inline constexpr int LOCK_MAX_TRIES = 11;
inline constexpr int MIN_LOCKOUT_DURATION_SEC = 1;
inline constexpr float MIN_AUTH_THRESHOLD = 0.2f;
inline constexpr float MIN_DETECTION_THRESHOLD = 0.1f;
inline constexpr int MAX_CONFIG_BYTES = 1024 * 1024;
inline constexpr int MAX_PROFILE_BYTES = 1024 * 1024;
inline constexpr int IR_BURST_RETRY_ATTEMPTS = 2;
inline constexpr mode_t SECURE_FILE_MODE = 0600;
inline constexpr mode_t SECURE_DIR_MODE = 0700;
inline constexpr double RGB_CHANNELS = 3.0;
inline constexpr uid_t DEFAULT_MIN_UID = 1000;

inline constexpr int DEFAULT_AUTH_TIMEOUT_MS = 3000;
inline constexpr int MAX_AUTH_TIMEOUT_MS = 60000;
inline constexpr int AUTH_IPC_MARGIN_MS = 4000;
// Deadline for enrollment, training and the camera test.
inline constexpr int ENROLL_TIMEOUT_MS = 60000;

// Camera & Auth constants
inline constexpr int CAMERA_WARMUP_FRAMES = 10;
inline constexpr int CAMERA_WARMUP_DELAY_MS = 100;
// A read that fails after this time or later is a stall, not a dropped frame.
inline constexpr int CAMERA_READ_STALL_MS = 1000;
inline constexpr int CAMERA_AVERAGE_FRAMES = 5;
inline constexpr int MIN_AVERAGE_FRAMES = 1;
inline constexpr int MAX_AVERAGE_FRAMES = 15;
inline constexpr int IR_TRIGGER_DELAY_MS = 200;
inline constexpr int CAPTURE_RETRY_DELAY_S = 1;

// HDR Constants
inline constexpr int HDR_EXPOSURE_1 = 50;
inline constexpr int HDR_EXPOSURE_2 = 150;
inline constexpr int HDR_EXPOSURE_3 = 400;
inline constexpr int HDR_SETTLE_MS = 100;
inline constexpr int HDR_BIT_DEPTH = 255;
inline constexpr int CAMERA_RGB_WEIGHT = 40;
inline constexpr int DEFAULT_MIN_BRIGHTNESS = 40;
inline constexpr int CAPTURE_RETRY_ATTEMPTS = 3;
inline constexpr int CAMERA_DRAIN_GRAB_COUNT = 2;
inline constexpr int HDR_CANDIDATE_READS = 4;
inline constexpr int MIN_HDR_EXPOSURES = 2;
inline constexpr size_t MIN_BURST_CANDIDATES = 6;
inline constexpr size_t MAX_BURST_CANDIDATES = 32;

inline constexpr float MIRROR_THRESHOLD_DEFAULT = 0.6f;
inline constexpr int MIRROR_SIZE = 640;
inline constexpr int MIRROR_NMS = 5000;
}
