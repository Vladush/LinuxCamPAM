
#include "auth_engine.hpp"

#include "camera.hpp"
#include "camera_frames.hpp"
#include "config.hpp"
#include "constants.hpp"
#include "json.hpp"
#include "logger.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <opencv2/core/ocl.hpp>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>

#include <optional>

namespace fs = std::filesystem;
using json = nlohmann::json;

static std::string writeFileAtomic(const fs::path &final_path,
                                   std::string_view data, mode_t mode) {
  std::string tmp_path = final_path.string() + ".tmp.XXXXXX";
  linuxcampam::FileDescriptor fd(mkostemp(tmp_path.data(), O_CLOEXEC));
  if (!fd.isValid()) {
    return "mkostemp failed: " + std::system_category().message(errno);
  }
  if (fchmod(fd.get(), mode) < 0) {
    const int saved_errno = errno;
    std::error_code ec;
    fs::remove(tmp_path, ec);
    return "fchmod failed: " + std::system_category().message(saved_errno);
  }
  size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = write(fd.get(), data.data() + written,
                            data.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      const int saved_errno = errno;
      std::error_code ec;
      fs::remove(tmp_path, ec);
      return "write failed: " + std::system_category().message(saved_errno);
    }
    written += static_cast<size_t>(n);
  }
  if (fsync(fd.get()) < 0) {
    const int saved_errno = errno;
    std::error_code ec;
    fs::remove(tmp_path, ec);
    return "fsync failed: " + std::system_category().message(saved_errno);
  }
  fd = linuxcampam::FileDescriptor{};
  std::error_code ec;
  fs::rename(tmp_path, final_path, ec);
  if (ec) {
    std::error_code remove_ec;
    fs::remove(tmp_path, remove_ec);
    return ec.message();
  }
  return "";
}

static void saveDiagnosticImageSafe(const std::string &filepath,
                                    const cv::Mat &frame) {
  if (frame.empty()) return;
  std::vector<uchar> encoded;
  try {
    if (!cv::imencode(".jpg", frame, encoded)) {
      log_warn("Failed to encode diagnostic image: " + filepath);
      return;
    }
  } catch (const cv::Exception &e) {
    log_warn("OpenCV error encoding diagnostic image " + filepath + ": " +
             e.what());
    return;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const std::string data(reinterpret_cast<const char *>(encoded.data()),
                         encoded.size());
  if (const std::string err =
          writeFileAtomic(filepath, data, linuxcampam::SECURE_FILE_MODE);
      !err.empty()) {
    log_warn("Failed to write diagnostic image " + filepath + ": " + err);
  }
}

// The config loader stores camera types in lower case. A profile that was
// written with `type = IR` holds "embeddings_IR": move such keys to the
// lower-case name, so that the stored face data is still found.
static void normalizeEmbeddingKeyCase(json &profile) {
  static constexpr std::array<std::string_view, 3> kTypes = {"ir", "rgb",
                                                             "generic"};
  static constexpr std::array<std::string_view, 2> kDataPrefixes = {
      "embeddings_", "embedding_"};
  static constexpr std::string_view kPendingPrefix = "_pending_";

  const auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](char c) {
      return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    return text;
  };

  std::vector<std::pair<std::string, std::string>> renames;
  for (const std::string_view type : kTypes) {
    // Face data under the lower-case type means that the user was enrolled
    // again after the upgrade. Leave the old entries alone then.
    bool has_lower_data = false;
    for (const std::string_view prefix : kDataPrefixes) {
      has_lower_data = has_lower_data ||
                       profile.contains(std::string(prefix) + std::string(type));
    }
    for (auto it = profile.begin(); it != profile.end(); ++it) {
      const std::string &key = it.key();
      // True for the prefix followed by this type in another spelling.
      const auto is_other_spelling = [&](std::string_view prefix) {
        return key.size() == prefix.size() + type.size() &&
               key.compare(0, prefix.size(), prefix) == 0 &&
               key.compare(prefix.size(), type.size(), type) != 0 &&
               lower(key.substr(prefix.size())) == type;
      };
      for (const std::string_view prefix : kDataPrefixes) {
        if (!has_lower_data && is_other_spelling(prefix)) {
          renames.emplace_back(key, std::string(prefix) + std::string(type));
        }
      }
      if (is_other_spelling(kPendingPrefix)) {
        renames.emplace_back(key,
                             std::string(kPendingPrefix) + std::string(type));
      }
    }
  }
  for (const auto &[from, to] : renames) {
    // emplace() never replaces an entry that is already there.
    if (profile.emplace(to, profile.at(from)).second) {
      profile.erase(from);
    }
  }
}

