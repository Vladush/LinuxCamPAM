#include "service/camera_frames.hpp"
#include <climits>
#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <vector>

namespace {

constexpr int kTestWidth = 100;
constexpr int kTestHeight = 100;
cv::Size testSize() { return {kTestWidth, kTestHeight}; }

constexpr int kSmallDim = 50;
cv::Size smallSize() { return {kSmallDim, kSmallDim}; }

constexpr int kMicroDim = 10;
cv::Size microSize() { return {kMicroDim, kMicroDim}; }

constexpr uint8_t kDarkVal = 1;
constexpr uint8_t kSunlightAmbient = 20;
constexpr uint8_t kLitVal35 = 35;
constexpr uint8_t kLitVal40 = 40;
constexpr uint8_t kLitVal44 = 44;
constexpr uint8_t kLitVal45 = 45;
constexpr uint8_t kLitVal50 = 50;
constexpr uint8_t kLitVal55 = 55;
constexpr uint8_t kLitVal60 = 60;
constexpr uint8_t kLitVal61 = 61;
constexpr uint8_t kLitVal70 = 70;
constexpr uint8_t kLitVal80 = 80;
constexpr uint8_t kLitVal81 = 81;
constexpr uint8_t kLitVal86 = 86;
constexpr uint8_t kLitVal90 = 90;
constexpr uint8_t kLitVal100 = 100;
constexpr uint8_t kLitVal120 = 120;
constexpr uint8_t kLitVal121 = 121;
constexpr uint8_t kLitVal122 = 122;
constexpr uint8_t kLitVal160 = 160;
constexpr uint8_t kLitVal220 = 220;
constexpr uint8_t kMaxPixelVal = 255;
constexpr float kFloatLowVal = 10.0f;
constexpr float kFloatHighVal = 50.0f;
constexpr float kFloatDarkVal = 20.0f;
constexpr uint8_t kUnderflowLow = 10;
constexpr uint8_t kUnderflowHigh = 30;

constexpr int kReads3 = 3;
constexpr int kReads4 = 4;
constexpr int kReads5 = 5;
constexpr int kReads6 = 6;
constexpr int kReads12 = 12;

constexpr double kGlareFraction01 = 0.01;
constexpr double kGlareFraction10 = 0.10;

cv::Mat makeSolidFrame(cv::Size size, uint8_t value) {
  return cv::Mat(size, CV_8UC1, cv::Scalar::all(value));
}

cv::Mat makeGlareFrame(double glare_fraction, cv::Size size, uint8_t base_val) {
  cv::Mat frame = makeSolidFrame(size, base_val);
  int glare_rows = static_cast<int>(size.height * glare_fraction);
  if (glare_rows > 0) {
    frame.rowRange(0, glare_rows).setTo(cv::Scalar(kMaxPixelVal));
  }
  return frame;
}

double meanBrightness(const cv::Mat &mat) {
  return cv::mean(mat).val[0];
}

linuxcampam::CapturePolicy policyWithReads(
    int max_reads,
    linuxcampam::AmbientSubtraction ambient =
        linuxcampam::AmbientSubtraction::Disabled) {
  linuxcampam::CapturePolicy policy;
  policy.max_reads = max_reads;
  policy.ambient_subtraction = ambient;
  return policy;
}

class SequenceReader {
public:
  explicit SequenceReader(std::vector<cv::Mat> sequence)
      : sequence_(std::move(sequence)) {}

  bool operator()(cv::Mat &out_frame) {
    if (idx_ < sequence_.size()) {
      out_frame = sequence_.at(idx_++).clone();
      return true;
    }
    out_frame = cv::Mat();
    return false;
  }

  size_t readsPerformed() const { return idx_; }

private:
  std::vector<cv::Mat> sequence_{};
  size_t idx_ = 0;
};

auto makeValueReader(const std::vector<int> &values) {
  return [vals = values, index = std::size_t{0}](cv::Mat &out) mutable {
    out.release();
    if (index >= vals.size()) {
      return false;
    }
    const int val = vals.at(index++);
    if (val < 0) {
      return false;
    }
    out = makeSolidFrame(microSize(), static_cast<uint8_t>(val));
    return true;
  };
}

} // namespace

