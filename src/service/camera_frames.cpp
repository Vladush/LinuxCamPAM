#include "camera_frames.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <opencv2/imgproc.hpp>
#include <utility>

namespace linuxcampam {

namespace {
constexpr double kRgbChannelCount = 3.0;
constexpr double kSaturationPenaltyScale = 50.0;
constexpr double kTargetMidtoneBrightness = 60.0;
constexpr double kMinExposureScore = 0.1;
constexpr double kMaxBrightnessDistance = 120.0;
constexpr double kMidpointDivisor = 2.0;

int boundedBurstReads(int requested_reads) {
  return std::min(requested_reads, static_cast<int>(MAX_BURST_CANDIDATES));
}

const Candidate *findDarkestCandidate(const std::vector<Candidate> &dark_candidates) {
  if (dark_candidates.empty()) {
    return nullptr;
  }
  const auto it = std::min_element(
      dark_candidates.begin(), dark_candidates.end(),
      [](const Candidate &a, const Candidate &b) {
        return a.metrics.mean_brightness < b.metrics.mean_brightness;
      });
  return (it != dark_candidates.end()) ? &(*it) : nullptr;
}
} // namespace

cv::Mat subtractAmbient(const cv::Mat &lit_frame, const cv::Mat &dark_frame) {
  if (lit_frame.empty()) {
    return {};
  }
  if (dark_frame.empty() || lit_frame.size() != dark_frame.size()) {
    return lit_frame.clone();
  }

  cv::Mat matched_dark = dark_frame;
  if (lit_frame.channels() != dark_frame.channels()) {
    if (lit_frame.channels() == 3 && dark_frame.channels() == 1) {
      cv::cvtColor(dark_frame, matched_dark, cv::COLOR_GRAY2BGR);
    } else if (lit_frame.channels() == 1 && dark_frame.channels() == 3) {
      cv::cvtColor(dark_frame, matched_dark, cv::COLOR_BGR2GRAY);
    } else {
      return lit_frame.clone();
    }
  }

  if (matched_dark.type() != lit_frame.type()) {
    matched_dark.convertTo(matched_dark, lit_frame.type());
  }

  const double lit_mean = evaluateFrame(lit_frame).mean_brightness;
  const double dark_mean = evaluateFrame(matched_dark).mean_brightness;
  if (dark_mean >= lit_mean) {
    return lit_frame.clone();
  }

  cv::Mat diff;
  cv::subtract(lit_frame, matched_dark, diff);
  cv::max(diff, cv::Scalar::all(0), diff);
  return diff;
}

FrameMetrics evaluateFrame(const cv::Mat &frame, const CapturePolicy &policy) {
  const int cn = frame.channels();
  const int depth = frame.depth();
  if (frame.empty() || (cn != 1 && cn != 3 && cn != 4) ||
      (depth != CV_8U && depth != CV_32F)) {
    return {};
  }

  FrameMetrics m;
  const cv::Scalar mean_val = cv::mean(frame);
  std::array<double, 4> means{};
  std::copy(std::begin(mean_val.val), std::end(mean_val.val), means.begin());

  if (cn == 1) {
    m.mean_brightness = means.at(0);
  } else {
    m.mean_brightness =
        (means.at(0) + means.at(1) + means.at(2)) / kRgbChannelCount;
  }

  if (!std::isfinite(m.mean_brightness)) {
    return {};
  }

  m.is_lit = (m.mean_brightness >= policy.dark_threshold);

  const std::size_t total_pixels =
      static_cast<std::size_t>(frame.rows) * static_cast<std::size_t>(frame.cols);
  if (total_pixels > 0) {
    cv::Mat gray;
    if (cn == 1) {
      gray = frame;
    } else if (cn == 3) {
      cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
    } else {
      cv::cvtColor(frame, gray, cv::COLOR_BGRA2GRAY);
    }

    const int sat_pixels = cv::countNonZero(gray >= kSaturationPixelValue);
    m.saturation_ratio =
        static_cast<double>(sat_pixels) / static_cast<double>(total_pixels);
    m.is_overexposed = (m.saturation_ratio > policy.max_saturation);
  }

  if (!m.is_lit) {
    m.quality_score = 0.0;
  } else {
    const double saturation_penalty =
        1.0 / (1.0 + (m.saturation_ratio * kSaturationPenaltyScale));
    const double distance_from_target =
        std::abs(m.mean_brightness - kTargetMidtoneBrightness);
    const double exposure_score = std::max(
        kMinExposureScore, 1.0 - (distance_from_target / kMaxBrightnessDistance));
    m.quality_score = saturation_penalty * exposure_score;
  }

  return m;
}

CandidateBurst readCandidateBurst(const FrameReader &reader,
                                  const CapturePolicy &policy) {
  CandidateBurst burst;
  const int raw_reads = policy.max_reads.value_or(kDefaultMaxCandidateReads);
  if (!reader || raw_reads <= 0) {
    burst.complete = false;
    return burst;
  }
  const int bounded_reads = boundedBurstReads(raw_reads);
  burst.candidates.reserve(static_cast<std::size_t>(bounded_reads));

  cv::Size expected_size;
  int expected_type = -1;

  for (int i = 0; i < bounded_reads; ++i) {
    cv::Mat frame;
    if (!reader(frame) || frame.empty()) {
      burst.complete = false;
      ++burst.dropped_reads;
      continue;
    }
    if (expected_type == -1) {
      expected_size = frame.size();
      expected_type = frame.type();
    } else if (frame.size() != expected_size || frame.type() != expected_type) {
      burst.complete = false;
      ++burst.dropped_reads;
      continue;
    }
    FrameMetrics m = evaluateFrame(frame, policy);
    burst.candidates.push_back({frame.clone(), m});
  }
  return burst;
}

PhasePartition partitionCandidates(const std::vector<Candidate> &candidates,
                                   double dark_threshold) {
  PhasePartition result;
  if (candidates.empty()) {
    result.classification = IlluminationClassification::Empty;
    return result;
  }

  double min_b = std::numeric_limits<double>::infinity();
  double max_b = -std::numeric_limits<double>::infinity();
  for (const auto &cand : candidates) {
    min_b = std::min(min_b, cand.metrics.mean_brightness);
    max_b = std::max(max_b, cand.metrics.mean_brightness);
  }

  if (max_b < dark_threshold) {
    result.classification = IlluminationClassification::Empty;
    return result;
  }

  const double delta = max_b - min_b;

  std::vector<double> sorted_b;
  sorted_b.reserve(candidates.size());
  std::transform(candidates.begin(), candidates.end(),
                 std::back_inserter(sorted_b),
                 [](const Candidate &c) { return c.metrics.mean_brightness; });
  std::sort(sorted_b.begin(), sorted_b.end());

  const std::size_t n = sorted_b.size();
  const std::size_t min_cluster_size = (n >= 4) ? 2 : 1;

  double best_gap = -1.0;
  double best_threshold = 0.0;

  for (std::size_t k = min_cluster_size; k + min_cluster_size <= n; ++k) {
    const double max_low = sorted_b.at(k - 1);
    const double min_low = sorted_b.front();
    const double min_high = sorted_b.at(k);
    const double max_high = sorted_b.back();
    const double gap = min_high - max_low;
    const double spread_low = max_low - min_low;
    const double spread_high = max_high - min_high;

    const bool compact_groups =
        (spread_low <= kStableSpread) && (spread_high <= kStableSpread);

    if (compact_groups && gap >= kMinStrobeDelta && min_high >= dark_threshold) {
      if (gap > best_gap) {
        best_gap = gap;
        best_threshold = (max_low + min_high) / kMidpointDivisor;
      }
    }
  }

  if (best_gap >= kMinStrobeDelta) {
    result.classification = IlluminationClassification::SeparatedStrobe;
    for (const auto &cand : candidates) {
      if (cand.metrics.mean_brightness >= best_threshold) {
        result.lit_candidates.push_back(cand);
      } else {
        result.dark_candidates.push_back(cand);
      }
    }
    return result;
  }

  // A single frame cannot prove temporal illumination stability.
  if (n >= 2 && delta <= kStableSpread && min_b >= dark_threshold) {
    result.classification = IlluminationClassification::StableContinuous;
    result.lit_candidates = candidates;
    return result;
  }

  result.classification = IlluminationClassification::Ambiguous;
  return result;
}

IrFramePair selectBestLitPair(const FrameReader &reader,
                              const CapturePolicy &policy) {
  // The reasons are the ones of collectLitFramesResult(), so that the log of
  // a single capture and of an averaged one read the same.
  const auto failed = [](const char *why) {
    IrFramePair none;
    none.reason = why;
    return none;
  };
  if (!reader || (policy.max_reads.has_value() && *policy.max_reads <= 0)) {
    return failed("Invalid reader or max_reads");
  }

  auto burst = readCandidateBurst(reader, policy);
  if (!burst.complete) {
    return failed("Incomplete burst (dropped or mismatched frame)");
  }
  if (burst.candidates.empty()) {
    return failed("No candidate frames captured");
  }

  auto partition = partitionCandidates(burst.candidates, policy.dark_threshold);
  if (partition.lit_candidates.empty()) {
    return failed(partition.classification == IlluminationClassification::Empty
                      ? "All frames dark"
                      : "Ambiguous illumination burst");
  }

  Candidate *best_lit = nullptr;
  for (auto &cand : partition.lit_candidates) {
    if (cand.metrics.is_overexposed || cand.metrics.quality_score <= 0.0) {
      continue;
    }
    if (!best_lit || cand.metrics.quality_score > best_lit->metrics.quality_score) {
      best_lit = &cand;
    }
  }
  if (!best_lit) {
    return failed("All lit frames overexposed");
  }

  IrFramePair pair;
  pair.lit = std::move(best_lit->frame);

  if (const Candidate *best_dark = findDarkestCandidate(partition.dark_candidates)) {
    pair.dark = best_dark->frame;
    pair.has_dark = true;
  }

  return pair;
}

cv::Mat selectBestLitFrame(const FrameReader &reader,
                           const CapturePolicy &policy, std::string *reason) {
  IrFramePair pair = selectBestLitPair(reader, policy);
  if (reason != nullptr) {
    *reason = pair.reason;
  }
  if (pair.lit.empty()) {
    return {};
  }
  if (policy.ambient_subtraction == AmbientSubtraction::Enabled && pair.has_dark) {
    return subtractAmbient(pair.lit, pair.dark);
  }
  return pair.lit;
}

LitFrameCollection collectLitFramesResult(const FrameReader &reader,
                                          int wanted_frames,
                                          const CapturePolicy &policy) {
  if (!reader || wanted_frames <= 0) {
    return {{}, "Invalid reader or frame count"};
  }
  if (policy.max_reads.has_value() && *policy.max_reads <= 0) {
    return {{}, "Invalid max_reads"};
  }

  const int raw_reads = policy.max_reads.value_or(
      std::max(kDefaultMaxCandidateReads, wanted_frames * 2 + 2));
  CapturePolicy burst_policy = policy;
  burst_policy.max_reads = boundedBurstReads(raw_reads);

  auto burst = readCandidateBurst(reader, burst_policy);
  if (!burst.complete) {
    return {{}, "Incomplete burst (dropped or mismatched frame)"};
  }
  if (burst.candidates.empty()) {
    return {{}, "No candidate frames captured"};
  }

  auto partition = partitionCandidates(burst.candidates, policy.dark_threshold);
  if (partition.lit_candidates.empty()) {
    if (partition.classification == IlluminationClassification::Empty) {
      return {{}, "All frames dark"};
    }
    return {{}, "Ambiguous illumination burst"};
  }

  std::vector<Candidate> usable_lit;
  usable_lit.reserve(partition.lit_candidates.size());
  std::copy_if(std::make_move_iterator(partition.lit_candidates.begin()),
               std::make_move_iterator(partition.lit_candidates.end()),
               std::back_inserter(usable_lit),
               [](const Candidate &c) {
                 return !c.metrics.is_overexposed && c.metrics.quality_score > 0.0;
               });

  if (usable_lit.empty()) {
    return {{}, "All lit frames overexposed"};
  }
  if (usable_lit.size() < static_cast<std::size_t>(wanted_frames)) {
    return {{}, "Insufficient non-overexposed lit frames"};
  }

  cv::Mat dark_ref;
  if (policy.ambient_subtraction == AmbientSubtraction::Enabled) {
    if (const Candidate *best_dark = findDarkestCandidate(partition.dark_candidates)) {
      dark_ref = best_dark->frame;
    }
  }

  LitFrameCollection result;
  const std::size_t count = static_cast<std::size_t>(wanted_frames);
  result.frames.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    auto &lit_mat = usable_lit.at(i).frame;
    if (policy.ambient_subtraction == AmbientSubtraction::Enabled &&
        !dark_ref.empty()) {
      result.frames.push_back(subtractAmbient(lit_mat, dark_ref));
    } else {
      result.frames.push_back(std::move(lit_mat));
    }
  }

