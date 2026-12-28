
#include "service/auth_engine.hpp"
#include "service/icamera.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <linux/videodev2.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include "json.hpp"
#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace fs = std::filesystem;

using ::testing::NiceMock;
using ::testing::Return;
using ::testing::StrictMock;

// RAII guard to clean up config file even on ASSERT failure
struct TempConfigFile {
  std::string path;
  explicit TempConfigFile(std::string p) : path(std::move(p)) {}
  ~TempConfigFile() { fs::remove(path); }
  TempConfigFile(const TempConfigFile&) = delete;
  TempConfigFile& operator=(const TempConfigFile&) = delete;
  TempConfigFile(TempConfigFile&&) = delete;
  TempConfigFile& operator=(TempConfigFile&&) = delete;
};

constexpr int MOCK_FRAME_WIDTH = 640;
constexpr int MOCK_FRAME_HEIGHT = 480;
constexpr int MOCK_EMBEDDING_SIZE = 128;

class MockCamera : public ICamera {
public:
  MOCK_METHOD(cv::Mat, capture, (), (override));
  MOCK_METHOD(cv::Mat, captureHDR, (), (override));
  MOCK_METHOD(cv::Mat, captureAveraged, (int), (override));
  MOCK_METHOD(bool, supportsManualExposure, (), (const, override));
  MOCK_METHOD(void, triggerIrEmitter, (), (override));
};

class AuthEngineTest : public ::testing::Test {
public:
  void SetUp() override {
    fs::create_directories("/tmp/linuxcampam_test_users");

    std::ofstream config_file("test_auth_config.ini");
    config_file << "[Paths]\n"
                << "users_dir=/tmp/linuxcampam_test_users\n"
#ifdef LINUXCAMPAM_TEST_MODELS_DIR
                << "models_dir=" << LINUXCAMPAM_TEST_MODELS_DIR << "\n"
#endif
                << "\n"
                << "[Cameras]\n"
                << "names=mock_cam\n"
                << "\n"
                << "[Camera.mock_cam]\n"
                << "path=/dev/video0\n"
                << "type=rgb\n"
                << "\n"
                << "[Auth]\n"
                << "timeout_ms=30000\n"
                << "\n"
                << "[Security]\n"
                << "lockout_attempts=3\n"
                << "lockout_duration_sec=60\n";
    config_file.close();

    auth_engine = std::make_unique<AuthEngine>();
  }

  void TearDown() override {
    if (fs::exists("test_auth_config.ini"))
      fs::remove("test_auth_config.ini");

    if (fs::exists("/tmp/linuxcampam_test_users"))
      fs::remove_all("/tmp/linuxcampam_test_users");
  }

  // Returns a JSON-formatted string like "[0.1, 0.1, ...]" with
  // MOCK_EMBEDDING_SIZE elements, suitable for embedding in test JSON files.
  static std::string makeDummyVec() {
    std::string vec = "[";
    for (int k = 0; k < MOCK_EMBEDDING_SIZE; ++k)
      vec += (k == 0 ? "0.1" : ", 0.1");
    vec += ']';
    return vec;
  }

  // Writes a user JSON file with a single embedding entry under embeddings_rgb.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) - local test helper; parameters are self-documenting.
  void writeUserWithEmbedding(const std::string &username,
                              const std::string &label) {
    std::string vec = makeDummyVec();
    std::ofstream f("/tmp/linuxcampam_test_users/" + username + ".json");
    f << "{\n"
      << "  \"embeddings_rgb\": [\n"
      << "    {\"label\": \"" << label << "\", \"data\": " << vec << "}\n"
      << "  ]\n"
      << "}";
    f.close();
  }

  // Initializes the engine with a NiceMock camera that returns nothing.
  void initWithMockCamera() {
    auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
      return std::make_unique<NiceMock<MockCamera>>();
    });
    ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));
  }

  // Forwarders for private APIs (friend access isn't inherited by TEST_F subclasses).
  static bool isUserLockedOut(AuthEngine &engine, std::string_view user) {
    return engine.isUserLockedOut(user);
  }
  static void recordAuthAttempt(AuthEngine &engine, std::string_view user,
                                bool success) {
    engine.recordAuthAttempt(user, success);
  }
  static void setPolicy(AuthEngine &engine, Configuration::AuthPolicy policy) {
    engine.config.policy = policy;
  }
  static void setMaxEmbeddings(AuthEngine &engine, int limit) {
    engine.config.max_embeddings = limit;
  }
  static void setTimeoutMs(AuthEngine &engine, int timeout_ms) {
    engine.config.timeout_ms = timeout_ms;
  }
  static void useModels(AuthEngine &engine, const cv::Ptr<cv::FaceDetectorYN> &detector,
                        const cv::Ptr<cv::FaceRecognizerSF> &recognizer) {
    constexpr float kDefaultThreshold = 0.5F;
    constexpr int kHighLockoutAttempts = 10000;
    engine.detector = detector;
    engine.recognizer = recognizer;
    engine.config.users_dir = "/tmp/linuxcampam_test_users";
    engine.config.gpu_throttle_ms = 0;
    engine.config.gpu_flush = false;
    engine.config.threshold = kDefaultThreshold;
    engine.config.lockout_attempts = kHighLockoutAttempts;
  }
  static constexpr int kDefaultVerifyAverageFrames = 3;
  static constexpr int kDefaultEnrollAverageFrames = 5;
  static void setVerifyAveraging(AuthEngine &engine, bool enabled,
                                int frames = kDefaultVerifyAverageFrames) {
    engine.config.verify_averaging = enabled;
    engine.config.verify_average_frames = frames;
  }
  static void setEnrollAveraging(AuthEngine &engine, bool enabled,
                                int frames = kDefaultEnrollAverageFrames) {
    engine.config.enroll_averaging = enabled;
    engine.config.enroll_average_frames = frames;
  }
  static void clearActiveCameras(AuthEngine &engine) {
    engine.active_cameras.clear();
  }
  static void addActiveCamera(AuthEngine &engine, std::unique_ptr<ICamera> cam,
                              Configuration::CameraDefinition def) {
    engine.active_cameras.push_back({std::move(cam), std::move(def)});
  }
  static ICamera *firstCamera(AuthEngine &engine) {
    return engine.active_cameras.empty()
               ? nullptr
               : engine.active_cameras.front().cam.get();
  }

  std::unique_ptr<AuthEngine> auth_engine;
};

TEST_F(AuthEngineTest, InitializationLoadsCameras) {
  bool factory_called = false;
  auth_engine->setCameraFactory(
      [&](const Configuration::CameraDefinition &def) {
        factory_called = true;
        EXPECT_EQ(def.id, "mock_cam");
        return std::make_unique<NiceMock<MockCamera>>();
      });

  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));
  EXPECT_TRUE(factory_called)
      << "Camera factory should have been called during init";
}

TEST_F(AuthEngineTest, VerifyUserReturnsFalseWhenNotEnrolled) {
  initWithMockCamera();

  AuthResult result = auth_engine->verifyUserWithDetails("ghost_user");
  EXPECT_FALSE(result.success);
  EXPECT_FALSE(result.reason.empty());
}

TEST_F(AuthEngineTest, RateLimitingLockout) {
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    cv::Mat black_frame =
        cv::Mat::zeros(MOCK_FRAME_HEIGHT, MOCK_FRAME_WIDTH, CV_8UC3);
    ON_CALL(*mock, capture()).WillByDefault(Return(black_frame));
    return mock;
  });
  EXPECT_TRUE(auth_engine->init("test_auth_config.ini"));

  writeUserWithEmbedding("user_limited", "default");

  for (int i = 0; i < 3; ++i) {
    AuthResult res = auth_engine->verifyUserWithDetails("user_limited");
    EXPECT_FALSE(res.success);
  }

  AuthResult lockoutRes = auth_engine->verifyUserWithDetails("user_limited");
  EXPECT_FALSE(lockoutRes.success);
  EXPECT_THAT(lockoutRes.reason, ::testing::HasSubstr("locked"));
}

TEST_F(AuthEngineTest, HandlesEmptyFramesGracefully) {
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    EXPECT_CALL(*mock, capture()).WillOnce(Return(cv::Mat()));
    return mock;
  });
  EXPECT_TRUE(auth_engine->init("test_auth_config.ini"));

  writeUserWithEmbedding("user_empty_frame", "default");

  AuthResult res = auth_engine->verifyUserWithDetails("user_empty_frame");
  EXPECT_FALSE(res.success);
}

TEST_F(AuthEngineTest, EngineOfTheWorkerKeepsTheEmitterInTheGroupOfTheWorker) {
  std::string tmpl = "/tmp/linuxcampam-engine-emitter-XXXXXX";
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

  // Asked for its version, the script leaves a marker. Asked to run, it
  // reports its process ID and its process group, the fifth field of
  // /proc/<pid>/stat. A subshell reads the file: user-mode QEMU, which runs
  // the tests of some architectures, gives a process a made-up stat file of
  // itself, with 0 as the group.
  const fs::path marker = tmp_dir / "version_asked";
  const fs::path report = tmp_dir / "ids.txt";
  const fs::path script = tmp_dir / "emitter.sh";
  {
    std::ofstream f(script);
    f << "#!/bin/sh\n"
      << "if [ \"$1\" = \"-V\" ]; then\n"
      << "  echo asked > '" << marker.string() << "'\n"
      << "  echo 6.1.2\n"
      << "  exit 0\n"
      << "fi\n"
      << "(\n"
      << "  read -r _pid _comm _state _ppid pgrp _rest < /proc/$$/stat\n"
      << "  echo \"$$ $pgrp\" > '" << report.string() << "'\n"
      << ")\n"
      << ":\n";
  }
  ASSERT_EQ(chmod(script.c_str(), 0755), 0);

  const std::string config_path = (tmp_dir / "config.ini").string();
  {
    std::ofstream cfg(config_path);
    cfg << "[Paths]\n"
        << "users_dir=/tmp/linuxcampam_test_users\n"
        << "ir_emitter_path=" << script.string() << "\n\n"
        << "[Cameras]\nnames=ir_cam\n\n"
        << "[Camera.ir_cam]\npath=/dev/video0\ntype=ir\n";
  }

  const auto emitter_ids = [&](AuthEngine &engine) {
    std::pair<pid_t, pid_t> ids{-1, -1};
    ICamera *camera = firstCamera(engine);
    if (camera != nullptr) {
      camera->triggerIrEmitter();
      std::ifstream in(report);
      in >> ids.first >> ids.second;
    }
    return ids;
  };

  // The daemon: the version goes to its log, and the emitter gets a process
  // group of its own.
  {
    AuthEngine daemon_engine;
    ASSERT_TRUE(daemon_engine.init(config_path, false));
    EXPECT_TRUE(fs::exists(marker));
    const auto ids = emitter_ids(daemon_engine);
    ASSERT_GT(ids.first, 0);
    EXPECT_EQ(ids.second, ids.first);
  }
  fs::remove(marker);
  fs::remove(report);

  // The verification worker: no helper outside its process group. The
  // supervisor kills that group at the deadline.
  {
    AuthEngine worker_engine;
    worker_engine.setHelpersShareProcessGroup(true);
    ASSERT_TRUE(worker_engine.init(config_path, false));
    EXPECT_FALSE(fs::exists(marker));
    const auto ids = emitter_ids(worker_engine);
    ASSERT_GT(ids.first, 0);
    EXPECT_EQ(ids.second, getpgrp());
    EXPECT_NE(ids.second, ids.first);
  }
}

TEST_F(AuthEngineTest, MissingModelFilesFailClosed) {
  const TempConfigFile guard("/tmp/linuxcampam_test_bad_models.ini");
  {
    std::ofstream config_file(guard.path);
    config_file << "[Paths]\n"
                << "users_dir=/tmp/linuxcampam_test_users\n"
                << "models_dir=/nonexistent/linuxcampam-models\n"
                << "\n"
                << "[Cameras]\n"
                << "names=mock_cam\n"
                << "\n"
                << "[Camera.mock_cam]\n"
                << "path=/dev/video0\n"
                << "type=rgb\n";
  }
  auth_engine->setCameraFactory([](const Configuration::CameraDefinition &) {
    return std::make_unique<NiceMock<MockCamera>>();
  });
  writeUserWithEmbedding("enrolled_user", "default");

  // When the models are loaded at the start, the start fails.
  EXPECT_FALSE(auth_engine->init(guard.path));

  // The daemon and its worker load them with the first request. Then that
  // request fails, and it is not the fault of the face.
  ASSERT_TRUE(auth_engine->init(guard.path, false));
  const AuthResult res = auth_engine->verifyUserWithDetails("enrolled_user");
  EXPECT_FALSE(res.success);
  EXPECT_EQ(res.reason, "Failed to load models");
  EXPECT_EQ(classifyAuthFailure(res), AuthFailureKind::Capture);

  EXPECT_FALSE(auth_engine->enrollUser("new_user").first);
  EXPECT_FALSE(fs::exists("/tmp/linuxcampam_test_users/new_user.json"));
  EXPECT_FALSE(auth_engine->testCameraAndAuth());
}

