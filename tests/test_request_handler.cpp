#include "service/request_handler.hpp"
#include "service/logger.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>

namespace {
constexpr uid_t kRoot = 0;
constexpr uid_t kAlice = 1000;
constexpr uid_t kBob = 1001;
constexpr auto kOneMillisecond = std::chrono::milliseconds(1);
constexpr auto kGap = linuxcampam::RequestRateLimiter::kMinRequestGap;
const char *const kDenied = "ERROR Permission Denied";
const char *const kRateLimited = "ERROR Rate limited";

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
      return AuthResult{true, "", 1.0F};
    });
  }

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

TEST_F(RequestHandlerTest, EmbeddingsOfAnotherUserCannotBeListedOrRemoved) {
  EXPECT_EQ(send("LIST_EMBEDDINGS alice", kBob), kDenied);
  EXPECT_EQ(send("REMOVE_EMBEDDING alice work", kBob), kDenied);
}

TEST_F(RequestHandlerTest, SetLogLevelIsRootOnly) {
  const LogLevel before = Logger::getLevel();
  const char *const other =
      before == LogLevel::DEBUG ? "SET_LOG_LEVEL INFO" : "SET_LOG_LEVEL DEBUG";
  EXPECT_EQ(send(other, kAlice), kDenied);
  EXPECT_EQ(Logger::getLevel(), before);
}
