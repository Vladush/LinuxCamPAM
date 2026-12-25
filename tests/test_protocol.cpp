#include "ipc_protocol.hpp"
#include "../src/cli/cli_result.hpp"

#include <gtest/gtest.h>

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