// --- setLabel tests ---

TEST_F(AuthEngineTest, SetLabelPromotesPendingEmbedding) {
  initWithMockCamera();

  std::string vec = makeDummyVec();
  std::ofstream user_file("/tmp/linuxcampam_test_users/test_user.json");
  user_file << "{\n"
            << "  \"_pending_rgb\": " << vec << "\n"
            << "}";
  user_file.close();

  EXPECT_TRUE(auth_engine->setLabel("test_user", "my_label"));

  std::ifstream verify_file("/tmp/linuxcampam_test_users/test_user.json");
  nlohmann::json j;
  verify_file >> j;
  EXPECT_FALSE(j.contains("_pending_rgb"));
  ASSERT_TRUE(j.contains("embeddings_rgb"));
  ASSERT_EQ(j.at("embeddings_rgb").size(), 1);
  EXPECT_EQ(j.at("embeddings_rgb").at(0).at("label"), "my_label");

  // Verify embedding data survived the round-trip
  auto stored = j.at("embeddings_rgb").at(0).at("data").get<std::vector<float>>();
  ASSERT_EQ(stored.size(), MOCK_EMBEDDING_SIZE);
  for (int k = 0; k < MOCK_EMBEDDING_SIZE; ++k) {
    EXPECT_FLOAT_EQ(stored.at(k), 0.1f);
  }
}

TEST_F(AuthEngineTest, SetLabelReturnsFalseWithoutPendingData) {
  initWithMockCamera();

  // User file exists but has no _pending_* keys
  writeUserWithEmbedding("test_user", "existing");

  EXPECT_FALSE(auth_engine->setLabel("test_user", "new_label"));
}

TEST_F(AuthEngineTest, SetLabelIgnoresInvalidPendingEmbedding) {
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini", false));

  // Right size but zero norm: only the validation of the pending data keeps
  // it from becoming a stored embedding.
  {
    nlohmann::json user_data = {
        {"_pending_rgb", std::vector<float>(MOCK_EMBEDDING_SIZE, 0.0f)}};
    std::ofstream user_file("/tmp/linuxcampam_test_users/pending_user.json");
    user_file << user_data;
  }

  EXPECT_FALSE(auth_engine->setLabel("pending_user", "my_label"));

  std::ifstream verify_file("/tmp/linuxcampam_test_users/pending_user.json");
  nlohmann::json j;
  verify_file >> j;
  EXPECT_FALSE(j.contains("embeddings_rgb"));
}

// --- removeEmbedding tests ---

TEST_F(AuthEngineTest, RemoveEmbeddingDeletesCorrectLabel) {
  initWithMockCamera();

  std::string vec = makeDummyVec();
  std::ofstream user_file("/tmp/linuxcampam_test_users/test_user.json");
  user_file << "{\n"
            << "  \"embeddings_rgb\": [\n"
            << "    {\"label\": \"label_to_keep\", \"data\": " << vec << "},\n"
            << "    {\"label\": \"label_to_remove\", \"data\": " << vec << "}\n"
            << "  ]\n"
            << "}";
  user_file.close();

  EXPECT_TRUE(auth_engine->removeEmbedding("test_user", "label_to_remove"));

  std::ifstream verify_file("/tmp/linuxcampam_test_users/test_user.json");
  nlohmann::json j;
  verify_file >> j;
  ASSERT_EQ(j.at("embeddings_rgb").size(), 1);
  EXPECT_EQ(j.at("embeddings_rgb").at(0).at("label"), "label_to_keep");
}

TEST_F(AuthEngineTest, RemoveEmbeddingReturnsFalseForNonexistentLabel) {
  initWithMockCamera();

  writeUserWithEmbedding("test_user", "existing_label");

  EXPECT_FALSE(auth_engine->removeEmbedding("test_user", "no_such_label"));
}

TEST_F(AuthEngineTest, RemoveEmbeddingReturnsFalseForMissingUser) {
  initWithMockCamera();

  EXPECT_FALSE(auth_engine->removeEmbedding("nonexistent_user", "any_label"));
}

// --- trainUser tests ---

TEST_F(AuthEngineTest, TrainUserHandlesMissingFace) {
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    EXPECT_CALL(*mock, captureAveraged(::testing::_)).WillOnce(Return(cv::Mat()));
    return mock;
  });
  EXPECT_TRUE(auth_engine->init("test_auth_config.ini"));

  std::ofstream user_file("/tmp/linuxcampam_test_users/test_user.json");
  user_file << "{}";
  user_file.close();

  EXPECT_FALSE(auth_engine->trainUser("test_user", "new_label", true));
}

TEST_F(AuthEngineTest, TrainUserRejectsInvalidUsername) {
  initWithMockCamera();

  EXPECT_FALSE(auth_engine->trainUser("../evil", "label", true));
  EXPECT_FALSE(auth_engine->trainUser("", "label", false));
}

TEST_F(AuthEngineTest, ValidFrameTriggersFaceDetection) {
  // Return a solid grey frame to trigger the detector without failing early on empty matrix
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    constexpr int GREY_PIXEL_VALUE = 128;
    cv::Mat grey_frame(MOCK_FRAME_HEIGHT, MOCK_FRAME_WIDTH, CV_8UC3, 
                       cv::Scalar(GREY_PIXEL_VALUE, GREY_PIXEL_VALUE, GREY_PIXEL_VALUE));
    EXPECT_CALL(*mock, capture()).WillOnce(Return(grey_frame));
    return mock;
  });
  EXPECT_TRUE(auth_engine->init("test_auth_config.ini"));

  writeUserWithEmbedding("user_valid_frame", "default");

  // Since it's just a grey frame, Yunet will detect 0 faces.
  // But this executes the detection pipeline instead of exiting early.
  AuthResult res = auth_engine->verifyUserWithDetails("user_valid_frame");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("No face detected"));
}

// --- Lockout tests ---

TEST_F(AuthEngineTest, LockoutActivatesAfterNFailures) {
  initWithMockCamera();

  ASSERT_FALSE(isUserLockedOut(*auth_engine, "alice"));
  recordAuthAttempt(*auth_engine, "alice", false);
  recordAuthAttempt(*auth_engine, "alice", false);
  EXPECT_FALSE(isUserLockedOut(*auth_engine, "alice")); // 2 < threshold of 3
  recordAuthAttempt(*auth_engine, "alice", false);
  EXPECT_TRUE(isUserLockedOut(*auth_engine, "alice")); // 3 == threshold
}

TEST_F(AuthEngineTest, LockoutBlocksVerifyWithoutModels) {
  // Ensure lockout is checked before models are loaded
  initWithMockCamera();

  recordAuthAttempt(*auth_engine, "bob", false);
  recordAuthAttempt(*auth_engine, "bob", false);
  recordAuthAttempt(*auth_engine, "bob", false);
  ASSERT_TRUE(isUserLockedOut(*auth_engine, "bob"));

  AuthResult res = auth_engine->verifyUserWithDetails("bob");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("locked"));
}

TEST_F(AuthEngineTest, SuccessfulAttemptResetsCounter) {
  initWithMockCamera();

  recordAuthAttempt(*auth_engine, "charlie", false);
  recordAuthAttempt(*auth_engine, "charlie", false);
  EXPECT_FALSE(isUserLockedOut(*auth_engine, "charlie"));

  recordAuthAttempt(*auth_engine, "charlie", true);
  EXPECT_FALSE(isUserLockedOut(*auth_engine, "charlie"));

  // Counter should be reset after success
  recordAuthAttempt(*auth_engine, "charlie", false);
  recordAuthAttempt(*auth_engine, "charlie", false);
  EXPECT_FALSE(isUserLockedOut(*auth_engine, "charlie"));
}

TEST_F(AuthEngineTest, LockoutBoundsValidation) {
  TempConfigFile guard("/tmp/test_no_lockout.ini");
  {
    std::ofstream cfg(guard.path);
    cfg << "[Paths]\nusers_dir=/tmp/linuxcampam_test_users\n\n"
        << "[Cameras]\nnames=mock_cam\n\n"
        << "[Camera.mock_cam]\npath=/dev/video0\ntype=rgb\n\n"
        << "[Security]\nlockout_attempts=0\nlockout_duration_sec=10\n";
  }

  AuthEngine engine;
  engine.setCameraFactory([](const Configuration::CameraDefinition&) {
    return std::make_unique<NiceMock<MockCamera>>();
  });
  EXPECT_FALSE(engine.init(guard.path));
}

TEST_F(AuthEngineTest, LockoutExpiresAfterDuration) {
  TempConfigFile guard("/tmp/test_short_lockout.ini");
  {
    std::ofstream cfg(guard.path);
    cfg << "[Paths]\nusers_dir=/tmp/linuxcampam_test_users\n\n"
        << "[Cameras]\nnames=mock_cam\n\n"
        << "[Camera.mock_cam]\npath=/dev/video0\ntype=rgb\n\n"
        << "[Security]\nlockout_attempts=3\nlockout_duration_sec=1\n";
  }

  AuthEngine engine;
  engine.setCameraFactory([](const Configuration::CameraDefinition&) {
    return std::make_unique<NiceMock<MockCamera>>();
  });
  ASSERT_TRUE(engine.init(guard.path));

  recordAuthAttempt(engine, "eve", false);
  recordAuthAttempt(engine, "eve", false);
  recordAuthAttempt(engine, "eve", false);
  ASSERT_TRUE(isUserLockedOut(engine, "eve"));

  std::this_thread::sleep_for(std::chrono::seconds(2));
  EXPECT_FALSE(isUserLockedOut(engine, "eve"));
}

TEST_F(AuthEngineTest, LockoutIsUserSpecific) {
  initWithMockCamera();

  recordAuthAttempt(*auth_engine, "frank", false);
  recordAuthAttempt(*auth_engine, "frank", false);
  recordAuthAttempt(*auth_engine, "frank", false);
  ASSERT_TRUE(isUserLockedOut(*auth_engine, "frank"));

  EXPECT_FALSE(isUserLockedOut(*auth_engine, "grace"));
}

// --- Permission tests ---

TEST_F(AuthEngineTest, SetLabelWritesFileWithSecurePermissions) {
  initWithMockCamera();

  std::string vec = makeDummyVec();
  {
    std::ofstream f("/tmp/linuxcampam_test_users/perm_user.json");
    f << "{\"_pending_rgb\": " << vec << "}";
  }

  ASSERT_TRUE(auth_engine->setLabel("perm_user", "perm_label"));

  struct stat st{};
  ASSERT_EQ(stat("/tmp/linuxcampam_test_users/perm_user.json", &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600u)
      << "setLabel must produce a 0600 file; POSIX open() fix is broken";

  // Biometric dir must be 0700.
  struct stat dir_st{};
  ASSERT_EQ(stat("/tmp/linuxcampam_test_users", &dir_st), 0);
  EXPECT_EQ(dir_st.st_mode & 0777, 0700u)
      << "writeJsonAtomic must tighten the users directory to 0700";

  // Ensure no stale tmp files are left behind.
  for (const auto &entry :
       fs::directory_iterator("/tmp/linuxcampam_test_users")) {
    EXPECT_EQ(entry.path().filename().string().find(".tmp."),
              std::string::npos)
        << "leftover temp file: " << entry.path();
  }
}

// --- Fail-closed config and policy tests ---

TEST_F(AuthEngineTest, InitFailsClosedOnMalformedConfig) {
  std::ofstream bad_cfg("bad_config.ini");
  bad_cfg << "[Auth]\nthreshold = not_a_float\n";
  bad_cfg.close();
  TempConfigFile guard("bad_config.ini");

  EXPECT_FALSE(auth_engine->init("bad_config.ini"))
      << "AuthEngine::init must fail-closed on malformed config";
}

TEST_F(AuthEngineTest, VerificationEnforcesTimeoutMs) {
  constexpr int kSleepDelayMs = 25;
  constexpr int kShortTimeoutMs = 5;
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(kSleepDelayMs));
      return cv::Mat::zeros(MOCK_FRAME_HEIGHT, MOCK_FRAME_WIDTH, CV_8UC3);
    });
    return mock;
  });
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));
  setTimeoutMs(*auth_engine, kShortTimeoutMs);

  writeUserWithEmbedding("timeout_user", "default");

  AuthResult res = auth_engine->verifyUserWithDetails("timeout_user");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("Verification timeout"));
}

TEST_F(AuthEngineTest, AdaptivePolicyMandatoryCaptureFailure) {
  auth_engine->setCameraFactory([&](const Configuration::CameraDefinition &) {
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(cv::Mat()));
    return mock;
  });
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));

  setPolicy(*auth_engine, Configuration::AuthPolicy::ADAPTIVE);
  clearActiveCameras(*auth_engine);

  Configuration::CameraDefinition ir_cam;
  ir_cam.id = "cam_ir";
  ir_cam.type = "ir";
  ir_cam.mandatory = true;
  addActiveCamera(*auth_engine, std::make_unique<NiceMock<MockCamera>>(), ir_cam);

  writeUserWithEmbedding("policy_user", "default");

  AuthResult res = auth_engine->verifyUserWithDetails("policy_user");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("Mandatory Camera cam_ir failed"));
}