TEST(CameraFramesTest, EvaluateEmptyFrame) {
  cv::Mat empty;
  auto m = linuxcampam::evaluateFrame(empty);
  EXPECT_FALSE(m.is_lit);
  EXPECT_FALSE(m.is_overexposed);
  EXPECT_DOUBLE_EQ(m.mean_brightness, 0.0);
  EXPECT_DOUBLE_EQ(m.saturation_ratio, 0.0);
  EXPECT_DOUBLE_EQ(m.quality_score, 0.0);
}

TEST(CameraFramesTest, EvaluateUnsupportedChannelsAndDepthFailClosed) {
  cv::Mat two_channel(microSize(), CV_8UC2, cv::Scalar(kLitVal60, kLitVal60));
  auto m2 = linuxcampam::evaluateFrame(two_channel);
  EXPECT_FALSE(m2.is_lit);
  EXPECT_FALSE(m2.is_overexposed);
  EXPECT_DOUBLE_EQ(m2.quality_score, 0.0);

  constexpr int kFiveChannels = 5;
  cv::Mat five_channel = cv::Mat::zeros(microSize(), CV_8UC(kFiveChannels));
  auto m5 = linuxcampam::evaluateFrame(five_channel);
  EXPECT_FALSE(m5.is_lit);
  EXPECT_DOUBLE_EQ(m5.quality_score, 0.0);

  constexpr uint16_t kU16Lit = 30000;
  cv::Mat u16_frame(microSize(), CV_16UC1, cv::Scalar::all(kU16Lit));
  auto m16 = linuxcampam::evaluateFrame(u16_frame);
  EXPECT_FALSE(m16.is_lit);
  EXPECT_DOUBLE_EQ(m16.quality_score, 0.0);

  constexpr uint8_t kOpaqueAlpha = 255;
  cv::Mat four_channel(microSize(), CV_8UC4,
                       cv::Scalar(kLitVal60, kLitVal60, kLitVal60, kOpaqueAlpha));
  auto m4 = linuxcampam::evaluateFrame(four_channel);
  EXPECT_TRUE(m4.is_lit);
  EXPECT_FALSE(m4.is_overexposed);
  EXPECT_NEAR(m4.mean_brightness, 60.0, 0.1);
}

TEST(CameraFramesTest, EvaluateDarkAndLitFrames) {
  cv::Mat dark_frame = makeSolidFrame(testSize(), kDarkVal);
  auto dark_m = linuxcampam::evaluateFrame(dark_frame);
  EXPECT_FALSE(dark_m.is_lit);
  EXPECT_DOUBLE_EQ(dark_m.quality_score, 0.0);

  cv::Mat lit_frame = makeSolidFrame(testSize(), kLitVal50);
  auto lit_m = linuxcampam::evaluateFrame(lit_frame);
  EXPECT_TRUE(lit_m.is_lit);
  EXPECT_FALSE(lit_m.is_overexposed);
  EXPECT_GT(lit_m.quality_score, 0.5);
}

TEST(CameraFramesTest, EvaluateOverexposureAndSaturation) {
  cv::Mat glare_frame = makeGlareFrame(kGlareFraction10, testSize(), kLitVal45);
  auto m = linuxcampam::evaluateFrame(glare_frame);

  EXPECT_TRUE(m.is_lit);
  EXPECT_TRUE(m.is_overexposed);
  EXPECT_NEAR(m.saturation_ratio, kGlareFraction10, 0.01);
  EXPECT_LT(m.quality_score, 0.2);
}

TEST(CameraFramesTest, SubtractAmbientRemovesSunlightBackground) {
  cv::Mat lit_frame = makeSolidFrame(testSize(), kLitVal60);
  cv::Mat dark_frame = makeSolidFrame(testSize(), kSunlightAmbient);

  cv::Mat diff = linuxcampam::subtractAmbient(lit_frame, dark_frame);
  ASSERT_FALSE(diff.empty());
  EXPECT_EQ(diff.size(), testSize());
  EXPECT_NEAR(meanBrightness(diff), 40.0, 0.1);
}