  return result;
}

std::vector<cv::Mat> collectLitFrames(const FrameReader &reader,
                                      int wanted_frames,
                                      const CapturePolicy &policy) {
  return collectLitFramesResult(reader, wanted_frames, policy).frames;
}

cv::Mat averageFrames(const std::vector<cv::Mat> &frames) {
  if (frames.empty() || frames.front().empty()) {
    return {};
  }

  const cv::Size expected_size = frames.front().size();
  const int expected_type = frames.front().type();
  const bool all_compatible = std::all_of(
      frames.begin(), frames.end(), [&](const cv::Mat &frame) {
        return !frame.empty() && frame.size() == expected_size &&
               frame.type() == expected_type;
      });
  if (!all_compatible) {
    return {};
  }

  if (frames.size() == 1) {
    return frames.front().clone();
  }

  cv::Mat sum;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    if (i == 0) {
      frames.at(i).convertTo(sum, CV_32F);
    } else {
      cv::Mat f32;
      frames.at(i).convertTo(f32, CV_32F);
      cv::add(sum, f32, sum);
    }
  }

  sum /= static_cast<float>(frames.size());
  cv::Mat result;
  sum.convertTo(result, expected_type);
  cv::max(result, cv::Scalar::all(0), result);
  return result;
}

} // namespace linuxcampam
