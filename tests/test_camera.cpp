#include "../src/service/camera.hpp"
#include "../src/service/camera_frames.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace linuxcampam;
namespace fs = std::filesystem;

class CameraTest : public ::testing::Test {
};

TEST_F(CameraTest, TriggerIrEmitterDoesNotCrash) {
  Camera cam("/dev/null", true, "/bin/false");
  cam.triggerIrEmitter();
}

TEST_F(CameraTest, TriggerIrEmitterTimesOutAndReapsProcessGroup) {
  int previous = 0;
  if (prctl(PR_GET_CHILD_SUBREAPER, &previous) != 0 ||
      prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
    GTEST_SKIP() << "PR_SET_CHILD_SUBREAPER unavailable in this environment";
  }
  struct RestoreSubreaper {
    int prev;
    explicit RestoreSubreaper(int p) : prev(p) {}
    ~RestoreSubreaper() { (void)prctl(PR_SET_CHILD_SUBREAPER, prev); }
    RestoreSubreaper(const RestoreSubreaper &) = delete;
    RestoreSubreaper &operator=(const RestoreSubreaper &) = delete;
    RestoreSubreaper(RestoreSubreaper &&) = delete;
    RestoreSubreaper &operator=(RestoreSubreaper &&) = delete;
  } restore_subreaper(previous);

  std::string tmpl = "/tmp/linuxcampam-irtrig-XXXXXX";
  char *created = mkdtemp(tmpl.data());
  ASSERT_NE(created, nullptr);
  const fs::path tmp_dir(created);
  struct CleanupDir {
    fs::path dir;
    ~CleanupDir() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
    CleanupDir(const CleanupDir &) = delete;
    CleanupDir &operator=(const CleanupDir &) = delete;
    CleanupDir(CleanupDir &&) = delete;
    CleanupDir &operator=(CleanupDir &&) = delete;
  } cleanup{tmp_dir};

  const fs::path pid_file = tmp_dir / "grandchild.pid";
  const fs::path script = tmp_dir / "hang_trigger.sh";
  {
    std::ofstream f(script);
    f << "#!/bin/sh\n"
      << "sleep 30 &\n"
      << "echo $! > '" << pid_file.string() << "'\n"
      << "wait\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  constexpr int kShortTriggerTimeoutMs = 150;
  constexpr auto kMaxTriggerElapsed = std::chrono::milliseconds(800);
  constexpr auto kPollStep = std::chrono::milliseconds(5);

  Camera cam("/dev/video0", true, script);
  cam.setIrEmitterTimeoutMs(kShortTriggerTimeoutMs);

  const auto start = std::chrono::steady_clock::now();
  cam.triggerIrEmitter();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_LT(elapsed, kMaxTriggerElapsed);

  pid_t grandchild = -1;
  {
    std::ifstream pf(pid_file);
    pf >> grandchild;
  }
  ASSERT_GT(grandchild, 0);

  int status = 0;
  pid_t reaped = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < until) {
    reaped = waitpid(grandchild, &status, WNOHANG);
    if (reaped != 0) {
      break;
    }
    std::this_thread::sleep_for(kPollStep);
  }
  EXPECT_EQ(reaped, grandchild);
  if (reaped == 0) {
    (void)kill(grandchild, SIGKILL);
    (void)waitpid(grandchild, &status, 0);
  }
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_EQ(WTERMSIG(status), SIGKILL);
}

