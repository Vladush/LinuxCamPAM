#pragma once

#include "constants.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <opencv2/core.hpp>
#include <optional>
#include <string>
#include <vector>

namespace linuxcampam {

inline constexpr double kDefaultIrDarkFrameMean = 3.0;
inline constexpr double kDefaultMaxSaturationRatio = 0.02; // 2% clipping
inline constexpr int kSaturationPixelValue = 250;
inline constexpr int kDefaultMaxCandidateReads =
    static_cast<int>(MIN_BURST_CANDIDATES);
inline constexpr double kMinStrobeDelta = 8.0;
inline constexpr double kStableSpread = 4.0;

enum class AmbientSubtraction : std::uint8_t { Disabled, Enabled };

struct CapturePolicy {
  std::optional<int> max_reads = std::nullopt;
  AmbientSubtraction ambient_subtraction = AmbientSubtraction::Disabled;
  double dark_threshold = kDefaultIrDarkFrameMean;
  double max_saturation = kDefaultMaxSaturationRatio;
};

struct FrameMetrics {
  double mean_brightness = 0.0;
  double saturation_ratio = 0.0;
  bool is_lit = false;
  bool is_overexposed = false;
  double quality_score = 0.0;
};

enum class IlluminationClassification : std::uint8_t {
  Empty,
  SeparatedStrobe,
  StableContinuous,
  Ambiguous
};

struct Candidate {
  cv::Mat frame;
  FrameMetrics metrics;
};

struct CandidateBurst {
  std::vector<Candidate> candidates;
  bool complete = true;
  std::size_t dropped_reads = 0;
};

struct PhasePartition {
  IlluminationClassification classification = IlluminationClassification::Empty;
  std::vector<Candidate> lit_candidates;
  std::vector<Candidate> dark_candidates;
};

struct LitFrameCollection {
  std::vector<cv::Mat> frames;
  std::string reason;
};

// Pure function: partitions candidate frames into illuminated and ambient phases.
// Distinguishes separated strobe, stable continuous, and ambiguous illumination.
// Fails closed (empty lit_candidates) on ambiguous bursts.
[[nodiscard]] PhasePartition partitionCandidates(
    const std::vector<Candidate> &candidates,
    double dark_threshold = kDefaultIrDarkFrameMean);

struct IrFramePair {
  cv::Mat lit{};
  cv::Mat dark{};
  bool has_dark = false;
  // Why there is no lit frame; empty when there is one.
  std::string reason{};
};

// Pure function: subtracts ambient dark frame from illuminated lit frame using saturating subtraction.
// Returns a clone of lit_frame if dark_frame is empty, invalid, or mismatched.
[[nodiscard]] cv::Mat subtractAmbient(const cv::Mat &lit_frame,
                                      const cv::Mat &dark_frame);

// Evaluates exposure and illumination metrics for a frame.
// Supports 1-channel (GREY), 3-channel (BGR), and 4-channel (BGRA) 8U/32F frames.
[[nodiscard]] FrameMetrics evaluateFrame(const cv::Mat &frame,
                                         const CapturePolicy &policy = {});

using FrameReader = std::function<bool(cv::Mat &)>;

// Reads a burst of frames, evaluating metrics and tracking read completeness.
// Incomplete bursts fail closed; transient-drop retries happen at the Camera session layer.
[[nodiscard]] CandidateBurst readCandidateBurst(
    const FrameReader &reader, const CapturePolicy &policy = {});

// Reads candidate frames and retains both the best lit frame (IR_ON) and ambient frame (IR_OFF).
[[nodiscard]] IrFramePair selectBestLitPair(const FrameReader &reader,
                                            const CapturePolicy &policy = {});

// Reads consecutive frames to capture at least one IR_ON phase.
// Selects the best non-overexposed lit frame and optionally subtracts ambient IR.
// A frame counts as overexposed when more than max_saturation of its pixels
// (2 % by default) are at kSaturationPixelValue or above.
// On failure *reason, when given, says why no frame was selected.
[[nodiscard]] cv::Mat selectBestLitFrame(const FrameReader &reader,
                                         const CapturePolicy &policy = {},
                                         std::string *reason = nullptr);

// Collects wanted_frames valid, non-overexposed illuminated frames with a structured reason on failure.
// Incomplete bursts fail closed by design; Camera::captureAverageOnSession() retries once on failure.
[[nodiscard]] LitFrameCollection collectLitFramesResult(
    const FrameReader &reader, int wanted_frames,
    const CapturePolicy &policy = {});

// Convenience wrapper returning collected frames (empty on failure).
[[nodiscard]] std::vector<cv::Mat> collectLitFrames(
    const FrameReader &reader, int wanted_frames,
    const CapturePolicy &policy = {});

// Averages a collection of valid, uniformly sized/typed frames. Returns empty on mismatch.
[[nodiscard]] cv::Mat averageFrames(const std::vector<cv::Mat> &frames);

} // namespace linuxcampam