TEST_F(AuthEngineTest, AdaptivePolicyMandatoryDarkFailure) {
  constexpr int kMinBrightnessThreshold = 50;
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));

  setPolicy(*auth_engine, Configuration::AuthPolicy::ADAPTIVE);
  clearActiveCameras(*auth_engine);

  Configuration::CameraDefinition ir_cam;
  ir_cam.id = "cam_ir";
  ir_cam.type = "ir";
  ir_cam.min_brightness = kMinBrightnessThreshold;
  ir_cam.mandatory = true;

  auto mock = std::make_unique<NiceMock<MockCamera>>();
  cv::Mat black_frame = cv::Mat::zeros(MOCK_FRAME_HEIGHT, MOCK_FRAME_WIDTH, CV_8UC3);
  ON_CALL(*mock, capture()).WillByDefault(Return(black_frame));
  addActiveCamera(*auth_engine, std::move(mock), ir_cam);

  writeUserWithEmbedding("policy_user", "default");

  AuthResult res = auth_engine->verifyUserWithDetails("policy_user");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("Mandatory Camera cam_ir too dark"));
}

TEST_F(AuthEngineTest, StrictPolicyFailsOnAnyDarkOrCaptureFailure) {
  constexpr int kMinBrightnessThreshold = 50;
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));

  setPolicy(*auth_engine, Configuration::AuthPolicy::STRICT_ALL);
  clearActiveCameras(*auth_engine);

  Configuration::CameraDefinition opt_cam;
  opt_cam.id = "cam_opt";
  opt_cam.type = "rgb";
  opt_cam.min_brightness = kMinBrightnessThreshold;
  opt_cam.mandatory = false;

  auto mock = std::make_unique<NiceMock<MockCamera>>();
  cv::Mat black_frame = cv::Mat::zeros(MOCK_FRAME_HEIGHT, MOCK_FRAME_WIDTH, CV_8UC3);
  ON_CALL(*mock, capture()).WillByDefault(Return(black_frame));
  addActiveCamera(*auth_engine, std::move(mock), opt_cam);

  writeUserWithEmbedding("policy_user", "default");

  AuthResult res = auth_engine->verifyUserWithDetails("policy_user");
  EXPECT_FALSE(res.success);
  EXPECT_THAT(res.reason, ::testing::HasSubstr("Camera cam_opt too dark"));
}

TEST_F(AuthEngineTest, LenientPolicyToleratesMandatoryCaptureFailure) {
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini"));

  setPolicy(*auth_engine, Configuration::AuthPolicy::LENIENT_ANY);
  clearActiveCameras(*auth_engine);

  Configuration::CameraDefinition ir_cam;
  ir_cam.id = "cam_ir";
  ir_cam.type = "ir";
  ir_cam.mandatory = true;

  auto mock_ir = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock_ir, capture()).WillByDefault(Return(cv::Mat())); // Capture fails
  addActiveCamera(*auth_engine, std::move(mock_ir), ir_cam);

  writeUserWithEmbedding("policy_user", "default");

  // Since IR capture fails and there are no other cameras, participants == 0
  AuthResult res = auth_engine->verifyUserWithDetails("policy_user");
  EXPECT_FALSE(res.success);
  EXPECT_EQ(res.reason, "No cameras participated");
}

// Inference doubles let policy tests exercise the real capture/brightness/data/
// detection/matching pipeline, including successful results, without face photos.
class PolicyDetector : public cv::FaceDetectorYN {
public:
  static constexpr int kInputDim = 8;
  static constexpr float kScoreThreshold = 0.9F;
  static constexpr float kNmsThreshold = 0.3F;
  static constexpr uchar kNoFacePixel = 140;
  static constexpr int kFaceFeatureCols = 15;

  cv::Size last_input_size{0, 0};
  int last_channels = 0;

  void setInputSize(const cv::Size &s) override { last_input_size = s; }
  cv::Size getInputSize() override { return last_input_size.width > 0 ? last_input_size : cv::Size{kInputDim, kInputDim}; }
  void setScoreThreshold(float) override {}
  float getScoreThreshold() override { return kScoreThreshold; }
  void setNMSThreshold(float) override {}
  float getNMSThreshold() override { return kNmsThreshold; }
  void setTopK(int) override {}
  int getTopK() override { return 1; }
  int detect(cv::InputArray image, cv::OutputArray faces) override {
    last_channels = image.channels();
    if (*image.getMat().ptr<uchar>(0, 0) == kNoFacePixel) { faces.release(); return 0; }
    cv::Mat face = cv::Mat::ones(1, kFaceFeatureCols, CV_32F);
    face.copyTo(faces);
    return 1;
  }
};

class PolicyRecognizer : public cv::FaceRecognizerSF {
public:
  static constexpr double kMatchScore = 0.9;
  static constexpr double kMismatchScore = 0.1;
  static constexpr float kMatchPixel = 100.0F;

  void alignCrop(cv::InputArray source, cv::InputArray, cv::OutputArray aligned) const override {
    source.getMat().copyTo(aligned);
  }
  void feature(cv::InputArray aligned, cv::OutputArray feature) override {
    cv::Mat value(1, MOCK_EMBEDDING_SIZE, CV_32F,
                  cv::Scalar(*aligned.getMat().ptr<uchar>(0, 0)));
    value.copyTo(feature);
  }
  double match(cv::InputArray value, cv::InputArray, int) const override {
    return value.getMat().at<float>(0, 0) == kMatchPixel ? kMatchScore : kMismatchScore;
  }
};

// Gives every person (a pixel value below 128) a vector of its own and
// compares the live vector with the stored one, as the real recognizer does.
// PolicyRecognizer above never looks at the stored vector.
class ComparingRecognizer : public PolicyRecognizer {
public:
  static std::vector<float> vectorOf(uchar person) {
    std::vector<float> values(MOCK_EMBEDDING_SIZE, 0.0F);
    values.at(person) = 1.0F;
    return values;
  }
  void feature(cv::InputArray aligned, cv::OutputArray out) override {
    const std::vector<float> values = vectorOf(*aligned.getMat().ptr<uchar>(0, 0));
    cv::Mat(values, true).reshape(1, 1).copyTo(out);
  }
  double match(cv::InputArray live, cv::InputArray stored, int) const override {
    return live.getMat().dot(stored.getMat());
  }
};

TEST_F(AuthEngineTest, TemplateOfAnotherPersonIsRejected) {
  constexpr uchar kAlice = 100;
  constexpr uchar kBob = 20;
  // useModels() sets the threshold to 0.5.
  constexpr float kBelowThreshold = 0.45F;
  constexpr float kAboveThreshold = 0.55F;

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<ComparingRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.mandatory = true;
  // Alice sits in front of the camera in every request.
  const cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim,
                      CV_8UC3, cv::Scalar::all(kAlice));
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const auto verify_against = [&engine](const std::vector<float> &stored) {
    const nlohmann::json user_data = {
        {"embeddings_rgb", nlohmann::json::array({
            {{"label", "default"}, {"data", stored}}
        })}};
    {
      std::ofstream file("/tmp/linuxcampam_test_users/target.json");
      file << user_data;
    }
    return engine.verifyUserWithDetails("target");
  };

  EXPECT_TRUE(verify_against(ComparingRecognizer::vectorOf(kAlice)).success);

  // The same face against the account of Bob.
  const AuthResult stranger =
      verify_against(ComparingRecognizer::vectorOf(kBob));
  EXPECT_FALSE(stranger.success);
  EXPECT_EQ(classifyAuthFailure(stranger), AuthFailureKind::Credential);

  // The configured threshold decides between "similar" and "the same".
  std::vector<float> similar = ComparingRecognizer::vectorOf(kBob);
  similar.at(kAlice) = kBelowThreshold;
  EXPECT_FALSE(verify_against(similar).success);
  similar.at(kAlice) = kAboveThreshold;
  EXPECT_TRUE(verify_against(similar).success);
}

TEST_F(AuthEngineTest, MultiCameraPolicyOutcomeMatrix) {
  enum class Outcome : std::uint8_t { Match, Mismatch, NoFace, MissingEmbedding, Dark, CaptureFailure };
  using Policy = Configuration::AuthPolicy;
  constexpr int kMinBrightness = 50;
  constexpr int kDarkValue = 0;
  constexpr int kNoFaceValue = 140;
  constexpr int kMismatchValue = 120;
  constexpr int kMatchValue = 100;
  constexpr float kEmbeddingVal = 0.1F;

  for (const auto policy : {Policy::STRICT_ALL, Policy::ADAPTIVE, Policy::LENIENT_ANY}) {
    for (int required = 0; required < 4; ++required) {
      for (int first = static_cast<int>(Outcome::Match); first <= static_cast<int>(Outcome::CaptureFailure); ++first) {
        for (int second = static_cast<int>(Outcome::Match); second <= static_cast<int>(Outcome::CaptureFailure); ++second) {
          SCOPED_TRACE(::testing::Message() << "policy=" << static_cast<int>(policy)
                       << " required=" << required << " outcomes=" << first << "," << second);
          AuthEngine engine;
          useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
          setPolicy(engine, policy);
          nlohmann::json data;
          const std::array<Outcome, 2> outcomes{static_cast<Outcome>(first), static_cast<Outcome>(second)};
          bool any_match = false;
          bool all_acceptable = true;
          for (size_t i = 0; i < outcomes.size(); ++i) {
            const bool mandatory = (required & (1 << i)) != 0;
            const Outcome outcome = outcomes.at(i);
            Configuration::CameraDefinition camera;
            camera.id = i == 0 ? "rgb" : "ir";
            camera.type = camera.id;
            camera.mandatory = mandatory;
            camera.min_brightness = kMinBrightness;
            auto mock = std::make_unique<NiceMock<MockCamera>>();
            cv::Mat frame;
            if (outcome != Outcome::CaptureFailure) {
              int value = outcome == Outcome::Dark ? kDarkValue
                        : outcome == Outcome::NoFace ? kNoFaceValue
                        : outcome == Outcome::Mismatch ? kMismatchValue : kMatchValue;
              frame = cv::Mat(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3, cv::Scalar::all(value));
            }
            ON_CALL(*mock, capture()).WillByDefault(Return(frame));
            addActiveCamera(engine, std::move(mock), camera);
            if (outcome != Outcome::MissingEmbedding) {
              const std::vector<float> vec(MOCK_EMBEDDING_SIZE, kEmbeddingVal);
              data.emplace("embeddings_" + camera.type, nlohmann::json::array({{{"label", "default"}, {"data", vec}}}));
            }
            any_match = any_match || outcome == Outcome::Match;
            // Adaptive permits unavailable optional cameras; a participating
            // camera's mismatch/no-face/missing template still vetoes it.
            const bool optional_unavailable = !mandatory && i == 0 && (outcome == Outcome::Dark || outcome == Outcome::CaptureFailure);
            all_acceptable = all_acceptable && (outcome == Outcome::Match ||
                (policy == Policy::ADAPTIVE && optional_unavailable));
          }
          { std::ofstream file("/tmp/linuxcampam_test_users/matrix.json"); file << data; }
          const bool expected = any_match && (policy == Policy::LENIENT_ANY || all_acceptable);
          EXPECT_EQ(engine.verifyUserWithDetails("matrix").success, expected);
        }
      }
    }
  }
}

TEST_F(AuthEngineTest, WorkerTimeoutsCannotResetSupervisorLockout) {
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini", false));
  int calls = 0;
  auth_engine->setVerificationRunner([&](std::string_view, bool) {
    ++calls;
    return AuthResult{false, "Verification timeout", 0.0f};
  });
  for (int i = 0; i < 3; ++i) EXPECT_FALSE(auth_engine->verifyUser("worker_user"));
  EXPECT_EQ(auth_engine->verifyUserWithDetails("worker_user").reason,
            "Verification timeout");
  EXPECT_EQ(calls, 4);
}

TEST_F(AuthEngineTest, WorkerFaceMismatchesTripSupervisorLockout) {
  constexpr float kMismatchScore = 0.1F;
  ASSERT_TRUE(auth_engine->init("test_auth_config.ini", false));
  int calls = 0;
  // The reason the worker reports for a normal request that does not match.
  auth_engine->setVerificationRunner([&](std::string_view, bool) {
    ++calls;
    return AuthResult{false, "Face mismatch (score: 0.100000)", kMismatchScore};
  });
  // lockout_attempts=3 in the fixture: the supervisor must refuse the fourth
  // request itself, without another worker run.
  for (int i = 0; i < 3; ++i) EXPECT_FALSE(auth_engine->verifyUser("worker_user"));
  EXPECT_EQ(auth_engine->verifyUserWithDetails("worker_user").reason,
            "User locked out");
  EXPECT_EQ(calls, 3);
}

