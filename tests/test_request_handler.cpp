#include "service/request_handler.hpp"
#include "service/logger.hpp"
#include "json.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace {
constexpr uid_t kRoot = 0;
constexpr uid_t kAlice = 1000;
constexpr uid_t kBob = 1001;
constexpr auto kOneMillisecond = std::chrono::milliseconds(1);
constexpr auto kGap = linuxcampam::RequestRateLimiter::kMinRequestGap;
constexpr auto kFirstPause = linuxcampam::CaptureFailureBackoff::kFirstPause;
constexpr auto kMaxPause = linuxcampam::CaptureFailureBackoff::kMaxPause;
const char *const kDenied = "ERROR Permission Denied";
const char *const kRateLimited = "ERROR Rate limited";
const char *const kPaused = "AUTH_FAIL: Paused after failed captures";
const char *const kTestPaused =
    "HW_OK | AUTH_FAIL: Paused after failed captures";

// Removes the file again, also when an ASSERT ends the test early.
struct TempFile {
  std::string path;
  explicit TempFile(std::string p) : path(std::move(p)) {}
  ~TempFile() { std::filesystem::remove(path); }
  TempFile(const TempFile &) = delete;
  TempFile &operator=(const TempFile &) = delete;
  TempFile(TempFile &&) = delete;
  TempFile &operator=(TempFile &&) = delete;
};
} // namespace

// The request handler without a socket: the caller UID, the user lookup and
// the clock are given by the test, and the engine answers through a runner
// that counts how often a verification really starts.
class RequestHandlerTest : public ::testing::Test {
protected:
  void SetUp() override {
    context.uid_for_username =
        [](const std::string &name) -> std::optional<uid_t> {
      if (name == "alice") return kAlice;
      if (name == "bob") return kBob;
      return std::nullopt;
    };
    context.now = [this] { return fake_now; };
    engine.setVerificationRunner([this](std::string_view, bool) {
      ++verifications;
      return next_result;
    });
  }

  // The next verifications end without a comparison of a face.
  void failCaptures() { next_result = {false, "Verification timeout", 0.0F}; }
  void succeed() { next_result = {true, "", 1.0F}; }

  // Sends at the current fake time.
  std::string sendNow(const std::string &request, uid_t caller) {
    return linuxcampam::handleRequest(request, caller, engine, context);
  }

  // Sends after the rate limit gap has passed, so that the limiter does not
  // take part in the permission tests.
  std::string send(const std::string &request, uid_t caller) {
    fake_now += kGap;
    return sendNow(request, caller);
  }

  AuthEngine engine;
  linuxcampam::RequestContext context;
  linuxcampam::RequestRateLimiter::Clock::time_point fake_now{
      std::chrono::hours(1)};
  int verifications = 0;
  // What the runner answers.
  AuthResult next_result{true, "", 1.0F};
};

TEST_F(RequestHandlerTest, SecondRequestInsideTheGapIsRefusedAndNotExecuted) {
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  EXPECT_EQ(verifications, 1);

  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), kRateLimited);
  fake_now += kGap - kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), kRateLimited);
  EXPECT_EQ(verifications, 1);

  // The refused requests did not move the window.
  fake_now += kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  EXPECT_EQ(verifications, 2);
}

TEST_F(RequestHandlerTest, RateLimitCountsPerUidAndNotForRoot) {
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kBob), "AUTH_SUCCESS");
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_SUCCESS");
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_SUCCESS");
  EXPECT_EQ(verifications, 4);
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kBob), kRateLimited);
}

TEST_F(RequestHandlerTest, VersionAndLogLevelQueriesAreNotRateLimited) {
  // They do not count as a request: a real request at the same time is still
  // served after them.
  EXPECT_NE(sendNow("GET_VERSION", kAlice), kRateLimited);
  EXPECT_NE(sendNow("GET_LOG_LEVEL", kAlice), kRateLimited);
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  // And they are answered inside the gap of that request.
  EXPECT_NE(sendNow("GET_VERSION", kAlice), kRateLimited);
  EXPECT_NE(sendNow("GET_LOG_LEVEL", kAlice), kRateLimited);
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), kRateLimited);
}

