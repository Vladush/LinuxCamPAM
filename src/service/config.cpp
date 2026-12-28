#include "config.hpp"
#include "constants.hpp"
#include "logger.hpp"
#include "utils.hpp"
#include "../common/config_parser.hpp"
#include "../common/device_validator.hpp"
#include "../pam/pam_config.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace fs = std::filesystem;

namespace {

constexpr int kMaxBrightness = 255;
constexpr int kMaxConfidence = 100;

[[nodiscard]] bool isAbsoluteSafePath(std::string_view path) {
  return !path.empty() && path.front() == '/' &&
         path.find("..") == std::string_view::npos &&
         path.find('\0') == std::string_view::npos;
}

[[nodiscard]] bool isSafeCameraId(std::string_view id) {
  constexpr size_t kMaxIdLength = 32;
  if (id.empty() || id.size() > kMaxIdLength) return false;
  return std::all_of(id.begin(), id.end(), [](char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '-';
  });
}

[[nodiscard]] std::string normalizeCameraType(std::string_view value) {
  std::string type(value);
  std::transform(type.begin(), type.end(), type.begin(), [](char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  });
  if (type != "ir" && type != "rgb" && type != "generic") {
    throw std::invalid_argument("Invalid camera type: " + std::string(value));
  }
  return type;
}

[[nodiscard]] bool isSafeLogLevel(std::string_view level) {
  return level == "debug" || level == "info" || level == "warn" ||
         level == "warning" || level == "error";
}

[[nodiscard]] bool isSafeSensorId(std::string_view id) {
  constexpr size_t kMaxIdLength = 32;
  if (id.empty() || id.size() > kMaxIdLength) return false;
  return std::all_of(id.begin(), id.end(), [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0;
  });
}

// The settings of the file as "Section.key". A lookup takes the name off the
// list of unused ones, so the code that reads the settings is itself the list
// of the known names.
struct IniSettings {
  std::map<std::string, std::string, config_parser::NameLess> values;
  std::set<std::string, config_parser::NameLess> unused;

  [[nodiscard]] bool count(const std::string &name) {
    unused.erase(name);
    return values.find(name) != values.end();
  }

  [[nodiscard]] const std::string &at(const std::string &name) const {
    return values.at(name);
  }

  // True when the file has at least one setting in this section.
  [[nodiscard]] bool has_section(const std::string &section) const {
    std::string prefix = config_parser::to_lower(section);
    prefix += '.';
    const auto first = values.lower_bound(prefix);
    return first != values.end() &&
           config_parser::to_lower(first->first).rfind(prefix, 0) == 0;
  }
};

// Helper to parse INI stream
IniSettings parse_ini_stream(std::istream &input) {
  IniSettings result;
  std::string line, current_section;
  config_parser::IniData data;
  size_t line_number = 0;
  while (std::getline(input, line)) {
    ++line_number;
    try {
      config_parser::parse_ini_line(line, current_section, data);
    } catch (const std::invalid_argument &error) {
      throw std::invalid_argument("Line " + std::to_string(line_number) + ": " + error.what());
    }
  }
  if (input.bad() || (input.fail() && !input.eof()))
    throw std::invalid_argument("Could not read configuration stream");
  for (const auto& [section, keys] : data) {
    for (const auto& [k, v] : keys) {
      std::string full_key = section;
      if (!full_key.empty()) full_key += '.';
      full_key += k;
      result.unused.insert(full_key);
      result.values[full_key] = v;
    }
  }
  return result;
}

inline std::optional<int> parse_int(std::string_view str, int min_val = std::numeric_limits<int>::min(), int max_val = std::numeric_limits<int>::max()) {
  return config_parser::parse_int_strict(str, min_val, max_val);
}

inline std::optional<float> parse_float(std::string_view str, float min_val = -std::numeric_limits<float>::infinity(), float max_val = std::numeric_limits<float>::infinity()) {
  return config_parser::parse_float_strict(str, min_val, max_val);
}

inline std::optional<bool> parse_bool(std::string_view str) {
  return config_parser::parse_bool_strict(str);
}

std::string normalize_hdr_mode(std::string_view key, std::string_view val) {
  if (val == "on" || val == "auto" || val == "off") {
    return std::string(val);
  }
  if (auto b = config_parser::parse_bool_strict(val)) {
    return *b ? "on" : "off";
  }
  throw std::invalid_argument("Invalid value for " + std::string(key) + ": " +
                              std::string(val) + " (expected: on, auto, off)");
}

void reject_deferred_ambient_setting(std::string_view key, std::string_view val,
                                     bool is_deprecated) {
  auto b = config_parser::parse_bool_strict(val);
  if (!b) {
    throw std::invalid_argument("Invalid boolean for " + std::string(key) +
                                ": " + std::string(val));
  }
  if (*b) {
    throw std::invalid_argument(
        std::string(key) +
        " is deferred and not supported in this release; must be false or omitted");
  }
  if (is_deprecated) {
    log_warn("[Config] " + std::string(key) +
             " is deprecated; use Capture.ir_ambient_subtraction");
  }
}

} // namespace