TEST_F(AuthEngineTest, StoredEmbeddingOfAnotherModelVersionIsSkipped) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.mandatory = true;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, kValidVal);

  // The only stored embedding was made with another recognition model. The
  // mock recognizer would report a match for this frame.
  {
    nlohmann::json user_data = {
        {"embeddings_rgb", nlohmann::json::array({
            {{"label", "old"}, {"data", valid}, {"model_version", "another_model"}}
        })}};
    std::ofstream f("/tmp/linuxcampam_test_users/model_version_user.json");
    f << user_data;
  }
  EXPECT_FALSE(engine.verifyUserWithDetails("model_version_user").success);

  // The same data without a version is used, so the version was the reason.
  {
    nlohmann::json user_data = {
        {"embeddings_rgb", nlohmann::json::array({
            {{"label", "old"}, {"data", valid}}
        })}};
    std::ofstream f("/tmp/linuxcampam_test_users/model_version_user.json");
    f << user_data;
  }
  EXPECT_TRUE(engine.verifyUserWithDetails("model_version_user").success);
}

TEST_F(AuthEngineTest, DetectFacesNormalizesChannelsAndSetsInputSize) {
  AuthEngine engine;
  auto detector = cv::makePtr<PolicyDetector>();
  auto recognizer = cv::makePtr<PolicyRecognizer>();
  useModels(engine, detector, recognizer);

  cv::Mat faces;

  constexpr int kHeight360 = 360;
  constexpr int kWidth640 = 640;
  constexpr int kHeight240 = 240;
  constexpr int kWidth320 = 320;
  constexpr int kHeight600 = 600;
  constexpr int kWidth800 = 800;
  constexpr uint8_t kPixelVal = 100;
  constexpr uint8_t kAlphaOpaque = 255;

  // 1-channel (GRAY) 640x360 frame
  cv::Mat gray(kHeight360, kWidth640, CV_8UC1, cv::Scalar(kPixelVal));
  cv::Mat bgr1 = engine.detectFaces(gray, faces);
  EXPECT_EQ(bgr1.channels(), 3);
  EXPECT_EQ(bgr1.size(), cv::Size(kWidth640, kHeight360));
  EXPECT_EQ(detector->last_input_size, cv::Size(kWidth640, kHeight360));
  EXPECT_EQ(detector->last_channels, 3);
  EXPECT_EQ(faces.rows, 1);

  // 4-channel (BGRA) 320x240 frame
  cv::Mat bgra(kHeight240, kWidth320, CV_8UC4,
               cv::Scalar(kPixelVal, kPixelVal, kPixelVal, kAlphaOpaque));
  cv::Mat bgr4 = engine.detectFaces(bgra, faces);
  EXPECT_EQ(bgr4.channels(), 3);
  EXPECT_EQ(bgr4.size(), cv::Size(kWidth320, kHeight240));
  EXPECT_EQ(detector->last_input_size, cv::Size(kWidth320, kHeight240));
  EXPECT_EQ(detector->last_channels, 3);
  EXPECT_EQ(faces.rows, 1);

  // 3-channel (BGR) 800x600 frame
  cv::Mat bgr(kHeight600, kWidth800, CV_8UC3,
              cv::Scalar(kPixelVal, kPixelVal, kPixelVal));
  cv::Mat bgr3 = engine.detectFaces(bgr, faces);
  EXPECT_EQ(bgr3.channels(), 3);
  EXPECT_EQ(bgr3.size(), cv::Size(kWidth800, kHeight600));
  EXPECT_EQ(detector->last_input_size, cv::Size(kWidth800, kHeight600));
  EXPECT_EQ(detector->last_channels, 3);

  // Empty frame returns empty and clears faces
  cv::Mat empty;
  cv::Mat empty_res = engine.detectFaces(empty, faces);
  EXPECT_TRUE(empty_res.empty());
  EXPECT_TRUE(faces.empty());
}

TEST_F(AuthEngineTest, TestCameraAndAuthHandlesDynamicResolutionWithoutThrowing) {
  AuthEngine engine;
  auto detector = cv::makePtr<PolicyDetector>();
  auto recognizer = cv::makePtr<PolicyRecognizer>();
  useModels(engine, detector, recognizer);

  Configuration::CameraDefinition cam_def;
  cam_def.id = "ir_cam";
  cam_def.path = "/dev/video0";
  cam_def.type = "ir";

  constexpr int kIrHeight = 360;
  constexpr int kIrWidth = 640;
  constexpr uint8_t kIrPixelVal = 100;

  auto mock = std::make_unique<NiceMock<MockCamera>>();
  // Non-640x640 resolution (e.g. 640x360 typical of Lenovo Yoga IR sensors)
  cv::Mat ir_frame(kIrHeight, kIrWidth, CV_8UC1, cv::Scalar(kIrPixelVal));
  EXPECT_CALL(*mock, capture()).WillOnce(Return(ir_frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  EXPECT_TRUE(engine.testCameraAndAuth());
  EXPECT_EQ(detector->last_input_size, cv::Size(kIrWidth, kIrHeight));
  EXPECT_EQ(detector->last_channels, 3);
}

TEST_F(AuthEngineTest, VerifyUserRoutesToCaptureAveragedWhenConfigured) {
  AuthEngine engine;
  auto detector = cv::makePtr<PolicyDetector>();
  auto recognizer = cv::makePtr<PolicyRecognizer>();
  useModels(engine, detector, recognizer);

  constexpr float kEmbeddingVal = 0.1F;
  constexpr uint8_t kFrameBrightness = 100;
  constexpr int kVerifyAverageFrames = 4;

  // Set up enrolled user with template
  nlohmann::json user_data;
  user_data.emplace("embeddings_ir",
                    nlohmann::json::array({{{"label", "default"},
                                            {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, kEmbeddingVal)}}}));
  {
    std::ofstream file("/tmp/linuxcampam_test_users/avg_user.json");
    file << user_data;
  }

  Configuration::CameraDefinition cam_def;
  cam_def.id = "ir";
  cam_def.type = "ir";
  cam_def.mandatory = true;

  cv::Mat frame = cv::Mat(PolicyDetector::kInputDim, PolicyDetector::kInputDim,
                          CV_8UC3, cv::Scalar::all(kFrameBrightness));

  // Case 1: verify_averaging = false -> calls capture(), NOT captureAveraged()
  {
    setVerifyAveraging(engine, false);
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, capture()).WillOnce(Return(frame));
    EXPECT_CALL(*mock, captureAveraged(::testing::_)).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    EXPECT_TRUE(engine.verifyUserWithDetails("avg_user").success);
  }

  // Case 2: verify_averaging = true -> calls captureAveraged(verify_average_frames), NOT capture()
  {
    setVerifyAveraging(engine, true, kVerifyAverageFrames);
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, captureAveraged(kVerifyAverageFrames)).WillOnce(Return(frame));
    EXPECT_CALL(*mock, capture()).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    EXPECT_TRUE(engine.verifyUserWithDetails("avg_user").success);
  }
}

TEST_F(AuthEngineTest, EnrollUserPerCameraAveragingOverride) {
  AuthEngine engine;
  auto detector = cv::makePtr<PolicyDetector>();
  auto recognizer = cv::makePtr<PolicyRecognizer>();
  useModels(engine, detector, recognizer);

  constexpr uint8_t kFrameBrightness = 100;
  constexpr int kOverrideAverageFrames = 6;
  constexpr int kGlobalAverageFrames = 5;

  cv::Mat frame = cv::Mat(PolicyDetector::kInputDim, PolicyDetector::kInputDim,
                          CV_8UC3, cv::Scalar::all(kFrameBrightness));

  Configuration::CameraDefinition cam_def;
  cam_def.id = "cam";
  cam_def.type = "generic";
  cam_def.enroll_hdr = "off";

  // Case 1: Global averaging ON, but CameraDefinition specifies enroll_averaging = false
  {
    setEnrollAveraging(engine, true);
    cam_def.enroll_averaging = false;
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, capture()).WillOnce(Return(frame));
    EXPECT_CALL(*mock, captureAveraged(::testing::_)).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    auto result = engine.enrollUser("enroll_test1");
    EXPECT_TRUE(result.first);
  }

  // Case 2: Global averaging OFF, but CameraDefinition specifies enroll_averaging = true
  {
    setEnrollAveraging(engine, false);
    cam_def.enroll_averaging = true;
    cam_def.enroll_average_frames = kOverrideAverageFrames;
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, captureAveraged(kOverrideAverageFrames)).WillOnce(Return(frame));
    EXPECT_CALL(*mock, capture()).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    auto result = engine.enrollUser("enroll_test2");
    EXPECT_TRUE(result.first);
  }

  // Case 3: CameraDefinition enroll_averaging = std::nullopt -> respects global setting
  {
    setEnrollAveraging(engine, true, kGlobalAverageFrames);
    cam_def.enroll_averaging = std::nullopt;
    cam_def.enroll_average_frames = std::nullopt;
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, captureAveraged(kGlobalAverageFrames)).WillOnce(Return(frame));
    EXPECT_CALL(*mock, capture()).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    auto result = engine.enrollUser("enroll_test3");
    EXPECT_TRUE(result.first);
  }
}

TEST_F(AuthEngineTest, AuthEngineEnrollAndTrainRoutesHdrModeToCamera) {
  // Verifies that AuthEngine's enrollUser and trainUser route the configured enroll_hdr policy
  // to ICamera::captureEnrollment. (Production session capability discovery is verified in CameraTest).
  AuthEngine engine;
  auto detector = cv::makePtr<PolicyDetector>();
  auto recognizer = cv::makePtr<PolicyRecognizer>();
  useModels(engine, detector, recognizer);

  constexpr double kFrameBrightness = 50.0;
  cv::Mat frame = cv::Mat(PolicyDetector::kInputDim, PolicyDetector::kInputDim,
                          CV_8UC3, cv::Scalar::all(kFrameBrightness));

  Configuration::CameraDefinition cam_def;
  cam_def.id = "hdr_cam";
  cam_def.type = "generic";
  cam_def.enroll_hdr = "auto";
  cam_def.enroll_averaging = false;

  // Case 1: Camera supports manual exposure -> auto selects HDR
  {
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, supportsManualExposure()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock, captureHDR()).WillOnce(Return(frame));
    EXPECT_CALL(*mock, capture()).Times(0);
    EXPECT_CALL(*mock, captureAveraged(::testing::_)).Times(0);
    addActiveCamera(engine, std::move(mock), cam_def);

    auto result = engine.enrollUser("hdr_supported_user");
    EXPECT_TRUE(result.first);
  }

  // Case 2: Camera does NOT support manual exposure -> auto falls back to standard capture
  {
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, supportsManualExposure()).WillRepeatedly(Return(false));
    EXPECT_CALL(*mock, captureHDR()).Times(0);
    EXPECT_CALL(*mock, capture()).WillOnce(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    auto result = engine.enrollUser("hdr_unsupported_user");
    EXPECT_TRUE(result.first);
  }

  // Case 3: trainUser also honors active session capability detection
  {
    clearActiveCameras(engine);
    auto mock = std::make_unique<StrictMock<MockCamera>>();
    EXPECT_CALL(*mock, supportsManualExposure()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock, captureHDR()).WillOnce(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    bool trained = engine.trainUser("hdr_supported_user", "test_label");
    EXPECT_TRUE(trained);
  }
}

namespace {

class CustomDetector : public cv::FaceDetectorYN {
public:
  using DetectFn = std::function<int(cv::OutputArray)>;
  explicit CustomDetector(DetectFn fn) : fn_(std::move(fn)) {}
  void setInputSize(const cv::Size &) override {}
  cv::Size getInputSize() override { return {PolicyDetector::kInputDim, PolicyDetector::kInputDim}; }
  void setScoreThreshold(float) override {}
  float getScoreThreshold() override { return PolicyDetector::kScoreThreshold; }
  void setNMSThreshold(float) override {}
  float getNMSThreshold() override { return PolicyDetector::kNmsThreshold; }
  void setTopK(int) override {}
  int getTopK() override { return 1; }
  int detect(cv::InputArray, cv::OutputArray faces) override { return fn_(faces); }

private:
  DetectFn fn_;
};

class CustomRecognizer : public cv::FaceRecognizerSF {
public:
  using FeatureFn = std::function<void(cv::OutputArray)>;
  using MatchFn = std::function<double()>;
  CustomRecognizer(FeatureFn feature_fn, MatchFn match_fn)
      : feature_fn_(std::move(feature_fn)), match_fn_(std::move(match_fn)) {}

  void alignCrop(cv::InputArray source, cv::InputArray, cv::OutputArray aligned) const override {
    source.getMat().copyTo(aligned);
  }
  void feature(cv::InputArray, cv::OutputArray feature) override { feature_fn_(feature); }
  double match(cv::InputArray, cv::InputArray, int) const override { return match_fn_(); }

private:
  FeatureFn feature_fn_;
  MatchFn match_fn_;
};

} // namespace

