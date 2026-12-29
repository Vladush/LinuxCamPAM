#include "../src/parsers/Ite8353Parser.hpp"
#include <gtest/gtest.h>
#include <array>

constexpr size_t EXPECTED_PAYLOAD_SIZE = 12;
constexpr size_t SHORT_PAYLOAD_SIZE = 11;
constexpr uint8_t TEST_CONFIDENCE = 85;

TEST(Ite8353ParserTest, ParseValidPayload) {
  Ite8353Parser parser;
  std::array<uint8_t, EXPECTED_PAYLOAD_SIZE> buffer = {0x02, 0, 0, 0, 0, 0, 0, TEST_CONFIDENCE, 0, 0, 0, 1}; // Magic 0x02, Presence 1
  auto result = parser.parse_payload(buffer.data(), buffer.size());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->confidence_cm, TEST_CONFIDENCE);
  EXPECT_TRUE(result->human_present);
}

TEST(Ite8353ParserTest, ParseInvalidMagicByte) {
  Ite8353Parser parser;
  std::array<uint8_t, EXPECTED_PAYLOAD_SIZE> buffer = {0x03, 0, 0, 0, 0, 0, 0, TEST_CONFIDENCE, 0, 0, 0, 1}; // Magic 0x03 (invalid)
  auto result = parser.parse_payload(buffer.data(), buffer.size());
  EXPECT_FALSE(result.has_value());
}

TEST(Ite8353ParserTest, ParseTooSmallBuffer) {
  Ite8353Parser parser;
  std::array<uint8_t, SHORT_PAYLOAD_SIZE> buffer = {0x02, 0, 0, 0, 0, 0, 0, TEST_CONFIDENCE, 0, 0, 0}; // Size 11
  auto result = parser.parse_payload(buffer.data(), buffer.size());
  EXPECT_FALSE(result.has_value());
}

TEST(Ite8353ParserTest, NullBuffer) {
  Ite8353Parser parser;
  auto result = parser.parse_payload(nullptr, EXPECTED_PAYLOAD_SIZE);
  EXPECT_FALSE(result.has_value());
}

namespace {
constexpr uint8_t MAX_CONFIDENCE = 100;

// A packet with the right magic byte and the given two values.
std::array<uint8_t, EXPECTED_PAYLOAD_SIZE> packet(uint8_t confidence,
                                                  uint8_t presence) {
  return {0x02, 0, 0, 0, 0, 0, 0, confidence, 0, 0, 0, presence};
}
} // namespace

TEST(Ite8353ParserTest, ValuesAtTheEdgeOfTheRangeAreAccepted) {
  Ite8353Parser parser;

  auto buffer = packet(MAX_CONFIDENCE, 1);
  auto result = parser.parse_payload(buffer.data(), buffer.size());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->human_present);
  EXPECT_EQ(result->confidence_cm, MAX_CONFIDENCE);

  buffer = packet(1, 1);
  result = parser.parse_payload(buffer.data(), buffer.size());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->human_present);
  EXPECT_EQ(result->confidence_cm, 1);

  buffer = packet(0, 0);
  result = parser.parse_payload(buffer.data(), buffer.size());
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->human_present);
  EXPECT_EQ(result->confidence_cm, 0);
}

TEST(Ite8353ParserTest, ValuesOutsideTheRangeReportAbsent) {
  Ite8353Parser parser;
  // Presence above 1, confidence above 100, and "present" without any
  // confidence. None may be dropped: a dropped packet leaves an earlier
  // "present" in place.
  const std::array<std::array<uint8_t, EXPECTED_PAYLOAD_SIZE>, 3> packets = {
      packet(TEST_CONFIDENCE, 2), packet(MAX_CONFIDENCE + 1, 1), packet(0, 1)};
  for (const auto &buffer : packets) {
    auto result = parser.parse_payload(buffer.data(), buffer.size());
    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result->human_present);
    EXPECT_EQ(result->confidence_cm, 0);
  }
}