bool Configuration::load(const fs::path &config_path,
                         const linuxcampam::ICameraBackend *backend) {
  std::error_code error;
  const auto status = fs::status(config_path, error);
  if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status))) {
    // Missing config file is acceptable: load default configuration
    std::stringstream ss;
    return load(ss, backend);
  }
  if (error || !fs::is_regular_file(status)) {
    log_error("Configuration is not a readable regular file: " + config_path.string());
    return false;
  }
  linuxcampam::FileDescriptor fd(
      open(config_path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd.isValid()) {
    log_error("Failed to open configuration file: " + config_path.string());
    return false;
  }
  // Check the file that is open, not the path: the path can name another file
  // a moment later.
  struct stat st {};
  if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    log_error("Configuration is not a regular file: " + config_path.string());
    return false;
  }
  // Root's group may write the file; any other group may not.
  const bool foreign_group_can_write =
      (st.st_mode & S_IWGRP) != 0 && st.st_gid != 0;
  if (geteuid() == 0 && (st.st_uid != 0 || (st.st_mode & S_IWOTH) != 0 ||
                         foreign_group_can_write)) {
    log_error("Configuration ownership is unsafe: " + config_path.string());
    return false;
  }
  // A longer file was cut off before and parsed as if it were complete.
  if (st.st_size > static_cast<off_t>(linuxcampam::MAX_CONFIG_BYTES)) {
    log_error("Configuration file is too large: " + config_path.string());
    return false;
  }
  std::string contents;
  contents.resize(linuxcampam::MAX_CONFIG_BYTES);
  size_t total = 0;
  while (total < contents.size()) {
    const ssize_t n =
        read(fd.get(), contents.data() + total, contents.size() - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      log_error("Failed to read configuration file: " + config_path.string());
      return false;
    }
    if (n == 0) break;
    total += static_cast<size_t>(n);
  }
  contents.resize(total);
  std::istringstream input(contents);
  return load(input, backend);
}

bool Configuration::load(std::istream &input,
                         const linuxcampam::ICameraBackend *backend) {
  Configuration temp;
  try {
    temp.parse_ini_into_self(input, backend);
    *this = std::move(temp);
    return true;
  } catch (const std::ios_base::failure &e) {
    log_error("Configuration read error: " + std::string(e.what()));
    return false;
  } catch (const std::invalid_argument &e) {
    log_error("Configuration error: " + std::string(e.what()));
    return false;
  } catch (const std::filesystem::filesystem_error &e) {
    log_error("Configuration filesystem error: " + std::string(e.what()));
    return false;
  }
}