// A camera type other than ir, rgb or generic is refused now, and a camera
// with such a type has to be changed to `generic`. Face data that was stored
// under the old type name would then not be found. When the profile has no
// data for `generic` and has data under exactly one other type name, that data
// is read as `generic`. With several other names the choice is not clear, and
// nothing is changed. Call it after normalizeEmbeddingKeyCase().
static void adoptCustomTypeAsGeneric(json &profile) {
  static constexpr std::array<std::string_view, 3> kKnownTypes = {"ir", "rgb",
                                                                  "generic"};
  static constexpr std::array<std::string_view, 2> kDataPrefixes = {
      "embeddings_", "embedding_"};
  static constexpr std::string_view kPendingPrefix = "_pending_";
  static constexpr std::string_view kGeneric = "generic";

  // A known type in any spelling. An upper-case entry can be left over next
  // to newer lower-case data; it is not a type of its own.
  const auto is_known = [](std::string type) {
    std::transform(type.begin(), type.end(), type.begin(), [](char c) {
      return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    return std::find(kKnownTypes.begin(), kKnownTypes.end(), type) !=
           kKnownTypes.end();
  };

  std::optional<std::string> custom;
  for (auto it = profile.begin(); it != profile.end(); ++it) {
    const std::string &key = it.key();
    for (const std::string_view prefix : kDataPrefixes) {
      if (key.size() <= prefix.size() ||
          key.compare(0, prefix.size(), prefix) != 0) {
        continue;
      }
      const std::string type = key.substr(prefix.size());
      if (type == kGeneric) {
        return; // The user has data for generic already.
      }
      if (is_known(type)) {
        continue;
      }
      if (custom && *custom != type) {
        return; // Several other types: which one is meant is not clear.
      }
      custom = type;
    }
  }
  if (!custom) {
    return;
  }

  const auto move_to_generic = [&](std::string_view prefix) {
    const std::string from = std::string(prefix) + *custom;
    if (!profile.contains(from)) {
      return;
    }
    // emplace() never replaces an entry that is already there.
    if (profile
            .emplace(std::string(prefix) + std::string(kGeneric),
                     profile.at(from))
            .second) {
      profile.erase(from);
    }
  };
  for (const std::string_view prefix : kDataPrefixes) {
    move_to_generic(prefix);
  }
  move_to_generic(kPendingPrefix);
}

// Helper for loading user json safely
static std::optional<json> loadUserJsonSafe(const fs::path &user_file) {
  linuxcampam::FileDescriptor fd(
      open(user_file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (!fd.isValid()) {
    return std::nullopt;
  }
  struct stat st {};
  if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size < 0 ||
      st.st_size > static_cast<off_t>(linuxcampam::MAX_PROFILE_BYTES)) {
    log_error("Refusing unsafe user profile: " + user_file.string());
    return std::nullopt;
  }
  std::string contents(static_cast<size_t>(st.st_size), '\0');
  size_t total = 0;
  while (total < contents.size()) {
    const ssize_t n = read(fd.get(), contents.data() + total,
                           contents.size() - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      return std::nullopt;
    }
    if (n == 0) break;
    total += static_cast<size_t>(n);
  }
  contents.resize(total);
  try {
    json j = json::parse(contents);
    if (!j.is_object()) {
      log_error("User profile is not a JSON object: " + user_file.string());
      return std::nullopt;
    }
    normalizeEmbeddingKeyCase(j);
    adoptCustomTypeAsGeneric(j);
    return j;
  } catch (const json::exception &e) {
    log_error("JSON parse error in " + user_file.string() + ": " + e.what());
    return std::nullopt;
  }
}

static std::optional<std::string> tryGetEntryLabel(const json &entry) {
  if (!entry.is_object()) {
    return std::nullopt;
  }
  const auto it = entry.find("label");
  if (it == entry.end() || !it->is_string()) {
    return std::nullopt;
  }
  return it->get<std::string>();
}

static constexpr std::string_view kIrType = "ir";
static constexpr std::string_view kRgbType = "rgb";
static constexpr std::string_view kGenericType = "generic";

// True when the profile ever got face data from a camera of this type. An
// empty or malformed entry counts too: a user can remove own labels without
// root, which leaves an empty list, and that must not end the need for the
// camera.
static bool profileUsedCamera(const json &profile, std::string_view type) {
  std::string array_key = "embeddings_";
  array_key += type;
  std::string legacy_key = "embedding_";
  legacy_key += type;
  return profile.contains(array_key) || profile.contains(legacy_key);
}

// classifyAuthFailure() takes this as a capture failure: it starts a pause and
// does not count toward the lockout.
static std::string missingCameraReason(std::string_view type) {
  const bool is_ir = type == kIrType;
  std::string reason = is_ir ? "IR" : "RGB";
  reason += " camera not found. Connect it. If it was removed for good, set ";
  reason += is_ir ? "camera_path_rgb" : "camera_path_ir";
  reason += " in config.ini and restart the service";
  return reason;
}

inline void gpuSync(bool do_flush, int delay_ms) {
  if (!cv::ocl::useOpenCL()) {
    return;
  }
  if (do_flush) {
    try {
      cv::ocl::finish();
    } catch (const cv::Exception &e) {
      log_warn(std::string("GPU Sync warning: ") + e.what());
    }
  }
  if (delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
  }
}

// Extract version from model filename (e.g. sface_2021dec)
inline std::string getModelVersion(const fs::path &model_path) {
  std::string filename = model_path.stem().string();
  const std::string prefix = "face_recognition_";
  if (filename.rfind(prefix, 0) == 0) {
    return filename.substr(prefix.length());
  }
  return filename;
}

// Check for explicit legacy behavior, otherwise skip

// A default factory is set up here to create real Camera objects.
// Tests can override this later using setCameraFactory().
AuthEngine::AuthEngine() {
  camera_factory_ = [this](const Configuration::CameraDefinition &def) {
    auto camera = std::make_unique<Camera>(def.path, def.type == "ir",
                                           config.ir_emitter_path.string());
    camera->setIrEmitterOwnProcessGroup(!helpers_share_process_group_);
    return camera;
  };
}
void AuthEngine::setCameraFactory(CameraFactory factory) {
  camera_factory_ = std::move(factory);
}

bool AuthEngine::init(const fs::path &config_path, bool preload_models) {
  if (!config.load(config_path, camera_backend_)) {
    log_error("Failed to load config from " + config_path.string() +
              ". Refusing to start with invalid configuration.");
    return false;
  }

  // A strict preference says that this machine has the camera. So its type
  // counts as seen from the start: while the camera is missing no face is
  // enrolled, and the checks for a missing camera apply also to a user whose
  // face data does not need it.
  if (config.preferred_camera_strict) {
    if (!config.preferred_camera_ir.empty()) {
      seen_camera_types_.insert(std::string(kIrType));
    }
    if (!config.preferred_camera_rgb.empty()) {
      seen_camera_types_.insert(std::string(kRgbType));
    }
  }

  // Initialize last activity
  last_activity_ = std::chrono::steady_clock::now();

  fs::path models_dir = config.models_dir;
  std::error_code model_ec;
  if (models_dir == linuxcampam::MODELS_DIR &&
      !fs::exists(models_dir / linuxcampam::DETECTOR_MODEL_FILE, model_ec) &&
      !model_ec) {
#ifdef UNIT_TESTING
    if (fs::exists(fs::path("models") / linuxcampam::DETECTOR_MODEL_FILE,
                   model_ec) &&
        !model_ec) {
      models_dir = "models";
    } else if (fs::exists(
                   fs::path("../models") / linuxcampam::DETECTOR_MODEL_FILE,
                   model_ec) &&
               !model_ec) {
      models_dir = "../models";
    }
#endif
  }

  detection_model_path = models_dir / linuxcampam::DETECTOR_MODEL_FILE;
  recognition_model_path = models_dir / linuxcampam::RECOGNIZER_MODEL_FILE;

  // Initialize Cameras if any
  // Note: config.load() already populated config.camera_defs via auto-detection
  // if needed.
  initializeActiveCameras();

  return !preload_models || loadModels();
}

void AuthEngine::initializeActiveCameras() {
  if (active_cameras.empty()) {
    active_cameras.reserve(config.camera_defs.size());
    std::transform(
        config.camera_defs.begin(), config.camera_defs.end(),
        std::back_inserter(active_cameras), [&](const auto &def) {
          ActiveCamera ac;
          ac.config = def; // Copy config
          log_info("Initializing Camera: " + def.id + " (" + def.type +
                   ") at " + def.path);
          // The version is for the log only, and the daemon logs it. In the
          // worker it would be a helper that the supervisor cannot end.
          if (def.type == "ir" && !helpers_share_process_group_) {
            std::string ir_ver = linuxcampam::getIREmitterVersion(
                config.ir_emitter_path.string());
            if (!ir_ver.empty()) {
              log_info("IR Emitter Engine: " + config.ir_emitter_path.string() +
                       " (" + ir_ver + ")");
            } else {
              log_info("IR Emitter Engine: Not Installed");
            }
          }
          ac.cam = camera_factory_(def);
          return ac;
        });
    if (config.cameras_auto_detected) {
      std::transform(
          active_cameras.begin(), active_cameras.end(),
          std::inserter(seen_camera_types_, seen_camera_types_.end()),
          [](const ActiveCamera &ac) { return ac.config.type; });
    }
  }
}

void AuthEngine::redetectCameras() {
  if (!config.cameras_auto_detected) {
    return;
  }
  log_info("Searching for cameras again.");
  config.detectCameras(camera_backend_);
  active_cameras.clear();
  initializeActiveCameras();
}

bool AuthEngine::hasActiveCamera(std::string_view type) const {
  return std::any_of(
      active_cameras.begin(), active_cameras.end(),
      [&](const ActiveCamera &ac) { return ac.config.type == type; });
}

bool AuthEngine::activeCamerasChanged() const {
  // The list holds device numbers, and after an unplug another camera can have
  // the number of a preferred one. Only a search looks at the preferred names
  // again, so the strict option asks for one before each request.
  if (config.preferred_camera_strict) {
    return true;
  }
  return std::any_of(
      active_cameras.begin(), active_cameras.end(),
      [&](const ActiveCamera &ac) {
        const std::string found =
            camera_backend_ != nullptr
                ? linuxcampam::classifyCameraType(ac.config.path,
                                                  *camera_backend_)
                : linuxcampam::classifyCameraType(ac.config.path);
        // The search takes a camera without a known colour format as RGB.
        const bool same_kind =
            found == ac.config.type ||
            (ac.config.type == kRgbType && found == kGenericType);
        return !same_kind;
      });
}

std::string_view AuthEngine::missingSeenCamera() const {
  const auto is_missing = [&](std::string_view type) {
    return seen_camera_types_.count(type) != 0 && !hasActiveCamera(type);
  };
  if (is_missing(kIrType)) return kIrType;
  if (is_missing(kRgbType)) return kRgbType;
  return {};
}

std::vector<std::string> AuthEngine::faceDataTypes() const {
  std::vector<std::string> types;
  types.reserve(active_cameras.size() + seen_camera_types_.size());
  std::transform(active_cameras.begin(), active_cameras.end(),
                 std::back_inserter(types),
                 [](const ActiveCamera &ac) { return ac.config.type; });
  const auto add_missing = [&types](std::string_view type) {
    if (std::find(types.begin(), types.end(), type) == types.end()) {
      types.emplace_back(type);
    }
  };
  // An automatic search leaves out a camera that is absent. Its face data
  // must stay visible and removable all the same, also after a restart of the
  // daemon without that camera.
  if (config.cameras_auto_detected) {
    add_missing(kIrType);
    add_missing(kRgbType);
  }
  std::for_each(seen_camera_types_.begin(), seen_camera_types_.end(),
                add_missing);
  return types;
}

bool AuthEngine::loadModels() {
  if (detector && recognizer)
    return true; // Already loaded

  // Re-parse backend config in case priority changed or dynamic re-eval
  // needed? For now assuming config.provider_priority is static after init.
  int backend_id = cv::dnn::DNN_BACKEND_OPENCV;
  int target_id = cv::dnn::DNN_TARGET_CPU;

  for (std::string_view prov : config.provider_priority) {
    if (prov == "OpenCL") {
      if (cv::ocl::haveOpenCL()) {
        cv::ocl::setUseOpenCL(true);
        active_provider_ = "OpenCL";
        backend_id = cv::dnn::DNN_BACKEND_OPENCV;
        target_id = cv::dnn::DNN_TARGET_OPENCL;
        log_info("Selecting OpenCL Backend.");
        // Log the OpenCL device name for assurance
        const cv::ocl::Device &dev = cv::ocl::Device::getDefault();
        log_info("Hardware Device: " + dev.name() + " " + dev.version());
        break;
      } else {
        log_warn("OpenCL requested but not detected. Trying next provider "
                 "fallback.");
      }
    } else if (prov == "CPU") {
      backend_id = cv::dnn::DNN_BACKEND_OPENCV;
      target_id = cv::dnn::DNN_TARGET_CPU;
      active_provider_ = "CPU";
      log_info("Selecting CPU Backend.");
      break;
    } else {
      log_warn("Unsupported or unrecognized backend requested: " +
               std::string(prov));
    }
  }

  try {

    log_info("Loading Detector: " + detection_model_path.string());
    log_info("Loading Recognizer: " + recognition_model_path.string());

    detector = cv::FaceDetectorYN::create(
        detection_model_path, "",
        cv::Size(linuxcampam::MIRROR_SIZE, linuxcampam::MIRROR_SIZE),
        config.detection_threshold, linuxcampam::MIRROR_THRESHOLD_DEFAULT,
        linuxcampam::MIRROR_NMS, backend_id, target_id);

    recognizer = cv::FaceRecognizerSF::create(recognition_model_path, "",
                                              backend_id, target_id);

    // Cameras are lightweight, "active_cameras" structs can be maintained,
    // but maybe camera connection should be re-verified?
    // For now, Camera object holds a persistent path. `Camera` ctor doesn't
    // open stream until `capture`. So active_cameras list is fine to persist.
    initializeActiveCameras();
  } catch (const std::exception &e) {
    detector.release();
    recognizer.release();
    cv::ocl::setUseOpenCL(false);
    active_provider_ = "CPU (Default)";
    log_error("Error loading models: " + std::string(e.what()));
    return false;
  }

  last_activity_ = std::chrono::steady_clock::now();
  return true;
}

void AuthEngine::unloadModels() {
  if (detector || recognizer) {
    log_info("Unloading AI models to save RAM.");
    detector.release();
    recognizer.release();
  }
  // Optional: cv::cuda::resetDevice()? Usually not safe if multi-threaded.
}

bool AuthEngine::ensureModelsLoaded() {
  if (!detector || !recognizer) {
    log_info("Wake up! Reloading models...");
    return loadModels();
  }
  // Refresh activity
  last_activity_ = std::chrono::steady_clock::now();
  return true;
}

bool AuthEngine::performMaintenance() {
  {
    std::scoped_lock lock(lockout_mutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = lockout_map_.begin(); it != lockout_map_.end();) {
      if (it->second.lockout_until !=
              std::chrono::steady_clock::time_point{} &&
          now >= it->second.lockout_until) {
        it = lockout_map_.erase(it);
      } else {
        ++it;
      }
    }
  }
  // Check if unload is needed
  // TODO: maybe add configurable grace period?
  if (config.model_keep_alive_sec > 0 && detector) {
    auto now = std::chrono::steady_clock::now();
    auto elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(now - last_activity_)
            .count();
    if (elapsed > config.model_keep_alive_sec) {
      unloadModels();
      return true;
    }
  }
  return false;
}

void AuthEngine::fallbackToCPU() {
  log_warn("Attempting fallback to CPU backend...");
  try {
    detector = cv::FaceDetectorYN::create(
        detection_model_path, "",
        cv::Size(linuxcampam::MIRROR_SIZE, linuxcampam::MIRROR_SIZE),
        config.detection_threshold, linuxcampam::MIRROR_THRESHOLD_DEFAULT,
        linuxcampam::MIRROR_NMS, cv::dnn::DNN_BACKEND_OPENCV,
        cv::dnn::DNN_TARGET_CPU);
    recognizer = cv::FaceRecognizerSF::create(recognition_model_path, "",
                                              cv::dnn::DNN_BACKEND_OPENCV,
                                              cv::dnn::DNN_TARGET_CPU);
    active_provider_ = "CPU (fallback)";
    log_info("Successfully switched to CPU backend.");
  } catch (const cv::Exception &e) {
    detector.release();
    recognizer.release();
    cv::ocl::setUseOpenCL(false);
    active_provider_ = "CPU (Default)";
    log_error("Failed to switch to CPU backend: " + std::string(e.what()));
  }
}

cv::Mat AuthEngine::detectFaces(const cv::Mat &frame, cv::Mat &out_faces) {
  if (frame.empty()) {
    out_faces.release();
    return cv::Mat();
  }

  if (!ensureModelsLoaded() || !detector) {
    log_error("detectFaces: Models unavailable or failed to load");
    out_faces.release();
    return cv::Mat();
  }

  cv::Mat bgr;
  if (frame.channels() == 1) {
    cv::cvtColor(frame, bgr, cv::COLOR_GRAY2BGR);
  } else if (frame.channels() == 4) {
    cv::cvtColor(frame, bgr, cv::COLOR_BGRA2BGR);
  } else if (frame.channels() == 3) {
    bgr = frame;
  } else {
    log_warn("detectFaces: unsupported channel count: " +
             std::to_string(frame.channels()));
    out_faces.release();
    return cv::Mat();
  }

  auto run_detection = [&]() {
    log_debug("detectFaces: Setting input size to " + std::to_string(bgr.cols) +
              "x" + std::to_string(bgr.rows));
    detector->setInputSize(bgr.size());
    detector->detect(bgr, out_faces);
    gpuSync(config.gpu_flush, config.gpu_throttle_ms);
  };

  try {
    run_detection();
  } catch (const cv::Exception &e) {
    if (cv::ocl::useOpenCL()) {
      log_warn("OpenCL failure during detection, switching to CPU: " +
               std::string(e.what()));
      cv::ocl::setUseOpenCL(false);
      fallbackToCPU();
      if (!detector) {
        log_error("detectFaces: Failed to switch to CPU detector");
        out_faces.release();
        return cv::Mat();
      }
      try {
        run_detection();
      } catch (const cv::Exception &cpu_e) {
        log_error("detectFaces: CPU detection fallback failed: " +
                  std::string(cpu_e.what()));
        out_faces.release();
        return cv::Mat();
      }
    } else {
      throw;
    }
  }

  return bgr;
}

int AuthEngine::generateEmbedding(const cv::Mat &frame,
                                  std::vector<float> &out_embedding,
                                  cv::Mat &out_aligned_face) {
  out_embedding.clear();
  out_aligned_face.release();
  // Set where the models failed. A return of 0 alone would look like a frame
  // without a face, which counts toward the lockout.
  embedding_error_ = false;

  if (frame.empty())
    return 0;

  if (!ensureModelsLoaded() || !recognizer) {
    log_error("generateEmbedding: Recognizer unavailable or failed to load");
    embedding_error_ = true;
    return 0;
  }

  cv::Mat faces;
  cv::Mat bgr;
  try {
    bgr = detectFaces(frame, faces);
  } catch (const cv::Exception &e) {
    log_error("generateEmbedding: Detection failed: " + std::string(e.what()));
    embedding_error_ = true;
    return 0;
  }
  if (bgr.empty()) {
    // The frame was not empty, so the detection gave up: no detector, a
    // failed switch to the CPU, or a frame format it cannot use.
    embedding_error_ = true;
    return 0;
  }

  const int num_faces = faces.rows;
  if (faces.empty() || num_faces <= 0) {
    linuxcampam::FrameMetrics metrics = linuxcampam::evaluateFrame(frame);
    log_warn("Profiling: Detection complete. 0 faces found above threshold (" +
             std::to_string(config.detection_threshold) +
             ") [mean brightness=" + std::to_string(metrics.mean_brightness) +
             ", saturation=" + std::to_string(metrics.saturation_ratio * 100.0) +
             "%]. If using IR camera, check emitter or try lowering detection_threshold to 0.5 in config.ini.");
    return 0;
  }

  if (faces.cols <= linuxcampam::YUNET_FACE_SCORE_INDEX ||
      faces.type() != CV_32F) {
    log_error("generateEmbedding: Unexpected detector output shape/type");
    embedding_error_ = true;
    return 0;
  }

  const float best_score =
      faces.at<float>(0, linuxcampam::YUNET_FACE_SCORE_INDEX);
  if (!std::isfinite(best_score)) {
    log_warn("generateEmbedding: Non-finite detector score");
    embedding_error_ = true;
    return 0;
  }

  log_info("Profiling: Detection complete. Faces: " + std::to_string(num_faces) +
           " | Best score: " + std::to_string(best_score) +
           " | Threshold: " + std::to_string(config.detection_threshold));

  log_debug("Profiling: About to align and recognize");

  auto run_recognition = [&]() {
    cv::Mat emb_mat;
    // Row 0 has highest score from YuNet
    recognizer->alignCrop(bgr, faces.row(0), out_aligned_face);
    recognizer->feature(out_aligned_face, emb_mat);

    log_debug("Profiling: Recognition complete");
    gpuSync(config.gpu_flush, config.gpu_throttle_ms);

    if (emb_mat.empty() || emb_mat.type() != CV_32F ||
        emb_mat.total() != linuxcampam::SFACE_EMBEDDING_DIM) {
      log_warn("generateEmbedding: Unexpected recognizer output shape/type");
      return;
    }

    std::vector<float> candidate;
    emb_mat.reshape(1, 1).copyTo(candidate);
    if (!linuxcampam::isValidEmbedding(candidate)) {
      log_warn("generateEmbedding: Non-finite or invalid embedding generated");
      return;
    }
    out_embedding = std::move(candidate);
  };

  try {
    run_recognition();
  } catch (const cv::Exception &e) {
    if (cv::ocl::useOpenCL()) {
      log_warn("OpenCL failure during recognition, switching to CPU: " +
               std::string(e.what()));
      cv::ocl::setUseOpenCL(false);
      fallbackToCPU();
      if (!recognizer) {
        log_error("generateEmbedding: Failed to switch to CPU recognizer");
        out_embedding.clear();
        out_aligned_face.release();
        embedding_error_ = true;
        return 0;
      }
      try {
        run_recognition();
      } catch (const cv::Exception &cpu_e) {
        log_error("generateEmbedding: CPU recognition fallback failed: " +
                  std::string(cpu_e.what()));
        out_embedding.clear();
        out_aligned_face.release();
        embedding_error_ = true;
        return 0;
      }
    } else {
      log_error("generateEmbedding: Recognition failed: " +
                std::string(e.what()));
      out_embedding.clear();
      out_aligned_face.release();
      embedding_error_ = true;
      return 0;
    }
  }

  if (!linuxcampam::isValidEmbedding(out_embedding)) {
    // A face was found, but the recognizer gave no usable vector for it.
    out_embedding.clear();
    out_aligned_face.release();
    embedding_error_ = true;
    return 0;
  }

  return num_faces;
}

cv::Mat AuthEngine::captureFrame(ICamera *cam) {
  if (!cam)
    return cv::Mat();
  return cam->capture();
}

double AuthEngine::calculateBrightness(const cv::Mat &frame) {
  if (frame.empty())
    return 0.0;
  return linuxcampam::evaluateFrame(frame).mean_brightness;
}

AuthResult AuthEngine::verifyUserCore(std::string_view username,
                                      const PerCameraCallback &callback) {
  AuthResult result;
  result.success = false;
  result.best_score = 0.0f;

  if (!linuxcampam::isValidUsername(username)) {
    result.reason = "Invalid username";
    if (callback)
      callback("security", cv::Mat(), false, 0, result.reason);
    return result;
  }
  if (isUserLockedOut(username)) {
    result.reason = "User locked out";
    return result;
  }
  auto start_time = std::chrono::steady_clock::now();
  auto check_timeout = [&]() -> bool {
    if (config.timeout_ms <= 0) return false;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_time).count();
    return elapsed >= config.timeout_ms;
  };

  if (!ensureModelsLoaded()) {
    result.reason = "Failed to load models";
    return result;
  }
  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt) {
    result.reason = "User not enrolled or corrupt data";
    return result;
  }
  json j = std::move(*j_opt);

  // An automatic search leaves out a camera that is absent. Without this check
  // a machine with IR and RGB would be verified on RGB alone, which a photo
  // can pass. A camera that the configuration names stays in the list, and its
  // capture fails.
  if (config.cameras_auto_detected) {
    const auto is_missing = [&](std::string_view type) {
      const bool needed = seen_camera_types_.count(type) != 0 ||
                          profileUsedCamera(j, type);
      return needed && !hasActiveCamera(type);
    };
    const auto missing_camera = [&]() -> std::string_view {
      // One matching camera is enough for this policy by definition.
      if (config.policy == Configuration::AuthPolicy::LENIENT_ANY) return {};
      if (is_missing(kIrType)) return kIrType;
      if (config.policy == Configuration::AuthPolicy::STRICT_ALL &&
          is_missing(kRgbType)) {
        return kRgbType;
      }
      return {};
    };
    // Search again when a camera is missing (it may be back by now, for
    // example after a resume; this also holds for a camera that the policy
    // does not need), and when a camera of the list is no longer a camera of
    // the kind that was found: unplugged, or its device number now belongs to
    // a camera of another kind. Without the last check a running worker would
    // go on to use a colour camera on the number of the IR camera as "ir".
    if (active_cameras.empty() || activeCamerasChanged() ||
        !missingSeenCamera().empty() || !missing_camera().empty()) {
      redetectCameras();
    }
    if (const std::string_view missing = missing_camera(); !missing.empty()) {
      result.reason = missingCameraReason(missing);
      log_warn("Verification of " + std::string(username) +
               " refused: " + result.reason);
      return result;
    }
  }

  int participants = 0;
  int successes = 0;
  int failures = 0;
  int mandatory_failures = 0;
  bool any_no_face = false;
  bool processing_error = false;
  std::optional<float> overall_best_score;

  log_info("Verifying user " + std::string(username) + " with policy " +
           std::to_string(static_cast<int>(config.policy)));


  for (auto &ac : active_cameras) {
    if (check_timeout()) {
      log_warn("Verification timed out.");
      result.reason = "Verification timeout";
      return result;
    }

    std::string id = ac.config.id;
    cv::Mat frame;
    if (config.verify_averaging) {
      frame = ac.cam ? ac.cam->captureAveraged(config.verify_average_frames) : cv::Mat();
    } else {
      frame = captureFrame(ac.cam.get());
    }

    if (check_timeout()) {
      log_warn("Verification timed out after capture.");
      result.reason = "Verification timeout";
      return result;
    }

    if (frame.empty()) {
      if (callback)
        callback(id, frame, false, 0.0f, "Capture failed");

      if (config.policy == Configuration::AuthPolicy::STRICT_ALL) {
        result.reason = "Camera " + id + " failed to capture";
        return result;
      }
      if (config.policy == Configuration::AuthPolicy::ADAPTIVE &&
          (ac.config.mandatory || ac.config.type == "ir")) {
        log_warn("Critical Mandatory Camera " + id + " failed. Abort.");
        result.reason = "Mandatory Camera " + id + " failed";
        return result;
      }
      continue;
    }

    // Brightness Check
    if (ac.config.min_brightness > 0) {
      double b = calculateBrightness(frame);
      if (b < ac.config.min_brightness) {
        std::string msg = "Too dark (" + std::to_string(b) + " < " +
                          std::to_string(ac.config.min_brightness) + ")";
        if (callback)
          callback(id, frame, false, 0.0f, msg);

        if (config.policy == Configuration::AuthPolicy::STRICT_ALL) {
          result.reason = "Camera " + id + " too dark";
          return result;
        }
        if (config.policy == Configuration::AuthPolicy::ADAPTIVE &&
            (ac.config.mandatory || ac.config.type == "ir")) {
          log_warn("Mandatory Camera " + id + " is too dark. Failing.");
          result.reason = "Mandatory Camera " + id + " too dark";
          return result;
        }
        continue; // Skip dark camera
      }
    }

    participants++;

    // Load embeddings
    std::string emb_array_key = "embeddings_" + ac.config.type;
    std::string emb_key = "embedding_" + ac.config.type;
    std::vector<std::vector<float>> all_embeddings;

    auto try_add_embedding = [&](const json &data_node, std::string_view entry_label) {
      if (!data_node.is_array()) {
        log_warn("Skipping non-array embedding '" + std::string(entry_label) +
                 "' for " + std::string(username));
        return;
      }
      try {
        auto vec = data_node.get<std::vector<float>>();
        if (!linuxcampam::isValidEmbedding(vec)) {
          log_warn("Skipping malformed embedding '" + std::string(entry_label) +
                   "' for " + std::string(username));
          return;
        }
        all_embeddings.push_back(std::move(vec));
      } catch (const json::exception &e) {
        log_warn("Skipping unreadable embedding '" + std::string(entry_label) +
                 "' for " + std::string(username) + ": " + e.what());
      }
    };

    if (j.contains(emb_array_key) && j.at(emb_array_key).is_array()) {
      for (const auto &entry : j.at(emb_array_key)) {
        if (entry.is_object() && entry.contains("data")) {
          const std::string entry_label =
              tryGetEntryLabel(entry).value_or("unknown");
          if (entry.contains("model_version") &&
              entry.at("model_version").is_string() &&
              entry.at("model_version").get<std::string>() !=
                  getModelVersion(recognition_model_path)) {
            log_warn("Skipping embedding '" + entry_label +
                     "' with mismatched model version");
            continue;
          }
          try_add_embedding(entry.at("data"), entry_label);
        }
      }
    } else if (j.contains(emb_key)) {
      try_add_embedding(j.at(emb_key), "legacy");
    }

    if (all_embeddings.empty()) {
      if (callback)
        callback(id, frame, false, 0.0f, "No embeddings found");
      failures++;
      if ((ac.config.mandatory || ac.config.type == "ir")) mandatory_failures++;
      continue;
    }

    // Detect faces and generate embedding
    std::vector<float> curr_emb_vec;
    cv::Mat aligned_face;
    int num_faces = generateEmbedding(frame, curr_emb_vec, aligned_face);
    if (check_timeout()) {
      log_warn("Verification timed out after embedding generation.");
      result.reason = "Verification timeout";
      return result;
    }
    if (embedding_error_) {
      // The models failed on this frame. That says nothing about the face.
      processing_error = true;
      failures++;
      if ((ac.config.mandatory || ac.config.type == "ir")) mandatory_failures++;
      if (callback)
        callback(id, frame, false, 0.0f, "Recognition error");
      continue;
    }

    if (num_faces >= 1 && linuxcampam::isValidEmbedding(curr_emb_vec)) {
      if (num_faces > 1) {
        log_warn("Multiple faces detected (" + std::to_string(num_faces) +
                 "), using largest.");
      }

      cv::Mat curr_emb(1, static_cast<int>(curr_emb_vec.size()), CV_32F);
      std::copy(curr_emb_vec.begin(), curr_emb_vec.end(),
                curr_emb.ptr<float>());

      std::optional<float> best_camera_score;
      bool match_failed = false;

      try {
        for (auto &emb_vec : all_embeddings) {
          if (emb_vec.size() != curr_emb_vec.size()) {
            continue;
          }
          // Non-const pointer required by cv::Mat view; recognizer->match treats inputs read-only.
          cv::Mat emb_ref(1, static_cast<int>(emb_vec.size()), CV_32F, emb_vec.data());
          const float score = static_cast<float>(recognizer->match(
              curr_emb, emb_ref, cv::FaceRecognizerSF::FR_COSINE));
          if (!std::isfinite(score)) {
            log_warn("Ignoring non-finite similarity score on camera " + id);
            continue;
          }
          if (!best_camera_score || score > *best_camera_score)
            best_camera_score = score;
        }
      } catch (const cv::Exception &e) {
        log_error("Recognizer match failed on camera " + id + ": " + e.what());
        match_failed = true;
      }

      if (match_failed) {
        processing_error = true;
        failures++;
        if ((ac.config.mandatory || ac.config.type == "ir")) mandatory_failures++;
        if (callback)
          callback(id, frame, false, 0.0f, "Match failed");
        continue;
      }

      if (best_camera_score &&
          (!overall_best_score || *best_camera_score > *overall_best_score)) {
        overall_best_score = best_camera_score;
      }

      const bool match =
          best_camera_score && *best_camera_score >= config.threshold;
      if (match) {
        successes++;
      } else {
        failures++;
        if ((ac.config.mandatory || ac.config.type == "ir")) mandatory_failures++;
      }

      if (callback)
        callback(id, frame, match, best_camera_score.value_or(0.0f),
                 match ? "MATCH" : "NO MATCH");

    } else {
      any_no_face = true;
      failures++;
      if ((ac.config.mandatory || ac.config.type == "ir")) mandatory_failures++;
      if (callback)
        callback(id, frame, false, 0.0f, "NO_FACE_DETECTED");
    }
  }

  result.best_score = overall_best_score.value_or(0.0f);

  if (participants == 0) {
    log_warn("No cameras verified (all failed or skipped).");
    result.reason = "No cameras participated";
    return result;
  }

  bool auth_ok = false;
  if (config.policy == Configuration::AuthPolicy::STRICT_ALL) {
    auth_ok = (failures == 0 && successes > 0);
  } else if (config.policy == Configuration::AuthPolicy::ADAPTIVE) {
    auth_ok = (failures == 0 && successes > 0 && mandatory_failures == 0);
  } else if (config.policy == Configuration::AuthPolicy::LENIENT_ANY) {
    auth_ok = (successes > 0);
  }

  if (auth_ok) {
    result.success = true;
  } else {
    if (overall_best_score && *overall_best_score > 0) {
      std::ostringstream oss;
      oss << std::fixed << std::setprecision(2);
      oss << "Face mismatch (score: " << *overall_best_score << ")";
      result.reason = oss.str();
      if (any_no_face) {
        result.reason += " (some cameras failed detection)";
      }
    } else if (any_no_face) {
      result.reason = "No face detected";
    } else if (processing_error) {
      // Not a credential failure: classifyAuthFailure() does not count it
      // toward the lockout.
      result.reason = "Recognition error";
    } else {
      result.reason = "Authentication failed";
    }
  }

  return result;
}

bool AuthEngine::verifyUser(std::string_view username) {
  return verifyAndLog(username, false).success;
}

AuthResult AuthEngine::verifyUserWithDetails(std::string_view username,
                                             bool diagnostic) {
  return verifyAndLog(username, diagnostic);
}

std::string AuthEngine::makeWorkerRequest(std::string_view username,
                                          bool diagnostic) const {
  const json request = {{"user", username},
                        {"diagnostic", diagnostic},
                        {"log_level", static_cast<int>(Logger::getLevel())},
                        {"seen_cameras", seen_camera_types_}};
  return request.dump();
}

AuthResult AuthEngine::readWorkerReply(const std::string &reply) {
  const json data = json::parse(reply);
  if (data.contains("provider") && data.at("provider").is_string()) {
    setWorkerProvider(data.at("provider").get<std::string>());
  }
  // Keep what this worker found: the next worker may start without it.
  noteSeenCameras(data.at("seen_cameras").get<std::vector<std::string>>());
  return {data.at("success").get<bool>(), data.at("reason").get<std::string>(),
          data.at("score").get<float>()};
}

// What the worker does besides a verification, as the request names it.
static constexpr std::string_view kEnrollJob = "enroll";
static constexpr std::string_view kTrainJob = "train";
static constexpr std::string_view kTrainNewJob = "train_new";
static constexpr std::string_view kCameraTestJob = "test_cameras";

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::string AuthEngine::makeJobRequest(std::string_view job,
                                       std::string_view username,
                                       std::string_view label) const {
  const json request = {{"job", job},
                        {"user", username},
                        {"label", label},
                        {"log_level", static_cast<int>(Logger::getLevel())},
                        {"seen_cameras", seen_camera_types_}};
  // A label that is not valid UTF-8 must not throw here. No profile holds
  // such a label, so the worker refuses the replacement text.
  return request.dump(-1, ' ', false, json::error_handler_t::replace);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
AuthResult AuthEngine::runJob(std::string_view job, std::string_view username,
                              std::string_view label) {
  try {
    if (job == kEnrollJob) {
      const auto [success, message] = enrollUser(username);
      return {success, message, 0.0f};
    }
    if (job == kTrainJob || job == kTrainNewJob) {
      return {trainUser(username, label, job == kTrainNewJob), "", 0.0f};
    }
    if (job == kCameraTestJob) {
      return {testCameraAndAuth(), "", 0.0f};
    }
  } catch (const std::exception &error) {
    // For example a malformed profile. The worker itself can go on.
    log_error("Worker request '" + std::string(job) +
              "' failed: " + error.what());
    return {false, "Internal error, see the log of the daemon", 0.0f};
  }
  return {false, "Unknown worker request", 0.0f};
}

AuthFailureKind classifyAuthFailure(const AuthResult &result) {
  if (result.success) {
    return AuthFailureKind::None;
  }
  const std::string &reason = result.reason;
  if (reason.rfind("Face mismatch", 0) == 0 || reason == "No face detected" ||
      reason == "Authentication failed") {
    return AuthFailureKind::Credential;
  }
  if (reason == "Invalid username" || reason == "User locked out" ||
      reason == "User not enrolled or corrupt data" ||
      reason == "Client disconnected") {
    return AuthFailureKind::NotAttempted;
  }
  return AuthFailureKind::Capture;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
const char *clientGoneReason(std::chrono::milliseconds elapsed,
                             std::chrono::milliseconds deadline) {
  return elapsed * 2 < deadline ? "Client disconnected"
                                : "Client disconnected late";
}

AuthResult AuthEngine::verifyAndLog(std::string_view username, bool diagnostic) {
  if (!linuxcampam::isValidUsername(username)) return {false, "Invalid username", 0.0f};
  if (isUserLockedOut(username)) return {false, "User locked out", 0.0f};
  AuthResult result;
  if (verification_runner_) {
    result = verification_runner_(username, diagnostic);
  } else {
    result = verifyUserCore(username, [&](const std::string &id, const cv::Mat &frame,
                                        bool success, float score, const std::string &message) {
      std::string log = (diagnostic ? "[CLI] Camera " : "Camera ") + id + " " + message;
      if (score > 0) log += " (Score: " + std::to_string(score) + ")";
      if (success) log_info(log); else log_warn(log);
      if (frame.empty() || !(success ? config.save_success : config.save_fail)) return;
      const std::string prefix = success ? "success_" :
          message == "NO_FACE_DETECTED" ? "fail_" :
          message == "No embeddings found" ? "fail_missing_" : "fail_mismatched_";
      const auto path = config.log_dir / (prefix + (diagnostic ? "test_" : "") + id + "_" +
                                          std::string(username) + ".jpg");
      saveDiagnosticImageSafe(path.string(), frame);
    });
  }
  // Credential failures count toward lockout; hardware/timeouts/policy failures
  // are slowed down by CaptureFailureBackoff in the request handler.
  const bool credential_failure =
      classifyAuthFailure(result) == AuthFailureKind::Credential;
  if (result.success) {
    recordAuthAttempt(username, true);
  } else if (credential_failure) {
    recordAuthAttempt(username, false);
  }
  return result;
}

// Normalize legacy storage once before either labeling or training mutates it.
static json &embeddingArray(json &data, const std::string &type) {
  const std::string array_key = "embeddings_" + type;
  if (!data.contains(array_key)) {
    data.emplace(array_key, json::array());
    const std::string old_key = "embedding_" + type;
    if (data.contains(old_key)) {
      std::time_t created = std::time(nullptr);
      if (data.contains("created") && data.at("created").is_number_integer()) {
        created = data.at("created").get<std::time_t>();
      }
      data.at(array_key).push_back(
          {{"label", "default"}, {"data", data.at(old_key)}, {"created", created}});
      data.erase(old_key);
    }
  }
  auto &array = data.at(array_key);
  if (!array.is_array()) {
    throw std::invalid_argument("Malformed embeddings array for " + type);
  }
  return array;
}

// Drops every capture that waits for a label, also one of a camera type that no
// camera has now. Returns whether there was one.
static bool erasePendingCaptures(json &profile) {
  static constexpr std::string_view kPendingPrefix = "_pending_";
  if (!profile.is_object()) {
    return false;
  }
  bool erased = false;
  for (auto it = profile.begin(); it != profile.end();) {
    if (it.key().rfind(kPendingPrefix, 0) == 0) {
      it = profile.erase(it);
      erased = true;
    } else {
      ++it;
    }
  }
  return erased;
}

// The camera types that the profile holds face data for, configured or not.
static std::set<std::string> storedDataTypes(const json &profile) {
  static constexpr std::string_view kArrayPrefix = "embeddings_";
  static constexpr std::string_view kLegacyPrefix = "embedding_";
  std::set<std::string> types;
  if (!profile.is_object()) {
    return types;
  }
  for (auto it = profile.begin(); it != profile.end(); ++it) {
    const std::string &key = it.key();
    if (key.rfind(kArrayPrefix, 0) == 0) {
      types.insert(key.substr(kArrayPrefix.size()));
    } else if (key.rfind(kLegacyPrefix, 0) == 0) {
      types.insert(key.substr(kLegacyPrefix.size()));
    }
  }
  return types;
}

// Atomic write: stage to temp file, fsync, then rename.
// mkostemp's O_EXCL prevents symlink/tempfile collisions.
static std::string writeJsonAtomic(const fs::path &final_path,
                                   const std::string &data) {
  const fs::path dir = final_path.parent_path();
  if (dir.empty()) {
    return "invalid profile path";
  }
  linuxcampam::FileDescriptor dir_fd(
      open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!dir_fd.isValid()) {
    return "cannot open users directory: " +
           std::system_category().message(errno);
  }
  struct stat st {};
  if (fstat(dir_fd.get(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & S_IWOTH) != 0) {
    return "users directory ownership or permissions are unsafe";
  }
  if (fchmod(dir_fd.get(), linuxcampam::SECURE_DIR_MODE) != 0) {
    return "cannot secure users directory: " +
           std::system_category().message(errno);
  }
  if (fstat(dir_fd.get(), &st) != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    return "users directory is group/world writable";
  }

  std::string err =
      writeFileAtomic(final_path, data, linuxcampam::SECURE_FILE_MODE);
  if (!err.empty()) {
    return err;
  }
  (void)fsync(dir_fd.get());
  return "";
}

std::pair<bool, std::string>
AuthEngine::enrollUser(std::string_view username) {
  if (!linuxcampam::isValidUsername(username)) {
    log_warn("Security Warn: Invalid username string: " +
             std::string(username));
    return {false, "Invalid username (security restriction)."};
  }
  if (job_runner_) {
    const AuthResult result =
        job_runner_(makeJobRequest(kEnrollJob, username, ""));
    return {result.success, result.reason};
  }
  if (!ensureModelsLoaded())
    return {false, "Failed to load AI models."};
  // An IR camera that was not ready when the daemon started may be there now,
  // a camera that was missing may be back, and a camera of the list may be
  // gone.
  if (config.cameras_auto_detected &&
      (!hasActiveCamera(kIrType) || !missingSeenCamera().empty() ||
       activeCamerasChanged())) {
    redetectCameras();
  }
  // A camera that this machine has and that is absent now would get no face
  // data. Without IR data the user is verified on the RGB camera alone after
  // a restart of the daemon. Without RGB data every verification fails once
  // the RGB camera is back.
  if (config.cameras_auto_detected) {
    if (const std::string_view missing = missingSeenCamera();
        !missing.empty()) {
      return {false, missingCameraReason(missing)};
    }
  }
  if (active_cameras.empty()) {
    return {false, "No cameras configured; cannot enroll"};
  }

  // Load existing user file or create new
  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  json j;
  if (auto j_opt = loadUserJsonSafe(user_file)) {
    j = std::move(*j_opt);
  } else {
    // Only a profile that does not exist is created here. One that is there
    // but was refused (a symlink, too large, not readable, not valid JSON)
    // must not be replaced: that would lose the other face data of the user.
    std::error_code status_ec;
    const auto status = fs::symlink_status(user_file, status_ec);
    if (status.type() != fs::file_type::not_found) {
      log_error("Enroll: the existing profile cannot be used and is not "
                "overwritten: " + user_file.string());
      return {false, "Existing profile is unreadable; repair or remove it first."};
    }
    j = json{{"username", username}, {"created", std::time(nullptr)}};
  }
  // Also a capture of a camera that is absent now: setLabel() would store it.
  erasePendingCaptures(j);

  log_info("Enrolling user " + std::string(username) + " across " +
                                  std::to_string(active_cameras.size()) +
                                  " cameras.");

  for (auto &ac : active_cameras) {
    std::string id = ac.config.id;
    log_debug("Capturing from " + id + "...");

    // Use enhanced capture for enrollment
    // Per-camera settings override global if set
    std::string use_hdr = !ac.config.enroll_hdr.empty() ? ac.config.enroll_hdr
                                                        : config.enroll_hdr;
    bool use_averaging = ac.config.enroll_averaging.value_or(config.enroll_averaging);
    int avg_frames = ac.config.enroll_average_frames.value_or(config.enroll_average_frames);

    cv::Mat frame = ac.cam ? ac.cam->captureEnrollment(use_hdr, use_averaging, avg_frames)
                           : cv::Mat();

    if (frame.empty()) {
      log_error("Camera " + id + " failed. Enroll aborted.");
      return {false, "Camera " + id + " failed (empty frame)."};
    }

    // Align input size to 32 for YuNet stability

    // Use dynamic input size for enrollment
    // Detect and generate embedding
    std::vector<float> vec;
    cv::Mat aligned;
    int num_faces = generateEmbedding(frame, vec, aligned);

    if (num_faces != 1) {
      std::string err = "Found ";
      err += std::to_string(num_faces);
      err += " faces in ";
      err += id;
      err += ". Expecting exactly 1.";

      double brightness = calculateBrightness(frame);
      log_warn("Enroll failed: " + err +
                                      " | Frame: " +
                                      std::to_string(frame.cols) + "x" +
                                      std::to_string(frame.rows) +
                                      " | Brightness: " +
                                      std::to_string(static_cast<int>(brightness)) +
                                      " | threshold: " +
                                      std::to_string(config.detection_threshold));

      std::error_code dir_ec;
      fs::create_directories(config.log_dir, dir_ec);
      if (dir_ec)
        log_warn("Could not create log dir for debug frame: " + dir_ec.message());
      std::string fail_filename = (config.log_dir / "failed_enroll_").string();
      fail_filename += id;
      fail_filename += '_';
      fail_filename += std::string(username);
      fail_filename += ".jpg";
      if (config.save_fail) {
        saveDiagnosticImageSafe(fail_filename, frame);
        log_info("Debug frame saved: " + fail_filename +
                        " - inspect to verify camera output.");
      }

      return {false, err};
    }

    // Store as pending embedding (will be finalized by setLabel)
    std::string pending_key = "_pending_" + ac.config.type;
    j.erase(pending_key);
    j.emplace(pending_key, vec);
  }

  log_info("Saving pending enrollment...");
  std::error_code users_dir_ec;
  fs::create_directories(config.users_dir, users_dir_ec);
  if (users_dir_ec) {
    log_error("Failed to create user directory: " + users_dir_ec.message());
    return {false, "Failed to create user directory: " + users_dir_ec.message()};
  }
  if (auto err = writeJsonAtomic(user_file, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)); !err.empty()) {
    log_error("Failed to write user file: " + err);
    return {false, "Write failed"};
  }
  return {true, "Success"};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool AuthEngine::setLabel(std::string_view username,
                          std::string_view label) {
  if (!linuxcampam::isValidUsername(username) ||
      !linuxcampam::isValidLabel(label))
    return false;

  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt)
    return false;
  json j = std::move(*j_opt);

  bool updated = false;
  // Not only the cameras of the list: another add or train may have searched
  // again while a camera was absent, after this capture was taken.
  for (const std::string &type : faceDataTypes()) {
    std::string pending_key = "_pending_" + type;

    if (j.contains(pending_key)) {
      auto embedding_data = j.at(pending_key);
      if (!embedding_data.is_array()) {
        log_warn("Ignoring non-array pending embedding for " +
                 std::string(username));
        continue;
      }
      try {
        const auto pending_vec = embedding_data.get<std::vector<float>>();
        if (!linuxcampam::isValidEmbedding(pending_vec)) {
          log_warn("Ignoring invalid pending embedding for " +
                   std::string(username));
          continue;
        }
      } catch (const json::exception &e) {
        log_warn("Ignoring unreadable pending embedding for " +
                 std::string(username) + ": " + e.what());
        continue;
      }

      (void)embeddingArray(j, type);

      const std::string emb_array_key = "embeddings_" + type;
      auto &arr = j.at(emb_array_key);
      auto it = std::find_if(arr.begin(), arr.end(), [&](const json &entry) {
        return tryGetEntryLabel(entry) == label;
      });

      if (it != arr.end()) {
        it->update({{"data", embedding_data},
                    {"created", std::time(nullptr)},
                    {"model_version", getModelVersion(recognition_model_path)}});
      } else {
        if (config.max_embeddings > 0 &&
            arr.size() >= static_cast<size_t>(config.max_embeddings)) {
          log_warn("Max embeddings (" +
                   std::to_string(config.max_embeddings) +
                   ") reached for " + std::string(username));
          return false;
        }
        arr.push_back({
            {"label", label},
            {"data", embedding_data},
            {"created", std::time(nullptr)},
            {"model_version", getModelVersion(recognition_model_path)}
        });
      }

      j.erase(pending_key);
      updated = true;
    }
  }

  if (updated) {
    if (auto err = writeJsonAtomic(user_file, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)); !err.empty()) {
      log_error("Failed to write user file: " + err);
      return false;
    }
    log_info("Set label '" + std::string(label) + "' for " + std::string(username));
  }
  return updated;
}

bool AuthEngine::discardPending(std::string_view username) {
  if (!linuxcampam::isValidUsername(username))
    return false;

  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt)
    return false;
  json j = std::move(*j_opt);

  if (!erasePendingCaptures(j))
    return true; // Nothing is waiting.

  if (auto err = writeJsonAtomic(user_file, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)); !err.empty()) {
    log_error("Failed to write user file: " + err);
    return false;
  }
  log_info("Discarded the pending capture of " + std::string(username));
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool AuthEngine::trainUser(std::string_view username,
                           std::string_view label, bool create_new) {
  if (!linuxcampam::isValidUsername(username)) {
    log_warn("Security Warn: Invalid username string: " + std::string(username));
    return false;
  }

  const std::string effective_label = create_new && label.empty()
      ? "trained_" + std::to_string(std::time(nullptr)) : std::string(label);
  constexpr size_t kMaxLegacyLabelLength = 256;
  const bool has_control_char = std::any_of(
      effective_label.begin(), effective_label.end(), [](char c) {
        return std::iscntrl(static_cast<unsigned char>(c)) != 0;
      });
  if (effective_label.empty() ||
      effective_label.size() > kMaxLegacyLabelLength || has_control_char) {
    return false;
  }
  if (create_new && !linuxcampam::isValidLabel(effective_label)) {
    return false;
  }
  if (job_runner_) {
    const std::string_view job = create_new ? kTrainNewJob : kTrainJob;
    return job_runner_(makeJobRequest(job, username, effective_label)).success;
  }

  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt)
    return false;
  json j = std::move(*j_opt);

  // As in enrollUser(): the cameras may have changed since the last search.
  if (config.cameras_auto_detected &&
      (!hasActiveCamera(kIrType) || !missingSeenCamera().empty() ||
       activeCamerasChanged())) {
    redetectCameras();
  }
  if (config.cameras_auto_detected) {
    if (const std::string_view missing = missingSeenCamera();
        !missing.empty()) {
      log_warn("Training of " + std::string(username) +
               " refused: " + missingCameraReason(missing));
      return false;
    }
  }

  if (!create_new && !linuxcampam::isValidLabel(effective_label)) {
    const bool matches_existing = std::any_of(
        active_cameras.begin(), active_cameras.end(), [&](const ActiveCamera &ac) {
          const std::string emb_array_key = "embeddings_" + ac.config.type;
          if (!j.contains(emb_array_key) || !j.at(emb_array_key).is_array()) {
            return false;
          }
          // The old single entry has the label "default". That is a valid
          // label, so it never comes here.
          const auto &arr = j.at(emb_array_key);
          return std::any_of(arr.begin(), arr.end(), [&](const json &entry) {
            return tryGetEntryLabel(entry) == effective_label;
          });
        });
    if (!matches_existing) {
      return false;
    }
  }

  if (!ensureModelsLoaded())
    return false;

  bool updated_any = false;

  for (auto &ac : active_cameras) {
    std::string id = ac.config.id;
    std::string emb_array_key = "embeddings_" + ac.config.type;

    std::string use_hdr = !ac.config.enroll_hdr.empty() ? ac.config.enroll_hdr
                                                        : config.enroll_hdr;
    bool use_averaging = ac.config.enroll_averaging.value_or(config.enroll_averaging);
    int avg_frames = ac.config.enroll_average_frames.value_or(config.enroll_average_frames);

    cv::Mat frame = ac.cam ? ac.cam->captureEnrollment(use_hdr, use_averaging, avg_frames)
                           : cv::Mat();
    if (frame.empty()) {
      log_warn("Train: Camera " + id + " failed capture.");
      continue;
    }

    std::vector<float> new_vec;
    cv::Mat aligned;
    int num_faces = generateEmbedding(frame, new_vec, aligned);

    if (num_faces != 1) {
      log_warn("Train: Expected 1 face, found " + std::to_string(num_faces));
      continue;
    }

    (void)embeddingArray(j, ac.config.type);
    auto &arr = j.at(emb_array_key);

    // From here on a camera that cannot be updated is skipped. A return would
    // throw away what was already done for the cameras before it.
    if (create_new) {
      if (config.max_embeddings > 0 &&
          arr.size() >=
              static_cast<size_t>(config.max_embeddings)) {
        log_warn("Train: Max embeddings reached for " + std::string(username) +
                 " on camera " + id + "; skipping.");
        continue;
      }
      arr.push_back({
          {"label", effective_label},
          {"data", new_vec},
          {"created", std::time(nullptr)},
          {"model_version", getModelVersion(recognition_model_path)}
      });
      log_info("Train: Added new embedding '" + effective_label + "'");
      updated_any = true;
    } else {
      auto it = std::find_if(arr.begin(), arr.end(),
                             [&effective_label](const json &entry) {
                               return tryGetEntryLabel(entry) == effective_label;
                             });
      if (it != arr.end()) {
        auto &entry = *it;
        const std::string model_version =
            getModelVersion(recognition_model_path);
        if (entry.contains("model_version") &&
            entry.at("model_version").is_string() &&
            entry.at("model_version").get<std::string>() != model_version) {
          // A vector of another recognition model cannot be averaged with one
          // of this model. Verification skips such an entry, so replace it.
          entry.update({{"data", new_vec}, {"created", std::time(nullptr)},
                        {"model_version", model_version}});
          log_info("Train: Replaced embedding '" + effective_label +
                   "' of another model version");
          updated_any = true;
          continue;
        }
        if (!entry.contains("data") || !entry.at("data").is_array()) {
          log_warn("Train: Existing embedding '" + effective_label +
                   "' has invalid data; skipping.");
          continue;
        }
        std::vector<float> old_vec;
        try {
          old_vec = entry.at("data").get<std::vector<float>>();
        } catch (const json::exception &e) {
          log_warn("Train: Failed to read existing embedding '" +
                   effective_label + "': " + e.what());
          continue;
        }
        if (!linuxcampam::isValidEmbedding(old_vec) ||
            old_vec.size() != new_vec.size()) {
          log_warn("Train: Existing embedding '" + effective_label +
                   "' failed validation; skipping.");
          continue;
        }

        cv::Mat old_emb(1, static_cast<int>(old_vec.size()), CV_32F,
                        old_vec.data());
        cv::Mat new_emb(1, static_cast<int>(new_vec.size()), CV_32F,
                        new_vec.data());

        cv::Mat avg = old_emb + new_emb;
        cv::normalize(avg, avg);
        std::vector<float> avg_vec;
        avg.reshape(1, 1).copyTo(avg_vec);
        if (!linuxcampam::isValidEmbedding(avg_vec)) {
          log_warn("Train: Normalized embedding invalid for '" +
                   effective_label + "'; skipping.");
          continue;
        }
        entry.update({{"data", avg_vec}, {"created", std::time(nullptr)},
                      {"model_version", getModelVersion(recognition_model_path)}});
        log_info("Train: Refined embedding '" + effective_label + "'");
        updated_any = true;
      } else {
        if (!linuxcampam::isValidLabel(effective_label)) {
          // An old label that exists for another camera only.
          std::string msg = "Train: Label '";
          msg += effective_label;
          msg += "' is not valid for a new entry on camera ";
          msg += id;
          msg += "; skipping.";
          log_warn(msg);
          continue;
        }
        if (config.max_embeddings > 0 &&
            arr.size() >= static_cast<size_t>(config.max_embeddings)) {
          log_warn("Train: Max embeddings reached for " +
                   std::string(username) + " on camera " + id + "; skipping.");
          continue;
        }
        arr.push_back({
            {"label", effective_label},
            {"data", new_vec},
            {"created", std::time(nullptr)},
            {"model_version", getModelVersion(recognition_model_path)}
        });
        log_info("Train: Created new embedding '" + effective_label + "'");
        updated_any = true;
      }
    }
  }

  if (updated_any) {
    if (auto err = writeJsonAtomic(user_file, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)); !err.empty()) {
      log_error("Failed to write user file: " + err);
      return false;
    }
  }
  return updated_any;
}

