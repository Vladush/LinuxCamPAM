#pragma once

#include "constants.hpp"

#include <opencv2/opencv.hpp>
#include <string_view>

class ICamera {
public:
  virtual ~ICamera() = default;

  // Rule of 5
  ICamera() = default;
  ICamera(const ICamera &) = delete;
  ICamera &operator=(const ICamera &) = delete;
  ICamera(ICamera &&) = delete;
  ICamera &operator=(ICamera &&) = delete;

  virtual void triggerIrEmitter() = 0;

  // Standard capture (for verification - fast)
  [[nodiscard]] virtual cv::Mat capture() = 0;

  // Enhanced capture methods (for enrollment - quality)
  [[nodiscard]] virtual cv::Mat
  captureAveraged(int num_frames = linuxcampam::CAMERA_AVERAGE_FRAMES) = 0;
  [[nodiscard]] virtual cv::Mat captureHDR() = 0; // Multi-exposure

  // Capability detection
  [[nodiscard]] virtual bool supportsManualExposure() const = 0;

  // Unified enrollment capture that resolves HDR and averaging on the active session
  [[nodiscard]] virtual cv::Mat
  captureEnrollment(std::string_view hdr_mode, bool use_averaging, int avg_frames) {
    if (hdr_mode == "on" || hdr_mode == "true" ||
        (hdr_mode == "auto" && supportsManualExposure())) {
      return captureHDR();
    }
    if (use_averaging) {
      return captureAveraged(avg_frames);
    }
    return capture();
  }
};
