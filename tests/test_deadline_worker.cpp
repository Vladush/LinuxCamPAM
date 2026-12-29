#include "service/auth_engine.hpp"
#include "service/deadline_worker.hpp"
#include "constants.hpp"
#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <signal.h>
#include <thread>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "json.hpp"

#ifndef DEADLINE_WORKER_FIXTURE
#error "DEADLINE_WORKER_FIXTURE must be defined"
#endif

namespace {
constexpr int kDefaultTimeoutMs = 1000;
constexpr int kShortTimeoutMs = 100;
constexpr int kStallTimeoutMs = 50;
constexpr int kChildTimeoutMs = 200;
constexpr int kMaxTimeoutMs = 5000;
// Start of the real daemon binary plus one reply. Generous, because the
// package builds run the tests under emulation; a reply ends the wait early.
constexpr int kWorkerReplyTimeoutMs = 30000;
constexpr auto kPollInterval = std::chrono::milliseconds(5);
constexpr auto kDisconnectDelay = std::chrono::milliseconds(30);
constexpr auto kMaxWaitDuration = std::chrono::milliseconds(500);
constexpr auto kModelLoadThreshold = std::chrono::milliseconds(700);

// What the verification worker sends after a match.
nlohmann::json successReply() {
  return {{"success", true},
          {"reason", ""},
          {"score", 0.75F},
          {"provider", "OpenCL"},
          {"seen_cameras", nlohmann::json::array({"ir"})}};
}
} // namespace

TEST(DeadlineWorkerTest, ReusesWorkerAndReapsItOnDestruction) {
  pid_t pid = -1;
  {
    DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
    auto first = worker.request("pid", kDefaultTimeoutMs);
    ASSERT_TRUE(first.has_value());
    if (!first.has_value()) return;
    pid = std::stoi(first.value());
    EXPECT_EQ(worker.request("pid", kDefaultTimeoutMs), first);
  }
  EXPECT_EQ(kill(pid, 0), -1);
  EXPECT_EQ(errno, ESRCH);
}

TEST(DeadlineWorkerTest, WorkerDoesNotInheritDescriptorsOfTheSupervisor) {
  // A descriptor of the supervisor that is not close-on-exec: only the spawn
  // actions can keep it out of the worker.
  std::array<int, 2> pipefd{};
  ASSERT_EQ(pipe(pipefd.data()), 0);
  linuxcampam::FileDescriptor read_fd(pipefd.at(0)), write_fd(pipefd.at(1));
  ASSERT_GT(write_fd.get(), DeadlineWorker::CHANNEL_FD);
  const int flags = fcntl(write_fd.get(), F_GETFD);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(flags & FD_CLOEXEC, 0);

  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  const auto leaked =
      worker.request("fd " + std::to_string(write_fd.get()), kDefaultTimeoutMs);
  ASSERT_TRUE(leaked.has_value());
  if (!leaked.has_value()) return;
  // The number may be free or hold something of the worker itself, but never
  // the pipe of the supervisor.
  EXPECT_NE(leaked.value(), "pipe");

  // The fixture does see what is open: its own channel is a socket.
  const auto channel = worker.request(
      "fd " + std::to_string(DeadlineWorker::CHANNEL_FD), kDefaultTimeoutMs);
  ASSERT_TRUE(channel.has_value());
  if (!channel.has_value()) return;
  EXPECT_EQ(channel.value(), "socket");
}

TEST(DeadlineWorkerTest, TimeoutTerminatesBlockingWorkAndNextRequestRecovers) {
  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  auto first = worker.request("pid", kDefaultTimeoutMs);
  ASSERT_TRUE(first.has_value());
  if (!first.has_value()) return;
  auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(worker.request("stall", kStallTimeoutMs));
  auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_LT(elapsed, kMaxWaitDuration);
  EXPECT_EQ(kill(std::stoi(first.value()), 0), -1);
  auto second = worker.request("pid", kDefaultTimeoutMs);
  ASSERT_TRUE(second.has_value());
  EXPECT_NE(first, second);
}

