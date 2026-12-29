#include "camera.hpp"
#include "camera_frames.hpp"
#include "constants.hpp"
#include "logger.hpp"
#include "utils.hpp"
#include "../common/device_validator.hpp"
#include "../common/spawn_guards.hpp"
#include <array>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <filesystem>
#include <linux/videodev2.h>
#include <opencv2/core/utils/logger.hpp>
#include <opencv2/photo.hpp>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

// Required for posix_spawn environment inheritance
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern char **environ;

namespace {
using linuxcampam::FileDescriptor;
constexpr int kMsPerSecond = 1000;

class DefaultCameraSession : public ICameraSession {
public:
  DefaultCameraSession() = default;
  ~DefaultCameraSession() override = default;
  DefaultCameraSession(const DefaultCameraSession &) = delete;
  DefaultCameraSession &operator=(const DefaultCameraSession &) = delete;
  DefaultCameraSession(DefaultCameraSession &&) = delete;
  DefaultCameraSession &operator=(DefaultCameraSession &&) = delete;

  bool open(std::string_view path) override {
    if (!linuxcampam::isStandardVideoDeviceString(path)) {
      return false;
    }
    const std::string path_str(path);
    struct stat st {};
    if (stat(path_str.c_str(), &st) != 0 || !S_ISCHR(st.st_mode)) {
      return false;
    }
    return cap_.open(path_str, cv::CAP_V4L2);
  }

  [[nodiscard]] bool isOpened() const override {
    return cap_.isOpened();
  }

  [[nodiscard]] bool detectExposureSupport(std::string_view path) override {
    FileDescriptor fd_wrapper(::open(std::string(path).c_str(),
                                     O_RDWR | O_CLOEXEC | O_NONBLOCK |
                                         O_NOFOLLOW));
    if (!fd_wrapper.isValid())
      return false;

    struct stat st {};
    if (fstat(fd_wrapper.get(), &st) != 0 || !S_ISCHR(st.st_mode)) {
      return false;
    }

    struct v4l2_queryctrl queryctrl = {};
    queryctrl.id = V4L2_CID_EXPOSURE_ABSOLUTE;
    bool supported =
        (ioctl(fd_wrapper.get(), VIDIOC_QUERYCTRL, &queryctrl) == 0) &&
        !(queryctrl.flags & V4L2_CTRL_FLAG_DISABLED);
    return supported;
  }

  bool read(cv::Mat &frame) override {
    return cap_.read(frame);
  }

  bool grab() override {
    return cap_.grab();
  }

  [[nodiscard]] double getProperty(int prop_id) const override {
    return cap_.get(prop_id);
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  bool setProperty(int prop_id, double value) override {
    return cap_.set(prop_id, value);
  }

  void sleepMs(int ms) override {
    if (ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
  }

private:
  cv::VideoCapture cap_;
};

// Ends the reads of one capture after a stall. A camera that sends no frames
// any more makes every read wait for the timeout of the capture library,
// which is several seconds, and the capture loops read dozens of frames. A
// read that fails at once, such as a damaged first frame, is not a stall: the
// loops go on after it.
class StallGuardSession : public ICameraSession {
public:
  StallGuardSession(std::unique_ptr<ICameraSession> inner,
                    std::chrono::milliseconds stall_limit)
      : inner_(std::move(inner)), stall_limit_(stall_limit) {}
  ~StallGuardSession() override = default;
  StallGuardSession(const StallGuardSession &) = delete;
  StallGuardSession &operator=(const StallGuardSession &) = delete;
  StallGuardSession(StallGuardSession &&) = delete;
  StallGuardSession &operator=(StallGuardSession &&) = delete;

  bool open(std::string_view path) override { return inner_->open(path); }

  [[nodiscard]] bool isOpened() const override { return inner_->isOpened(); }

  [[nodiscard]] bool detectExposureSupport(std::string_view path) override {
    return inner_->detectExposureSupport(path);
  }

  bool read(cv::Mat &frame) override {
    if (stalled_) {
      frame.release();
      return false;
    }
    const auto start = Clock::now();
    const bool ok = inner_->read(frame);
    noteRead(ok, start);
    return ok;
  }

  bool grab() override {
    if (stalled_) {
      return false;
    }
    const auto start = Clock::now();
    const bool ok = inner_->grab();
    noteRead(ok, start);
    return ok;
  }

  [[nodiscard]] double getProperty(int prop_id) const override {
    return inner_->getProperty(prop_id);
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  bool setProperty(int prop_id, double value) override {
    return inner_->setProperty(prop_id, value);
  }

  void sleepMs(int ms) override { inner_->sleepMs(ms); }

private:
  using Clock = std::chrono::steady_clock;

  void noteRead(bool ok, Clock::time_point start) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - start);
    if (ok || elapsed < stall_limit_) {
      return;
    }
    stalled_ = true;
    log_warn("[Camera] A read failed after " + std::to_string(elapsed.count()) +
             " ms. The camera has stalled; this capture reads no more frames.");
  }

  std::unique_ptr<ICameraSession> inner_;
  std::chrono::milliseconds stall_limit_;
  bool stalled_ = false;
};

class ExposureRestoreGuard {
public:
  // NOLINTBEGIN(bugprone-easily-swappable-parameters)
  ExposureRestoreGuard(ICameraSession &session, const std::string &device_path,
                       double original_auto_exp, double original_exp,
                       bool &supports_manual_exposure)
      : session_(session),
        device_path_(device_path),
        original_auto_exp_(original_auto_exp),
        original_exp_(original_exp),
        supports_manual_exposure_(supports_manual_exposure) {}
  // NOLINTEND(bugprone-easily-swappable-parameters)