TEST_F(RequestHandlerTest, OnlyCommandsThatUseTheCameraAreRateLimited) {
  // "linuxcampam list" right before "linuxcampam test" must not make the
  // second one fail.
  EXPECT_NE(sendNow("LIST_EMBEDDINGS alice", kAlice), kRateLimited);
  EXPECT_EQ(sendNow("TEST_AUTH alice", kAlice), "HW_OK | AUTH_SUCCESS");
  EXPECT_EQ(verifications, 1);

  // And a listing inside the gap of a camera command is still answered.
  EXPECT_NE(sendNow("LIST_EMBEDDINGS alice", kAlice), kRateLimited);
  // The camera commands share one gap.
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kAlice), kRateLimited);
  EXPECT_EQ(verifications, 1);
}

TEST_F(RequestHandlerTest, GetConfigIsRootOnly) {
  EXPECT_EQ(send("GET_CONFIG", kAlice), kDenied);
  EXPECT_NE(send("GET_CONFIG", kRoot).find("Active Configuration"),
            std::string::npos);
}

TEST_F(RequestHandlerTest, HardwareTestIsRootOnly) {
  EXPECT_EQ(send("TEST_AUTH", kAlice), kDenied);
}

TEST_F(RequestHandlerTest, TestAuthForAnotherUserIsRefused) {
  EXPECT_EQ(send("TEST_AUTH alice", kBob), kDenied);
  EXPECT_EQ(send("TEST_AUTH ghost", kBob), kDenied);
  EXPECT_EQ(verifications, 0);
  EXPECT_EQ(send("TEST_AUTH alice", kAlice), "HW_OK | AUTH_SUCCESS");
  EXPECT_EQ(verifications, 1);
}