TEST_F(AuthEngineTest, MalformedDetectorOutputFailsClosedWithoutException) {
  constexpr uchar kPixelVal = 100;
  constexpr int kFewCols = 5;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  const std::array<CustomDetector::DetectFn, 3> malformed_detectors = {{
      [](cv::OutputArray faces) {
        cv::Mat m = cv::Mat::ones(1, kFewCols, CV_32F);
        m.copyTo(faces);
        return 1;
      },
      [](cv::OutputArray faces) {
        cv::Mat m = cv::Mat::ones(1, PolicyDetector::kFaceFeatureCols, CV_8U);
        m.copyTo(faces);
        return 1;
      },
      [](cv::OutputArray faces) {
        cv::Mat m = cv::Mat::ones(1, PolicyDetector::kFaceFeatureCols, CV_32F);
        m.at<float>(0, linuxcampam::YUNET_FACE_SCORE_INDEX) =
            std::numeric_limits<float>::quiet_NaN();
        m.copyTo(faces);
        return 1;
      }}};

  for (size_t i = 0; i < malformed_detectors.size(); ++i) {
    SCOPED_TRACE(i);
    AuthEngine engine;
    useModels(engine, cv::makePtr<CustomDetector>(malformed_detectors.at(i)),
              cv::makePtr<PolicyRecognizer>());
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    writeUserWithEmbedding("malformed_det_user", "default");
    EXPECT_NO_THROW({
      const AuthResult res = engine.verifyUserWithDetails("malformed_det_user");
      EXPECT_FALSE(res.success);
    });
  }
}

TEST_F(AuthEngineTest, MalformedRecognizerEmbeddingFailsClosed) {
  constexpr uchar kPixelVal = 100;
  constexpr int kWrongDim = 64;
  constexpr float kFeatureVal = 0.1F;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  const std::array<CustomRecognizer::FeatureFn, 4> bad_features = {{
      [](cv::OutputArray f) { f.release(); },
      [](cv::OutputArray f) {
        cv::Mat m(1, kWrongDim, CV_32F, cv::Scalar(kFeatureVal));
        m.copyTo(f);
      },
      [](cv::OutputArray f) {
        cv::Mat m(1, MOCK_EMBEDDING_SIZE, CV_32F, cv::Scalar(kFeatureVal));
        m.at<float>(0, 0) = std::numeric_limits<float>::quiet_NaN();
        m.copyTo(f);
      },
      [](cv::OutputArray f) {
        cv::Mat m(1, MOCK_EMBEDDING_SIZE, CV_32F, cv::Scalar(kFeatureVal));
        m.at<float>(0, 0) = std::numeric_limits<float>::infinity();
        m.copyTo(f);
      }}};

  for (size_t i = 0; i < bad_features.size(); ++i) {
    SCOPED_TRACE(i);
    AuthEngine engine;
    useModels(engine, cv::makePtr<PolicyDetector>(),
              cv::makePtr<CustomRecognizer>(bad_features.at(i),
                                            []() { return PolicyRecognizer::kMatchScore; }));
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    cam_def.enroll_hdr = "off";
    cam_def.enroll_averaging = false;

    auto mock_verify = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock_verify, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock_verify), cam_def);
    writeUserWithEmbedding("bad_rec_user", "default");
    const AuthResult res = engine.verifyUserWithDetails("bad_rec_user");
    EXPECT_FALSE(res.success);
    // The recognizer failed on a frame with a face. That is not "no face",
    // which would count toward the lockout.
    EXPECT_EQ(res.reason, "Recognition error");

    clearActiveCameras(engine);
    auto mock_enroll = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock_enroll, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock_enroll), cam_def);
    EXPECT_FALSE(engine.enrollUser("bad_rec_enroll").first);
  }
}

TEST_F(AuthEngineTest, ScoreThatIsNotFiniteIsNotAMatch) {
  constexpr uchar kPixelVal = 100;
  constexpr float kFeatureVal = 0.1F;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));
  writeUserWithEmbedding("odd_score_user", "default");

  // Infinity is above every threshold.
  for (const double score : {std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(score);
    AuthEngine engine;
    useModels(engine, cv::makePtr<PolicyDetector>(),
              cv::makePtr<CustomRecognizer>(
                  [](cv::OutputArray f) {
                    cv::Mat m(1, MOCK_EMBEDDING_SIZE, CV_32F,
                              cv::Scalar(kFeatureVal));
                    m.copyTo(f);
                  },
                  [score]() { return score; }));
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    EXPECT_FALSE(engine.verifyUserWithDetails("odd_score_user").success);
  }
}

TEST_F(AuthEngineTest, StoredEmbeddingsRejectsInvalidAndSurvivesMatchException) {
  constexpr uchar kPixelVal = 100;
  constexpr int kWrongDim = 64;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  // Case 1: Only invalid stored embeddings (empty, wrong size, non-numeric,
  // zero norm) -> fails closed. The zero vector has the right size, so only
  // the validation of stored embeddings keeps it away from the recognizer,
  // which would report a match for this frame.
  {
    AuthEngine engine;
    useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    nlohmann::json user_data = {
        {"embeddings_rgb", nlohmann::json::array({
            {{"label", "empty"}, {"data", nlohmann::json::array()}},
            {{"label", "short"}, {"data", std::vector<float>(kWrongDim, kValidVal)}},
            {{"label", "bad_elem"}, {"data", nlohmann::json::array({"nan"})}},
            {{"label", "zero"}, {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, 0.0f)}}
        })}};
    {
      std::ofstream f("/tmp/linuxcampam_test_users/bad_stored.json");
      f << user_data;
    }
    EXPECT_FALSE(engine.verifyUserWithDetails("bad_stored").success);
  }

  // Case 2: Mixed invalid + valid stored embedding -> valid one still matches
  {
    AuthEngine engine;
    useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    nlohmann::json user_data = {
        {"embeddings_rgb", nlohmann::json::array({
            {{"label", "short"}, {"data", std::vector<float>(kWrongDim, kValidVal)}},
            {{"label", "valid"}, {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, kValidVal)}}
        })}};
    {
      std::ofstream f("/tmp/linuxcampam_test_users/mixed_stored.json");
      f << user_data;
    }
    EXPECT_TRUE(engine.verifyUserWithDetails("mixed_stored").success);
  }

  // Case 3: Recognizer match() throws cv::Exception -> caught per-camera, fails closed
  {
    constexpr float kFeatureVal = 0.1F;
    AuthEngine engine;
    useModels(engine, cv::makePtr<PolicyDetector>(),
              cv::makePtr<CustomRecognizer>(
                  [](cv::OutputArray f) {
                    cv::Mat m(1, MOCK_EMBEDDING_SIZE, CV_32F,
                              cv::Scalar(kFeatureVal));
                    m.copyTo(f);
                  },
                  []() -> double {
                    CV_Error(cv::Error::StsBadArg, "Simulated match error");
                  }));
    Configuration::CameraDefinition cam_def;
    cam_def.id = "rgb";
    cam_def.type = "rgb";
    cam_def.mandatory = true;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);

    writeUserWithEmbedding("throw_match_user", "default");
    AuthResult res;
    EXPECT_NO_THROW({ res = engine.verifyUserWithDetails("throw_match_user"); });
    EXPECT_FALSE(res.success);
    // The models failed, not the face. That must not count toward the
    // lockout, as "Authentication failed" does.
    EXPECT_EQ(res.reason, "Recognition error");
    EXPECT_EQ(classifyAuthFailure(res), AuthFailureKind::Capture);
  }
}

TEST_F(AuthEngineTest, UpperCaseTypeKeysFromOlderProfilesAreStillFound) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.mandatory = true;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  // Written by a daemon whose config still said `type = RGB`.
  nlohmann::json user_data = {
      {"embeddings_RGB", nlohmann::json::array({
          {{"label", "valid"}, {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, kValidVal)}}
      })}};
  {
    std::ofstream f("/tmp/linuxcampam_test_users/upper_type.json");
    f << user_data;
  }
  EXPECT_TRUE(engine.verifyUserWithDetails("upper_type").success);
}

// --- Face data of a camera type that is no longer accepted ---
// An older daemon took any type name. The admin now has to change such a
// camera to `generic`; the stored face data must still be found then.

TEST_F(AuthEngineTest, DataOfOneCustomTypeIsReadAsGeneric) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "cam";
  cam_def.type = "generic";
  cam_def.mandatory = true;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, kValidVal);
  // Written while the config said `type = webcam`. The IR data of another
  // camera is a known type and does not make the choice unclear.
  nlohmann::json user_data = {
      {"embeddings_webcam", nlohmann::json::array({
          {{"label", "keep"}, {"data", valid}},
          {{"label", "drop"}, {"data", valid}}
      })},
      {"embeddings_ir", nlohmann::json::array({
          {{"label", "ir_label"}, {"data", valid}}
      })},
      // A capture of that camera that was not labelled yet moves along.
      {"_pending_webcam", valid}};
  const std::string path = "/tmp/linuxcampam_test_users/custom_type.json";
  {
    std::ofstream f(path);
    f << user_data;
  }
  EXPECT_TRUE(engine.verifyUserWithDetails("custom_type").success);

  // The next change of the profile saves the data under the new name.
  EXPECT_TRUE(engine.removeEmbedding("custom_type", "drop"));
  nlohmann::json saved;
  {
    std::ifstream f(path);
    f >> saved;
  }
  EXPECT_FALSE(saved.contains("embeddings_webcam"));
  ASSERT_TRUE(saved.contains("embeddings_generic"));
  ASSERT_EQ(saved.at("embeddings_generic").size(), 1U);
  EXPECT_EQ(saved.at("embeddings_generic").at(0).at("label"), "keep");
  EXPECT_TRUE(saved.contains("embeddings_ir"));
  EXPECT_FALSE(saved.contains("_pending_webcam"));
  EXPECT_TRUE(saved.contains("_pending_generic"));
}

TEST_F(AuthEngineTest, CustomTypeDataIsNotGuessedWhenTheChoiceIsNotClear) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "cam";
  cam_def.type = "generic";
  cam_def.mandatory = true;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, kValidVal);
  const auto entry = [&](const char *label) {
    return nlohmann::json::array({{{"label", label}, {"data", valid}}});
  };
  const auto write_profile = [](const std::string &user,
                                const nlohmann::json &data) {
    std::ofstream f("/tmp/linuxcampam_test_users/" + user + ".json");
    f << data;
  };

  // Two old type names: either could be the camera that is `generic` now.
  write_profile("two_custom", {{"embeddings_webcam", entry("a")},
                               {"embeddings_depth", entry("b")}});
  EXPECT_FALSE(engine.verifyUserWithDetails("two_custom").success);
  EXPECT_TRUE(engine.listEmbeddings("two_custom").empty());

  // An upper-case entry that was left next to newer lower-case data is the
  // known type `rgb` in an old spelling, not a type of its own.
  write_profile("stale_upper", {{"embeddings_rgb", entry("new")},
                                {"embeddings_RGB", entry("old")}});
  EXPECT_FALSE(engine.verifyUserWithDetails("stale_upper").success);
  EXPECT_TRUE(engine.listEmbeddings("stale_upper").empty());

  // The user was enrolled again for `generic`: that data stays the only data
  // of the camera, and the old entry is not mixed into it.
  write_profile("enrolled_again", {{"embeddings_generic", entry("new")},
                                   {"embeddings_webcam", entry("old")}});
  EXPECT_EQ(engine.listEmbeddings("enrolled_again"),
            std::vector<std::string>{"new"});
}

TEST_F(AuthEngineTest, ListAndRemoveCoverDataOfACameraThatIsNotConfigured) {
  initWithMockCamera(); // config.ini names an RGB camera only
  const std::string path = "/tmp/linuxcampam_test_users/test_user.json";
  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, 0.1F);
  const auto entry = [&](const char *label) {
    return nlohmann::json{{"label", label}, {"data", valid}};
  };
  {
    std::ofstream f(path);
    // "embedding_ir" is an old single entry that was left next to the array.
    f << nlohmann::json{
        {"embeddings_ir",
         nlohmann::json::array({entry("desk"), entry("ir_only")})},
        {"embedding_ir", valid},
        {"embeddings_rgb", nlohmann::json::array({entry("desk")})},
        {"embeddings_generic", nlohmann::json::array({entry("old_cam")})}};
  }

  EXPECT_EQ(auth_engine->listEmbeddings("test_user"),
            (std::vector<std::string>{"default", "desk", "ir_only"}));
  EXPECT_TRUE(auth_engine->removeEmbedding("test_user", "ir_only"));
  EXPECT_TRUE(auth_engine->removeEmbedding("test_user", "desk"));
  EXPECT_TRUE(auth_engine->removeEmbedding("test_user", "old_cam"));
  EXPECT_TRUE(auth_engine->removeEmbedding("test_user", "default"));

  nlohmann::json saved;
  {
    std::ifstream f(path);
    f >> saved;
  }
  EXPECT_TRUE(saved.at("embeddings_ir").empty());
  EXPECT_TRUE(saved.at("embeddings_rgb").empty());
  EXPECT_TRUE(saved.at("embeddings_generic").empty());
  EXPECT_FALSE(saved.contains("embedding_ir"));
}