namespace {
constexpr std::string_view kRequestedDevice =
    "/dev/v4l/by-id/linuxcampam-test-camera";
constexpr std::string_view kCanonicalDevice = "/dev/video7";
constexpr int kCanonicalDeviceId = 7;
constexpr std::string_view kReconnectedDevice = "/dev/video9";
constexpr int kReconnectedDeviceId = 9;

std::optional<CameraPathInfo> resolveMockDevice(std::string_view path) {
  EXPECT_EQ(path, kRequestedDevice);
  return CameraPathInfo{std::string(kCanonicalDevice), kCanonicalDeviceId};
}

constexpr int kMockFrameDim = 10;
constexpr int kAltMockFrameDim = 14;
constexpr int kTestAverageFrames5 = 5;
constexpr int kTestAverageFrames3 = 3;
constexpr double kMockBasePixelVal = 80.0;
constexpr double kMockStepPixelVal = 20.0;
constexpr double kInitialAutoExposure = 3.0;
constexpr double kInitialExposure = 120.0;
constexpr uint8_t kStalePixelVal = 42;
constexpr uint8_t kIrLitPixelVal = 70;

struct SessionState {
  bool mock_open_success = true;
  bool mock_exposure_support = false;
  bool mock_set_exposure_success = true;
  bool mock_restore_property_success = true;
  bool throw_after_manual_exposure = false;
  bool manual_exposure_active = false;
  bool exposure_restored = false;
  bool fail_read_leave_stale = false;
  bool mismatch_second_exposure_size = false;
  int open_count = 0;
  int detect_query_count = 0;
  int grab_count = 0;
  int read_count = 0;
  int wait_count = 0;
  std::string last_opened_path;
  std::string last_queried_path;
  std::vector<double> recorded_exposures;
  std::vector<double> recorded_auto_exposures;
  std::vector<bool> read_results;
  std::vector<uint8_t> read_values;
  size_t read_seq_idx = 0;
};

class MockCameraSession : public ICameraSession {
public:
  explicit MockCameraSession(std::shared_ptr<SessionState> state)
      : state_(std::move(state)) {}

  bool open(std::string_view path) override {
    state_->open_count++;
    state_->last_opened_path = path;
    opened_ = state_->mock_open_success;
    return opened_;
  }

  [[nodiscard]] bool isOpened() const override {
    return opened_;
  }

  [[nodiscard]] bool detectExposureSupport(std::string_view path) override {
    EXPECT_TRUE(opened_);
    state_->last_queried_path = path;
    state_->detect_query_count++;
    return state_->mock_exposure_support;
  }

  bool read(cv::Mat &frame) override {
    EXPECT_TRUE(opened_);
    state_->read_count++;

    if (state_->throw_after_manual_exposure &&
        state_->manual_exposure_active &&
        !state_->recorded_exposures.empty()) {
      CV_Error(cv::Error::StsError, "Simulated V4L2 read failure");
    }

    if (state_->fail_read_leave_stale) {
      frame = cv::Mat(kMockFrameDim, kMockFrameDim, CV_8UC3,
                      cv::Scalar::all(kStalePixelVal));
      return false;
    }

    if (state_->read_seq_idx < state_->read_results.size()) {
      const size_t idx = state_->read_seq_idx++;
      const bool ok = state_->read_results.at(idx);
      const uint8_t val = idx < state_->read_values.size()
                              ? state_->read_values.at(idx)
                              : kIrLitPixelVal;
      if (ok) {
        frame = cv::Mat(kMockFrameDim, kMockFrameDim, CV_8UC1,
                        cv::Scalar::all(val));
      } else {
        frame = cv::Mat();
      }
      return ok;
    }

    int dim = kMockFrameDim;
    if (state_->mismatch_second_exposure_size &&
        state_->recorded_exposures.size() == 2) {
      dim = kAltMockFrameDim;
    }
    double val = kMockBasePixelVal +
                 static_cast<double>(state_->recorded_exposures.size()) *
                     kMockStepPixelVal;
    frame = cv::Mat(dim, dim, CV_8UC3, cv::Scalar(val, val, val));
    return true;
  }

  bool grab() override {
    state_->grab_count++;
    return true;
  }

