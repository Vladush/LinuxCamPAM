#include "../src/service/camera.hpp"
#include "../src/service/camera_frames.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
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
      << "exec sleep 30\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  // The script must write its process ID before this deadline, also under
  // an emulator such as QEMU; so it is not a short one.
  constexpr int kTriggerTimeoutMs = 1500;
  constexpr auto kMaxTriggerElapsed = std::chrono::milliseconds(3000);
  constexpr auto kPollStep = std::chrono::milliseconds(5);

  Camera cam("/dev/video0", true, script);
  cam.setIrEmitterTimeoutMs(kTriggerTimeoutMs);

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

TEST_F(CameraTest, TriggerIrEmitterGivesTheEmitterNoInheritedDescriptors) {
  // A descriptor of the daemon that is not close-on-exec: only the spawn
  // actions can keep it out of the emitter, which runs as root.
  std::array<int, 2> pipefd{};
  ASSERT_EQ(pipe(pipefd.data()), 0);
  struct ClosePipe {
    std::array<int, 2> fds;
    ~ClosePipe() {
      (void)close(fds.at(0));
      (void)close(fds.at(1));
    }
    ClosePipe(const ClosePipe &) = delete;
    ClosePipe &operator=(const ClosePipe &) = delete;
    ClosePipe(ClosePipe &&) = delete;
    ClosePipe &operator=(ClosePipe &&) = delete;
  } close_pipe{pipefd};
  ASSERT_GT(pipefd.at(1), STDERR_FILENO);

  std::string tmpl = "/tmp/linuxcampam-irfds-XXXXXX";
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

  // The emitter has no output, so the script writes what it sees to a file.
  const fs::path report = tmp_dir / "report.txt";
  const fs::path script = tmp_dir / "check_fds.sh";
  const std::string leaked = std::to_string(pipefd.at(1));
  {
    std::ofstream f(script);
    // Only shell builtins look at the descriptors, so no helper process is
    // needed to read them.
    f << "#!/bin/sh\n"
      << "result=clean\n"
      << "if [ -p \"/proc/$$/fd/" << leaked << "\" ]; then\n"
      << "  result=inherited\n"
      << "fi\n"
      << "for fd in 0 1 2; do\n"
      << "  [ \"/proc/$$/fd/$fd\" -ef /dev/null ] || result=stdio\n"
      << "done\n"
      << "echo \"$result\" > '" << report.string() << "'\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  Camera cam("/dev/video0", true, script);
  cam.triggerIrEmitter();

  std::string result;
  {
    std::ifstream in(report);
    in >> result;
  }
  EXPECT_EQ(result, "clean");
}

TEST_F(CameraTest, TriggerIrEmitterCanKeepTheEmitterInTheGroupOfTheCaller) {
  std::string tmpl = "/tmp/linuxcampam-irgrp-XXXXXX";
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

  // The script reports its process ID and its process group, the fifth field
  // of /proc/<pid>/stat. Only shell builtins are used. A subshell reads the
  // file: user-mode QEMU, which runs the tests of some architectures, gives a
  // process a made-up stat file of itself, with 0 as the group.
  const fs::path report = tmp_dir / "ids.txt";
  const fs::path script = tmp_dir / "pgrp.sh";
  {
    std::ofstream f(script);
    f << "#!/bin/sh\n"
      << "(\n"
      << "  read -r _pid _comm _state _ppid pgrp _rest < /proc/$$/stat\n"
      << "  echo \"$$ $pgrp\" > '" << report.string() << "'\n"
      << ")\n"
      << ":\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  const auto run = [&](bool own_group) {
    std::error_code ec;
    fs::remove(report, ec);
    Camera cam("/dev/video0", true, script);
    cam.setIrEmitterOwnProcessGroup(own_group);
    cam.triggerIrEmitter();
    std::pair<pid_t, pid_t> ids{-1, -1};
    std::ifstream in(report);
    in >> ids.first >> ids.second;
    return ids;
  };

  // The default: a group of its own, which the camera kills as a whole.
  const auto own = run(true);
  ASSERT_GT(own.first, 0);
  EXPECT_EQ(own.second, own.first);

  // For the verification worker: the group of the caller. The supervisor
  // kills that group at the deadline, and with it a hanging emitter.
  const auto shared = run(false);
  ASSERT_GT(shared.first, 0);
  EXPECT_EQ(shared.second, getpgrp());
  EXPECT_NE(shared.second, shared.first);
}

TEST_F(CameraTest, TimeoutInTheGroupOfTheCallerKillsOnlyTheEmitter) {
  std::string tmpl = "/tmp/linuxcampam-irgrpkill-XXXXXX";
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

  const fs::path pid_file = tmp_dir / "emitter.pid";
  const fs::path script = tmp_dir / "hang.sh";
  {
    std::ofstream f(script);
    f << "#!/bin/sh\n"
      << "echo $$ > '" << pid_file.string() << "'\n"
      << "exec sleep 30\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  // The script must write its process ID before this deadline, also under
  // an emulator such as QEMU; so it is not a short one.
  constexpr int kTriggerTimeoutMs = 1500;
  constexpr auto kMaxTriggerElapsed = std::chrono::milliseconds(3000);

  Camera cam("/dev/video0", true, script);
  cam.setIrEmitterOwnProcessGroup(false);
  cam.setIrEmitterTimeoutMs(kTriggerTimeoutMs);

  // The emitter is in the group of this test. A kill of the group would end
  // the test; a kill of a group named after the emitter would reach nobody,
  // and the call would wait for the 30 seconds of the script.
  const auto start = std::chrono::steady_clock::now();
  cam.triggerIrEmitter();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_LT(elapsed, kMaxTriggerElapsed);

  pid_t emitter = -1;
  {
    std::ifstream pf(pid_file);
    pf >> emitter;
  }
  ASSERT_GT(emitter, 0);
  // Killed and collected: it is no child of this process any more.
  int status = 0;
  errno = 0;
  EXPECT_EQ(waitpid(emitter, &status, WNOHANG), -1);
  EXPECT_EQ(errno, ECHILD);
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
  // Every read takes this long.
  int read_delay_ms = 0;
  // After this many reads none succeeds any more; negative means never.
  int fail_after_reads = -1;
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

    if (state_->read_delay_ms > 0) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(state_->read_delay_ms));
    }
    if (state_->fail_after_reads >= 0 &&
        state_->read_count > state_->fail_after_reads) {
      frame = cv::Mat();
      return false;
    }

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

namespace {
constexpr uint8_t kIrDarkPixelVal = 1;        // below the dark threshold of 3
constexpr uint8_t kIrSaturatedPixelVal = 255; // every pixel clipped
constexpr int kIrAmbiguousStep = 10;

// The tests below count the bursts. One retry, so two bursts: a change of
// this number must be a decision, not a side effect.
static_assert(linuxcampam::IR_BURST_RETRY_ATTEMPTS == 2,
              "an IR capture reads one burst and retries once");

// One IR burst as a mock session plays it: for each read, whether it
// succeeds and which brightness the frame has.
struct IrBurstCase {
  const char *name;
  bool (*read_ok)(int index);
  uint8_t (*pixel)(int index);
};

bool readAlwaysOk(int) { return true; }
bool readDropsThird(int index) { return index != 2; }
uint8_t pixelDark(int) { return kIrDarkPixelVal; }
uint8_t pixelLit(int) { return kIrLitPixelVal; }
uint8_t pixelSaturated(int) { return kIrSaturatedPixelVal; }
uint8_t pixelRamp(int index) {
  return static_cast<uint8_t>((index + 1) * kIrAmbiguousStep);
}
uint8_t pixelTwoLitThenDark(int index) {
  return index < 2 ? kIrLitPixelVal : kIrDarkPixelVal;
}

// Bursts that must never give a frame: a frame from one of them would let an
// unlit or unusable picture through as a live IR capture.
const std::array<IrBurstCase, 4> kFailingIrBursts = {{
    {"all frames dark", readAlwaysOk, pixelDark},
    {"ambiguous brightness", readAlwaysOk, pixelRamp},
    {"one dropped read", readDropsThird, pixelLit},
    {"all frames overexposed", readAlwaysOk, pixelSaturated},
}};

void scriptWarmup(SessionState &state) {
  for (int i = 0; i < linuxcampam::CAMERA_WARMUP_FRAMES; ++i) {
    state.read_results.push_back(true);
    state.read_values.push_back(kIrLitPixelVal);
  }
}

void scriptBurst(SessionState &state, const IrBurstCase &burst, int reads) {
  for (int i = 0; i < reads; ++i) {
    state.read_results.push_back(burst.read_ok(i));
    state.read_values.push_back(burst.pixel(i));
  }
}
} // namespace

TEST_F(CameraTest, IrCaptureFailsClosedWhenBothBurstsFail) {
  constexpr int kBurstReads = linuxcampam::kDefaultMaxCandidateReads;
  for (const auto &burst : kFailingIrBursts) {
    SCOPED_TRACE(burst.name);
    auto state = std::make_shared<SessionState>();
    scriptWarmup(*state);
    for (int attempt = 0; attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS;
         ++attempt) {
      scriptBurst(*state, burst, kBurstReads);
    }

    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    cv::Mat frame = cam.capture();

    EXPECT_TRUE(frame.empty());
    // The warm-up and exactly two bursts: no third attempt, and no read past
    // the script, where the mock would hand out a bright frame.
    EXPECT_EQ(state->read_count,
              linuxcampam::CAMERA_WARMUP_FRAMES +
                  linuxcampam::IR_BURST_RETRY_ATTEMPTS * kBurstReads);
    EXPECT_EQ(state->read_seq_idx, state->read_results.size());
    EXPECT_EQ(cam.emitter_calls, 1);
  }
}

TEST_F(CameraTest, IrCaptureStopsAfterTheFirstGoodBurst) {
  constexpr int kBurstReads = linuxcampam::kDefaultMaxCandidateReads;
  const IrBurstCase lit = {"lit", readAlwaysOk, pixelLit};

  // A good first burst: no second one is read.
  {
    auto state = std::make_shared<SessionState>();
    scriptWarmup(*state);
    scriptBurst(*state, lit, kBurstReads);
    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    EXPECT_FALSE(cam.capture().empty());
    EXPECT_EQ(state->read_count,
              linuxcampam::CAMERA_WARMUP_FRAMES + kBurstReads);
  }

  // A dark first burst and a good second one: the one retry is used.
  {
    auto state = std::make_shared<SessionState>();
    scriptWarmup(*state);
    scriptBurst(*state, kFailingIrBursts.front(), kBurstReads);
    scriptBurst(*state, lit, kBurstReads);
    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    EXPECT_FALSE(cam.capture().empty());
    EXPECT_EQ(state->read_count,
              linuxcampam::CAMERA_WARMUP_FRAMES + 2 * kBurstReads);
  }
}

TEST_F(CameraTest, IrAveragedCaptureFailsClosedWhenBothBurstsFail) {
  // collectLitFramesResult(3) reads max(6, 3 * 2 + 2) = 8 candidates.
  constexpr int kBurstReads = std::max(linuxcampam::kDefaultMaxCandidateReads,
                                       kTestAverageFrames3 * 2 + 2);
  // A strobe with two lit frames only: fewer than the three wanted.
  const IrBurstCase too_few_lit = {"too few lit frames", readAlwaysOk,
                                   pixelTwoLitThenDark};
  std::vector<IrBurstCase> bursts(kFailingIrBursts.begin(),
                                  kFailingIrBursts.end());
  bursts.push_back(too_few_lit);

  for (const auto &burst : bursts) {
    SCOPED_TRACE(burst.name);
    auto state = std::make_shared<SessionState>();
    scriptWarmup(*state);
    for (int attempt = 0; attempt < linuxcampam::IR_BURST_RETRY_ATTEMPTS;
         ++attempt) {
      scriptBurst(*state, burst, kBurstReads);
    }

    EmitterRecordingCamera cam(
        kRequestedDevice, true, "",
        [state]() { return std::make_unique<MockCameraSession>(state); },
        resolveMockDevice);
    cv::Mat frame = cam.captureAveraged(kTestAverageFrames3);

    EXPECT_TRUE(frame.empty());
    EXPECT_EQ(state->read_count,
              linuxcampam::CAMERA_WARMUP_FRAMES +
                  linuxcampam::IR_BURST_RETRY_ATTEMPTS * kBurstReads);
    EXPECT_EQ(state->read_seq_idx, state->read_results.size());
  }
}

TEST_F(CameraTest, AStalledReadEndsTheReadsOfEveryCapture) {
  // Every read takes longer than the stall limit. The good ones must not
  // count as a stall; the first bad one must be the last read.
  constexpr int kReadDelayMs = 5;
  constexpr int kStallMs = 2;
  using Route = std::function<cv::Mat(Camera &)>;
  const std::array<Route, 4> routes = {{
      [](Camera &cam) { return cam.capture(); },
      [](Camera &cam) { return cam.captureAveraged(kTestAverageFrames3); },
      [](Camera &cam) { return cam.captureHDR(); },
      [](Camera &cam) {
        return cam.captureEnrollment("off", true, kTestAverageFrames3);
      },
  }};

  for (const bool is_ir : {false, true}) {
    // The camera stalls in the warm-up, and right after it.
    for (const int good_reads : {0, linuxcampam::CAMERA_WARMUP_FRAMES}) {
      for (size_t i = 0; i < routes.size(); ++i) {
        SCOPED_TRACE(::testing::Message() << "ir=" << is_ir << " good_reads="
                                          << good_reads << " route=" << i);
        auto state = std::make_shared<SessionState>();
        state->mock_exposure_support = true;
        state->read_delay_ms = kReadDelayMs;
        state->fail_after_reads = good_reads;

        EmitterRecordingCamera cam(
            kRequestedDevice, is_ir, "",
            [state]() { return std::make_unique<MockCameraSession>(state); },
            resolveMockDevice);
        cam.setReadStallMs(kStallMs);

        EXPECT_TRUE(routes.at(i)(cam).empty());
        EXPECT_EQ(state->read_count, good_reads + 1);
        if (good_reads == 0) {
          EXPECT_EQ(state->grab_count, 0);
        }
        // HDR has changed the exposure mode; it must be back.
        EXPECT_FALSE(state->manual_exposure_active);
      }
    }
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
