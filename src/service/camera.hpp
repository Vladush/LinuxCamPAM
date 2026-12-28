#pragma once

#include "../common/device_validator.hpp"
#include "constants.hpp"
#include "icamera.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <opencv2/opencv.hpp>
#include <optional>
#include <string>
#include <string_view>

class ICameraSession {
public:
  ICameraSession() = default;
  virtual ~ICameraSession() = default;
  ICameraSession(const ICameraSession &) = delete;
  ICameraSession &operator=(const ICameraSession &) = delete;
  ICameraSession(ICameraSession &&) = delete;
  ICameraSession &operator=(ICameraSession &&) = delete;

  virtual bool open(std::string_view path) = 0;
  [[nodiscard]] virtual bool isOpened() const = 0;
  [[nodiscard]] virtual bool detectExposureSupport(std::string_view path) = 0;
  virtual bool read(cv::Mat &frame) = 0;
  virtual bool grab() = 0;
  [[nodiscard]] virtual double getProperty(int prop_id) const = 0;
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  virtual bool setProperty(int prop_id, double value) = 0;
  virtual void sleepMs(int ms) = 0;
};

class Camera : public ICamera {
public:
  using SessionFactory = std::function<std::unique_ptr<ICameraSession>()>;
  using DeviceResolver = std::function<
      std::optional<linuxcampam::CameraPathInfo>(std::string_view)>;

  explicit Camera(std::string_view device_path, bool is_ir = false,
                  const std::filesystem::path &ir_cmd_path = "",
                  SessionFactory session_factory = nullptr,
                  DeviceResolver device_resolver = nullptr);
  ~Camera() override = default;

  // Delete copy/move to enforce unique ownership (Rule of 5)
  Camera(const Camera &) = delete;
  Camera &operator=(const Camera &) = delete;
  Camera(Camera &&) = delete;
  Camera &operator=(Camera &&) = delete;

  void triggerIrEmitter() override;

  // Standard capture (for verification - fast)
  [[nodiscard]] cv::Mat capture() override;

  // Enhanced capture methods (for enrollment - quality)
  [[nodiscard]] cv::Mat
  captureAveraged(int num_frames = linuxcampam::CAMERA_AVERAGE_FRAMES) override;
  [[nodiscard]] cv::Mat
  captureHDR() override; // Multi-exposure, requires manual exposure support
  [[nodiscard]] cv::Mat
  captureEnrollment(std::string_view hdr_mode, bool use_averaging, int avg_frames) override;

  // Capability detection
  bool supportsManualExposure() const override {
    return supports_manual_exposure_;
  }

  void setSessionFactory(SessionFactory factory) {
    session_factory_ = std::move(factory);
  }

  void setIrEmitterTimeoutMs(int timeout_ms) {
    if (timeout_ms > 0) {
      ir_emitter_timeout_ms_ = timeout_ms;
    }
  }

  // A read that fails after this time or later ends the reads of the capture.
  void setReadStallMs(int stall_ms) {
    if (stall_ms > 0) {
      read_stall_ms_ = stall_ms;
    }
  }

  // False for the verification worker: the emitter then stays in the process
  // group of the worker, so the supervisor, which kills that group at the
  // deadline, also ends a hanging emitter. True (the default) gives the
  // emitter a group of its own.
  // Limit of false: when the emitter runs into its own timeout first (only
  // with a deadline above that timeout, as enrollment has), the emitter process
  // alone is killed. Processes that it started stay until the supervisor
  // next stops the worker.
  void setIrEmitterOwnProcessGroup(bool own_group) {
    ir_emitter_own_process_group_ = own_group;
  }

private:
  std::string raw_device_path_;
  std::string device_path;
  std::filesystem::path ir_emitter_path_;
  bool is_ir_camera = false;
  bool supports_manual_exposure_ = false;
  int ir_emitter_timeout_ms_ = linuxcampam::IR_EMITTER_TRIGGER_TIMEOUT_MS;
  int read_stall_ms_ = linuxcampam::CAMERA_READ_STALL_MS;
  bool ir_emitter_own_process_group_ = true;
  SessionFactory session_factory_;
  DeviceResolver device_resolver_;

  [[nodiscard]] std::unique_ptr<ICameraSession> createSession() const;
  [[nodiscard]] std::optional<linuxcampam::CameraPathInfo> resolveDevice() const;
  bool openAndWarmup(ICameraSession &session);
  cv::Mat captureSingleOnSession(ICameraSession &session);
  cv::Mat captureAverageOnSession(ICameraSession &session, int num_frames);
};