TEST(CameraFramesTest, SubtractAmbientHandlesMismatchedOrEmptyFrames) {
  cv::Mat lit_frame = makeSolidFrame(testSize(), kLitVal40);
  cv::Mat mismatched_frame = makeSolidFrame(smallSize(), kSunlightAmbient);
  cv::Mat empty_frame;

  cv::Mat fallback_empty = linuxcampam::subtractAmbient(lit_frame, empty_frame);
  EXPECT_NEAR(meanBrightness(fallback_empty), 40.0, 0.1);

  cv::Mat fallback_mismatch = linuxcampam::subtractAmbient(lit_frame, mismatched_frame);
  EXPECT_NEAR(meanBrightness(fallback_mismatch), 40.0, 0.1);

  cv::Mat fallback_lit_empty = linuxcampam::subtractAmbient(empty_frame, lit_frame);
  EXPECT_TRUE(fallback_lit_empty.empty());
}

TEST(CameraFramesTest, StrobePhaseSelectionPairRetention) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal44)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads4));

  ASSERT_FALSE(pair.lit.empty());
  ASSERT_TRUE(pair.has_dark);
  ASSERT_FALSE(pair.dark.empty());
  EXPECT_NEAR(meanBrightness(pair.lit), 45.0, 0.5);
  EXPECT_NEAR(meanBrightness(pair.dark), 1.0, 0.5);
}

TEST(CameraFramesTest, StrobePhaseSelectionAmbientSubtractionEnabled) {
  // Explicit AmbientSubtraction::Enabled subtracts ambient dark frame (val=1) from lit frame (val=40) -> 39
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal40),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal40),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  cv::Mat selected = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); },
      policyWithReads(kReads4, linuxcampam::AmbientSubtraction::Enabled));

  ASSERT_FALSE(selected.empty());
  EXPECT_NEAR(meanBrightness(selected), 39.0, 0.5);
}

TEST(CameraFramesTest, StrobePhaseSelectionAmbientSubtractionDisabled) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal40),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal40),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  cv::Mat selected = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); },
      policyWithReads(kReads4, linuxcampam::AmbientSubtraction::Disabled));

  ASSERT_FALSE(selected.empty());
  EXPECT_NEAR(meanBrightness(selected), 40.0, 0.5);
}

TEST(CameraFramesTest, StrobePhaseSelectionInverted) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45)};

  SequenceReader reader(stream);
  cv::Mat selected = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); },
      policyWithReads(kReads4, linuxcampam::AmbientSubtraction::Enabled));

  ASSERT_FALSE(selected.empty());
  EXPECT_NEAR(meanBrightness(selected), 44.0, 0.5);
}

TEST(CameraFramesTest, AvoidsOverexposedFrameInBurst) {
  cv::Mat blown_out = makeGlareFrame(kGlareFraction01, testSize(), kLitVal55);
  cv::Mat balanced = makeSolidFrame(testSize(), kLitVal55);
  cv::Mat dark = makeSolidFrame(testSize(), kDarkVal);

  EXPECT_GT(meanBrightness(blown_out), meanBrightness(balanced));

  std::vector<cv::Mat> stream = {blown_out, balanced, dark};
  SequenceReader reader(stream);

  cv::Mat selected = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads3));

  ASSERT_FALSE(selected.empty());
  EXPECT_NEAR(meanBrightness(selected), 55.0, 0.5);
}

TEST(CameraFramesTest, SelectBestLitFailsClosedWhenAllLitFramesOverexposed) {
  cv::Mat glare1 = makeGlareFrame(kGlareFraction10, testSize(), kLitVal45);
  cv::Mat glare2 = makeGlareFrame(kGlareFraction10, testSize(), kLitVal45);
  cv::Mat dark = makeSolidFrame(testSize(), kDarkVal);

  SequenceReader reader({glare1, dark, glare2, dark});
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads4));
  EXPECT_TRUE(pair.lit.empty());

  SequenceReader reader2({glare1, dark, glare2, dark});
  cv::Mat best = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader2(f); }, policyWithReads(kReads4));
  EXPECT_TRUE(best.empty());
}

TEST(CameraFramesTest, FailsClosedWhenEmitterDoesNotFire) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  cv::Mat selected = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads4));

  EXPECT_TRUE(selected.empty());
}