void Configuration::parse_ini_into_self(
    std::istream &input, const linuxcampam::ICameraBackend *backend) {
  auto ini = parse_ini_stream(input);
  auto get = [&](const std::string &key, const std::string &def = "") {
    return ini.count(key) ? ini.at(key) : def;
  };

  auto get_int = [&](const std::string &key, const std::string &def, int min_val = std::numeric_limits<int>::min(), int max_val = std::numeric_limits<int>::max()) {
    std::string str = get(key, def);
    if (auto val = parse_int(str, min_val, max_val)) return *val;
    throw std::invalid_argument("Invalid integer or out of bounds for " + key + ": " + str);
  };
  auto get_float = [&](const std::string &key, const std::string &def, float min_val = -std::numeric_limits<float>::infinity(), float max_val = std::numeric_limits<float>::infinity()) {
    std::string str = get(key, def);
    if (auto val = parse_float(str, min_val, max_val)) return *val;
    throw std::invalid_argument("Invalid float or out of bounds for " + key + ": " + str);
  };
  auto get_bool = [&](const std::string &key, const std::string &def) {
    std::string str = get(key, def);
    if (auto val = parse_bool(str)) return *val;
    throw std::invalid_argument("Invalid boolean for " + key + ": " + str);
  };


  // Logic ported from AuthEngine::init
  // General & Auth (Support both for backward compatibility, prefer [Auth])
  // General.threshold (Legacy) vs Auth.threshold
  threshold = get_float(
      "Auth.threshold",
      get("General.threshold", std::to_string(DEFAULT_THRESHOLD)),
      linuxcampam::MIN_AUTH_THRESHOLD, 1.0f);

  detection_threshold = get_float(
      "Auth.detection_threshold",
      get("General.detection_threshold",
          std::to_string(DEFAULT_DETECTION_THRESHOLD)),
      linuxcampam::MIN_DETECTION_THRESHOLD, 1.0f);

  timeout_ms = get_int("Auth.timeout_ms",
                       get("General.timeout_ms", std::to_string(DEFAULT_TIMEOUT_MS)),
                       1, linuxcampam::MAX_AUTH_TIMEOUT_MS);

  log_level = get("General.log_level", "info");
  if (!isSafeLogLevel(log_level)) {
    throw std::invalid_argument("Invalid log level: " + log_level);
  }
  log_file = get("General.log_file", "");
  if (!log_file.empty() && !isAbsoluteSafePath(log_file)) {
    throw std::invalid_argument("log_file must be an absolute path");
  }

  // Auth Policy
  std::string method = get("Auth.policy");
  if (method.empty()) {
    // Fallback to General
    method = get("General.auth_method");
    if (method.empty() && ini.count("General.policy"))
      method = get("General.policy");
  }

  if (method.empty() || method == "adaptive")
    policy = AuthPolicy::ADAPTIVE;
  else if (method == "strict_all" || method == "2fa" || method == "strict")
    policy = AuthPolicy::STRICT_ALL;
  else if (method == "lenient_any" || method == "1fa" || method == "lenient")
    policy = AuthPolicy::LENIENT_ANY;
  else
    throw std::invalid_argument("Invalid auth policy: " + method);


  // Paths must be absolute and free of traversal.
  if (ini.count("Paths.users_dir")) {
    const std::string value = get("Paths.users_dir");
    if (!isAbsoluteSafePath(value)) {
      throw std::invalid_argument("Paths.users_dir must be absolute");
    }
    users_dir = value;
  }
  if (ini.count("Paths.models_dir")) {
    const std::string value = get("Paths.models_dir");
    if (!isAbsoluteSafePath(value)) {
      throw std::invalid_argument("Paths.models_dir must be absolute");
    }
    models_dir = value;
  }
  if (ini.count("Paths.ir_emitter_path")) {
    const std::string value = get("Paths.ir_emitter_path");
    if (!isAbsoluteSafePath(value)) {
      throw std::invalid_argument("Paths.ir_emitter_path must be absolute");
    }
    // The camera refuses any other path before it starts the emitter. Report
    // it here once, not as a log line at every capture.
    if (!linuxcampam::hasSafeExecutablePathSyntax(value)) {
      throw std::invalid_argument(
          "Paths.ir_emitter_path may contain only letters, digits and / . _ -");
    }
    ir_emitter_path = value;
  }

  // Limits
  // Can be in Auth or General
  max_embeddings = get_int(
      "Auth.max_embeddings",
      get("General.max_embeddings", std::to_string(DEFAULT_MAX_EMBEDDINGS)), 0);

  // Capture Settings (Global)
  if (ini.count("Capture.enroll_hdr")) {
    enroll_hdr = normalize_hdr_mode("Capture.enroll_hdr", get("Capture.enroll_hdr"));
  }
  if (ini.count("Capture.enroll_averaging"))
    enroll_averaging = get_bool("Capture.enroll_averaging", "false");
  enroll_average_frames = get_int("Capture.enroll_average_frames",
                                  std::to_string(DEFAULT_ENROLL_AVG_FRAMES),
                                  linuxcampam::MIN_AVERAGE_FRAMES,
                                  linuxcampam::MAX_AVERAGE_FRAMES);

  if (ini.count("Capture.verify_averaging"))
    verify_averaging = get_bool("Capture.verify_averaging", "false");
  verify_average_frames = get_int("Capture.verify_average_frames",
                                  std::to_string(DEFAULT_VERIFY_AVG_FRAMES),
                                  linuxcampam::MIN_AVERAGE_FRAMES,
                                  linuxcampam::MAX_AVERAGE_FRAMES);

  // Ambient subtraction is deferred in this release; requests to enable it are rejected.
  const std::array<std::pair<const char *, bool>, 3> ambient_aliases = {{
      {"Capture.ir_ambient_subtraction", false},
      {"Hardware.ir_ambient_subtraction", true},
      {"Cameras.ir_ambient_subtraction", true}
  }};

  for (const auto &[key, is_deprecated] : ambient_aliases) {
    if (ini.count(key)) {
      reject_deferred_ambient_setting(key, get(key), is_deprecated);
    }
  }

  // Cameras
  std::string cam_names = get("Cameras.names", "");
  if (!cam_names.empty()) {
    for (const auto &id : config_parser::split_trimmed(cam_names)) {
      if (!isSafeCameraId(id)) {
        throw std::invalid_argument("Invalid camera id: " + id);
      }
      if (!ini.has_section("Camera." + id)) {
        std::string msg = "Camera ";
        msg += id;
        msg += " is in [Cameras] names but has no settings in a section [Camera.";
        msg += id;
        msg += ']';
        throw std::invalid_argument(msg);
      }
      CameraDefinition def;
      def.id = id;
      std::string path_str = get("Camera." + id + ".path", "/dev/video0");
      if (!linuxcampam::isValidCameraPath(path_str)) {
        std::string msg = "Invalid camera device path for Camera.";
        msg += id;
        msg += ": ";
        msg += path_str;
        throw std::invalid_argument(msg);
      }
      def.path = path_str;
      def.type = normalizeCameraType(get("Camera." + id + ".type", "generic"));
      def.min_brightness = get_int("Camera." + id + ".min_brightness", "0", 0, kMaxBrightness);
      def.mandatory = get_bool("Camera." + id + ".mandatory",
                               def.type == "ir" ? "true" : "false");
      if (policy == AuthPolicy::ADAPTIVE && def.type == "ir" && !def.mandatory) {
        throw std::invalid_argument("Adaptive policy requires IR camera " + id);
      }
      if (ini.count("Camera." + id + ".enroll_hdr")) {
        const std::string key = "Camera." + id + ".enroll_hdr";
        def.enroll_hdr = normalize_hdr_mode(key, get(key));
      }
      if (ini.count("Camera." + id + ".enroll_averaging")) {
        std::string raw = get("Camera." + id + ".enroll_averaging");
        if (auto b = config_parser::parse_bool_strict(raw)) {
          def.enroll_averaging = b;
        } else {
          std::string msg = "Invalid boolean for Camera.";
          msg += id;
          msg += ".enroll_averaging: ";
          msg += raw;
          throw std::invalid_argument(msg);
        }
      }
      if (ini.count("Camera." + id + ".enroll_average_frames")) {
        def.enroll_average_frames = get_int(
            "Camera." + id + ".enroll_average_frames",
            std::to_string(linuxcampam::CAMERA_AVERAGE_FRAMES),
            linuxcampam::MIN_AVERAGE_FRAMES, linuxcampam::MAX_AVERAGE_FRAMES);
      }
      if (ini.count("Camera." + id + ".ambient_subtraction")) {
        const std::string key = "Camera." + id + ".ambient_subtraction";
        reject_deferred_ambient_setting(key, get(key), false);
      }

      camera_defs.push_back(def);
    }
  } else {
    // Auto detection logic
    std::string path_ir = get("Hardware.camera_path_ir", "");
    std::string path_rgb = get("Hardware.camera_path_rgb", "");
    if (!path_ir.empty() || !path_rgb.empty()) {
      if (!path_ir.empty()) {
        if (!linuxcampam::isValidCameraPath(path_ir)) {
          throw std::invalid_argument("Invalid camera device path for Hardware.camera_path_ir: " + path_ir);
        }
        camera_defs.push_back({"ir", path_ir, "ir", 0, true});
      }
      if (!path_rgb.empty()) {
        if (!linuxcampam::isValidCameraPath(path_rgb)) {
          throw std::invalid_argument("Invalid camera device path for Hardware.camera_path_rgb: " + path_rgb);
        }
        int mb = get_int("Hardware.min_brightness",
                         std::to_string(linuxcampam::DEFAULT_MIN_BRIGHTNESS), 0, kMaxBrightness);
        camera_defs.push_back({"rgb", path_rgb, "rgb", mb, false});
      }
    } else {
      // Full auto detect
      cameras_auto_detected = true;
      // Read only here: with cameras named above they have no effect, and the
      // warning for a setting that is not used says so.
      preferred_camera_ir = get("Hardware.preferred_camera_ir", "");
      if (!preferred_camera_ir.empty() &&
          !linuxcampam::isValidCameraPath(preferred_camera_ir)) {
        throw std::invalid_argument("Invalid camera device path for Hardware.preferred_camera_ir: " + preferred_camera_ir);
      }
      preferred_camera_rgb = get("Hardware.preferred_camera_rgb", "");
      if (!preferred_camera_rgb.empty() &&
          !linuxcampam::isValidCameraPath(preferred_camera_rgb)) {
        throw std::invalid_argument("Invalid camera device path for Hardware.preferred_camera_rgb: " + preferred_camera_rgb);
      }
      preferred_camera_strict =
          get_bool("Hardware.preferred_camera_strict", "false");
      // The option protects only a type that has a preferred camera.
      if (preferred_camera_strict && preferred_camera_ir.empty()) {
        log_warn("preferred_camera_strict is on without preferred_camera_ir: "
                 "any IR camera is accepted.");
      }
      detectCameras(backend);
    }
  }

  // Hardware/Provider
  provider_priority.clear();
  std::string priority_str = get("Hardware.provider_priority", "");
  log_debug("Raw provider_priority: '" + priority_str + "'");

  provider_priority = config_parser::split_trimmed(priority_str);
  if (provider_priority.empty()) {
    log_debug("Using defaults for provider_priority");
    provider_priority = {"OpenCL", "CPU"};
  }

  for (const auto &p : provider_priority) {
    log_debug("Provider: " + p);
  }

  std::string prox_str = get("Hardware.proximity_sensor", "auto");
  if (prox_str == "true" || prox_str == "on" || prox_str == "enabled") {
    proximity_sensor = ProximitySensorMode::ENABLED;
  } else if (prox_str == "false" || prox_str == "off" || prox_str == "disabled") {
    proximity_sensor = ProximitySensorMode::DISABLED;
  } else if (prox_str == "auto") {
    proximity_sensor = ProximitySensorMode::AUTO;
  } else {
    throw std::invalid_argument("Invalid proximity_sensor mode: " + prox_str);
  }
  proximity_sensor_id = get("Hardware.proximity_sensor_id", "ITE8353");
  if (!isSafeSensorId(proximity_sensor_id)) {
    throw std::invalid_argument("Invalid proximity_sensor_id");
  }
  proximity_enforce = get_bool("Hardware.proximity_enforce", "false");

  // Proximity Wake/Lock
  wake_enabled = get_bool("Proximity.wake_enabled", "true");
  always_wake_on_presence_detected = get_bool("Proximity.always_wake_on_presence_detected", "true");
  wake_confidence_threshold = get_int("Proximity.wake_confidence_threshold", "50", 0, kMaxConfidence);
  lock_enabled = get_bool("Proximity.lock_enabled", "false");
  lock_confidence_threshold = get_int("Proximity.lock_confidence_threshold", "5", 0, kMaxConfidence);
  lock_timeout_seconds = get_int("Proximity.lock_timeout_seconds", "10", 0);
  lock_command = get("Proximity.lock_command", "loginctl lock-sessions");
  // Found here, a malformed command stops the start with a clear reason. Found
  // at lock time, the screen would stay open.
  if (!lock_command.empty() && !linuxcampam::splitCommandLine(lock_command)) {
    throw std::invalid_argument(
        "Invalid lock_command: not a well-formed command line (check the quotes)");
  }

  // Other settings
  if (ini.count("Storage.save_success_images")) save_success = get_bool("Storage.save_success_images", "false");
  if (ini.count("Storage.save_fail_images")) save_fail = get_bool("Storage.save_fail_images", "false");
  model_keep_alive_sec = get_int("Performance.model_keep_alive_sec", "0", 0);
  if (ini.count("Security.lockout_attempts") || ini.count("General.lockout_attempts")) {
    std::string val_str = get("Security.lockout_attempts", get("General.lockout_attempts"));
    auto val = parse_int(val_str);
    if (!val || *val < 1) {
      throw std::invalid_argument("Invalid integer for lockout_attempts: " + val_str);
    }
    lockout_attempts = *val;
  }

  if (ini.count("Security.lockout_duration_sec") || ini.count("General.lockout_duration_sec")) {
    std::string val_str = get("Security.lockout_duration_sec", get("General.lockout_duration_sec"));
    auto val = parse_int(val_str);
    if (!val || *val < linuxcampam::MIN_LOCKOUT_DURATION_SEC) {
      throw std::invalid_argument("Invalid integer for lockout_duration_sec: " + val_str);
    }
    lockout_duration_sec = *val;
  }

  // Minimal UID (shared with PAM module)
  // Int is used for parsing, then cast to uid_t
  if (ini.count("Security.min_uid") || ini.count("General.min_uid")) {
    const std::string uid_str =
        get("Security.min_uid", get("General.min_uid"));
    const auto val = config_parser::parse_uint32_strict(
        uid_str, 0,
        static_cast<uint32_t>(std::numeric_limits<uid_t>::max() - 1));
    if (!val) {
      throw std::invalid_argument("Invalid integer for min_uid: " + uid_str);
    }
    min_uid = static_cast<uid_t>(*val);
  }

  gpu_flush = get_bool("Performance.gpu_flush", "true");
  gpu_throttle_ms = get_int("Performance.gpu_throttle_ms", "20", 0);

  // The PAM module reads other settings of the same file. What is left has no
  // effect. The caller reports it: not here, because every verification worker
  // loads the file again.
  for (const auto &name : pam_setting_names()) {
    ini.unused.erase(name);
  }
  unused_settings.assign(ini.unused.begin(), ini.unused.end());
}

