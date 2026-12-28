#pragma once

#include "constants.hpp"
#include "utils.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
class Configuration {
public:
  // Defaults
  // Defaults are maintained here for immediate reference and structural compatibility.
  static constexpr float DEFAULT_THRESHOLD = 0.363f;
  static constexpr float DEFAULT_DETECTION_THRESHOLD = 0.9f;
  static constexpr int DEFAULT_TIMEOUT_MS = linuxcampam::DEFAULT_AUTH_TIMEOUT_MS;
  static constexpr int DEFAULT_MAX_EMBEDDINGS = 5;
  static constexpr int DEFAULT_ENROLL_AVG_FRAMES = 5;
  static constexpr int DEFAULT_VERIFY_AVG_FRAMES = 3;
  static constexpr int DEFAULT_LOCKOUT_ATTEMPTS = 5;
  static constexpr int DEFAULT_LOCKOUT_DURATION_SEC = 300;
  static constexpr int DEFAULT_GPU_THROTTLE_MS = 20;
  static constexpr int DEFAULT_WAKE_CONFIDENCE_THRESHOLD = 50;
  static constexpr int DEFAULT_LOCK_CONFIDENCE_THRESHOLD = 5;
  static constexpr int DEFAULT_LOCK_TIMEOUT_SECONDS = 10;

  enum class AuthPolicy : std::uint8_t { STRICT_ALL, LENIENT_ANY, ADAPTIVE };
  enum class ProximitySensorMode : std::uint8_t { AUTO, ENABLED, DISABLED };

  struct CameraDefinition {
    std::string id{};
    std::string path{};
    std::string type{};
    int min_brightness = 0;
    bool mandatory = false;
    std::string enroll_hdr = "";
    std::optional<bool> enroll_averaging = std::nullopt;
    std::optional<int> enroll_average_frames = std::nullopt;
  };

  // Data Members
  float threshold = DEFAULT_THRESHOLD;
  float detection_threshold = DEFAULT_DETECTION_THRESHOLD;
  int timeout_ms = DEFAULT_TIMEOUT_MS;
  int max_embeddings = DEFAULT_MAX_EMBEDDINGS;

  AuthPolicy policy = AuthPolicy::ADAPTIVE;
  std::vector<CameraDefinition> camera_defs{};
  // True when the configuration names no camera and camera_defs is what a
  // search found. A camera that is absent is not in the list then.
  bool cameras_auto_detected = false;
  // Cameras that the search takes first when it finds several of a type. They
  // do not name the cameras: the search and its checks go on, and a preferred
  // camera that is absent or of the other type is not used.
  std::string preferred_camera_ir{};
  std::string preferred_camera_rgb{};
  // With this, no other camera stands in for a preferred camera that the
  // search did not find: the type is then without a camera.
  bool preferred_camera_strict = false;

  bool save_success = false;
  bool save_fail = false;
  std::filesystem::path log_dir = "/var/log/linuxcampam/";
  std::string log_level = "info";
  std::string log_file = "";
  std::vector<std::string> provider_priority{};
  int model_keep_alive_sec = 0;

  std::string enroll_hdr = "auto";
  bool enroll_averaging = true;
  int enroll_average_frames = DEFAULT_ENROLL_AVG_FRAMES;
  bool verify_averaging = false;
  int verify_average_frames = DEFAULT_VERIFY_AVG_FRAMES;

  ProximitySensorMode proximity_sensor = ProximitySensorMode::AUTO;
  std::string proximity_sensor_id = "ITE8353";
  bool proximity_enforce = false;

  bool wake_enabled = true;
  bool always_wake_on_presence_detected = true;
  int wake_confidence_threshold = DEFAULT_WAKE_CONFIDENCE_THRESHOLD;
  bool lock_enabled = false;
  int lock_confidence_threshold = DEFAULT_LOCK_CONFIDENCE_THRESHOLD;
  int lock_timeout_seconds = DEFAULT_LOCK_TIMEOUT_SECONDS;
  std::string lock_command = "loginctl lock-sessions";

  std::filesystem::path users_dir = linuxcampam::USERS_DIR;
  std::filesystem::path models_dir = linuxcampam::MODELS_DIR;
  std::filesystem::path ir_emitter_path = linuxcampam::IR_EMITTER_PATH;

  int lockout_attempts = DEFAULT_LOCKOUT_ATTEMPTS;
  int lockout_duration_sec = DEFAULT_LOCKOUT_DURATION_SEC;
  uid_t min_uid = linuxcampam::DEFAULT_MIN_UID;

  bool gpu_flush = true;
  int gpu_throttle_ms = DEFAULT_GPU_THROTTLE_MS;

  // Settings of the file that neither the daemon nor the PAM module reads, as
  // "Section.key": a misspelled name, or one that another setting replaces.
  std::vector<std::string> unused_settings{};

  // Methods
  [[nodiscard]] bool load(const std::filesystem::path &config_path,
                          const linuxcampam::ICameraBackend *backend = nullptr);
  [[nodiscard]] bool load(std::istream &input,
                          const linuxcampam::ICameraBackend *backend = nullptr);
  // Searches for cameras and replaces camera_defs with the result.
  void detectCameras(const linuxcampam::ICameraBackend *backend = nullptr);
  [[nodiscard]] std::string toString() const;

private:
  void
  parse_ini_into_self(std::istream &input,
                      const linuxcampam::ICameraBackend *backend = nullptr);
};