TEST(CameraFramesTest, CollectLitFramesWithAmbientSubtraction) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal44),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  auto collected = linuxcampam::collectLitFrames(
      [&](cv::Mat &f) { return reader(f); }, 2,
      policyWithReads(kReads6, linuxcampam::AmbientSubtraction::Enabled));

  ASSERT_EQ(collected.size(), 2U);
  EXPECT_NEAR(meanBrightness(collected.at(0)), 43.0, 0.5);
  EXPECT_NEAR(meanBrightness(collected.at(1)), 44.0, 0.5);
}

TEST(CameraFramesTest, CollectLitFramesWithoutAmbientSubtraction) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal44),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kLitVal45),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  auto collected = linuxcampam::collectLitFrames(
      [&](cv::Mat &f) { return reader(f); }, 2, policyWithReads(kReads6));

  ASSERT_EQ(collected.size(), 2U);
  EXPECT_NEAR(meanBrightness(collected.at(0)), 44.0, 0.5);
  EXPECT_NEAR(meanBrightness(collected.at(1)), 45.0, 0.5);
}

TEST(CameraFramesTest, CollectLitFramesFiltersOverexposedAndRejectsWhenInsufficient) {
  // Glare frame mean brightness ~ 35*0.9 + 255*0.1 = 57.0 (within kStableSpread of 55.0)
  cv::Mat glare = makeGlareFrame(kGlareFraction10, testSize(), kLitVal35);
  cv::Mat clean1 = makeSolidFrame(testSize(), kLitVal55);
  cv::Mat clean2 = makeSolidFrame(testSize(), kLitVal55);
  cv::Mat dark = makeSolidFrame(testSize(), kDarkVal);

  // Mixed burst with 2 clean frames and 1 overexposed frame -> collects 2 clean frames
  SequenceReader mixed_reader({glare, dark, clean1, dark, clean2, dark});
  auto mixed_res = linuxcampam::collectLitFramesResult(
      [&](cv::Mat &f) { return mixed_reader(f); }, 2, policyWithReads(kReads6));
  ASSERT_EQ(mixed_res.frames.size(), 2U);
  for (const auto &f : mixed_res.frames) {
    EXPECT_FALSE(linuxcampam::evaluateFrame(f).is_overexposed);
    EXPECT_NEAR(meanBrightness(f), 55.0, 0.5);
  }

  // Requesting 3 clean frames when only 2 are non-overexposed fails closed with reason
  SequenceReader insufficient_reader({glare, dark, clean1, dark, clean2, dark});
  auto insufficient_res = linuxcampam::collectLitFramesResult(
      [&](cv::Mat &f) { return insufficient_reader(f); }, 3,
      policyWithReads(kReads6));
  EXPECT_TRUE(insufficient_res.frames.empty());
  EXPECT_FALSE(insufficient_res.reason.empty());

  // All lit frames overexposed fails closed
  SequenceReader all_glare_reader({glare, dark, glare, dark});
  auto all_glare_res = linuxcampam::collectLitFramesResult(
      [&](cv::Mat &f) { return all_glare_reader(f); }, 2,
      policyWithReads(kReads4));
  EXPECT_TRUE(all_glare_res.frames.empty());
  EXPECT_EQ(all_glare_res.reason, "All lit frames overexposed");
}

TEST(CameraFramesTest, CollectLitFramesTerminatesOnDarkStream) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal),
      makeSolidFrame(testSize(), kDarkVal)};

  SequenceReader reader(stream);
  auto res = linuxcampam::collectLitFramesResult(
      [&](cv::Mat &f) { return reader(f); }, kReads3, policyWithReads(kReads4));

  EXPECT_TRUE(res.frames.empty());
  EXPECT_EQ(res.reason, "All frames dark");
  EXPECT_EQ(reader.readsPerformed(), 4U);
}

