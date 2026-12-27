#include "ipc_protocol.hpp"
#include "../src/cli/cli_result.hpp"
#include "../src/cli/label_capture.hpp"
#include "../src/common/resources.hpp"

#include <csignal>
#include <functional>
#include <sstream>
#include <streambuf>
#include <vector>

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace linuxcampam::protocol;

TEST(ProtocolTest, CommandToString) {
  EXPECT_EQ(commandToString(Command::AUTH_REQUEST), "AUTH_REQUEST");
  EXPECT_EQ(commandToString(Command::ADD_USER), "ADD_USER");
  EXPECT_EQ(commandToString(Command::UNKNOWN), "UNKNOWN");
}

TEST(ProtocolTest, StringToCommand) {
  EXPECT_EQ(stringToCommand("AUTH_REQUEST"), Command::AUTH_REQUEST);
  EXPECT_EQ(stringToCommand("ADD_USER"), Command::ADD_USER);
  EXPECT_EQ(stringToCommand("INVALID_CMD"), Command::UNKNOWN);
}

TEST(ProtocolTest, SerializeRequest) {
  Request req{Command::AUTH_REQUEST, {"user1"}};
  EXPECT_EQ(req.serialize(), "AUTH_REQUEST user1");

  Request req2{Command::TRAIN_USER, {"user2", "label"}};
  EXPECT_EQ(req2.serialize(), "TRAIN_USER user2 label");

  Request req3{Command::GET_VERSION, {}};
  EXPECT_EQ(req3.serialize(), "GET_VERSION");
}

TEST(ProtocolTest, SerializeRejectsASpaceInAnArgument) {
  // The space separates the arguments, so "john smith" would arrive as two
  // and the daemon would act on "john".
  const Request one{Command::AUTH_REQUEST, {"john smith"}};
  EXPECT_THROW((void)one.serialize(), std::invalid_argument);

  const Request two{Command::TRAIN_USER, {"john", "work"}};
  EXPECT_EQ(two.serialize(), "TRAIN_USER john work");
}

TEST(ProtocolTest, DeserializeRequest) {
  Request req = Request::deserialize("AUTH_REQUEST user1");
  EXPECT_EQ(req.cmd, Command::AUTH_REQUEST);
  ASSERT_EQ(req.args.size(), 1);
  EXPECT_EQ(req.args[0], "user1");

  Request req2 = Request::deserialize("TRAIN_USER user2 label");
  EXPECT_EQ(req2.cmd, Command::TRAIN_USER);
  ASSERT_EQ(req2.args.size(), 2);
  EXPECT_EQ(req2.args[0], "user2");
  EXPECT_EQ(req2.args[1], "label");

  Request req3 = Request::deserialize("GET_VERSION");
  EXPECT_EQ(req3.cmd, Command::GET_VERSION);
  EXPECT_TRUE(req3.args.empty());
}

TEST(ProtocolTest, DeserializeEdgeCases) {
  Request req = Request::deserialize("AUTH_REQUEST   user1  ");
  EXPECT_EQ(req.cmd, Command::AUTH_REQUEST);
  ASSERT_EQ(req.args.size(), 1);
  EXPECT_EQ(req.args[0], "user1");

  Request req2 = Request::deserialize("");
  EXPECT_EQ(req2.cmd, Command::UNKNOWN);
}

TEST(ProtocolTest, SerializeRejectsControlCharacters) {
  // A tab, a newline, a carriage return, an escape, a delete and a NUL: each
  // could split the request or forge a line in a log.
  const std::vector<std::string> arguments = {
      "user\tname",
      "user\nADD_USER evil",
      "user\r",
      std::string("user") + '\x1b' + "[2K",
      std::string("user") + '\x7f',
      std::string("user\0name", 9)};
  for (const auto &argument : arguments) {
    const Request req{Command::AUTH_REQUEST, {argument}};
    EXPECT_THROW((void)req.serialize(), std::invalid_argument);
  }
}

// The CLI derives its messages and its exit code from these checks.
TEST(CliResultTest, OnlyExactSuccessRepliesCount) {
  using namespace linuxcampam::cli;
  EXPECT_TRUE(enroll_succeeded("ENROLL_SUCCESS"));
  EXPECT_FALSE(enroll_succeeded("ENROLL_FAIL No face detected"));
  EXPECT_TRUE(label_saved("LABEL_SET"));
  EXPECT_FALSE(label_saved("LABEL_FAIL"));
  EXPECT_FALSE(label_saved(""));
  EXPECT_TRUE(train_succeeded("TRAIN_SUCCESS"));
  EXPECT_FALSE(train_succeeded("TRAIN_FAIL"));
  EXPECT_TRUE(remove_succeeded("REMOVED"));
  EXPECT_FALSE(remove_succeeded("REMOVE_FAIL"));
  EXPECT_FALSE(remove_succeeded("ERROR Permission Denied"));
}