std::vector<std::string>
AuthEngine::listEmbeddings(std::string_view username) {
  std::set<std::string> unique_labels;
  if (!linuxcampam::isValidUsername(username))
    return {};

  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt)
    return {};
  json j = std::move(*j_opt);

  // config.ini may name only one of the IR and the RGB camera, also after the
  // other one was in use. Show its labels too: its face data is still there.
  std::vector<std::string> types = faceDataTypes();
  if (hasActiveCamera(kIrType) || hasActiveCamera(kRgbType)) {
    types.emplace_back(kIrType);
    types.emplace_back(kRgbType);
  }
  for (const std::string &type : types) {
    std::string emb_array_key = "embeddings_" + type;
    if (j.contains(emb_array_key) && j.at(emb_array_key).is_array()) {
      for (const auto &entry : j.at(emb_array_key)) {
        if (auto lbl = tryGetEntryLabel(entry)) {
          unique_labels.insert(*lbl);
        }
      }
    }
    // Check legacy format
    std::string emb_key = "embedding_" + type;
    if (j.contains(emb_key)) {
      unique_labels.insert("default");
    }
  }
  return {unique_labels.begin(), unique_labels.end()};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool AuthEngine::removeEmbedding(std::string_view username,
                                 std::string_view label) {
  constexpr size_t kMaxLegacyLabelLength = 256;
  const bool has_control_char = std::any_of(label.begin(), label.end(), [](char c) {
    return std::iscntrl(static_cast<unsigned char>(c)) != 0;
  });
  if (!linuxcampam::isValidUsername(username) || label.empty() ||
      label.size() > kMaxLegacyLabelLength || has_control_char)
    return false;

  fs::path user_file = config.users_dir / (std::string(username) + ".json");
  auto j_opt = loadUserJsonSafe(user_file);
  if (!j_opt)
    return false;
  json j = std::move(*j_opt);

  bool removed = false;
  // Every type that the file has data for, not only those of the cameras: a
  // camera that is not configured now may be configured again.
  for (const std::string &type : storedDataTypes(j)) {
    const std::string emb_array_key = "embeddings_" + type;
    // embeddingArray() throws for a value that is not an array. Check first,
    // so that a malformed profile gives a failed removal, not an exception.
    if (j.contains(emb_array_key) && !j.at(emb_array_key).is_array()) {
      log_warn("Remove: malformed embeddings entry for camera type " + type);
      return false;
    }
    auto &arr = embeddingArray(j, type);
    for (auto it = arr.begin(); it != arr.end();) {
      if (tryGetEntryLabel(*it) == label) {
        it = arr.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }
    // A single old entry can be left next to the array. It is "default" too.
    if (label == "default" && j.erase("embedding_" + type) != 0) {
      removed = true;
    }
  }

  if (removed) {
    if (auto err = writeJsonAtomic(user_file, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)); !err.empty()) {
      log_error("Failed to write user file: " + err);
      return false;
    }
    log_info("Removed embedding '" + std::string(label) + "' for " + std::string(username));
  }
  return removed;
}