  [[nodiscard]] double getProperty(int prop_id) const override {
    if (prop_id == cv::CAP_PROP_AUTO_EXPOSURE) {
      return kInitialAutoExposure;
    }
    if (prop_id == cv::CAP_PROP_EXPOSURE) {
      return kInitialExposure;
    }
    return 0.0;
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  bool setProperty(int prop_id, double value) override {
    if (prop_id == cv::CAP_PROP_AUTO_EXPOSURE) {
      state_->recorded_auto_exposures.push_back(value);
      if (value == 1.0) {
        state_->manual_exposure_active = true;
      } else if (value == kInitialAutoExposure) {
        state_->manual_exposure_active = false;
        if (!state_->mock_restore_property_success) {
          return false;
        }
      }
      return true;
    }
    if (prop_id == cv::CAP_PROP_EXPOSURE) {
      if (value == kInitialExposure) {
        state_->exposure_restored = state_->mock_restore_property_success;
        return state_->mock_restore_property_success;
      }
      state_->recorded_exposures.push_back(value);
      return state_->mock_set_exposure_success;
    }
    return true;
  }

  void sleepMs(int) override { ++state_->wait_count; }

private:
  std::shared_ptr<SessionState> state_;
  bool opened_ = false;
};

class EmitterRecordingCamera : public Camera {
public:
  using Camera::Camera;
  void triggerIrEmitter() override { ++emitter_calls; }
  int emitter_calls = 0;
};

void expectNoCapture(const SessionState &state,
                     const EmitterRecordingCamera &camera) {
  EXPECT_EQ(state.open_count, 0);
  EXPECT_EQ(state.detect_query_count, 0);
  EXPECT_EQ(state.read_count, 0);
  EXPECT_EQ(state.grab_count, 0);
  EXPECT_EQ(camera.emitter_calls, 0);
  EXPECT_FALSE(camera.supportsManualExposure());
}
} // namespace

TEST_F(CameraTest, CaptureEnrollmentFailsWhenDeviceOpenFails) {
  auto state = std::make_shared<SessionState>();
  state->mock_open_success = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames5);
  EXPECT_TRUE(result.empty());
  EXPECT_EQ(state->open_count, linuxcampam::CAPTURE_RETRY_ATTEMPTS);
}

TEST_F(CameraTest, NullSessionFactoryFailsClosedWithoutCrash) {
  Camera cam(kRequestedDevice, false, "",
             []() -> std::unique_ptr<ICameraSession> { return nullptr; },
             resolveMockDevice);

  EXPECT_TRUE(cam.capture().empty());
  EXPECT_TRUE(cam.captureAveraged(kTestAverageFrames3).empty());
  EXPECT_TRUE(cam.captureHDR().empty());
  EXPECT_TRUE(cam.captureEnrollment("auto", true, kTestAverageFrames5).empty());
}

TEST_F(CameraTest, FailingReadWithStaleMatIsIgnored) {
  auto state = std::make_shared<SessionState>();
  state->fail_read_leave_stale = true;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  EXPECT_TRUE(cam.capture().empty());
  EXPECT_TRUE(cam.captureAveraged(kTestAverageFrames3).empty());

  state->mock_exposure_support = true;
  EXPECT_TRUE(cam.captureEnrollment("on", false, 1).empty());
}

TEST_F(CameraTest, CaptureEnrollmentSupportedSessionAutoExecutesHdr) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("auto", true, kTestAverageFrames5);
  EXPECT_FALSE(result.empty());
  EXPECT_TRUE(cam.supportsManualExposure());
  EXPECT_EQ(state->detect_query_count, 1);
  ASSERT_EQ(state->recorded_exposures.size(), 3U);
  EXPECT_EQ(state->recorded_exposures.at(0), linuxcampam::HDR_EXPOSURE_1);
  EXPECT_EQ(state->recorded_exposures.at(1), linuxcampam::HDR_EXPOSURE_2);
  EXPECT_EQ(state->recorded_exposures.at(2), linuxcampam::HDR_EXPOSURE_3);
  ASSERT_EQ(state->recorded_auto_exposures.size(), 2U);
  EXPECT_DOUBLE_EQ(state->recorded_auto_exposures.back(), kInitialAutoExposure);
}

TEST_F(CameraTest, CaptureEnrollmentSupportedSessionOnExecutesHdr) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames5);
  EXPECT_FALSE(result.empty());
  EXPECT_TRUE(cam.supportsManualExposure());
  EXPECT_EQ(state->detect_query_count, 1);
  ASSERT_EQ(state->recorded_exposures.size(), 3U);
}

TEST_F(CameraTest, HdrRestoresExposureOnReadExceptionAndFallsBack) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;
  state->throw_after_manual_exposure = true;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result;
  EXPECT_NO_THROW(
      result = cam.captureEnrollment("on", true, kTestAverageFrames3));
  EXPECT_FALSE(result.empty());
  ASSERT_FALSE(state->recorded_auto_exposures.empty());
  EXPECT_DOUBLE_EQ(state->recorded_auto_exposures.back(), kInitialAutoExposure);
  EXPECT_TRUE(state->exposure_restored);
}