TEST(CameraFramesTest, SelectBestLitFrameSaysWhyItFoundNoFrame) {
  cv::Mat glare = makeGlareFrame(kGlareFraction10, testSize(), kLitVal35);
  cv::Mat clean = makeSolidFrame(testSize(), kLitVal55);
  cv::Mat dark = makeSolidFrame(testSize(), kDarkVal);

  // Lit but blown out: the emitter works, the exposure is the problem. The
  // log of the camera must not point at the emitter then.
  std::string reason;
  SequenceReader glare_reader({glare, dark, glare, dark});
  EXPECT_TRUE(linuxcampam::selectBestLitFrame(
                  [&](cv::Mat &f) { return glare_reader(f); },
                  policyWithReads(kReads4), &reason)
                  .empty());
  EXPECT_EQ(reason, "All lit frames overexposed");

  // No light at all: this one does point at the emitter.
  SequenceReader dark_reader({dark, dark, dark, dark});
  EXPECT_TRUE(linuxcampam::selectBestLitFrame(
                  [&](cv::Mat &f) { return dark_reader(f); },
                  policyWithReads(kReads4), &reason)
                  .empty());
  EXPECT_EQ(reason, "All frames dark");

  // A usable frame: no reason is left over from the call before.
  SequenceReader good_reader({clean, dark, clean, dark});
  EXPECT_FALSE(linuxcampam::selectBestLitFrame(
                   [&](cv::Mat &f) { return good_reader(f); },
                   policyWithReads(kReads4), &reason)
                   .empty());
  EXPECT_TRUE(reason.empty());
}

TEST(CameraFramesTest, AverageFramesMathematicalAccuracyAndMismatchRejection) {
  cv::Mat f1 = makeSolidFrame(smallSize(), kLitVal40);
  cv::Mat f2 = makeSolidFrame(smallSize(), kLitVal60);

  cv::Mat avg = linuxcampam::averageFrames({f1, f2});
  ASSERT_FALSE(avg.empty());
  EXPECT_EQ(avg.size(), smallSize());
  EXPECT_NEAR(meanBrightness(avg), 50.0, 0.1);

  cv::Mat single_avg = linuxcampam::averageFrames({f1});
  EXPECT_NEAR(meanBrightness(single_avg), 40.0, 0.1);

  EXPECT_TRUE(linuxcampam::averageFrames({}).empty());
  EXPECT_TRUE(linuxcampam::averageFrames({f1, cv::Mat()}).empty());
  EXPECT_TRUE(linuxcampam::averageFrames({cv::Mat(), f1}).empty());

  cv::Mat diff_size = makeSolidFrame(microSize(), kLitVal60);
  EXPECT_TRUE(linuxcampam::averageFrames({f1, diff_size}).empty());

  cv::Mat diff_type(smallSize(), CV_8UC3, cv::Scalar::all(kLitVal60));
  EXPECT_TRUE(linuxcampam::averageFrames({f1, diff_type}).empty());
}

TEST(CameraFramesTest, SubtractAmbientGuaranteesNoNegativeValuesOnFloatingPoint) {
  cv::Mat lit_frame(smallSize(), CV_32FC1, cv::Scalar(kFloatLowVal));
  lit_frame.rowRange(smallSize().height / 2, smallSize().height)
      .setTo(cv::Scalar(kFloatHighVal));

  cv::Mat dark_frame(smallSize(), CV_32FC1, cv::Scalar(kFloatDarkVal));

  cv::Mat diff = linuxcampam::subtractAmbient(lit_frame, dark_frame);
  ASSERT_FALSE(diff.empty());
  EXPECT_EQ(diff.type(), CV_32FC1);

  EXPECT_FLOAT_EQ(diff.at<float>(0, 0), 0.0f);
  EXPECT_FLOAT_EQ(diff.at<float>(smallSize().height - 1, 0), 30.0f);

  double min_val = 0.0;
  double max_val = 0.0;
  cv::minMaxLoc(diff, &min_val, &max_val);
  EXPECT_GE(min_val, 0.0);
}

TEST(CameraFramesTest, SubtractAmbientGuaranteesNoUnderflowWrapAroundOn8Bit) {
  cv::Mat lit_frame = makeSolidFrame(smallSize(), kUnderflowLow);
  lit_frame.rowRange(smallSize().height / 2, smallSize().height)
      .setTo(cv::Scalar(kLitVal60));

  cv::Mat dark_frame = makeSolidFrame(smallSize(), kUnderflowHigh);

  cv::Mat diff = linuxcampam::subtractAmbient(lit_frame, dark_frame);
  ASSERT_FALSE(diff.empty());

  EXPECT_EQ(diff.at<uint8_t>(0, 0), 0);
  EXPECT_EQ(diff.at<uint8_t>(smallSize().height - 1, 0), 30);
}