TEST_F(RequestHandlerTest, AuthRequestForAnotherUserNeverStartsAVerification) {
  EXPECT_EQ(send("AUTH_REQUEST alice", kBob), "AUTH_FAIL");
  EXPECT_EQ(send("AUTH_REQUEST ghost", kBob), "AUTH_FAIL");
  EXPECT_EQ(verifications, 0);
  EXPECT_EQ(send("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  EXPECT_EQ(send("AUTH_REQUEST alice", kRoot), "AUTH_SUCCESS");
  EXPECT_EQ(verifications, 2);
}

TEST_F(RequestHandlerTest, TestAuthWithMoreThanOneArgumentIsRefused) {
  // The same rule as for AUTH_REQUEST: "alice smith" is not "alice".
  EXPECT_EQ(send("TEST_AUTH alice smith", kAlice), "ERROR Invalid Arguments");
  EXPECT_EQ(send("TEST_AUTH alice smith", kRoot), "ERROR Invalid Arguments");
  EXPECT_EQ(verifications, 0);
  EXPECT_EQ(send("TEST_AUTH alice", kAlice), "HW_OK | AUTH_SUCCESS");
  EXPECT_EQ(verifications, 1);
}

TEST_F(RequestHandlerTest, AuthRequestWithMoreThanOneArgumentIsRefused) {
  // A name with a space arrives as two arguments. Verifying only the first
  // word would let the face of alice open the account "alice smith".
  EXPECT_EQ(send("AUTH_REQUEST alice smith", kAlice), "AUTH_FAIL");
  EXPECT_EQ(send("AUTH_REQUEST alice smith", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 0);
}

TEST_F(RequestHandlerTest, ProximityEnforcementRefusesWhenNobodyIsPresent) {
  const TempFile config("/tmp/linuxcampam_request_handler_proximity.ini");
  {
    std::ofstream file(config.path);
    file << "[Paths]\nusers_dir=/tmp/linuxcampam_test_users\n\n"
         << "[Cameras]\nnames=mock_cam\n\n"
         << "[Camera.mock_cam]\npath=/dev/video9999\ntype=rgb\n\n"
         << "[Hardware]\nproximity_enforce=true\n";
  }
  // No model is loaded and no camera is opened: the runner answers.
  ASSERT_TRUE(engine.init(config.path, false));

  context.human_present = [] { return false; };
  EXPECT_EQ(send("AUTH_REQUEST alice", kAlice),
            "AUTH_FAIL: Proximity sensor reports no human present");
  EXPECT_EQ(verifications, 0);

  context.human_present = [] { return true; };
  EXPECT_EQ(send("AUTH_REQUEST alice", kAlice), "AUTH_SUCCESS");
  EXPECT_EQ(verifications, 1);
}

TEST_F(RequestHandlerTest, EnrollmentCommandsAreRootOnlyAlsoForTheOwnAccount) {
  EXPECT_EQ(send("ADD_USER alice", kAlice), kDenied);
  EXPECT_EQ(send("TRAIN_USER alice", kAlice), kDenied);
  EXPECT_EQ(send("TRAIN_NEW alice work", kAlice), kDenied);
  EXPECT_EQ(send("SET_LABEL alice work", kAlice), kDenied);
}

TEST_F(RequestHandlerTest, CameraWorkOfEnrollmentIsLeftToTheWorker) {
  std::vector<std::string> jobs;
  engine.setJobRunner([&](const std::string &request) {
    const auto data = nlohmann::json::parse(request);
    std::string job = data.at("job").get<std::string>();
    job += '|';
    job += data.at("user").get<std::string>();
    job += '|';
    job += data.at("label").get<std::string>();
    jobs.push_back(job);
    return next_result;
  });

  // The engine of this test has no models and no camera, so a success can
  // only come from the runner.
  EXPECT_EQ(send("ADD_USER alice", kRoot), "ENROLL_SUCCESS");
  EXPECT_EQ(send("TRAIN_USER alice", kRoot), "TRAIN_SUCCESS");
  EXPECT_EQ(send("TRAIN_NEW alice desk", kRoot), "TRAIN_SUCCESS");
  EXPECT_EQ(send("TEST_AUTH", kRoot), "HW_OK");
  EXPECT_EQ(jobs, (std::vector<std::string>{"enroll|alice|",
                                            "train|alice|default",
                                            "train_new|alice|desk",
                                            "test_cameras||"}));

  // What the daemon answers at the deadline.
  next_result = {false, "Timeout or worker failure", 0.0F};
  EXPECT_EQ(send("ADD_USER alice", kRoot),
            "ENROLL_FAIL Timeout or worker failure");
  EXPECT_EQ(send("TRAIN_USER alice", kRoot), "TRAIN_FAIL");
  EXPECT_EQ(send("TEST_AUTH", kRoot), "HW_FAIL");

  // A caller without the right never gets as far as the worker.
  jobs.clear();
  EXPECT_EQ(send("ADD_USER alice", kAlice), kDenied);
  EXPECT_EQ(send("TRAIN_NEW alice desk", kAlice), kDenied);
  EXPECT_TRUE(jobs.empty());
}

TEST_F(RequestHandlerTest, EmbeddingsOfAnotherUserCannotBeListedOrRemoved) {
  EXPECT_EQ(send("LIST_EMBEDDINGS alice", kBob), kDenied);
  EXPECT_EQ(send("REMOVE_EMBEDDING alice work", kBob), kDenied);
}

TEST_F(RequestHandlerTest, DiscardingAPendingCaptureIsRootOnly) {
  // The same privilege as SET_LABEL, also for the own account.
  EXPECT_EQ(send("DISCARD_PENDING alice", kAlice), kDenied);
  EXPECT_EQ(send("DISCARD_PENDING alice", kBob), kDenied);
}

TEST_F(RequestHandlerTest, DiscardPendingRemovesTheWaitingCapture) {
  const std::string users_dir = "/tmp/linuxcampam_request_handler_discard";
  std::filesystem::create_directories(users_dir);
  // Declared first, so it is removed last, when it is empty.
  const TempFile directory(users_dir);
  const TempFile profile(users_dir + "/alice.json");
  const TempFile config("/tmp/linuxcampam_request_handler_discard.ini");
  {
    std::ofstream file(config.path);
    file << "[Paths]\nusers_dir=" << users_dir << "\n\n"
         << "[Cameras]\nnames=mock_cam\n\n"
         << "[Camera.mock_cam]\npath=/dev/video9999\ntype=rgb\n";
    std::ofstream waiting(profile.path);
    waiting << "{\"_pending_rgb\": [0.5]}";
  }
  ASSERT_TRUE(engine.init(config.path, false));

  EXPECT_EQ(send("DISCARD_PENDING alice", kRoot), "DISCARDED");
  std::ifstream in(profile.path);
  const std::string saved((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
  EXPECT_FALSE(saved.empty());
  EXPECT_EQ(saved.find("_pending_rgb"), std::string::npos);

  // Nothing waits any more, which is fine too.
  EXPECT_EQ(send("DISCARD_PENDING alice", kRoot), "DISCARDED");
  EXPECT_EQ(send("DISCARD_PENDING ghost", kRoot), "DISCARD_FAIL");
  EXPECT_EQ(send("DISCARD_PENDING", kRoot), "ERROR Invalid Arguments");
  EXPECT_EQ(send("DISCARD_PENDING alice smith", kRoot),
            "ERROR Invalid Arguments");
}

TEST_F(RequestHandlerTest, SetLogLevelIsRootOnly) {
  const LogLevel before = Logger::getLevel();
  const char *const other =
      before == LogLevel::DEBUG ? "SET_LOG_LEVEL INFO" : "SET_LOG_LEVEL DEBUG";
  EXPECT_EQ(send(other, kAlice), kDenied);
  EXPECT_EQ(Logger::getLevel(), before);
}

// --- Pause after failed captures ---
// The requests come from root, as those of sudo and of login managers do, so
// the rate limit does not take part.

TEST_F(RequestHandlerTest, CaptureFailurePausesTheUserAndThePauseGrows) {
  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 1);

  // First pause: refused without a verification until it is over.
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  fake_now += kFirstPause - kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  EXPECT_EQ(verifications, 1);
  fake_now += kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 2);

  // The second failure in a row doubles it.
  fake_now += 2 * kFirstPause - kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  EXPECT_EQ(verifications, 2);
  fake_now += kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 3);
}

TEST_F(RequestHandlerTest, ThePauseStopsGrowingAtItsMaximum) {
  constexpr int kManyFailures = 10;
  failCaptures();
  for (int i = 0; i < kManyFailures; ++i) {
    EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
    // Every pause is over after this time.
    fake_now += kMaxPause;
  }
  EXPECT_EQ(verifications, kManyFailures);

  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += kMaxPause - kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  fake_now += kOneMillisecond;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, kManyFailures + 2);
}

TEST_F(RequestHandlerTest, ThePauseIsPerUserAndEndsWithASuccess) {
  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  // Another user is not held up.
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 2);

  // A second failure: the next pause of alice would be the doubled one.
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += 2 * kFirstPause;
  succeed();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_SUCCESS");

  // After the success a failure starts with the first pause again.
  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 6);
}