TEST_F(CameraTest, HdrRestoresExposureOnMergeFailureAndFallsBackToAveraging) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;
  state->mismatch_second_exposure_size = true;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  // MergeMertens throws cv::Exception on mismatched exposure sizes; guard restores exposure
  // and falls back cleanly to averaging.
  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames3);
  EXPECT_FALSE(result.empty());
  ASSERT_EQ(state->recorded_auto_exposures.size(), 2U);
  EXPECT_DOUBLE_EQ(state->recorded_auto_exposures.back(), kInitialAutoExposure);
}

TEST_F(CameraTest, HdrRestoreFailureClearsManualExposureSupport) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;
  state->mock_restore_property_success = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames5);
  EXPECT_FALSE(result.empty());
  EXPECT_FALSE(cam.supportsManualExposure());
}

TEST_F(CameraTest, IrBurstRetriesOnceOnTransientReadFailure) {
  // Single capture: warmup (10) + first burst fails (6 reads with 1 dropped) + second burst succeeds (6 reads)
  {
    auto state = std::make_shared<SessionState>();
    for (int i = 0; i < linuxcampam::CAMERA_WARMUP_FRAMES; ++i) {
      state->read_results.push_back(true);
      state->read_values.push_back(kIrLitPixelVal);
    }
    // First burst (6 reads): one dropped read fails burst completeness
    state->read_results.insert(state->read_results.end(),
                               {true, false, true, true, true, true});
    state->read_values.insert(state->read_values.end(),
                              {kIrLitPixelVal, 0, kIrLitPixelVal, kIrLitPixelVal,
                               kIrLitPixelVal, kIrLitPixelVal});
    // Second burst (6 reads): all valid
    for (int i = 0; i < linuxcampam::kDefaultMaxCandidateReads; ++i) {
      state->read_results.push_back(true);
      state->read_values.push_back(kIrLitPixelVal);
    }

    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    cv::Mat frame = cam.capture();
    EXPECT_FALSE(frame.empty());
    EXPECT_EQ(state->last_opened_path, kCanonicalDevice);
  }

  // Averaged capture: warmup (10) + first burst fails + second burst collects 3 frames
  {
    auto state = std::make_shared<SessionState>();
    for (int i = 0; i < linuxcampam::CAMERA_WARMUP_FRAMES; ++i) {
      state->read_results.push_back(true);
      state->read_values.push_back(kIrLitPixelVal);
    }
    // collectLitFrames(3) reads max(6, 3*2+2) = 8 candidates per attempt
    constexpr int kBurstReadsFor3 = 8;
    for (int i = 0; i < kBurstReadsFor3; ++i) {
      state->read_results.push_back(i != 2);
      state->read_values.push_back(kIrLitPixelVal);
    }
    for (int i = 0; i < kBurstReadsFor3; ++i) {
      state->read_results.push_back(true);
      state->read_values.push_back(kIrLitPixelVal);
    }

    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    cv::Mat frame = cam.captureAveraged(kTestAverageFrames3);
    EXPECT_FALSE(frame.empty());
  }
}

TEST_F(CameraTest, CaptureEnrollmentDynamicReconnectRefreshesCapability) {
  auto state = std::make_shared<SessionState>();
  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  state->mock_exposure_support = true;
  cv::Mat res1 = cam.captureEnrollment("auto", true, kTestAverageFrames5);
  EXPECT_FALSE(res1.empty());
  EXPECT_TRUE(cam.supportsManualExposure());
  ASSERT_EQ(state->recorded_exposures.size(), 3U);

  state->recorded_exposures.clear();
  state->mock_exposure_support = false;
  cv::Mat res2 = cam.captureEnrollment("auto", true, kTestAverageFrames5);
  EXPECT_FALSE(res2.empty());
  EXPECT_FALSE(cam.supportsManualExposure());
  EXPECT_TRUE(state->recorded_exposures.empty());

  state->recorded_exposures.clear();
  state->mock_exposure_support = true;
  cv::Mat res3 = cam.captureEnrollment("auto", true, kTestAverageFrames5);
  EXPECT_FALSE(res3.empty());
  EXPECT_TRUE(cam.supportsManualExposure());
  ASSERT_EQ(state->recorded_exposures.size(), 3U);
}

TEST_F(CameraTest, CaptureEnrollmentExposureWriteFailureFallsBackWithoutFalseHdrClaim) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;
  state->mock_set_exposure_success = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames5);
  EXPECT_FALSE(result.empty());
}