TEST_F(AuthEngineTest, LegacyLabelCompatibilityAndNewLabelValidation) {
  constexpr uchar kPixelVal = 100;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.enroll_hdr = "off";
  cam_def.enroll_averaging = false;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  writeUserWithEmbedding("legacy_user", "office desk");

  // Refining an existing legacy label with spaces succeeds
  EXPECT_TRUE(engine.trainUser("legacy_user", "office desk", false));

  // Creating a new invalid label (not already present, or create_new=true) is rejected
  EXPECT_FALSE(engine.trainUser("legacy_user", "new bad label", false));
  EXPECT_FALSE(engine.trainUser("legacy_user", "office desk", true));

  // Removing an existing legacy label with spaces succeeds
  EXPECT_TRUE(engine.removeEmbedding("legacy_user", "office desk"));
  EXPECT_TRUE(engine.listEmbeddings("legacy_user").empty());

  // setLabel rejects invalid labels (spaces or '$')
  {
    std::ofstream f("/tmp/linuxcampam_test_users/legacy_user.json");
    f << "{\"_pending_rgb\": " << makeDummyVec() << "}";
  }
  EXPECT_FALSE(engine.setLabel("legacy_user", "bad label"));
  EXPECT_FALSE(engine.setLabel("legacy_user", "bad$label"));
  EXPECT_TRUE(engine.setLabel("legacy_user", "good_label-1"));
}

TEST_F(AuthEngineTest, MalformedJsonLabelEntriesDoNotThrow) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.mandatory = true;
  cam_def.enroll_hdr = "off";
  cam_def.enroll_averaging = false;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  constexpr int kMalformedEntry = 42;
  constexpr int kNumericLabel = 123;
  const std::vector<float> valid_vec(MOCK_EMBEDDING_SIZE, kValidVal);
  nlohmann::json user_data = {
      {"embeddings_rgb", nlohmann::json::array({
          kMalformedEntry,
          {{"label", kNumericLabel}, {"data", valid_vec}},
          {{"label", "good"}, {"data", valid_vec}}
      })},
      {"_pending_rgb", valid_vec}};
  {
    std::ofstream f("/tmp/linuxcampam_test_users/malformed_label.json");
    f << user_data;
  }

  EXPECT_NO_THROW({
    EXPECT_TRUE(engine.verifyUserWithDetails("malformed_label").success);
  });

  EXPECT_NO_THROW({
    const auto labels = engine.listEmbeddings("malformed_label");
    ASSERT_EQ(labels.size(), 1U);
    EXPECT_EQ(labels.front(), "good");
  });

  EXPECT_NO_THROW({
    EXPECT_TRUE(engine.trainUser("malformed_label", "good", false));
  });

  EXPECT_NO_THROW({
    EXPECT_TRUE(engine.removeEmbedding("malformed_label", "good"));
  });

  EXPECT_NO_THROW({
    EXPECT_TRUE(engine.setLabel("malformed_label", "promoted"));
  });
}

// --- Smaller engine points from the review of PR #84 ---

TEST_F(AuthEngineTest, TrainKeepsEarlierCamerasWhenALaterOneIsSkipped) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  for (const char *type : {"rgb", "ir"}) {
    Configuration::CameraDefinition cam_def;
    cam_def.id = type;
    cam_def.type = type;
    cam_def.enroll_hdr = "off";
    cam_def.enroll_averaging = false;
    auto mock = std::make_unique<NiceMock<MockCamera>>();
    ON_CALL(*mock, capture()).WillByDefault(Return(frame));
    addActiveCamera(engine, std::move(mock), cam_def);
  }

  // An old label with a space exists for the first camera only. It can be
  // refined there, but it is not valid for a new entry of the second camera.
  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, kValidVal);
  nlohmann::json user_data = {
      {"embeddings_rgb", nlohmann::json::array({
          {{"label", "office desk"}, {"data", valid}}
      })}};
  const std::string path = "/tmp/linuxcampam_test_users/two_cams.json";
  {
    std::ofstream f(path);
    f << user_data;
  }

  // Before, the second camera ended the call with false, and the refinement
  // of the first camera was never written.
  EXPECT_TRUE(engine.trainUser("two_cams", "office desk", false));

  nlohmann::json saved;
  {
    std::ifstream f(path);
    f >> saved;
  }
  ASSERT_EQ(saved.at("embeddings_rgb").size(), 1U);
  EXPECT_TRUE(saved.at("embeddings_rgb").at(0).contains("model_version"));
  EXPECT_TRUE(!saved.contains("embeddings_ir") ||
              saved.at("embeddings_ir").empty());
}

TEST_F(AuthEngineTest, TrainReplacesAVectorOfAnotherModelVersion) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.enroll_hdr = "off";
  cam_def.enroll_averaging = false;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const std::vector<float> old_vec(MOCK_EMBEDDING_SIZE, kValidVal);
  nlohmann::json user_data = {
      {"embeddings_rgb", nlohmann::json::array({
          {{"label", "work"}, {"data", old_vec}, {"model_version", "another_model"}}
      })}};
  const std::string path = "/tmp/linuxcampam_test_users/other_model.json";
  {
    std::ofstream f(path);
    f << user_data;
  }

  EXPECT_TRUE(engine.trainUser("other_model", "work", false));

  nlohmann::json saved;
  {
    std::ifstream f(path);
    f >> saved;
  }
  ASSERT_EQ(saved.at("embeddings_rgb").size(), 1U);
  const nlohmann::json &entry = saved.at("embeddings_rgb").at(0);
  // The vector as the recognizer gave it, not an average with a vector of
  // the other model.
  EXPECT_EQ(entry.at("data").at(0).get<float>(), PolicyRecognizer::kMatchPixel);
  EXPECT_NE(entry.at("model_version"), "another_model");
}

TEST_F(AuthEngineTest, EnrollDoesNotReplaceAProfileThatCannotBeRead) {
  constexpr uchar kPixelVal = 100;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.enroll_hdr = "off";
  cam_def.enroll_averaging = false;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  // A profile that is there but is not valid JSON.
  const std::string path = "/tmp/linuxcampam_test_users/unreadable.json";
  const std::string broken = "{ \"embeddings_rgb\": [";
  {
    std::ofstream f(path);
    f << broken;
  }
  EXPECT_FALSE(engine.enrollUser("unreadable").first);
  std::string content;
  {
    std::ifstream f(path);
    std::getline(f, content, '\0');
  }
  // Unchanged: what is in it can still be repaired by hand.
  EXPECT_EQ(content, broken);

  // A symbolic link in place of the profile is refused, not replaced.
  const std::string link = "/tmp/linuxcampam_test_users/linked.json";
  fs::create_symlink(path, link);
  EXPECT_FALSE(engine.enrollUser("linked").first);
  EXPECT_TRUE(fs::is_symlink(link));

  // A user without a profile is enrolled as before.
  EXPECT_TRUE(engine.enrollUser("fresh_user").first);
}

TEST_F(AuthEngineTest, ProfileThatIsTooLargeOrALinkIsNotUsed) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.mandatory = true;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);
  // No deadline: the test is about the file, not about the time that the
  // reading of 1 MiB takes in a slow build.
  setTimeoutMs(engine, 0);

  // The face matches this profile, so only the checks of the file refuse it.
  const nlohmann::json user_data = {
      {"embeddings_rgb", nlohmann::json::array({
          {{"label", "valid"}, {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, kValidVal)}}
      })}};

  // Spaces at the end change the size of the file and not its content.
  std::string content = user_data.dump();
  content.resize(static_cast<size_t>(linuxcampam::MAX_PROFILE_BYTES), ' ');
  const std::string padded = "/tmp/linuxcampam_test_users/padded.json";
  {
    std::ofstream f(padded);
    f << content;
  }
  EXPECT_TRUE(engine.verifyUserWithDetails("padded").success);
  // One byte over the limit.
  {
    std::ofstream f(padded);
    f << content << ' ';
  }
  const AuthResult too_large = engine.verifyUserWithDetails("padded");
  EXPECT_FALSE(too_large.success);
  EXPECT_EQ(too_large.reason, "User not enrolled or corrupt data");

  // A link to the profile of another user.
  const std::string owner = "/tmp/linuxcampam_test_users/owner.json";
  {
    std::ofstream f(owner);
    f << user_data;
  }
  fs::create_symlink(owner, "/tmp/linuxcampam_test_users/borrower.json");
  EXPECT_TRUE(engine.verifyUserWithDetails("owner").success);
  EXPECT_FALSE(engine.verifyUserWithDetails("borrower").success);
}

TEST_F(AuthEngineTest, MaxEmbeddingsStopsNewLabelsOnly) {
  constexpr uchar kPixelVal = 100;
  constexpr float kValidVal = 0.1f;
  constexpr int kLimit = 2;
  cv::Mat frame(PolicyDetector::kInputDim, PolicyDetector::kInputDim, CV_8UC3,
                cv::Scalar::all(kPixelVal));

  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  setMaxEmbeddings(engine, kLimit);
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  cam_def.enroll_hdr = "off";
  cam_def.enroll_averaging = false;
  auto mock = std::make_unique<NiceMock<MockCamera>>();
  ON_CALL(*mock, capture()).WillByDefault(Return(frame));
  addActiveCamera(engine, std::move(mock), cam_def);

  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, kValidVal);
  const nlohmann::json user_data = {
      {"embeddings_rgb", nlohmann::json::array({
          {{"label", "first"}, {"data", valid}},
          {{"label", "second"}, {"data", valid}}
      })},
      {"_pending_rgb", valid}};
  {
    std::ofstream f("/tmp/linuxcampam_test_users/full_user.json");
    f << user_data;
  }
  const std::vector<std::string> both = {"first", "second"};

  // The three ways to add a label are refused at the limit.
  EXPECT_FALSE(engine.setLabel("full_user", "third"));
  EXPECT_FALSE(engine.trainUser("full_user", "third", true));
  EXPECT_FALSE(engine.trainUser("full_user", "third", false));
  EXPECT_EQ(engine.listEmbeddings("full_user"), both);

  // A label that is there can still be renewed.
  EXPECT_TRUE(engine.setLabel("full_user", "first"));
  EXPECT_TRUE(engine.trainUser("full_user", "second", false));
  EXPECT_EQ(engine.listEmbeddings("full_user"), both);

  // 0 means no limit.
  setMaxEmbeddings(engine, 0);
  EXPECT_TRUE(engine.trainUser("full_user", "third", true));
  EXPECT_EQ(engine.listEmbeddings("full_user").size(), 3U);
}

TEST_F(AuthEngineTest, RemoveFailsCleanlyForAMalformedEmbeddingsEntry) {
  AuthEngine engine;
  useModels(engine, cv::makePtr<PolicyDetector>(), cv::makePtr<PolicyRecognizer>());
  Configuration::CameraDefinition cam_def;
  cam_def.id = "rgb";
  cam_def.type = "rgb";
  addActiveCamera(engine, std::make_unique<NiceMock<MockCamera>>(), cam_def);

  {
    std::ofstream f("/tmp/linuxcampam_test_users/not_an_array.json");
    f << "{\"embeddings_rgb\": 5}";
  }
  // Before, this threw, and the client got "ERROR Exception".
  bool removed = true;
  EXPECT_NO_THROW({ removed = engine.removeEmbedding("not_an_array", "x"); });
  EXPECT_FALSE(removed);
}

TEST_F(AuthEngineTest, ShowConfigNamesTheProviderOfTheWorker) {
  AuthEngine engine;
  // This process loaded no models, so its own provider says nothing.
  EXPECT_THAT(engine.getConfigString(),
              ::testing::HasSubstr("Active Provider: CPU (Default)"));
  engine.setWorkerProvider("OpenCL");
  EXPECT_THAT(engine.getConfigString(),
              ::testing::HasSubstr("Active Provider: OpenCL"));
}

// --- Automatically detected cameras that are missing ---

namespace {

// Cameras that a test can plug in and remove while an engine runs.
class PluggableCameras : public linuxcampam::ICameraBackend {
public:
  static constexpr std::string_view kRgbPath = "/dev/video0";
  static constexpr std::string_view kIrPath = "/dev/video2";

  bool ir = true;
  bool rgb = true;
  // A colour camera that got the device number of the IR camera.
  bool colour_on_ir_number = false;