TEST_F(RequestHandlerTest, OnlyCaptureFailuresStartAPause) {
  // A frame without a face counts toward the lockout instead.
  next_result = {false, "No face detected", 0.0F};
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 2);

  // No camera was used.
  next_result = {false, "User not enrolled or corrupt data", 0.0F};
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kRoot), "AUTH_FAIL");
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 4);

  // The client went away, for example Ctrl-C at sudo: not a failed capture.
  next_result = {false, "Client disconnected", 0.0F};
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kRoot), "AUTH_FAIL");
  EXPECT_EQ(sendNow("AUTH_REQUEST bob", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 6);
}

TEST_F(RequestHandlerTest, AComparedFaceEndsTheRowOfCaptureFailures) {
  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += 2 * kFirstPause;

  // The camera gave a frame, although the face did not match.
  next_result = {false, "Face mismatch (score: 0.100000)", 0.1F};
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");

  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 5);
}

TEST_F(RequestHandlerTest, ARowOfFailuresIsForgottenAfterAQuietTime) {
  failCaptures();
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");

  // The doubled pause has ended, and then nothing happened for a long time.
  fake_now +=
      2 * kFirstPause + linuxcampam::CaptureFailureBackoff::kForgetAfter;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  // The first pause again, not four times as long.
  fake_now += kFirstPause;
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), "AUTH_FAIL");
  EXPECT_EQ(verifications, 4);
}