TEST_F(CameraTest, CaptureEnrollmentExplicitHdrFallbackToAveraging) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", true, kTestAverageFrames5);
  EXPECT_FALSE(result.empty());
  EXPECT_TRUE(state->recorded_exposures.empty());
  EXPECT_FALSE(cam.supportsManualExposure());
}

TEST_F(CameraTest, CaptureEnrollmentExplicitHdrFallbackToSingleWhenAveragingDisabled) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("on", false, 1);
  EXPECT_FALSE(result.empty());
  EXPECT_TRUE(state->recorded_exposures.empty());
}

TEST_F(CameraTest, CaptureEnrollmentAutoHdrFallback) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = false;

  Camera cam(kRequestedDevice, false, "",
             [state]() { return std::make_unique<MockCameraSession>(state); },
             resolveMockDevice);

  cv::Mat result = cam.captureEnrollment("auto", true, kTestAverageFrames3);
  EXPECT_FALSE(result.empty());
  EXPECT_TRUE(state->recorded_exposures.empty());
}

TEST_F(CameraTest, GracefulFailureOnInvalidDevicePath) {
  auto state = std::make_shared<SessionState>();
  Camera cam(kRequestedDevice, false, "",
             [state] { return std::make_unique<MockCameraSession>(state); },
             [](std::string_view) -> std::optional<CameraPathInfo> {
               return std::nullopt;
             });
  EXPECT_TRUE(cam.capture().empty());
  EXPECT_TRUE(cam.captureAveraged(kTestAverageFrames3).empty());
  EXPECT_TRUE(cam.captureHDR().empty());
  EXPECT_EQ(state->open_count, 0);
  EXPECT_EQ(state->detect_query_count, 0);
  EXPECT_FALSE(cam.supportsManualExposure());
}

TEST_F(CameraTest, UnresolvedDeviceBlocksEveryCaptureRouteAndEmitter) {
  enum class CaptureKind : std::uint8_t { Single, Averaged, Hdr, Enrollment };
  const std::array<CaptureKind, 4> kinds = {
      CaptureKind::Single, CaptureKind::Averaged,
      CaptureKind::Hdr, CaptureKind::Enrollment};
  for (const auto kind : kinds) {
    SCOPED_TRACE(static_cast<int>(kind));
    auto state = std::make_shared<SessionState>();
    int resolution_count = 0;
    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state] { return std::make_unique<MockCameraSession>(state); },
        [&resolution_count](std::string_view path)
            -> std::optional<CameraPathInfo> {
          EXPECT_EQ(path, kRequestedDevice);
          ++resolution_count;
          return std::nullopt;
        });
    cv::Mat result;
    switch (kind) {
    case CaptureKind::Single:
      result = cam.capture();
      break;
    case CaptureKind::Averaged:
      result = cam.captureAveraged(kTestAverageFrames3);
      break;
    case CaptureKind::Hdr:
      result = cam.captureHDR();
      break;
    case CaptureKind::Enrollment:
      result = cam.captureEnrollment("auto", true, kTestAverageFrames5);
      break;
    }
    EXPECT_TRUE(result.empty());
    expectNoCapture(*state, cam);
    EXPECT_EQ(resolution_count, CAPTURE_RETRY_ATTEMPTS);
    EXPECT_EQ(state->wait_count, CAPTURE_RETRY_ATTEMPTS - 1);
  }
}

TEST_F(CameraTest, InvalidSyntaxDoesNotInvokeResolverOrBackend) {
  auto state = std::make_shared<SessionState>();
  int resolution_count = 0;
  EmitterRecordingCamera cam(
      "/tmp/linuxcampam-not-a-camera", true, "",
      [state] { return std::make_unique<MockCameraSession>(state); },
      [&resolution_count](std::string_view) -> std::optional<CameraPathInfo> {
        ++resolution_count;
        return CameraPathInfo{std::string(kCanonicalDevice), kCanonicalDeviceId};
      });
  EXPECT_TRUE(cam.capture().empty());
  EXPECT_EQ(resolution_count, 0);
  expectNoCapture(*state, cam);
}