// --- The label prompt of `linuxcampam add` ---

namespace {
// Stands in for the service and keeps what the CLI sends.
struct FakeService {
  std::vector<std::string> requests;
  std::string label_reply = "LABEL_SET";

  std::string operator()(const std::string &request) {
    requests.push_back(request);
    if (request.rfind("LIST_EMBEDDINGS ", 0) == 0) return "Labels: old";
    if (request.rfind("SET_LABEL ", 0) == 0) return label_reply;
    return "DISCARDED";
  }
};

int runLabelPrompt(FakeService &service, const std::string &typed) {
  std::istringstream in(typed);
  std::ostringstream out;
  std::ostringstream err;
  const volatile std::sig_atomic_t interrupted = 0;
  return linuxcampam::cli::label_capture("alice", in, out, err,
                                         std::ref(service), interrupted);
}

// A terminal at which Ctrl-C is pressed while the label is read.
class InterruptedInput : public std::streambuf {
public:
  volatile std::sig_atomic_t interrupted = 0;

protected:
  int_type underflow() override {
    interrupted = 1;
    return traits_type::eof();
  }
};

const std::vector<std::string> kListedAndDiscarded = {"LIST_EMBEDDINGS alice",
                                                      "DISCARD_PENDING alice"};
} // namespace

TEST(LabelCaptureTest, ASavedCaptureIsNotDiscarded) {
  FakeService service;
  EXPECT_EQ(runLabelPrompt(service, "desk\n"), 0);
  EXPECT_EQ(service.requests,
            (std::vector<std::string>{"LIST_EMBEDDINGS alice",
                                      "SET_LABEL alice desk"}));
}

TEST(LabelCaptureTest, DecliningTheOverwriteDiscardsTheCapture) {
  FakeService service;
  EXPECT_EQ(runLabelPrompt(service, "old\nn\n"), 0);
  EXPECT_EQ(service.requests, kListedAndDiscarded);
}

TEST(LabelCaptureTest, ALabelThatCannotBeSavedDiscardsTheCapture) {
  FakeService service;
  service.label_reply = "LABEL_FAIL";
  EXPECT_EQ(runLabelPrompt(service, "desk\n"), 1);
  EXPECT_EQ(service.requests,
            (std::vector<std::string>{"LIST_EMBEDDINGS alice",
                                      "SET_LABEL alice desk",
                                      "DISCARD_PENDING alice"}));
}

TEST(LabelCaptureTest, EndOfInputAfterARefusedLabelDiscardsTheCapture) {
  FakeService service;
  EXPECT_EQ(runLabelPrompt(service, "bad label\n"), 1);
  EXPECT_EQ(service.requests, kListedAndDiscarded);
}

TEST(LabelCaptureTest, CtrlCAtThePromptDiscardsAndSavesNothing) {
  FakeService service;
  InterruptedInput terminal;
  std::istream in(&terminal);
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(linuxcampam::cli::label_capture("alice", in, out, err,
                                            std::ref(service),
                                            terminal.interrupted),
            linuxcampam::cli::kExitInterrupted);
  // Not taken for the end of the input, which would save "default".
  EXPECT_EQ(service.requests, kListedAndDiscarded);
}

TEST(LabelCaptureTest, CtrlCIsNotedAndDoesNotRestartARead) {
  const linuxcampam::cli::InterruptCatcher catcher;
  struct sigaction current {};
  ASSERT_EQ(sigaction(SIGINT, nullptr, &current), 0);
  EXPECT_EQ(current.sa_flags & SA_RESTART, 0);
  ASSERT_EQ(std::raise(SIGINT), 0);
  EXPECT_EQ(static_cast<int>(linuxcampam::cli::interrupted_flag), 1);
}

TEST(CliResultTest, TestCommandNeedsHardwareAndAuthentication) {
  using namespace linuxcampam::cli;
  EXPECT_TRUE(test_succeeded("HW_OK"));
  EXPECT_TRUE(test_succeeded("HW_OK | AUTH_SUCCESS"));
  EXPECT_FALSE(test_succeeded("HW_OK | AUTH_FAIL: Face mismatch (score: 0.1)"));
  EXPECT_FALSE(test_succeeded("HW_FAIL"));
  EXPECT_FALSE(test_succeeded("ERROR Rate limited"));
  EXPECT_FALSE(test_succeeded(""));
}

TEST(CliResultTest, DataRepliesFailOnErrorOrSilence) {
  using namespace linuxcampam::cli;
  EXPECT_FALSE(is_error_reply("Labels: default work"));
  EXPECT_FALSE(is_error_reply("No embeddings found"));
  EXPECT_TRUE(is_error_reply("ERROR Permission Denied"));
  EXPECT_TRUE(is_error_reply(""));
}