TEST(CameraFramesTest, SubtractAmbientRejectsDarkFrameBrighterThanLitFrame) {
  cv::Mat lit_frame = makeSolidFrame(smallSize(), kLitVal35);
  cv::Mat dark_frame = makeSolidFrame(smallSize(), kLitVal50);

  cv::Mat diff = linuxcampam::subtractAmbient(lit_frame, dark_frame);
  ASSERT_FALSE(diff.empty());
  EXPECT_NEAR(meanBrightness(diff), 35.0, 0.1);
}

TEST(CameraFramesTest, SubtractAmbientHandlesChannelConversionGracefully) {
  cv::Mat lit_frame(smallSize(), CV_8UC3, cv::Scalar::all(kLitVal50));
  cv::Mat dark_frame(smallSize(), CV_8UC1, cv::Scalar::all(kSunlightAmbient));

  cv::Mat diff = linuxcampam::subtractAmbient(lit_frame, dark_frame);
  ASSERT_FALSE(diff.empty());
  EXPECT_EQ(diff.channels(), 3);
  EXPECT_NEAR(meanBrightness(diff), 30.0, 0.5);
}

TEST(CameraFramesTest, StrobePhaseSelectionInSunlightAmbient) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads4));

  ASSERT_FALSE(pair.lit.empty());
  ASSERT_TRUE(pair.has_dark);
  ASSERT_FALSE(pair.dark.empty());
  EXPECT_NEAR(meanBrightness(pair.lit), 60.0, 0.5);
  EXPECT_NEAR(meanBrightness(pair.dark), 20.0, 0.5);

  cv::Mat subtracted = linuxcampam::subtractAmbient(pair.lit, pair.dark);
  ASSERT_FALSE(subtracted.empty());
  EXPECT_NEAR(meanBrightness(subtracted), 40.0, 0.5);

  double min_val = 0.0;
  double max_val = 0.0;
  cv::minMaxLoc(subtracted, &min_val, &max_val);
  EXPECT_GE(min_val, 0.0);
}

TEST(CameraFramesTest, BrightAmbientCannotWinExposureRanking) {
  constexpr uint8_t kBrightOff = 80;
  constexpr uint8_t kBrightOn = 120;
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kBrightOff),
      makeSolidFrame(testSize(), kBrightOn),
      makeSolidFrame(testSize(), kBrightOff),
      makeSolidFrame(testSize(), kBrightOn)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads4));

  ASSERT_FALSE(pair.lit.empty());
  ASSERT_TRUE(pair.has_dark);
  EXPECT_NEAR(meanBrightness(pair.lit), 120.0, 0.5);
  EXPECT_NEAR(meanBrightness(pair.dark), 80.0, 0.5);
}

TEST(CameraFramesTest, DaylightAveragingNeverContaminatedByAmbientOff) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60)};

  SequenceReader reader(stream);
  auto collected = linuxcampam::collectLitFrames(
      [&](cv::Mat &f) { return reader(f); }, kReads3, policyWithReads(kReads6));

  ASSERT_EQ(collected.size(), 3U);
  for (const auto &f : collected) {
    EXPECT_NEAR(meanBrightness(f), 60.0, 0.5);
  }
  cv::Mat avg = linuxcampam::averageFrames(collected);
  EXPECT_NEAR(meanBrightness(avg), 60.0, 0.5);
}

TEST(CameraFramesTest, DroppedFrameDoesNotBreakPhaseSeparation) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));

  ASSERT_FALSE(pair.lit.empty());
  ASSERT_TRUE(pair.has_dark);
  EXPECT_NEAR(meanBrightness(pair.lit), 60.0, 0.5);
  EXPECT_NEAR(meanBrightness(pair.dark), 20.0, 0.5);
}