  [[nodiscard]] std::vector<std::string> getDevicePaths() const override {
    std::vector<std::string> paths;
    if (rgb) paths.emplace_back(kRgbPath);
    if (ir || colour_on_ir_number) paths.emplace_back(kIrPath);
    return paths;
  }
  // A device that is unplugged is not there for a later look either.
  [[nodiscard]] bool isVideoCaptureDevice(std::string_view path) const override {
    if (path == kRgbPath) return rgb;
    return path == kIrPath && (ir || colour_on_ir_number);
  }
  [[nodiscard]] std::vector<uint32_t>
  getPixelFormats(std::string_view path) const override {
    if (path == kIrPath && !colour_on_ir_number) return {V4L2_PIX_FMT_GREY};
    return {V4L2_PIX_FMT_YUYV};
  }
};

const char *const kIrMissing =
    "IR camera not found. Connect it. If it was removed for good, set "
    "camera_path_rgb in config.ini and restart the service";
const char *const kRgbMissing =
    "RGB camera not found. Connect it. If it was removed for good, set "
    "camera_path_ir in config.ini and restart the service";

} // namespace

class DetectedCamerasTest : public AuthEngineTest {
public:
  using Policy = Configuration::AuthPolicy;

  // Starts an engine as the daemon or a new worker does. Every camera gives a
  // frame that matches the stored face, as a photo does for the RGB camera.
  void start(AuthEngine &engine, const std::string &camera_config = "") {
    constexpr uchar kMatchingPixel = 100;
    {
      std::ofstream file(config_file.path);
      file << "[Paths]\nusers_dir=/tmp/linuxcampam_test_users\n"
           << camera_config;
    }
    engine.setCameraBackend(&cameras);
    engine.setCameraFactory([this](const Configuration::CameraDefinition &def) {
      created_cameras.push_back(def.type);
      auto mock = std::make_unique<NiceMock<MockCamera>>();
      ON_CALL(*mock, capture())
          .WillByDefault(Return(cv::Mat(PolicyDetector::kInputDim,
                                        PolicyDetector::kInputDim, CV_8UC3,
                                        cv::Scalar::all(kMatchingPixel))));
      return mock;
    });
    ASSERT_TRUE(engine.init(config_file.path, false));
    useModels(engine, cv::makePtr<PolicyDetector>(),
              cv::makePtr<PolicyRecognizer>());
    setEnrollAveraging(engine, false);
  }

  static nlohmann::json entry(const std::string &label) {
    constexpr float kEmbeddingVal = 0.1F;
    return {{"label", label},
            {"data", std::vector<float>(MOCK_EMBEDDING_SIZE, kEmbeddingVal)}};
  }
  static void writeProfile(const std::string &user, const nlohmann::json &data) {
    std::ofstream file("/tmp/linuxcampam_test_users/" + user + ".json");
    file << data;
  }
  static nlohmann::json readProfile(const std::string &user) {
    std::ifstream file("/tmp/linuxcampam_test_users/" + user + ".json");
    nlohmann::json data;
    file >> data;
    return data;
  }
  static void writeBothCamerasProfile(const std::string &user) {
    writeProfile(user,
                 {{"embeddings_ir", nlohmann::json::array({entry("default")})},
                  {"embeddings_rgb", nlohmann::json::array({entry("default")})}});
  }
  static void writeRgbProfile(const std::string &user) {
    writeProfile(user,
                 {{"embeddings_rgb", nlohmann::json::array({entry("default")})}});
  }

  PluggableCameras cameras;
  // The type of every camera that an engine has put into its list, in order.
  std::vector<std::string> created_cameras;
  TempConfigFile config_file{"test_detected_cameras.ini"};
};

TEST_F(DetectedCamerasTest, UserWithIrDataIsNotVerifiedOnRgbAlone) {
  writeBothCamerasProfile("both");
  cameras.ir = false;

  // A new worker that starts while the IR camera is absent, and that was told
  // nothing by the supervisor (for example after a boot without the camera).
  AuthEngine worker;
  start(worker);
  const AuthResult refused = worker.verifyUserWithDetails("both");
  EXPECT_FALSE(refused.success);
  EXPECT_EQ(refused.reason, kIrMissing);
  // Not the fault of the face: a pause, and no step toward the lockout.
  EXPECT_EQ(classifyAuthFailure(refused), AuthFailureKind::Capture);

  // A profile in the old format, with one vector for each camera, counts too.
  const std::vector<float> old_data(MOCK_EMBEDDING_SIZE, 0.1F);
  writeProfile("legacy", {{"embedding_ir", old_data}, {"embedding_rgb", old_data}});
  EXPECT_EQ(worker.verifyUserWithDetails("legacy").reason, kIrMissing);

  // The same worker finds the camera when it is back.
  cameras.ir = true;
  EXPECT_TRUE(worker.verifyUserWithDetails("both").success);
}

TEST_F(DetectedCamerasTest, RunningWorkerNoticesThatTheIrCameraIsGone) {
  writeBothCamerasProfile("both");
  // A worker that has used both cameras.
  AuthEngine worker;
  start(worker);
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);

  // Unplugged while the worker runs. Its list still names the camera.
  cameras.ir = false;
  EXPECT_EQ(worker.verifyUserWithDetails("both").reason, kIrMissing);

  cameras.ir = true;
  EXPECT_TRUE(worker.verifyUserWithDetails("both").success);
}

TEST_F(DetectedCamerasTest, ColourCameraOnTheNumberOfTheIrCameraIsNotTheIrCamera) {
  writeBothCamerasProfile("both");
  AuthEngine worker;
  start(worker);
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);
  AuthEngine training;
  start(training);

  // The IR camera is unplugged, and another colour camera gets its device
  // number. The worker must not take the frames of that camera for IR frames.
  cameras.ir = false;
  cameras.colour_on_ir_number = true;
  EXPECT_EQ(worker.verifyUserWithDetails("both").reason, kIrMissing);

  // Training must also refuse while a seen camera is missing so the profile
  // is not updated unevenly.
  EXPECT_FALSE(training.trainUser("both", "default", false));
  const nlohmann::json trained = readProfile("both");
  EXPECT_FALSE(trained.at("embeddings_ir").at(0).contains("model_version"));
  EXPECT_FALSE(trained.at("embeddings_rgb").at(0).contains("model_version"));
}

TEST_F(DetectedCamerasTest, PreferredCamerasKeepTheChecksOfTheSearch) {
  writeBothCamerasProfile("both");
  // What the camera setup saves when it runs while the IR camera is switched
  // off: the colour camera alone. A camera_path_rgb line with the same content
  // would accept this user on the colour camera.
  std::string colour_only = "[Hardware]\npreferred_camera_rgb=";
  colour_only += PluggableCameras::kRgbPath;
  colour_only += '\n';
  cameras.ir = false;
  AuthEngine worker;
  start(worker, colour_only);
  EXPECT_EQ(worker.verifyUserWithDetails("both").reason, kIrMissing);
  cameras.ir = true;
  EXPECT_TRUE(worker.verifyUserWithDetails("both").success);

  // Both cameras are saved. Then a colour camera gets the device of the IR
  // camera. It is not taken as the IR camera, also not as the preferred one.
  std::string both = "[Hardware]\npreferred_camera_ir=";
  both += PluggableCameras::kIrPath;
  both += "\npreferred_camera_rgb=";
  both += PluggableCameras::kRgbPath;
  both += '\n';
  AuthEngine second;
  start(second, both);
  ASSERT_TRUE(second.verifyUserWithDetails("both").success);
  cameras.ir = false;
  cameras.colour_on_ir_number = true;
  EXPECT_EQ(second.verifyUserWithDetails("both").reason, kIrMissing);
}

TEST_F(DetectedCamerasTest, StrictPreferredIrCameraIsNotReplacedByAnotherOne) {
  writeBothCamerasProfile("both");
  // The preferred IR camera is another device than the grey camera that is
  // connected, as after somebody put a grey-only camera in its place.
  const std::string wish = "[Hardware]\npreferred_camera_ir=/dev/video4\n";

  // The control: without the option the camera that is there stands in.
  AuthEngine falls_back;
  start(falls_back, wish);
  EXPECT_TRUE(falls_back.verifyUserWithDetails("both").success);

  // With the option the daemon has no IR camera, and says so.
  AuthEngine strict;
  start(strict, wish + "preferred_camera_strict=true\n");
  const AuthResult refused = strict.verifyUserWithDetails("both");
  EXPECT_FALSE(refused.success);
  EXPECT_EQ(refused.reason, kIrMissing);
  // Not the fault of the face: a pause, and no step toward the lockout.
  EXPECT_EQ(classifyAuthFailure(refused), AuthFailureKind::Capture);

  // The preferred camera counts as a camera of this machine. So a user without
  // IR data is not accepted on the colour camera alone either, and no face is
  // enrolled without that camera.
  writeRgbProfile("colour_only");
  EXPECT_EQ(strict.verifyUserWithDetails("colour_only").reason, kIrMissing);
  const auto enrolled = strict.enrollUser("new_user");
  EXPECT_FALSE(enrolled.first);
  EXPECT_EQ(enrolled.second, kIrMissing);
}

TEST_F(DetectedCamerasTest, StrictPreferenceIsLookedAtBeforeEachRequest) {
  writeBothCamerasProfile("both");
  std::string wish = "[Hardware]\npreferred_camera_ir=";
  wish += PluggableCameras::kIrPath;
  wish += "\npreferred_camera_strict=true\n";
  AuthEngine worker;
  start(worker, wish);
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);

  // The list holds a device number, and after an unplug another camera can
  // have that number. Only a search looks at the preferred name again, so each
  // request starts with one, also when nothing seems to have changed.
  created_cameras.clear();
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);
  EXPECT_EQ(created_cameras, (std::vector<std::string>{"ir", "rgb"}));
}

TEST_F(DetectedCamerasTest, CameraThatThePolicyDoesNotNeedIsFoundAgainToo) {
  writeBothCamerasProfile("both");
  AuthEngine worker;
  start(worker);
  setPolicy(worker, Policy::LENIENT_ANY);

  // Lenient goes on with the RGB camera alone ...
  cameras.ir = false;
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);

  // ... and the same worker takes the IR camera into its list again when it
  // is back, without a restart.
  cameras.ir = true;
  created_cameras.clear();
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);
  EXPECT_EQ(created_cameras, (std::vector<std::string>{"ir", "rgb"}));

  // With all cameras in the list there is no further search.
  created_cameras.clear();
  ASSERT_TRUE(worker.verifyUserWithDetails("both").success);
  EXPECT_TRUE(created_cameras.empty());
}

TEST_F(DetectedCamerasTest, EnrollIsRefusedWhileASeenCameraIsMissing) {
  AuthEngine supervisor;
  start(supervisor);
  // The daemon has seen the IR camera, and it is gone when a user is added.
  cameras.ir = false;
  const auto [enrolled, message] = supervisor.enrollUser("no_ir");
  EXPECT_FALSE(enrolled);
  EXPECT_EQ(message, kIrMissing);
  EXPECT_FALSE(fs::exists("/tmp/linuxcampam_test_users/no_ir.json"));

  // The same for the RGB camera. With IR data alone the user would fail every
  // verification once the RGB camera is back.
  cameras.ir = true;
  cameras.rgb = false;
  const auto [enrolled_without_rgb, rgb_message] =
      supervisor.enrollUser("no_rgb");
  EXPECT_FALSE(enrolled_without_rgb);
  EXPECT_EQ(rgb_message, kRgbMissing);
  EXPECT_FALSE(fs::exists("/tmp/linuxcampam_test_users/no_rgb.json"));

  // With both cameras back the user is added.
  cameras.rgb = true;
  EXPECT_TRUE(supervisor.enrollUser("with_both").first);
}

TEST_F(DetectedCamerasTest, ListAndRemoveCoverTheDataOfAMissingCamera) {
  writeProfile("owner",
               {{"embeddings_ir",
                 nlohmann::json::array({entry("default"), entry("ir_only")})},
                {"embeddings_rgb", nlohmann::json::array({entry("default")})}});
  AuthEngine supervisor;
  start(supervisor);
  // A refused add makes the daemon search again while the IR camera is
  // absent. After that its list has the RGB camera only.
  cameras.ir = false;
  ASSERT_FALSE(supervisor.enrollUser("somebody").first);

  // The face data of the IR camera is still shown, and a label is removed
  // from it. Otherwise that face would open the machine again later.
  EXPECT_EQ(supervisor.listEmbeddings("owner"),
            (std::vector<std::string>{"default", "ir_only"}));

  // The same for a daemon that was restarted without the IR camera. It has
  // never seen one.
  AuthEngine restarted;
  start(restarted);
  EXPECT_EQ(restarted.listEmbeddings("owner"),
            (std::vector<std::string>{"default", "ir_only"}));
  ASSERT_TRUE(restarted.removeEmbedding("owner", "ir_only"));

  ASSERT_TRUE(supervisor.removeEmbedding("owner", "default"));
  const nlohmann::json left = readProfile("owner");
  EXPECT_TRUE(left.at("embeddings_ir").empty());
  EXPECT_TRUE(left.at("embeddings_rgb").empty());

  // The other way round: restarted with the IR camera alone.
  writeProfile("rgb_owner",
               {{"embeddings_rgb",
                 nlohmann::json::array({entry("rgb_only")})}});
  cameras.ir = true;
  cameras.rgb = false;
  AuthEngine ir_alone;
  start(ir_alone);
  EXPECT_EQ(ir_alone.listEmbeddings("rgb_owner"),
            (std::vector<std::string>{"rgb_only"}));
}