TEST(CliResultTest, LogLevelErrorIsNotAnErrorReply) {
  using namespace linuxcampam::cli;
  EXPECT_TRUE(is_log_level("ERROR"));
  EXPECT_TRUE(is_log_level("DEBUG"));
  EXPECT_FALSE(is_log_level("ERROR Rate limited"));
  EXPECT_FALSE(is_log_level(""));
  EXPECT_TRUE(log_level_set("LOG_LEVEL_DEBUG"));
  EXPECT_TRUE(log_level_set("LOG_LEVEL_INFO"));
  EXPECT_FALSE(log_level_set("ERROR Invalid Log Level"));
}

TEST(ProtocolTest, FrameOfAnotherProtocolVersionIsRefused) {
  constexpr int kTimeoutMs = 1000;
  std::array<int, 2> fds{};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()), 0);
  struct CloseBoth {
    std::array<int, 2> fds;
    ~CloseBoth() {
      (void)close(fds.at(0));
      (void)close(fds.at(1));
    }
    CloseBoth(const CloseBoth &) = delete;
    CloseBoth &operator=(const CloseBoth &) = delete;
    CloseBoth(CloseBoth &&) = delete;
    CloseBoth &operator=(CloseBoth &&) = delete;
  } close_both{fds};

  // A frame with the version number of the release before. That release had
  // the length in host byte order, so its frames must not be read as frames
  // of this one. The version is checked before the length, so the byte order
  // of the length in this test plays no role.
  const std::string payload = "GET_VERSION";
  std::array<char, kHeaderSize> header{};
  header.at(0) = static_cast<char>(PROTOCOL_VERSION - 1);
  const uint32_t length = htonl(static_cast<uint32_t>(payload.size()));
  std::memcpy(header.data() + 1, &length, sizeof(length));
  ASSERT_EQ(write(fds.at(0), header.data(), header.size()),
            static_cast<ssize_t>(header.size()));
  ASSERT_EQ(write(fds.at(0), payload.data(), payload.size()),
            static_cast<ssize_t>(payload.size()));

  std::string received;
  errno = 0;
  EXPECT_FALSE(recv_message(fds.at(1), received, kTimeoutMs));
  EXPECT_EQ(errno, EPROTO);
}

TEST(ProtocolTest, FrameOfThisVersionPasses) {
  constexpr int kTimeoutMs = 1000;
  std::array<int, 2> fds{};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()), 0);
  const std::string payload = "GET_VERSION";
  std::string received;
  EXPECT_TRUE(send_message(fds.at(0), payload, kTimeoutMs));
  EXPECT_TRUE(recv_message(fds.at(1), received, kTimeoutMs));
  EXPECT_EQ(received, payload);
  (void)close(fds.at(0));
  (void)close(fds.at(1));
}

TEST(ProtocolTest, FrameIsCheckedPieceByPiece) {
  const std::string payload = "GET_VERSION";
  std::string frame(kHeaderSize, '\0');
  frame.at(0) = static_cast<char>(PROTOCOL_VERSION);
  const uint32_t length = htonl(static_cast<uint32_t>(payload.size()));
  std::memcpy(frame.data() + 1, &length, sizeof(length));
  const std::string header = frame;
  frame += payload;

  // Nothing yet, or a part of the header: only the header is asked for.
  EXPECT_EQ(checkFrame("").state, FrameState::Incomplete);
  EXPECT_EQ(checkFrame("").total, kHeaderSize);
  EXPECT_EQ(checkFrame(header.substr(0, kHeaderSize - 1)).state,
            FrameState::Incomplete);
  // With the header the size of the whole frame is known.
  const FrameCheck with_header = checkFrame(header);
  EXPECT_EQ(with_header.state, FrameState::Incomplete);
  EXPECT_EQ(with_header.total, frame.size());
  EXPECT_EQ(checkFrame(frame.substr(0, frame.size() - 1)).state,
            FrameState::Incomplete);
  EXPECT_EQ(checkFrame(frame).state, FrameState::Complete);

  // A frame without a payload is complete with its header.
  std::string empty_frame(kHeaderSize, '\0');
  empty_frame.at(0) = static_cast<char>(PROTOCOL_VERSION);
  EXPECT_EQ(checkFrame(empty_frame).state, FrameState::Complete);

  // Another version shows at the first byte.
  const std::string other_version(1, static_cast<char>(PROTOCOL_VERSION - 1));
  EXPECT_EQ(checkFrame(other_version).state, FrameState::BadVersion);

  // A payload over the limit of the reader is refused by the header alone.
  const auto limit = static_cast<uint32_t>(payload.size());
  EXPECT_EQ(checkFrame(header, limit).state, FrameState::Incomplete);
  EXPECT_EQ(checkFrame(header, limit - 1).state, FrameState::TooLong);
}