TEST(CameraFramesTest, PartitionCandidatesCoversAllClassifications) {
  EXPECT_EQ(linuxcampam::partitionCandidates({}).classification,
            linuxcampam::IlluminationClassification::Empty);

  auto dark_burst = linuxcampam::readCandidateBurst(
      makeValueReader({1, 1, 1, 1}), policyWithReads(kReads4));
  EXPECT_EQ(linuxcampam::partitionCandidates(dark_burst.candidates).classification,
            linuxcampam::IlluminationClassification::Empty);

  auto strobe_burst = linuxcampam::readCandidateBurst(
      makeValueReader({20, 60, 20, 60}), policyWithReads(kReads4));
  auto strobe_part = linuxcampam::partitionCandidates(strobe_burst.candidates);
  EXPECT_EQ(strobe_part.classification,
            linuxcampam::IlluminationClassification::SeparatedStrobe);
  EXPECT_EQ(strobe_part.lit_candidates.size(), 2U);
  EXPECT_EQ(strobe_part.dark_candidates.size(), 2U);

  auto continuous_burst = linuxcampam::readCandidateBurst(
      makeValueReader({60, 61, 60, 61}), policyWithReads(kReads4));
  auto continuous_part =
      linuxcampam::partitionCandidates(continuous_burst.candidates);
  EXPECT_EQ(continuous_part.classification,
            linuxcampam::IlluminationClassification::StableContinuous);
  EXPECT_EQ(continuous_part.lit_candidates.size(), 4U);

  auto ambiguous_burst = linuxcampam::readCandidateBurst(
      makeValueReader({20, 100, 20, 100, 40, 100}), policyWithReads(kReads6));
  auto ambiguous_part =
      linuxcampam::partitionCandidates(ambiguous_burst.candidates);
  EXPECT_EQ(ambiguous_part.classification,
            linuxcampam::IlluminationClassification::Ambiguous);
  EXPECT_TRUE(ambiguous_part.lit_candidates.empty());
}

TEST(CameraFramesTest, ReadCandidateBurstCompletenessAndBounds) {
  auto dropped = linuxcampam::readCandidateBurst(
      makeValueReader({60, -1, 60, 60}), policyWithReads(kReads4));
  EXPECT_FALSE(dropped.complete);
  EXPECT_EQ(dropped.dropped_reads, 1U);
  EXPECT_EQ(dropped.candidates.size(), 3U);

  SequenceReader mismatch_reader({
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(smallSize(), kLitVal60),
      makeSolidFrame(testSize(), kLitVal60)});
  auto mismatched = linuxcampam::readCandidateBurst(
      [&](cv::Mat &f) { return mismatch_reader(f); }, policyWithReads(kReads3));
  EXPECT_FALSE(mismatched.complete);
  EXPECT_EQ(mismatched.dropped_reads, 1U);
  EXPECT_EQ(mismatched.candidates.size(), 2U);

  size_t huge_reads = 0;
  auto counting_reader = [&huge_reads](cv::Mat &out) {
    ++huge_reads;
    out = makeSolidFrame(microSize(), kLitVal60);
    return true;
  };
  auto clamped = linuxcampam::readCandidateBurst(counting_reader,
                                               policyWithReads(INT_MAX));
  EXPECT_TRUE(clamped.complete);
  EXPECT_EQ(huge_reads, linuxcampam::MAX_BURST_CANDIDATES);
  EXPECT_EQ(clamped.candidates.size(), linuxcampam::MAX_BURST_CANDIDATES);

  auto zero_reads =
      linuxcampam::readCandidateBurst(counting_reader, policyWithReads(0));
  EXPECT_FALSE(zero_reads.complete);
  EXPECT_TRUE(zero_reads.candidates.empty());
}

TEST(CameraFramesTest, MultilevelBurstsAreClassifiedAmbiguousAndFailClosed) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal100),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal160),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal220)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));
  EXPECT_TRUE(pair.lit.empty());

  SequenceReader reader2(stream);
  auto collected = linuxcampam::collectLitFrames(
      [&](cv::Mat &f) { return reader2(f); }, kReads3, policyWithReads(kReads6));
  EXPECT_TRUE(collected.empty());
}