TEST(DeadlineWorkerTest, CrashAndMissingExecutableFailClosed) {
  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  EXPECT_FALSE(worker.request("exit", kDefaultTimeoutMs));
  EXPECT_TRUE(worker.request("pid", kDefaultTimeoutMs));
  DeadlineWorker missing({"/nonexistent/linuxcampam-worker"});
  EXPECT_FALSE(missing.request("pid", kShortTimeoutMs));
}

TEST(DeadlineWorkerTest, TimeoutAlsoTerminatesDescendants) {
  int previous = 0;
  ASSERT_EQ(prctl(PR_GET_CHILD_SUBREAPER, &previous), 0);
  ASSERT_EQ(prctl(PR_SET_CHILD_SUBREAPER, 1), 0);
  struct RestoreSubreaper {
    int value;
    RestoreSubreaper(const RestoreSubreaper &) = delete;
    RestoreSubreaper &operator=(const RestoreSubreaper &) = delete;
    RestoreSubreaper(RestoreSubreaper &&) = delete;
    RestoreSubreaper &operator=(RestoreSubreaper &&) = delete;
    ~RestoreSubreaper() { (void)prctl(PR_SET_CHILD_SUBREAPER, value); }
  } restore{previous};
  const auto path = std::filesystem::temp_directory_path() /
                    ("linuxcampam-descendant-" + std::to_string(getpid()));
  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  EXPECT_FALSE(worker.request("child " + path.string(), kChildTimeoutMs));
  pid_t child = -1;
  { std::ifstream file(path); file >> child; }
  std::filesystem::remove(path);
  ASSERT_GT(child, 0);
  int status = 0;
  pid_t reaped = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < until) {
    reaped = waitpid(child, &status, WNOHANG);
    if (reaped != 0) break;
    std::this_thread::sleep_for(kPollInterval);
  }
  EXPECT_EQ(reaped, child);
  if (reaped == 0) { (void)kill(child, SIGKILL); (void)waitpid(child, &status, 0); }
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_EQ(WTERMSIG(status), SIGKILL);
}