TEST_F(RequestHandlerTest, TestAuthSharesThePauseAndNamesIt) {
  failCaptures();
  EXPECT_EQ(sendNow("TEST_AUTH alice", kRoot),
            "HW_OK | AUTH_FAIL: Verification timeout");
  EXPECT_EQ(sendNow("TEST_AUTH alice", kRoot), kTestPaused);
  EXPECT_EQ(sendNow("AUTH_REQUEST alice", kRoot), kPaused);
  EXPECT_EQ(verifications, 1);
}

TEST_F(RequestHandlerTest, ThePauseAlsoHoldsForRequestsOfTheUserThemself) {
  static_assert(kGap < kFirstPause,
                "the second request must pass the rate limit inside the pause");
  failCaptures();
  EXPECT_EQ(send("AUTH_REQUEST alice", kAlice), "AUTH_FAIL");
  EXPECT_EQ(send("AUTH_REQUEST alice", kAlice), kPaused);
  EXPECT_EQ(verifications, 1);
}

TEST(ClassifyAuthFailureTest, SortsTheReasonsOfAVerification) {
  EXPECT_EQ(classifyAuthFailure({true, "", 1.0F}), AuthFailureKind::None);

  // These count toward the lockout.
  for (const char *reason :
       {"Face mismatch (score: 0.100000)", "No face detected",
        "Authentication failed"}) {
    EXPECT_EQ(classifyAuthFailure({false, reason, 0.0F}),
              AuthFailureKind::Credential)
        << reason;
  }
  // Says nothing about the camera.
  for (const char *reason :
       {"Invalid username", "User locked out",
        "User not enrolled or corrupt data", "Client disconnected"}) {
    EXPECT_EQ(classifyAuthFailure({false, reason, 0.0F}),
              AuthFailureKind::NotAttempted)
        << reason;
  }
  // Everything else starts a pause.
  for (const char *reason :
       {"Verification timeout", "Verification timeout or worker failure",
        "Camera ir failed to capture", "Mandatory Camera ir too dark",
        "No cameras participated", "Failed to load models",
        "Proximity sensor reports no human present",
        "Client disconnected late", "Recognition error",
        "IR camera not found. Connect it. If it was removed for good, set "
        "camera_path_rgb in config.ini and restart the service"}) {
    EXPECT_EQ(classifyAuthFailure({false, reason, 0.0F}),
              AuthFailureKind::Capture)
        << reason;
  }
}

TEST(ClassifyAuthFailureTest, AHangUpCountsOnlyLateInTheDeadline) {
  using std::chrono::milliseconds;
  constexpr milliseconds kDeadline{3000};
  constexpr milliseconds kHalf{1500};
  const auto kind = [&](milliseconds elapsed) {
    return classifyAuthFailure(
        {false, clientGoneReason(elapsed, kDeadline), 0.0F});
  };

  // Early, for example Ctrl-C at sudo: it says nothing about the camera.
  EXPECT_EQ(kind(milliseconds{0}), AuthFailureKind::NotAttempted);
  EXPECT_EQ(kind(kHalf - kOneMillisecond), AuthFailureKind::NotAttempted);
  // From the middle of the deadline on it counts like a timeout. Otherwise a
  // caller could hold the camera and hang up shortly before each deadline.
  EXPECT_EQ(kind(kHalf), AuthFailureKind::Capture);
  EXPECT_EQ(kind(kDeadline), AuthFailureKind::Capture);
}