void Configuration::detectCameras(const linuxcampam::ICameraBackend *backend) {
  camera_defs.clear();

  std::vector<std::pair<std::string, std::string>> detected;
  if (backend) {
    detected = linuxcampam::enumerateCameras(*backend);
  } else {
    detected = linuxcampam::enumerateCameras();
  }
  if (detected.empty()) {
    log_warn("No cameras detected.");
    return;
  }

  // The device of a preferred camera, if the search found it with the type
  // that it is preferred for. A name from udev is a link to the device. So a
  // preference can only choose among cameras that the search would accept.
  const auto preferred = [&detected, strict = preferred_camera_strict](
                             const std::string &wish,
                             bool colour) -> std::string {
    if (wish.empty()) {
      return {};
    }
    std::string device;
    if (const auto resolved = linuxcampam::resolveCameraPath(wish)) {
      device = resolved->canonical_path;
    }
    const bool found = std::any_of(
        detected.begin(), detected.end(), [&](const auto &camera) {
          const bool right_type =
              colour ? camera.second != "ir" : camera.second == "ir";
          return right_type && camera.first == device;
        });
    if (!found) {
      std::string msg = "The preferred camera ";
      msg += wish;
      msg += colour ? " was not found as a colour camera."
                    : " was not found as an IR camera.";
      msg += strict ? " No other camera of this type is used "
                      "(preferred_camera_strict)."
                    : " The search picks one.";
      log_warn(msg);
      return {};
    }
    return device;
  };

  std::string ir_p = preferred(preferred_camera_ir, false);
  std::string rgb_p = preferred(preferred_camera_rgb, true);
  // With preferred_camera_strict nothing stands in for a preferred camera that
  // was not found. The type then has no camera, as if none were connected, and
  // the checks for a missing camera apply.
  const bool search_ir =
      !(preferred_camera_strict && !preferred_camera_ir.empty());
  const bool search_rgb =
      !(preferred_camera_strict && !preferred_camera_rgb.empty());
  for (const auto &[device_path, type] : detected) {
    if (type == "ir" && search_ir && ir_p.empty())
      ir_p = device_path;
    else if ((type == "rgb" || type == "generic") && search_rgb &&
             rgb_p.empty())
      rgb_p = device_path;
  }
  if (!ir_p.empty() && !rgb_p.empty()) {
    camera_defs.push_back({"ir", ir_p, "ir", 0, true});
    camera_defs.push_back(
        {"rgb", rgb_p, "rgb", linuxcampam::CAMERA_RGB_WEIGHT, false});
  } else if (!rgb_p.empty()) {
    camera_defs.push_back({"rgb", rgb_p, "rgb", 0, true});
  } else if (!ir_p.empty()) {
    camera_defs.push_back({"ir", ir_p, "ir", 0, true});
  }
  // Otherwise the strict option left a type without its preferred camera, and
  // no other camera is taken in its place: the list stays empty.
}