TEST(CameraFramesTest, CompactStrobeSeparationWithTolerantSpread) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal120),
      makeSolidFrame(testSize(), kLitVal81),
      makeSolidFrame(testSize(), kLitVal122),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal121)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));
  ASSERT_FALSE(pair.lit.empty());
  EXPECT_GE(meanBrightness(pair.lit), 119.5);
  ASSERT_TRUE(pair.has_dark);
  EXPECT_NEAR(meanBrightness(pair.dark), 80.5, 1.0);
}

TEST(CameraFramesTest, WeakSeparationIsClassifiedAmbiguousAndFailsClosed) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal86),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal86),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal86)};

  SequenceReader reader(stream);
  cv::Mat best = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));
  EXPECT_TRUE(best.empty());

  SequenceReader reader2(stream);
  auto collected = linuxcampam::collectLitFrames(
      [&](cv::Mat &f) { return reader2(f); }, kReads3, policyWithReads(kReads6));
  EXPECT_TRUE(collected.empty());
}

TEST(CameraFramesTest, StableContinuousIlluminationAcceptsAllFrames) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kLitVal61),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kLitVal61),
      makeSolidFrame(testSize(), kLitVal60)};

  SequenceReader reader(stream);
  cv::Mat best = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads5));
  ASSERT_FALSE(best.empty());
  EXPECT_NEAR(meanBrightness(best), 60.5, 1.0);
}

TEST(CameraFramesTest, MonotonicExposureRampIsClassifiedAmbiguous) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal50),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kLitVal70),
      makeSolidFrame(testSize(), kLitVal80),
      makeSolidFrame(testSize(), kLitVal90),
      makeSolidFrame(testSize(), kLitVal100)};

  SequenceReader reader(stream);
  cv::Mat best = linuxcampam::selectBestLitFrame(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));
  EXPECT_TRUE(best.empty());
}

TEST(CameraFramesTest, StrobePhaseSelectionStartingOnLit) {
  std::vector<cv::Mat> stream = {
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient),
      makeSolidFrame(testSize(), kLitVal60),
      makeSolidFrame(testSize(), kSunlightAmbient)};

  SequenceReader reader(stream);
  auto pair = linuxcampam::selectBestLitPair(
      [&](cv::Mat &f) { return reader(f); }, policyWithReads(kReads6));
  ASSERT_FALSE(pair.lit.empty());
  EXPECT_NEAR(meanBrightness(pair.lit), 60.0, 0.5);
  ASSERT_TRUE(pair.has_dark);
  EXPECT_NEAR(meanBrightness(pair.dark), 20.0, 0.5);
}

TEST(CameraFramesTest, VaryingAmbientFailsClosedAsAmbiguous) {
  auto single_reader = makeValueReader({20, 100, 20, 100, 40, 100});
  EXPECT_TRUE(linuxcampam::selectBestLitFrame(single_reader).empty());

  auto avg_reader = makeValueReader(
      {20, 100, 20, 100, 40, 100, 20, 100, 20, 100, 40, 100});
  const auto avg_res =
      linuxcampam::collectLitFramesResult(avg_reader, kReads5);
  EXPECT_TRUE(avg_res.frames.empty());
  EXPECT_EQ(avg_res.reason, "Ambiguous illumination burst");
}

TEST(CameraFramesTest, CleanStrobeCollectsExactLitFrames) {
  auto strobe_reader = makeValueReader(
      {20, 100, 20, 100, 20, 100, 20, 100, 20, 100, 20, 100});
  const auto frames = linuxcampam::collectLitFrames(
      strobe_reader, kReads5, policyWithReads(kReads12));
  ASSERT_EQ(frames.size(), 5U);
  for (const auto &frame : frames) {
    EXPECT_DOUBLE_EQ(meanBrightness(frame), 100.0);
  }
}

TEST(CameraFramesTest, FailedReadsMustNotProveContinuousIllumination) {
  const auto frame = linuxcampam::selectBestLitFrame(
      makeValueReader({80, -1, -1, -1, -1, -1}));
  EXPECT_TRUE(frame.empty());
}

TEST(CameraFramesTest, MissingOnPhaseMustNotBecomeAllOffAverage) {
  const auto frames = linuxcampam::collectLitFrames(
      makeValueReader({80, -1, 80, -1, 80, -1, 80, -1, 80, -1, 80, -1}),
      kReads5);
  EXPECT_TRUE(frames.empty());
}