  ~ExposureRestoreGuard() noexcept {
    bool restored = true;
    try {
      if (!session_.setProperty(cv::CAP_PROP_AUTO_EXPOSURE, original_auto_exp_)) {
        log_warn("[Camera] Failed to restore auto-exposure on " + device_path_);
        restored = false;
      }
      // A failed read of the control gives -1 (or 0). Writing that back would
      // set a wrong exposure, so only a positive value is restored.
      if (std::isfinite(original_exp_) && original_exp_ > 0.0 &&
          !session_.setProperty(cv::CAP_PROP_EXPOSURE, original_exp_)) {
        log_warn("[Camera] Failed to restore exposure value on " + device_path_);
        restored = false;
      }
    } catch (const std::exception &e) {
      log_warn("[Camera] Exception restoring exposure on " + device_path_ +
               ": " + e.what());
      restored = false;
    } catch (...) {
      log_warn("[Camera] Unknown exception restoring exposure on " + device_path_);
      restored = false;
    }
    if (!restored) {
      supports_manual_exposure_ = false;
    }
  }

  ExposureRestoreGuard(const ExposureRestoreGuard &) = delete;
  ExposureRestoreGuard &operator=(const ExposureRestoreGuard &) = delete;
  ExposureRestoreGuard(ExposureRestoreGuard &&) = delete;
  ExposureRestoreGuard &operator=(ExposureRestoreGuard &&) = delete;

private:
  ICameraSession &session_;
  const std::string &device_path_;
  double original_auto_exp_;
  double original_exp_;
  bool &supports_manual_exposure_;
};

void drainWarmupFrames(ICameraSession &session) {
  cv::Mat frame;
  for (int i = 0; i < linuxcampam::CAMERA_WARMUP_FRAMES; ++i) {
    (void)session.read(frame);
  }
  session.sleepMs(linuxcampam::CAMERA_WARMUP_DELAY_MS);
  for (int i = 0; i < linuxcampam::CAMERA_DRAIN_GRAB_COUNT; ++i) {
    (void)session.grab();
  }
}

} // namespace

void Camera::triggerIrEmitter() {
  log_info("[Camera] Triggering IR emitter");

  const std::string emitter_path = ir_emitter_path_.string();
  if (!linuxcampam::isSafeExecutablePath(emitter_path)) {
    log_error("[Camera] IR emitter path is not a safe executable: " +
              emitter_path);
    return;
  }

  linuxcampam::spawn::SpawnFileActionsGuard actions;
  linuxcampam::spawn::SpawnAttrGuard attr;
  if (!actions.init() || !attr.init()) {
    log_error("[Camera] Failed to initialize posix_spawn attributes for IR emitter");
    return;
  }

  int setup_err = posix_spawn_file_actions_addopen(
      actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  if (setup_err == 0) {
    setup_err = posix_spawn_file_actions_addopen(
        actions.get(), STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  }
  if (setup_err == 0) {
    setup_err = posix_spawn_file_actions_addopen(
        actions.get(), STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  }
  if (setup_err == 0) {
    setup_err =
        linuxcampam::spawn::addCloseFrom(actions.get(), STDERR_FILENO + 1);
  }
  // With a process group of its own the whole emitter can be killed at the
  // timeout. Without one it stays in the group of this process, and whoever
  // kills that group (the supervisor of the verification worker) ends it too.
  if (setup_err == 0 && ir_emitter_own_process_group_) {
    setup_err = posix_spawnattr_setflags(attr.get(), POSIX_SPAWN_SETPGROUP);
    if (setup_err == 0) {
      setup_err = posix_spawnattr_setpgroup(attr.get(), 0);
    }
  }
  if (setup_err != 0) {
    log_error("[Camera] Failed to configure posix_spawn for IR emitter: " +
              std::system_category().message(setup_err));
    return;
  }

  pid_t pid = -1;
  std::string cmd = "run";
  std::string path_str = emitter_path;
  std::array<char *, 3> args = {path_str.data(), cmd.data(), nullptr};

  int status = posix_spawn(&pid, path_str.c_str(), actions.get(), attr.get(),
                           args.data(), environ);

  if (status == 0 && pid > 0) {
    const int ir_timeout_ms = ir_emitter_timeout_ms_;
    // In the group of this process only the emitter itself may be killed.
    const pid_t kill_target = ir_emitter_own_process_group_ ? -pid : pid;
    int wait_status = 0;

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    FileDescriptor pidfd(static_cast<int>(syscall(SYS_pidfd_open, pid, 0)));
    if (pidfd.isValid()) {
      struct pollfd pfd = {};
      pfd.fd = pidfd.get();
      pfd.events = POLLIN;
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(ir_timeout_ms);
      int ret = poll(&pfd, 1, ir_timeout_ms);
      while (ret < 0 && errno == EINTR) {
        const int remaining = linuxcampam::poll_remaining_ms(
            deadline, std::chrono::steady_clock::now());
        if (remaining == 0) {
          ret = 0;
          break;
        }
        ret = poll(&pfd, 1, remaining);
      }
      if (ret == 0) {
        log_error("[Camera] IR emitter timed out; killing it.");
        (void)kill(kill_target, SIGKILL);
      }
      while (waitpid(pid, &wait_status, 0) == -1 && errno == EINTR) {}
    } else {
      log_warn("[Camera] pidfd_open failed; falling back to sleep-poll.");
      constexpr int POLL_INTERVAL_MS = 100;
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(ir_timeout_ms);
      bool exited = false;
      while (true) {
        const pid_t w = waitpid(pid, &wait_status, WNOHANG);
        if (w == pid) {
          exited = true;
          break;
        }
        if (w == -1 && errno != EINTR) {
          wait_status = -1;
          exited = true;
          break;
        }
        const int remaining = linuxcampam::poll_remaining_ms(
            deadline, std::chrono::steady_clock::now());
        if (remaining <= 0) {
          break;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(std::min(remaining, POLL_INTERVAL_MS)));
      }
      if (!exited) {
        log_error("[Camera] IR emitter timed out; killing it.");
        (void)kill(kill_target, SIGKILL);
        while (waitpid(pid, &wait_status, 0) == -1 && errno == EINTR) {}
      }
    }

    if (wait_status != -1 && WIFEXITED(wait_status)) {
      log_info("[Camera] IR emitter exited with code: " +
               std::to_string(WEXITSTATUS(wait_status)));
    } else {
      log_error("[Camera] IR emitter terminated abnormally.");
    }
  } else {
    std::ostringstream oss;
    oss << "[Camera] posix_spawn failed for " << emitter_path << ": "
        << std::system_category().message(status) << " (" << status << ")";
    log_error(oss.str());
  }
}

Camera::Camera(std::string_view device_path, bool is_ir,
               const fs::path &ir_cmd_path, SessionFactory session_factory,
               DeviceResolver device_resolver)
    : raw_device_path_(device_path),
      device_path(device_path),
      is_ir_camera(is_ir),
      session_factory_(std::move(session_factory)),
      device_resolver_(std::move(device_resolver)) {
  if (ir_cmd_path.empty()) {
    ir_emitter_path_ = linuxcampam::IR_EMITTER_PATH;
  } else {
    ir_emitter_path_ = ir_cmd_path;
  }
  cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_ERROR);

  // Construction checks syntax only. Resolve devices at capture time.
  if (!linuxcampam::isValidCameraPath(raw_device_path_)) {
    log_error("[Camera] Invalid camera device path: " + raw_device_path_);
  }
}

std::unique_ptr<ICameraSession> Camera::createSession() const {
  std::unique_ptr<ICameraSession> session;
  if (session_factory_) {
    session = session_factory_();
  } else {
    session = std::make_unique<DefaultCameraSession>();
  }
  if (!session) {
    return nullptr;
  }
  return std::make_unique<StallGuardSession>(
      std::move(session), std::chrono::milliseconds(read_stall_ms_));
}

std::optional<linuxcampam::CameraPathInfo> Camera::resolveDevice() const {
  if (!linuxcampam::isValidCameraPath(raw_device_path_)) {
    return std::nullopt;
  }

  auto resolved = device_resolver_
                      ? device_resolver_(raw_device_path_)
                      : linuxcampam::resolveCameraPath(raw_device_path_, true);
  if (!resolved) {
    return std::nullopt;
  }

  const auto canonical_id =
      linuxcampam::extractVideoDeviceId(resolved->canonical_path);
  if (!canonical_id || *canonical_id < 0 ||
      *canonical_id != resolved->device_id) {
    return std::nullopt;
  }
  return resolved;
}

bool Camera::openAndWarmup(ICameraSession &session) {
  // Never reuse identity or capability from a previous capture session.
  device_path = raw_device_path_;
  supports_manual_exposure_ = false;
  bool opened_this_session = false;

  for (int attempt = 0; attempt < linuxcampam::CAPTURE_RETRY_ATTEMPTS; ++attempt) {
    const auto resolved = resolveDevice();
    if (resolved && session.open(resolved->canonical_path) &&
        session.isOpened()) {
      device_path = resolved->canonical_path;
      opened_this_session = true;
      break;
    }
    if (attempt + 1 < linuxcampam::CAPTURE_RETRY_ATTEMPTS) {
      log_warn("[Camera] Device unavailable or busy. Retrying (" +
               std::to_string(attempt + 1) + "/" +
               std::to_string(linuxcampam::CAPTURE_RETRY_ATTEMPTS) + ")...");
      session.sleepMs(linuxcampam::CAPTURE_RETRY_DELAY_S * kMsPerSecond);
    }
  }

  if (!opened_this_session) {
    return false;
  }

  supports_manual_exposure_ = session.detectExposureSupport(device_path);
  if (is_ir_camera) {
    triggerIrEmitter();
    session.sleepMs(linuxcampam::IR_TRIGGER_DELAY_MS);
  }
  return true;
}

cv::Mat Camera::capture() {
  auto session = createSession();
  if (!session) {
    log_error("[Camera] Failed to create capture session");
    return cv::Mat();
  }
  if (!openAndWarmup(*session)) {
    log_error("[Camera] Failed to open " + device_path);
    return cv::Mat();
  }

  drainWarmupFrames(*session);
  return captureSingleOnSession(*session);
}

cv::Mat Camera::captureAveraged(int num_frames) {
  if (num_frames <= 1) {
    return capture();
  }

  auto session = createSession();
  if (!session) {
    log_error("[Camera] Failed to create capture session for averaging");
    return cv::Mat();
  }
  if (!openAndWarmup(*session)) {
    log_error("[Camera] Failed to open for averaging " + device_path);
    return cv::Mat();
  }

  drainWarmupFrames(*session);
  return captureAverageOnSession(*session, num_frames);
}

cv::Mat Camera::captureEnrollment(std::string_view hdr_mode, bool use_averaging,
                                  int avg_frames) {
  auto session = createSession();
  if (!session) {
    log_error("[Camera] Failed to create capture session for enrollment");
    return cv::Mat();
  }
  if (!openAndWarmup(*session)) {
    log_error("[Camera] Failed to open for enrollment capture: " + device_path);
    return cv::Mat();
  }

  drainWarmupFrames(*session);

  bool is_hdr_explicit = (hdr_mode == "on" || hdr_mode == "true");
  bool is_hdr_auto = (hdr_mode == "auto");

  bool do_hdr = false;
  if (is_hdr_explicit) {
    if (supports_manual_exposure_) {
      do_hdr = true;
    } else if (use_averaging && avg_frames > 1) {
      log_warn("[Camera] Explicit HDR requested ('on'), but manual exposure unsupported on " +
               device_path + "; falling back to averaging (" + std::to_string(avg_frames) + " frames)");
    } else {
      log_warn("[Camera] Explicit HDR requested ('on'), but manual exposure unsupported on " +
               device_path + "; falling back to standard single capture");
    }
  } else if (is_hdr_auto) {
    if (supports_manual_exposure_) {
      do_hdr = true;
    } else if (use_averaging && avg_frames > 1) {
      log_info("[Camera] HDR auto: manual exposure unsupported on " + device_path +
               "; using configured averaging (" + std::to_string(avg_frames) + " frames)");
    } else {
      log_info("[Camera] HDR auto: manual exposure unsupported on " + device_path +
               "; using standard single capture");
    }
  }

  if (do_hdr) {
    const double original_auto_exp = session->getProperty(cv::CAP_PROP_AUTO_EXPOSURE);
    const double original_exp = session->getProperty(cv::CAP_PROP_EXPOSURE);

    constexpr double kV4l2ExposureManual = 1.0;
    if (!session->setProperty(cv::CAP_PROP_AUTO_EXPOSURE,
                              kV4l2ExposureManual)) {
      log_warn("[Camera] Failed to set manual exposure mode on " + device_path);
    } else {
      ExposureRestoreGuard restore_guard(
          *session, device_path, original_auto_exp, original_exp,
          supports_manual_exposure_);
      try {
        std::vector<cv::Mat> exposures;
        const std::array<int, 3> exp_values = {
            linuxcampam::HDR_EXPOSURE_1,
            linuxcampam::HDR_EXPOSURE_2,
            linuxcampam::HDR_EXPOSURE_3};

        bool exposure_failed = false;
        cv::Mat frame;
        // Why the last IR exposure without a frame gave none.
        std::string ir_reason;
        for (int exp : exp_values) {
          if (!session->setProperty(cv::CAP_PROP_EXPOSURE, exp)) {
            log_warn("[Camera] Failed to set exposure value " +
                     std::to_string(exp) + " on " + device_path);
            exposure_failed = true;
            break;
          }
          session->sleepMs(linuxcampam::HDR_SETTLE_MS);

          for (int j = 0; j < linuxcampam::CAMERA_DRAIN_GRAB_COUNT; ++j) {
            (void)session->grab();
          }

          cv::Mat exp_frame;
          if (is_ir_camera) {
            auto reader = [&session](cv::Mat &out) {
              return session->read(out);
            };
            linuxcampam::CapturePolicy policy;
            policy.max_reads = linuxcampam::HDR_CANDIDATE_READS;
            std::string attempt_reason;
            for (int attempt = 0;
                 attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS && exp_frame.empty();
                 ++attempt) {
              exp_frame = linuxcampam::selectBestLitFrame(reader, policy,
                                                          &attempt_reason);
            }
            if (exp_frame.empty()) {
              ir_reason = attempt_reason;
            }
          } else {
            frame.release();
            if (session->read(frame) && !frame.empty()) {
              exp_frame = frame.clone();
            }
          }
          if (!exp_frame.empty()) {
            exposures.push_back(std::move(exp_frame));
          }
        }

        if (!exposure_failed &&
            exposures.size() >= static_cast<size_t>(linuxcampam::MIN_HDR_EXPOSURES)) {
          cv::Ptr<cv::MergeMertens> merge = cv::createMergeMertens();
          cv::Mat hdr;
          merge->process(exposures, hdr);
          cv::Mat result;
          hdr.convertTo(result, CV_8U, linuxcampam::HDR_BIT_DEPTH);
          log_info("[Camera] HDR merged " + std::to_string(exposures.size()) +
                   " exposures on " + device_path);
          return result;
        }
        const std::string why =
            (exposure_failed || ir_reason.empty()) ? std::string()
                                                   : " (" + ir_reason + ")";
        log_warn("[Camera] HDR capture failed to collect sufficient exposures" +
                 why + " on " + device_path);
      } catch (const cv::Exception &e) {
        log_warn("[Camera] OpenCV error during HDR capture on " + device_path +
                 ": " + e.what());
      } catch (const std::exception &e) {
        log_warn("[Camera] Error during HDR capture on " + device_path +
                 ": " + e.what());
      }
    }
  }

  if (use_averaging && avg_frames > 1) {
    return captureAverageOnSession(*session, avg_frames);
  }

  return captureSingleOnSession(*session);
}

cv::Mat Camera::captureSingleOnSession(ICameraSession &session) {
  if (!is_ir_camera) {
    for (int attempt = 0; attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS;
         ++attempt) {
      cv::Mat frame;
      if (session.read(frame) && !frame.empty()) {
        return frame.clone();
      }
    }
    return cv::Mat();
  }

  auto reader = [&session](cv::Mat &out) {
    return session.read(out);
  };
  std::string last_reason;
  for (int attempt = 0; attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS; ++attempt) {
    cv::Mat best = linuxcampam::selectBestLitFrame(reader, {}, &last_reason);
    if (!best.empty()) {
      return best;
    }
    if (attempt + 1 < linuxcampam::IR_BURST_RETRY_ATTEMPTS) {
      log_warn("[Camera] IR burst failed (" + last_reason + ") on " +
               device_path + "; retrying once...");
    }
  }
  // The reason matters: "All frames dark" points at the emitter, "All lit
  // frames overexposed" at the exposure.
  log_warn("[Camera] IR capture rejected (" + last_reason + ") on " +
           device_path);
  return cv::Mat();
}

cv::Mat Camera::captureAverageOnSession(ICameraSession &session, int num_frames) {
  std::vector<cv::Mat> frames_to_average;
  if (is_ir_camera) {
    auto reader = [&session](cv::Mat &out) {
      return session.read(out);
    };
    std::string last_reason;
    for (int attempt = 0; attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS; ++attempt) {
      auto collection = linuxcampam::collectLitFramesResult(reader, num_frames);
      if (collection.frames.size() >= static_cast<size_t>(num_frames)) {
        frames_to_average = std::move(collection.frames);
        break;
      }
      last_reason = collection.reason;
      if (attempt + 1 < linuxcampam::IR_BURST_RETRY_ATTEMPTS) {
        log_warn("[Camera] IR averaging burst failed (" + last_reason + ") on " +
                 device_path + "; retrying once...");
      }
    }
    if (frames_to_average.empty() && !last_reason.empty()) {
      log_warn("[Camera] IR averaging rejected (" + last_reason + ") on " +
               device_path);
    }
  } else {
    frames_to_average.reserve(static_cast<size_t>(num_frames));
    cv::Mat frame;
    for (int i = 0; i < num_frames; ++i) {
      frame.release();
      if (session.read(frame) && !frame.empty()) {
        frames_to_average.push_back(frame.clone());
      }
    }
  }

  if (frames_to_average.size() >= static_cast<size_t>(num_frames)) {
    cv::Mat averaged = linuxcampam::averageFrames(frames_to_average);
    if (averaged.empty()) {
      log_warn("[Camera] Failed to average incompatible frames on " + device_path);
      return cv::Mat();
    }
    log_info("[Camera] Averaged " + std::to_string(frames_to_average.size()) +
             " frames on " + device_path);
    return averaged;
  }

  log_warn("[Camera] Failed to collect sufficient frames for averaging (" +
           std::to_string(frames_to_average.size()) + "/" +
           std::to_string(num_frames) + ") on " + device_path);
  return cv::Mat();
}

cv::Mat Camera::captureHDR() {
  return captureEnrollment("on", true, linuxcampam::CAMERA_AVERAGE_FRAMES);
}