TEST_F(CameraTest, DefaultResolverRejectsInvalidSyntaxBeforeBackendOpen) {
  auto state = std::make_shared<SessionState>();
  EmitterRecordingCamera cam(
      "/tmp/linuxcampam-not-a-camera", true, "",
      [state] { return std::make_unique<MockCameraSession>(state); });
  EXPECT_TRUE(cam.capture().empty());
  expectNoCapture(*state, cam);
}

TEST_F(CameraTest, DefaultResolverRejectsMissingDevicesBeforeBackendOpen) {
  const std::array<std::string_view, 2> missing_paths = {
      "/dev/video2147483647",
      "/dev/v4l/by-id/linuxcampam-test-missing-camera"};
  for (const auto path : missing_paths) {
    SCOPED_TRACE(std::string(path));
    ASSERT_TRUE(isValidCameraPath(path));
    ASSERT_FALSE(fs::exists(path));
    auto state = std::make_shared<SessionState>();
    EmitterRecordingCamera cam(
        path, true, "",
        [state] { return std::make_unique<MockCameraSession>(state); });
    EXPECT_TRUE(cam.capture().empty());
    expectNoCapture(*state, cam);
  }
}

TEST_F(CameraTest, InvalidResolvedIdentityNeverReachesBackend) {
  const std::array<CameraPathInfo, 3> invalid = {{
      {std::string(kCanonicalDevice), -1},
      {"/tmp/not-a-video-device", kCanonicalDeviceId},
      {std::string(kCanonicalDevice), kReconnectedDeviceId}
  }};
  for (const auto &identity : invalid) {
    SCOPED_TRACE(identity.canonical_path);
    auto state = std::make_shared<SessionState>();
    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state] { return std::make_unique<MockCameraSession>(state); },
        [identity](std::string_view) -> std::optional<CameraPathInfo> {
          return identity;
        });
    EXPECT_TRUE(cam.capture().empty());
    expectNoCapture(*state, cam);
  }
}

TEST_F(CameraTest, FailedResolutionAfterCaptureDoesNotReuseCachedIdentity) {
  auto state = std::make_shared<SessionState>();
  state->mock_exposure_support = true;
  bool resolvable = true;
  EmitterRecordingCamera cam(
      kRequestedDevice, true, "",
      [state] { return std::make_unique<MockCameraSession>(state); },
      [&resolvable](std::string_view path) -> std::optional<CameraPathInfo> {
        if (!resolvable) {
          return std::nullopt;
        }
        return resolveMockDevice(path);
      });
  ASSERT_FALSE(cam.capture().empty());
  EXPECT_TRUE(cam.supportsManualExposure());
  ASSERT_EQ(state->open_count, 1);
  EXPECT_EQ(state->last_opened_path, kCanonicalDevice);
  EXPECT_EQ(state->last_queried_path, kCanonicalDevice);
  const int reads_before = state->read_count;
  const int grabs_before = state->grab_count;
  ASSERT_EQ(cam.emitter_calls, 1);

  resolvable = false;
  EXPECT_TRUE(cam.captureEnrollment("auto", true, kTestAverageFrames5).empty());
  EXPECT_EQ(state->open_count, 1);
  EXPECT_EQ(state->detect_query_count, 1);
  EXPECT_EQ(state->read_count, reads_before);
  EXPECT_EQ(state->grab_count, grabs_before);
  EXPECT_EQ(cam.emitter_calls, 1);
  EXPECT_FALSE(cam.supportsManualExposure());
}

TEST_F(CameraTest, RetryResolvesFreshIdentityBeforeOpening) {
  auto state = std::make_shared<SessionState>();
  int resolution_count = 0;
  Camera cam(
      kRequestedDevice, false, "",
      [state] { return std::make_unique<MockCameraSession>(state); },
      [&resolution_count](std::string_view path)
          -> std::optional<CameraPathInfo> {
        EXPECT_EQ(path, kRequestedDevice);
        if (++resolution_count == 1) {
          return std::nullopt;
        }
        return CameraPathInfo{std::string(kReconnectedDevice),
                              kReconnectedDeviceId};
      });
  EXPECT_FALSE(cam.capture().empty());
  EXPECT_EQ(resolution_count, 2);
  EXPECT_EQ(state->open_count, 1);
  EXPECT_EQ(state->last_opened_path, kReconnectedDevice);
  EXPECT_EQ(state->last_queried_path, kReconnectedDevice);
}