std::string Configuration::toString() const {
  std::stringstream ss;
  ss << "=== Active Configuration ===\n\n";

  ss << "[General]\n";
  ss << "  Log Level: " << log_level << "\n";
  if (!log_file.empty()) {
    ss << "  Log File: " << log_file << "\n";
  }
  ss << "  Threshold: " << threshold << "\n";
  ss << "  Detection Threshold: " << detection_threshold << "\n";
  ss << "  Timeout: " << timeout_ms << " ms\n";
  std::string prox_mode_str = "auto";
  if (proximity_sensor == ProximitySensorMode::ENABLED) prox_mode_str = "enabled";
  if (proximity_sensor == ProximitySensorMode::DISABLED) prox_mode_str = "disabled";
  ss << "  Proximity Sensor: " << prox_mode_str << "\n";
  ss << "  Proximity Sensor ID: " << proximity_sensor_id << "\n";
  ss << "  Proximity Enforce: " << (proximity_enforce ? "true" : "false") << "\n";
  ss << "  Wake Enabled: " << (wake_enabled ? "true" : "false") << " (Always on return: " << (always_wake_on_presence_detected ? "true" : "false") << ", Threshold: " << wake_confidence_threshold << "%)\n";
  ss << "  Lock Enabled: " << (lock_enabled ? "true" : "false") << " (Threshold: " << lock_confidence_threshold << "%, Timeout: " << lock_timeout_seconds << "s)\n";
  ss << "  Lock Command: " << lock_command << "\n";
  ss << "  Auth Policy: ";
  switch (policy) {
  case AuthPolicy::ADAPTIVE:
    ss << "Adaptive (IR Strict, RGB Conditional)\n";
    break;
  case AuthPolicy::STRICT_ALL:
    ss << "Strict (All Cameras Must Match)\n";
    break;
  case AuthPolicy::LENIENT_ANY:
    ss << "Lenient (Any Camera Match)\n";
    break;
  default:
    ss << "Unknown (" << static_cast<int>(policy) << ")\n";
    break;
  }
  ss << "  Max Embeddings: " << max_embeddings << "\n\n";

  ss << "[Security]\n";
  ss << "  Lockout Attempts: " << lockout_attempts << "\n";
  ss << "  Lockout Duration: " << lockout_duration_sec << " s\n\n";

  ss << "[Cameras] (" << camera_defs.size() << " active)\n";
  for (const auto &cam : camera_defs) {
    ss << "  - ID: " << cam.id << "\n";
    ss << "    Path: " << cam.path << "\n";
    ss << "    Type: " << cam.type << "\n";
    ss << "    Mandatory: " << (cam.mandatory ? "Yes" : "No") << "\n";
    ss << "    Min Brightness: " << cam.min_brightness << "\n";
    if (!cam.enroll_hdr.empty()) {
      ss << "    Enroll HDR: " << cam.enroll_hdr << "\n";
    }
    if (cam.type == "ir") {
      ss << "    Ambient Subtraction: Disabled (deferred)\n";
      std::string ir_ver =
          linuxcampam::getIREmitterVersion(ir_emitter_path.string());
      if (!ir_ver.empty()) {
        ss << "    IR Emitter Path: " << ir_emitter_path.string() << "\n";
        ss << "    IR Emitter Version: " << ir_ver << "\n";
      } else {
        ss << "    IR Emitter: Not Installed\n";
      }
    }
    ss << "\n";
  }

  ss << "[Performance]\n";
  ss << "  GPU Flush: " << (gpu_flush ? "On" : "Off") << "\n";
  ss << "  GPU Throttle: " << gpu_throttle_ms << " ms\n";
  ss << "  Provider Priority: ";
  bool first = true;
  for (const auto &provider : provider_priority) {
    if (!first) {
      ss << " > ";
    }
    ss << provider;
    first = false;
  }
  ss << "\n";

  return ss.str();
}