TEST_F(DetectedCamerasTest, LabelIsSetForACameraThatWentAwayAfterTheCapture) {
  AuthEngine supervisor;
  start(supervisor);
  ASSERT_TRUE(supervisor.enrollUser("waiting").first);
  ASSERT_TRUE(readProfile("waiting").contains("_pending_ir"));

  // Another add makes the daemon search again while the IR camera is absent.
  // The capture that waits for its label must not be left behind.
  cameras.ir = false;
  ASSERT_FALSE(supervisor.enrollUser("somebody").first);
  ASSERT_TRUE(supervisor.setLabel("waiting", "desk"));
  const nlohmann::json saved = readProfile("waiting");
  EXPECT_FALSE(saved.contains("_pending_ir"));
  EXPECT_EQ(saved.at("embeddings_ir").size(), 1U);
  EXPECT_EQ(saved.at("embeddings_rgb").size(), 1U);

  // A new add without that camera drops an old capture of it, so that the
  // label of the new capture does not store the old one.
  constexpr float kPendingVal = 0.1F;
  writeProfile("again", {{"_pending_ir",
                          std::vector<float>(MOCK_EMBEDDING_SIZE, kPendingVal)}});
  AuthEngine restarted;
  start(restarted);
  ASSERT_TRUE(restarted.enrollUser("again").first);
  EXPECT_FALSE(readProfile("again").contains("_pending_ir"));
}

TEST_F(DetectedCamerasTest, EnrollmentInTheWorkerKeepsTheSeenCameras) {
  AuthEngine supervisor;
  start(supervisor);
  // The IR camera is gone, and the worker that starts now has never seen it.
  cameras.ir = false;
  AuthEngine worker;
  start(worker);
  AuthEngine late_supervisor;
  start(late_supervisor);

  // As the daemon does it, without the process in between.
  for (AuthEngine *engine : {&supervisor, &late_supervisor}) {
    engine->setJobRunner([engine, &worker](const std::string &request) {
      const auto data = nlohmann::json::parse(request);
      worker.noteSeenCameras(
          data.at("seen_cameras").get<std::vector<std::string>>());
      const AuthResult result = worker.runJob(
          data.at("job").get<std::string>(), data.at("user").get<std::string>(),
          data.at("label").get<std::string>());
      const nlohmann::json reply = {{"success", result.success},
                                    {"reason", result.reason},
                                    {"score", result.best_score},
                                    {"seen_cameras", worker.seenCameraTypes()}};
      return engine->readWorkerReply(reply.dump());
    });
  }

  // The worker knows from the request that a camera is missing.
  const auto [enrolled, message] = supervisor.enrollUser("no_ir");
  EXPECT_FALSE(enrolled);
  EXPECT_EQ(message, kIrMissing);
  EXPECT_FALSE(fs::exists("/tmp/linuxcampam_test_users/no_ir.json"));

  // The other way round: the worker finds a camera that this supervisor has
  // never seen, and the supervisor sets the label for its data too.
  cameras.ir = true;
  ASSERT_EQ(late_supervisor.seenCameraTypes(),
            (AuthEngine::CameraTypes{"rgb"}));
  ASSERT_TRUE(late_supervisor.enrollUser("late").first);
  EXPECT_EQ(late_supervisor.seenCameraTypes(),
            (AuthEngine::CameraTypes{"ir", "rgb"}));
  ASSERT_TRUE(late_supervisor.setLabel("late", "desk"));
  EXPECT_EQ(readProfile("late").at("embeddings_ir").size(), 1U);
  EXPECT_EQ(readProfile("late").at("embeddings_rgb").size(), 1U);

  ASSERT_TRUE(late_supervisor.trainUser("late", "second", true));
  EXPECT_EQ(readProfile("late").at("embeddings_ir").size(), 2U);
}

TEST_F(DetectedCamerasTest, AMalformedProfileDoesNotEndTheWorker) {
  constexpr int kMalformedEmbeddingsVal = 5;
  AuthEngine worker;
  start(worker);
  writeProfile("broken", {{"embeddings_ir", kMalformedEmbeddingsVal},
                          {"embeddings_rgb", kMalformedEmbeddingsVal}});
  // An exception would end the worker process, and the next verification
  // would have to load the models again.
  AuthResult result{true, "", 0.0F};
  EXPECT_NO_THROW({ result = worker.runJob("train", "broken", "default"); });
  EXPECT_FALSE(result.success);
  EXPECT_FALSE(result.reason.empty());
}

TEST_F(DetectedCamerasTest, HardwareTestFindsACameraThatCameBack) {
  cameras.ir = false;
  cameras.rgb = false;
  AuthEngine supervisor;
  start(supervisor);
  EXPECT_FALSE(supervisor.testCameraAndAuth());

  cameras.rgb = true;
  EXPECT_TRUE(supervisor.testCameraAndAuth());

  // Gone again: its old entry in the list must not count.
  cameras.rgb = false;
  EXPECT_FALSE(supervisor.testCameraAndAuth());

  // A camera that was missing next to another one is tested again too.
  cameras.rgb = true;
  cameras.ir = true;
  ASSERT_TRUE(supervisor.testCameraAndAuth());
  cameras.ir = false;
  ASSERT_TRUE(supervisor.testCameraAndAuth());
  cameras.ir = true;
  created_cameras.clear();
  ASSERT_TRUE(supervisor.testCameraAndAuth());
  EXPECT_EQ(created_cameras, (std::vector<std::string>{"ir", "rgb"}));
}

TEST_F(DetectedCamerasTest, CameraSeenBeforeIsNeededAlsoForAnRgbOnlyUser) {
  writeRgbProfile("rgb_only");
  cameras.ir = false;

  // A machine that never had an IR camera: nothing changes.
  AuthEngine worker;
  start(worker);
  EXPECT_TRUE(worker.verifyUserWithDetails("rgb_only").success);

  // The daemon saw an IR camera earlier. Unplugging it must not help.
  worker.noteSeenCameras({"ir"});
  EXPECT_EQ(worker.verifyUserWithDetails("rgb_only").reason, kIrMissing);
}

TEST_F(DetectedCamerasTest, SupervisorHandsSeenCamerasFromWorkerToWorker) {
  const auto seen_in_request = [](const AuthEngine &engine) {
    return nlohmann::json::parse(engine.makeWorkerRequest("user", false))
        .at("seen_cameras");
  };

  // Found by the supervisor itself.
  AuthEngine with_ir;
  start(with_ir);
  EXPECT_EQ(seen_in_request(with_ir), nlohmann::json::array({"ir", "rgb"}));

  // Started before the IR camera was ready; a worker found it later.
  cameras.ir = false;
  AuthEngine supervisor;
  start(supervisor);
  EXPECT_EQ(seen_in_request(supervisor), nlohmann::json::array({"rgb"}));
  const nlohmann::json reply = {
      {"success", false},
      {"reason", "No face detected"},
      {"score", 0.0F},
      {"provider", "CPU"},
      {"seen_cameras", nlohmann::json::array({"ir", "rgb"})}};
  EXPECT_EQ(supervisor.readWorkerReply(reply.dump()).reason,
            "No face detected");
  EXPECT_EQ(seen_in_request(supervisor), nlohmann::json::array({"ir", "rgb"}));
}

TEST_F(DetectedCamerasTest, ThePolicyDecidesWhichCameraIsNeeded) {
  writeBothCamerasProfile("both");

  // No RGB camera: the IR camera alone is enough for adaptive, not for strict.
  cameras.rgb = false;
  AuthEngine without_rgb;
  start(without_rgb);
  setPolicy(without_rgb, Policy::ADAPTIVE);
  EXPECT_TRUE(without_rgb.verifyUserWithDetails("both").success);
  setPolicy(without_rgb, Policy::STRICT_ALL);
  EXPECT_EQ(without_rgb.verifyUserWithDetails("both").reason, kRgbMissing);

  // No IR camera: only lenient accepts any one camera.
  cameras.rgb = true;
  cameras.ir = false;
  AuthEngine without_ir;
  start(without_ir);
  setPolicy(without_ir, Policy::STRICT_ALL);
  EXPECT_EQ(without_ir.verifyUserWithDetails("both").reason, kIrMissing);
  setPolicy(without_ir, Policy::LENIENT_ANY);
  EXPECT_TRUE(without_ir.verifyUserWithDetails("both").success);
}

TEST_F(DetectedCamerasTest, NamedCameraIsTheWayOutAfterRemovingTheIrCamera) {
  writeBothCamerasProfile("both");
  cameras.ir = false;
  // What the message tells the owner to do.
  AuthEngine engine;
  start(engine, "[Hardware]\ncamera_path_rgb=/dev/video0\n");
  engine.noteSeenCameras({"ir"});
  EXPECT_TRUE(engine.verifyUserWithDetails("both").success);
}

TEST_F(DetectedCamerasTest, RemovingTheIrLabelsDoesNotEndTheNeedForIr) {
  writeProfile("remover",
               {{"embeddings_ir", nlohmann::json::array({entry("default")})},
                {"embeddings_rgb",
                 nlohmann::json::array({entry("default"), entry("work")})}});
  {
    AuthEngine supervisor;
    start(supervisor);
    // Allowed for the user without root.
    ASSERT_TRUE(supervisor.removeEmbedding("remover", "default"));
  }
  cameras.ir = false;
  AuthEngine worker;
  start(worker);
  EXPECT_EQ(worker.verifyUserWithDetails("remover").reason, kIrMissing);
}

TEST_F(DetectedCamerasTest, WorkerThatStartedWithoutACameraFindsOneLater) {
  writeRgbProfile("rgb_only");
  cameras.ir = false;
  cameras.rgb = false;
  AuthEngine worker;
  start(worker);
  const AuthResult none = worker.verifyUserWithDetails("rgb_only");
  EXPECT_FALSE(none.success);
  EXPECT_EQ(none.reason, "No cameras participated");

  cameras.rgb = true;
  EXPECT_TRUE(worker.verifyUserWithDetails("rgb_only").success);
}

TEST_F(DetectedCamerasTest, EnrollAndTrainUseAnIrCameraThatAppearedLater) {
  cameras.ir = false;
  AuthEngine enrolling;
  start(enrolling);
  AuthEngine training;
  start(training);
  cameras.ir = true;

  ASSERT_TRUE(enrolling.enrollUser("late_enroll").first);
  EXPECT_TRUE(readProfile("late_enroll").contains("_pending_ir"));

  writeRgbProfile("late_train");
  ASSERT_TRUE(training.trainUser("late_train", "default", false));
  EXPECT_EQ(readProfile("late_train").at("embeddings_ir").size(), 1U);

  // An RGB camera that was missing for a while blocks training until it returns.
  cameras.rgb = false;
  EXPECT_FALSE(training.trainUser("late_train", "second", true));
  cameras.rgb = true;
  ASSERT_TRUE(training.trainUser("late_train", "third", true));
  EXPECT_EQ(readProfile("late_train").at("embeddings_rgb").size(), 2U);
  EXPECT_EQ(readProfile("late_train").at("embeddings_ir").size(), 2U);
}

// --- Captures that were not given a label ---

TEST_F(AuthEngineTest, DiscardPendingDropsEveryWaitingCapture) {
  initWithMockCamera(); // config.ini names an RGB camera only
  const std::string path = "/tmp/linuxcampam_test_users/test_user.json";
  const std::vector<float> valid(MOCK_EMBEDDING_SIZE, 0.1F);
  {
    std::ofstream f(path);
    f << nlohmann::json{
        {"_pending_rgb", valid},
        {"_pending_ir", valid},
        {"embeddings_rgb", nlohmann::json::array(
                               {{{"label", "keep"}, {"data", valid}}})}};
  }

  EXPECT_TRUE(auth_engine->discardPending("test_user"));
  nlohmann::json saved;
  {
    std::ifstream f(path);
    f >> saved;
  }
  EXPECT_FALSE(saved.contains("_pending_rgb"));
  EXPECT_FALSE(saved.contains("_pending_ir"));
  EXPECT_EQ(saved.at("embeddings_rgb").size(), 1U);
  EXPECT_FALSE(auth_engine->setLabel("test_user", "late"));
  EXPECT_TRUE(auth_engine->discardPending("test_user"));
  EXPECT_FALSE(auth_engine->discardPending("nobody"));
}

TEST_F(DetectedCamerasTest, EnrollDropsTheWaitingCaptureOfAnyCameraType) {
  // Left by an add that was not finished, for a type that no camera has now.
  constexpr float kPendingVal = 0.1F;
  writeProfile("again", {{"_pending_depth",
                          std::vector<float>(MOCK_EMBEDDING_SIZE, kPendingVal)}});
  AuthEngine supervisor;
  start(supervisor);
  ASSERT_TRUE(supervisor.enrollUser("again").first);
  EXPECT_FALSE(readProfile("again").contains("_pending_depth"));
}
