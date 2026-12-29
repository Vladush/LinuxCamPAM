#pragma once

#include <string_view>

// How the CLI reads the daemon's replies. Success is always an exact match,
// so a failure text the CLI does not know can never count as success.
namespace linuxcampam::cli {

[[nodiscard]] inline bool enroll_succeeded(std::string_view reply) {
  return reply == "ENROLL_SUCCESS";
}

[[nodiscard]] inline bool label_saved(std::string_view reply) {
  return reply == "LABEL_SET";
}

[[nodiscard]] inline bool capture_discarded(std::string_view reply) {
  return reply == "DISCARDED";
}

[[nodiscard]] inline bool train_succeeded(std::string_view reply) {
  return reply == "TRAIN_SUCCESS";
}

[[nodiscard]] inline bool remove_succeeded(std::string_view reply) {
  return reply == "REMOVED";
}

// TEST_AUTH answers "HW_OK" for the hardware test and
// "HW_OK | AUTH_SUCCESS" for a user test.
[[nodiscard]] inline bool test_succeeded(std::string_view reply) {
  return reply == "HW_OK" || reply == "HW_OK | AUTH_SUCCESS";
}

[[nodiscard]] inline bool log_level_set(std::string_view reply) {
  return reply == "LOG_LEVEL_DEBUG" || reply == "LOG_LEVEL_INFO";
}

// GET_LOG_LEVEL answers with the level name. "ERROR" alone is a level;
// "ERROR <text>" is an error reply.
[[nodiscard]] inline bool is_log_level(std::string_view reply) {
  return reply == "DEBUG" || reply == "INFO" || reply == "WARN" ||
         reply == "ERROR";
}

// For replies that carry data (the label list, the config text): no reply
// and an "ERROR ..." line are the failures.
[[nodiscard]] inline bool is_error_reply(std::string_view reply) {
  constexpr std::string_view prefix = "ERROR";
  return reply.empty() || reply.substr(0, prefix.size()) == prefix;
}

} // namespace linuxcampam::cli