TEST(DeadlineWorkerTest, ActualVerificationWorkerBoundsModelLoadingAndCapture) {
  const std::filesystem::path models_dir =
#ifdef LINUXCAMPAM_TEST_MODELS_DIR
      LINUXCAMPAM_TEST_MODELS_DIR;
#else
      linuxcampam::MODELS_DIR;
#endif
  if (!std::filesystem::exists(models_dir / linuxcampam::DETECTOR_MODEL_FILE) &&
      !std::filesystem::exists(std::filesystem::path(linuxcampam::MODELS_DIR) / linuxcampam::DETECTOR_MODEL_FILE)) {
    GTEST_SKIP() << "AI models not found, skipping deadline worker test";
  }
  std::string pattern = "/tmp/linuxcampam-worker-test-XXXXXX";
  char *directory = mkdtemp(pattern.data());
  ASSERT_NE(directory, nullptr);
  const std::filesystem::path root(directory);
  struct Cleanup {
    std::filesystem::path path;
    Cleanup(const Cleanup &) = delete;
    Cleanup &operator=(const Cleanup &) = delete;
    Cleanup(Cleanup &&) = delete;
    Cleanup &operator=(Cleanup &&) = delete;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{root};
  const auto config = root / "config.ini";
  { std::ofstream file(config);
    file << "[Paths]\nusers_dir=" << root.string()
         << "\nmodels_dir=" << models_dir.string()
         << "\n[Cameras]\nnames=invalid\n[Camera.invalid]\npath=/dev/video9999\ntype=rgb"
         << "\n[Hardware]\nprovider_priority=CPU\n[Auth]\ntimeout_ms=100\n";
  }
  { std::ofstream file(root / "enrolled.json"); file << "{}"; }
  DeadlineWorker worker({LINUXCAMPAMD_EXECUTABLE, "--verification-worker", config.string(), std::to_string(getpid())});
  const auto start = std::chrono::steady_clock::now();
  nlohmann::json request = {{"user", "enrolled"}, {"diagnostic", true}, {"log_level", 3},
                            {"seen_cameras", nlohmann::json::array()}};
  EXPECT_FALSE(worker.request(request.dump(), kShortTimeoutMs));
  EXPECT_LT(std::chrono::steady_clock::now() - start, kModelLoadThreshold);
}

TEST(DeadlineWorkerTest, ActualVerificationWorkerReportsReasonForNormalRequest) {
  std::string pattern = "/tmp/linuxcampam-worker-reason-XXXXXX";
  char *directory = mkdtemp(pattern.data());
  ASSERT_NE(directory, nullptr);
  const std::filesystem::path root(directory);
  struct Cleanup {
    std::filesystem::path path;
    Cleanup(const Cleanup &) = delete;
    Cleanup &operator=(const Cleanup &) = delete;
    Cleanup(Cleanup &&) = delete;
    Cleanup &operator=(Cleanup &&) = delete;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{root};
  const auto config = root / "config.ini";
  { std::ofstream file(config);
    file << "[Paths]\nusers_dir=" << root.string()
         << "\nmodels_dir=" << root.string()
         << "\n[Cameras]\nnames=invalid\n[Camera.invalid]\npath=/dev/video9999\ntype=rgb"
         << "\n[Hardware]\nprovider_priority=CPU\n";
  }
  DeadlineWorker worker({LINUXCAMPAMD_EXECUTABLE, "--verification-worker", config.string(), std::to_string(getpid())});
  // The worker refuses this name before it needs a model or a camera, so the
  // reply is the same on every machine. The supervisor never sends such a
  // name; the test only needs a failure with a known reason.
  for (const bool diagnostic : {true, false}) {
    const nlohmann::json request = {{"user", "not/a/user"}, {"diagnostic", diagnostic}, {"log_level", 3},
                                    {"seen_cameras", nlohmann::json::array({"ir"})}};
    const auto reply = worker.request(request.dump(), kWorkerReplyTimeoutMs);
    ASSERT_TRUE(reply.has_value())
        << "no reply from the verification worker, diagnostic=" << diagnostic;
    if (!reply.has_value()) return;
    const auto data = nlohmann::json::parse(reply.value());
    EXPECT_FALSE(data.at("success").get<bool>());
    // The supervisor counts a failure toward the lockout only by its reason,
    // so a normal request must carry it like a diagnostic one.
    EXPECT_EQ(data.at("reason").get<std::string>(), "Invalid username")
        << "diagnostic=" << diagnostic;
    // The worker took over what the supervisor had seen. Its own configuration
    // names a camera, so the type can only come from the request.
    EXPECT_EQ(data.at("seen_cameras"), nlohmann::json::array({"ir"}));
  }

  // Once more with the code of the supervisor on its side of the channel, so
  // both sides must use the same names.
  AuthEngine supervisor;
  const auto round_trip = worker.request(
      supervisor.makeWorkerRequest("not/a/user", false), kWorkerReplyTimeoutMs);
  ASSERT_TRUE(round_trip.has_value());
  if (!round_trip.has_value()) return;
  const AuthResult result = supervisor.readWorkerReply(round_trip.value());
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "Invalid username");
}

TEST(DeadlineWorkerTest, ActualVerificationWorkerAlsoRunsEnrollmentAndTraining) {
  std::string pattern = "/tmp/linuxcampam-worker-job-XXXXXX";
  char *directory = mkdtemp(pattern.data());
  ASSERT_NE(directory, nullptr);
  const std::filesystem::path root(directory);
  struct Cleanup {
    std::filesystem::path path;
    Cleanup(const Cleanup &) = delete;
    Cleanup &operator=(const Cleanup &) = delete;
    Cleanup(Cleanup &&) = delete;
    Cleanup &operator=(Cleanup &&) = delete;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{root};
  const auto config = root / "config.ini";
  { std::ofstream file(config);
    file << "[Paths]\nusers_dir=" << root.string()
         << "\nmodels_dir=" << root.string()
         << "\n[Cameras]\nnames=invalid\n[Camera.invalid]\npath=/dev/video9999\ntype=rgb"
         << "\n[Hardware]\nprovider_priority=CPU\n";
  }
  DeadlineWorker worker({LINUXCAMPAMD_EXECUTABLE, "--verification-worker", config.string(), std::to_string(getpid())});
  struct JobCase {
    const char *job;
    const char *user;
    const char *reason;
  };
  // All of them end before a model or a camera is needed.
  const std::array<JobCase, 3> cases = {{
      {"enroll", "not/a/user", "Invalid username (security restriction)."},
      {"train", "nobody", ""},
      {"something_else", "nobody", "Unknown worker request"},
  }};
  for (const auto &job_case : cases) {
    const nlohmann::json request = {{"job", job_case.job}, {"user", job_case.user}, {"label", "default"},
                                    {"log_level", 3}, {"seen_cameras", nlohmann::json::array({"ir"})}};
    const auto reply = worker.request(request.dump(), kWorkerReplyTimeoutMs);
    ASSERT_TRUE(reply.has_value()) << "no reply for " << job_case.job;
    if (!reply.has_value()) return;
    const auto data = nlohmann::json::parse(reply.value());
    EXPECT_FALSE(data.at("success").get<bool>()) << job_case.job;
    EXPECT_EQ(data.at("reason").get<std::string>(), job_case.reason);
    EXPECT_EQ(data.at("seen_cameras"), nlohmann::json::array({"ir"}));
  }
}

TEST(DeadlineWorkerTest, SuccessfulReplyReachesTheSupervisor) {
  AuthEngine supervisor;
  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  // The fixture answers with the text in place of the user name.
  const auto reply = worker.request(
      supervisor.makeWorkerRequest(successReply().dump(), false),
      kWorkerReplyTimeoutMs);
  ASSERT_TRUE(reply.has_value());
  if (!reply.has_value()) return;

  const AuthResult result = supervisor.readWorkerReply(reply.value());
  EXPECT_TRUE(result.success);
  EXPECT_TRUE(result.reason.empty());
  EXPECT_FLOAT_EQ(result.best_score, 0.75F);
  EXPECT_NE(supervisor.getConfigString().find("Active Provider: OpenCL"),
            std::string::npos);
  EXPECT_EQ(supervisor.seenCameraTypes().count("ir"), 1U);
}

TEST(DeadlineWorkerTest, MalformedReplyIsNeverASuccess) {
  // The request handler answers "ERROR Exception" when this throws.
  AuthEngine supervisor;
  for (const char *reply :
       {"", "AUTH_SUCCESS", "true", "[]", "{}", R"({"success":true})",
        R"({"success":"true","reason":"","score":1.0,"seen_cameras":[]})",
        R"({"success":1,"reason":"","score":1.0,"seen_cameras":[]})",
        R"({"success":true,"reason":null,"score":1.0,"seen_cameras":[]})",
        R"({"success":true,"reason":"","score":null,"seen_cameras":[]})",
        R"({"success":true,"reason":"","score":1.0})"}) {
    EXPECT_THROW((void)supervisor.readWorkerReply(reply),
                 nlohmann::json::exception)
        << reply;
  }
}

TEST(DeadlineWorkerTest, ClientDisconnectCancelsVerificationBeforeDeadline) {
  std::array<int, 2> sockets{};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
  linuxcampam::FileDescriptor client(sockets.at(0)), peer(sockets.at(1));
  DeadlineWorker worker({DEADLINE_WORKER_FIXTURE});
  auto pid = worker.request("pid", kDefaultTimeoutMs);
  ASSERT_TRUE(pid.has_value());
  if (!pid.has_value()) return;
  std::thread disconnect([&] {
    std::this_thread::sleep_for(kDisconnectDelay);
    (void)shutdown(peer.get(), SHUT_RDWR);
  });
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(worker.request("stall", std::chrono::milliseconds(kMaxTimeoutMs), client.get()));
  disconnect.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, kMaxWaitDuration);
  EXPECT_EQ(kill(std::stoi(pid.value()), 0), -1);
}