bool AuthEngine::testCameraAndAuth() {
  if (job_runner_) {
    return job_runner_(makeJobRequest(kCameraTestJob, "", "")).success;
  }
  if (!ensureModelsLoaded())
    return false;
  // The cameras may have changed since the last search.
  if (config.cameras_auto_detected &&
      (active_cameras.empty() || !missingSeenCamera().empty() ||
       activeCamerasChanged())) {
    redetectCameras();
  }
  bool any_ok = false;
  log_info("Testing " + std::to_string(active_cameras.size()) + " cameras.");

  for (auto &ac : active_cameras) {
    std::string id = ac.config.id;
    log_info("Testing Camera " + id + "...");
    cv::Mat frame = captureFrame(ac.cam.get());
    if (!frame.empty()) {
      log_info("Frame Props: " + std::to_string(frame.cols) + "x" +
               std::to_string(frame.rows) +
               " Type=" + std::to_string(frame.type()) +
               " Channels=" + std::to_string(frame.channels()));

      try {
        log_info("Running detector on frame...");
        cv::Mat faces;
        cv::Mat bgr = detectFaces(frame, faces);
        if (!bgr.empty()) {
          any_ok = true;
          if (faces.rows > 0) {
            log_info("Detected " + std::to_string(faces.rows) +
                     " faces on Camera " + id);
          } else {
            log_info("No faces detected on Camera " + id);
          }
        }
      } catch (const cv::Exception &e) {
        log_error("OpenCV Exception handling TEST_AUTH: " +
                  std::string(e.what()));
      } catch (const std::exception &e) {
        log_error("Exception handling TEST_AUTH: " + std::string(e.what()));
      } catch (...) {
        log_error("Unknown Exception handling TEST_AUTH");
      }
    } else {
      log_error("  -> Capture Failed.");
    }
  }

  return any_ok;
}

bool AuthEngine::isUserLockedOut(std::string_view username) {
  if (config.lockout_attempts <= 0)
    return false;

  std::scoped_lock lock(lockout_mutex_);
  if (auto it = lockout_map_.find(username); it != lockout_map_.end()) {
    const auto now = std::chrono::steady_clock::now();
    if (it->second.lockout_until !=
            std::chrono::steady_clock::time_point{} &&
        now >= it->second.lockout_until) {
      lockout_map_.erase(it);
      return false;
    }
    return now < it->second.lockout_until;
  }
  return false;
}

void AuthEngine::recordAuthAttempt(std::string_view username, bool success) {
  if (config.lockout_attempts <= 0)
    return;

  std::scoped_lock lock(lockout_mutex_);
  auto it = lockout_map_.find(username);

  if (success) {
    if (it != lockout_map_.end()) {
      it->second.failed_attempts = 0;
      it->second.lockout_until = {};
    }
  } else {
    const auto now = std::chrono::steady_clock::now();
    if (it == lockout_map_.end()) {
      it = lockout_map_.emplace(std::string(username), LockoutState{}).first;
    } else if (it->second.lockout_until !=
                   std::chrono::steady_clock::time_point{} &&
               now >= it->second.lockout_until) {
      it->second.failed_attempts = 0;
      it->second.lockout_until = {};
    }
    it->second.failed_attempts++;
    if (it->second.failed_attempts >= config.lockout_attempts) {
      it->second.lockout_until =
          now + std::chrono::seconds(config.lockout_duration_sec);
      log_warn(std::string(username) + " locked out");
    }
  }
}

const std::string &AuthEngine::getActiveProvider() const {
  return active_provider_;
}

std::string AuthEngine::getConfigString() const {
  std::string config_output = config.toString();

  // The verification worker loads the models, so its provider is the one in
  // use. This process knows it after the first verification.
  std::string provider =
      worker_provider_.empty() ? getActiveProvider() : worker_provider_;
  config_output +=
      "  Active Provider: " + (provider.empty() ? "None" : provider) + "\n\n";

  return config_output;
}
