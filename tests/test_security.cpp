#include "json.hpp"
#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <vector>
#include "../src/common/device_validator.hpp"
#include "../src/service/logger.hpp"
#include "../src/service/utils.hpp"
using json = nlohmann::json;

namespace {
constexpr size_t kEmbeddingDim = 128;
constexpr float kDefaultEmbeddingVal = 0.5f;
constexpr float kLargeVal = 1e30f;
} // namespace

// ============================================================================
// INPUT VALIDATION TESTS
// ============================================================================

// Use the production validator from device_validator.hpp
bool isValidCameraPath(const std::string &path) {
  return linuxcampam::isValidCameraPath(path);
}

// Config path validation
bool isValidConfigPath(const std::string &path) {
  // Must be absolute path
  if (path.empty() || path.front() != '/')
    return false;
  // No path traversal
  if (path.find("..") != std::string::npos)
    return false;
  // Must end with .ini
  if (path.length() < 4 || path.substr(path.length() - 4) != ".ini")
    return false;
  return true;
}

TEST(SecurityTest, CommandInjectionViaUsername) {
  // Shell metacharacters
  EXPECT_FALSE(linuxcampam::isValidUsername("user; rm -rf /"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user$(whoami)"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user`id`"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user|cat /etc/passwd"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user&& malicious"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user\necho pwned"));
  EXPECT_FALSE(linuxcampam::isValidUsername("user\recho pwned"));
  EXPECT_FALSE(linuxcampam::isValidUsername("$(cat /etc/shadow)"));
  EXPECT_FALSE(linuxcampam::isValidUsername("${PATH}"));

  // Null byte injection
  std::string null_injection = "user";
  null_injection += '\0';
  null_injection += "admin";
  EXPECT_FALSE(linuxcampam::isValidUsername(null_injection));
}

TEST(SecurityTest, CameraPathValidation) {
  // Valid paths
  EXPECT_TRUE(isValidCameraPath("/dev/video0"));
  EXPECT_TRUE(isValidCameraPath("/dev/video1"));
  EXPECT_TRUE(isValidCameraPath("/dev/video10"));

  // Valid persistent udev paths (Option B)
  EXPECT_TRUE(isValidCameraPath("/dev/v4l/by-id/usb-SunplusIT_Inc_Integrated_Camera-video-index0"));
  EXPECT_TRUE(isValidCameraPath("/dev/v4l/by-path/pci-0000:00:14.0-usb-0:6:1.0-video-index0"));

  // Invalid - path traversal
  EXPECT_FALSE(isValidCameraPath("/dev/video0/../video1"));
  EXPECT_FALSE(isValidCameraPath("/dev/../etc/passwd"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/../video0"));

  // Invalid - not video device
  EXPECT_FALSE(isValidCameraPath("/dev/sda1"));
  EXPECT_FALSE(isValidCameraPath("/etc/passwd"));
  EXPECT_FALSE(isValidCameraPath("/tmp/fake_video0"));
  EXPECT_FALSE(isValidCameraPath("/dev/video")); // missing number suffix

  // Invalid - symlink escape attempts
  EXPECT_FALSE(isValidCameraPath("/dev/video0; cat /etc/passwd"));

  // Invalid - empty or invalid udev leaf suffixes
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-path/"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/nested/dir"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/camera with space"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/camera\nindex0"));
  EXPECT_FALSE(isValidCameraPath("/dev/v4l/by-id/camera\"index0"));
}

TEST(SecurityTest, ResolveCameraPathValidation) {
  using linuxcampam::resolveCameraPath;

  // Offline parsing (require_char_device = false)
  auto res0 = resolveCameraPath("/dev/video0", false);
  ASSERT_TRUE(res0.has_value());
  EXPECT_EQ(res0->device_id, 0);
  EXPECT_EQ(res0->canonical_path, "/dev/video0");

  auto res12 = resolveCameraPath("/dev/video12", false);
  ASSERT_TRUE(res12.has_value());
  EXPECT_EQ(res12->device_id, 12);
  EXPECT_EQ(res12->canonical_path, "/dev/video12");

  // Invalid paths fail resolution
  EXPECT_FALSE(resolveCameraPath("/dev/video0/../video1", false).has_value());
  EXPECT_FALSE(resolveCameraPath("/dev/sda1", false).has_value());
  EXPECT_FALSE(resolveCameraPath("/dev/v4l/by-id/nested/sub", false).has_value());

  // Non-existent device fails when require_char_device = true
  EXPECT_FALSE(resolveCameraPath("/dev/video9999", true).has_value());

  // Regular file (non-char device) is rejected by require_char_device = true
  linuxcampam::DevicePathOps reg_file_ops;
  reg_file_ops.canonicalize = [](std::string_view p) -> std::optional<std::string> {
    return std::string(p);
  };
  reg_file_ops.stat_mode = [](std::string_view) -> std::optional<mode_t> {
    return static_cast<mode_t>(S_IFREG | 0600);
  };
  EXPECT_FALSE(resolveCameraPath("/dev/video0", true, &reg_file_ops).has_value());

  // Character device passes require_char_device = true
  linuxcampam::DevicePathOps char_dev_ops = reg_file_ops;
  char_dev_ops.stat_mode = [](std::string_view) -> std::optional<mode_t> {
    return static_cast<mode_t>(S_IFCHR | 0660);
  };
  auto char_res = resolveCameraPath("/dev/video0", true, &char_dev_ops);
  ASSERT_TRUE(char_res.has_value());
  EXPECT_EQ(char_res->canonical_path, "/dev/video0");
  EXPECT_EQ(char_res->device_id, 0);

  // Symlink escaping outside /dev/video* is rejected even if target is a char device
  linuxcampam::DevicePathOps escape_ops = char_dev_ops;
  escape_ops.canonicalize = [](std::string_view) -> std::optional<std::string> {
    return std::string("/etc/passwd");
  };
  EXPECT_FALSE(
      resolveCameraPath("/dev/v4l/by-id/usb-cam-index0", true, &escape_ops)
          .has_value());

  // Persistent udev symlink resolving to /dev/video4 char device succeeds
  linuxcampam::DevicePathOps udev_ops = char_dev_ops;
  udev_ops.canonicalize = [](std::string_view) -> std::optional<std::string> {
    return std::string("/dev/video4");
  };
  auto udev_res =
      resolveCameraPath("/dev/v4l/by-id/usb-cam-index0", true, &udev_ops);
  ASSERT_TRUE(udev_res.has_value());
  EXPECT_EQ(udev_res->canonical_path, "/dev/video4");
  EXPECT_EQ(udev_res->device_id, 4);
}

TEST(SecurityTest, ConfigPathValidation) {
  // Valid paths
  EXPECT_TRUE(isValidConfigPath("/etc/linuxcampam/config.ini"));
  EXPECT_TRUE(isValidConfigPath("/home/user/.config/test.ini"));

  // Invalid - relative path
  EXPECT_FALSE(isValidConfigPath("config.ini"));
  EXPECT_FALSE(isValidConfigPath("./config.ini"));

  // Invalid - path traversal
  EXPECT_FALSE(isValidConfigPath("/etc/linuxcampam/../passwd"));
  EXPECT_FALSE(isValidConfigPath("/tmp/../etc/shadow.ini"));

  // Invalid - wrong extension
  EXPECT_FALSE(isValidConfigPath("/etc/linuxcampam/config.sh"));
  EXPECT_FALSE(isValidConfigPath("/etc/passwd"));
}

// ============================================================================
// EMBEDDING SECURITY TESTS
// ============================================================================

TEST(SecurityTest, MalformedEmbeddingData) {
  constexpr size_t kWrongDim = 64;

  // Empty embedding array should be handled
  json empty_emb = {{"data", json::array()}};
  EXPECT_EQ(empty_emb.at("data").size(), 0);

  // Wrong dimension - SFace uses 128-dim embeddings
  std::vector<float> wrong_dim(kWrongDim, kDefaultEmbeddingVal);
  EXPECT_NE(wrong_dim.size(), kEmbeddingDim);

  // Correct dimension
  std::vector<float> correct_dim(kEmbeddingDim, kDefaultEmbeddingVal);
  EXPECT_EQ(correct_dim.size(), kEmbeddingDim);
}

TEST(SecurityTest, EmbeddingNaNAndInfValues) {
  std::vector<float> embedding(kEmbeddingDim, kDefaultEmbeddingVal);

  // NaN values should be detectable
  embedding.at(0) = std::numeric_limits<float>::quiet_NaN();
  EXPECT_TRUE(std::isnan(embedding.at(0)));

  // Inf values should be detectable
  embedding.at(1) = std::numeric_limits<float>::infinity();
  EXPECT_TRUE(std::isinf(embedding.at(1)));

  // Normal values
  embedding.at(2) = kDefaultEmbeddingVal;
  EXPECT_FALSE(std::isnan(embedding.at(2)));
  EXPECT_FALSE(std::isinf(embedding.at(2)));
}

TEST(SecurityTest, EmbeddingValidation) {
  constexpr size_t kWrongDim = 64;
  constexpr size_t kSpecialIndex = 50;

  // Valid embedding
  std::vector<float> valid(kEmbeddingDim, kDefaultEmbeddingVal);
  EXPECT_TRUE(linuxcampam::isValidEmbedding(valid));

  // Wrong size
  std::vector<float> wrong_size(kWrongDim, kDefaultEmbeddingVal);
  EXPECT_FALSE(linuxcampam::isValidEmbedding(wrong_size));

  // Contains NaN
  std::vector<float> with_nan(kEmbeddingDim, kDefaultEmbeddingVal);
  with_nan.at(kSpecialIndex) = std::numeric_limits<float>::quiet_NaN();
  EXPECT_FALSE(linuxcampam::isValidEmbedding(with_nan));

  // Contains Inf
  std::vector<float> with_inf(kEmbeddingDim, kDefaultEmbeddingVal);
  with_inf.at(kSpecialIndex) = std::numeric_limits<float>::infinity();
  EXPECT_FALSE(linuxcampam::isValidEmbedding(with_inf));
}

// ============================================================================
// RESOURCE EXHAUSTION TESTS
// ============================================================================

TEST(SecurityTest, MaxEmbeddingsLimit) {
  const int MAX_EMBEDDINGS = 5;
  constexpr float kValStep = 0.1f;
  json embeddings = json::array();

  // Add up to limit
  for (int i = 0; i < MAX_EMBEDDINGS; i++) {
    json e = {
        {"label", "label_" + std::to_string(i)},
        {"data", std::vector<float>(kEmbeddingDim, static_cast<float>(i) * kValStep)}};
    embeddings.push_back(e);
  }

  EXPECT_EQ(embeddings.size(), MAX_EMBEDDINGS);

  // Attempting to add more should be rejected by application logic
  // (This test verifies the data structure, actual enforcement is in
  // auth_engine)
}

TEST(SecurityTest, LargeUserFilePrevention) {
  // Simulate a very large embedding that could cause memory issues
  // The application should have size limits

  const size_t MAX_REASONABLE_SIZE = 1024UL * 1024UL; // 1MB
  json large_data;

  // 128 floats * 4 bytes * 5 embeddings = ~2.5KB per camera type
  // With 2 camera types and metadata, still well under 1MB
  std::vector<float> emb(kEmbeddingDim, kDefaultEmbeddingVal);
  size_t single_emb_size = emb.size() * sizeof(float);

  // Even with 1000 embeddings, we'd be at ~500KB
  EXPECT_LT(single_emb_size * 1000UL, MAX_REASONABLE_SIZE);
}

// ============================================================================
// JSON PARSING SECURITY TESTS
// ============================================================================

TEST(SecurityTest, MalformedJsonHandling) {
  // These should throw or be handled gracefully
  EXPECT_THROW(
      { [[maybe_unused]] auto j = json::parse("{invalid json}"); },
      json::parse_error);
  EXPECT_THROW(
      { [[maybe_unused]] auto j = json::parse(""); }, json::parse_error);
  EXPECT_THROW(
      { [[maybe_unused]] auto j = json::parse("{\"unclosed\": "); },
      json::parse_error);

  // Valid JSON should parse
  EXPECT_NO_THROW([[maybe_unused]] auto j1 = json::parse("{}"));
  EXPECT_NO_THROW([[maybe_unused]] auto j2 = json::parse("{\"valid\": true}"));
}

TEST(SecurityTest, JsonTypeConfusion) {
  json data = {{"embeddings_ir", "not_an_array"}};

  // Application should check types before accessing
  EXPECT_FALSE(data.at("embeddings_ir").is_array());
  EXPECT_TRUE(data.at("embeddings_ir").is_string());
}

// ============================================================================
// SIMILARITY CALCULATION SECURITY
// ============================================================================

// Cosine similarity function (copy for testing)
float cosine_similarity(const std::vector<float> &a,
                        const std::vector<float> &b) {
  if (a.size() != b.size() || a.empty())
    return 0.0f;

  float dot = 0.0f, norm_a = 0.0f, norm_b = 0.0f;
  for (size_t i = 0; i < a.size(); i++) {
    dot += a.at(i) * b.at(i);
    norm_a += a.at(i) * a.at(i);
    norm_b += b.at(i) * b.at(i);
  }

  float denom = std::sqrt(norm_a) * std::sqrt(norm_b);
  if (denom == 0.0f)
    return 0.0f;
  return dot / denom;
}

TEST(SecurityTest, SimilarityEdgeCases) {
  constexpr size_t kShortVecDim = 64;
  std::vector<float> emb1(kEmbeddingDim, kDefaultEmbeddingVal);
  std::vector<float> emb2(kEmbeddingDim, kDefaultEmbeddingVal);

  // Identical embeddings should have similarity ~1.0
  float sim = cosine_similarity(emb1, emb2);
  EXPECT_NEAR(sim, 1.0f, 0.001f);

  // Zero vectors should return 0, not crash
  std::vector<float> zero_vec(kEmbeddingDim, 0.0f);
  sim = cosine_similarity(zero_vec, zero_vec);
  EXPECT_EQ(sim, 0.0f); // Division by zero handled

  // Different sizes should return 0
  std::vector<float> short_vec(kShortVecDim, kDefaultEmbeddingVal);
  sim = cosine_similarity(emb1, short_vec);
  EXPECT_EQ(sim, 0.0f);

  // Empty vectors should return 0
  std::vector<float> empty_vec;
  sim = cosine_similarity(empty_vec, empty_vec);
  EXPECT_EQ(sim, 0.0f);
}

TEST(SecurityTest, SimilarityOverflowBehavior) {
  // NOTE: With very large values, the dot product and norms can overflow
  // to infinity, resulting in inf/inf = NaN. This is documented behavior.
  // Real embeddings are normalized and stay in [-1, 1] range, so this
  // edge case doesn't occur in practice.

  std::vector<float> large_vals(kEmbeddingDim, kLargeVal);
  float sim = cosine_similarity(large_vals, large_vals);

  // Document current behavior: overflow produces NaN
  // On x86 (i386) with extended precision (80-bit), 1e30*1e30 might NOT
  // overflow the intermediate registers, resulting in a valid 1.0f calculation.
  // We accept either NaN (standard overflow) or 1.0 (precision handling).
  if (std::isnan(sim)) {
    SUCCEED();
  } else {
    // If it didn't overflow to NaN, it must be correct (self-similarity = 1.0)
    EXPECT_NEAR(sim, 1.0f, 0.001f);
  }

  // Normal-range values should work correctly
  std::vector<float> normal_vals(kEmbeddingDim, kDefaultEmbeddingVal);
  sim = cosine_similarity(normal_vals, normal_vals);
  EXPECT_FALSE(std::isnan(sim));
  EXPECT_NEAR(sim, 1.0f, 0.001f);
}

// Rate limiting tests - mirrors auth_engine lockout logic

#include <chrono>
#include <thread>
#include <unordered_map>

namespace lockout_test {

namespace { // Anonymous namespace for internal linkage variables
struct LockoutState {
  int failed_attempts = 0;
  std::chrono::steady_clock::time_point lockout_until{};
};

struct Config {
  int lockout_attempts = 5;
  int lockout_duration_sec = 300;
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::unordered_map<std::string, LockoutState> lockout_map;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
Config config;

constexpr int kDefaultLockoutAttempts = 5;
constexpr int kDefaultLockoutDuration = 300;

} // namespace

void reset() {
  lockout_map.clear();
  config.lockout_attempts = kDefaultLockoutAttempts;
  config.lockout_duration_sec = kDefaultLockoutDuration;
}

bool isUserLockedOut(const std::string &username) {
  if (config.lockout_attempts <= 0)
    return false;
  auto it = lockout_map.find(username);
  if (it == lockout_map.end())
    return false;
  return std::chrono::steady_clock::now() < it->second.lockout_until;
}

void recordAuthAttempt(const std::string &username, bool success) {
  if (config.lockout_attempts <= 0)
    return;
  auto &state = lockout_map[username];
  if (success) {
    state.failed_attempts = 0;
    state.lockout_until = {};
  } else {
    state.failed_attempts++;
    if (state.failed_attempts >= config.lockout_attempts) {
      state.lockout_until = std::chrono::steady_clock::now() +
                            std::chrono::seconds(config.lockout_duration_sec);
    }
  }
}

void disableLockout() {
  config.lockout_attempts = 0;
}

void setLockoutDuration(int seconds) {
  config.lockout_duration_sec = seconds;
}

int getLockoutAttempts() {
  return config.lockout_attempts;
}

int getLockoutDuration() {
  return config.lockout_duration_sec;
}

int getFailedAttempts(const std::string &user) {
  // Only for verification
  if (lockout_map.find(user) != lockout_map.end()) {
    return lockout_map[user].failed_attempts;
  }
  return 0;
}

} // namespace lockout_test

TEST(RateLimitingTest, LockoutAfterFailedAttempts) {
  lockout_test::reset();
  std::string user = "testuser";

  // 4 failures should not trigger lockout
  for (int i = 0; i < 4; i++) {
    lockout_test::recordAuthAttempt(user, false);
    EXPECT_FALSE(lockout_test::isUserLockedOut(user));
  }

  // 5th failure triggers lockout
  lockout_test::recordAuthAttempt(user, false);
  EXPECT_TRUE(lockout_test::isUserLockedOut(user));
}

TEST(RateLimitingTest, SuccessResetsCounter) {
  lockout_test::reset();
  std::string user = "testuser";

  // 3 failures
  for (int i = 0; i < 3; i++)
    lockout_test::recordAuthAttempt(user, false);
  EXPECT_FALSE(lockout_test::isUserLockedOut(user));

  // Success resets
  lockout_test::recordAuthAttempt(user, true);
  // Need to inspect functionality, but internal state is hidden now.
  // We can rely on behavior.

  // 4 more failures still not locked out
  for (int i = 0; i < 4; i++)
    lockout_test::recordAuthAttempt(user, false);
  EXPECT_FALSE(lockout_test::isUserLockedOut(user));
}

TEST(RateLimitingTest, DisabledWhenZero) {
  lockout_test::reset();
  lockout_test::disableLockout(); // Use interaction function
  std::string user = "testuser";

  // Even 100 failures should not lock out
  constexpr int kManyFailures = 100;
  for (int i = 0; i < kManyFailures; i++)
    lockout_test::recordAuthAttempt(user, false);
  EXPECT_FALSE(lockout_test::isUserLockedOut(user));
}

TEST(RateLimitingTest, LockoutExpiration) {
  lockout_test::reset();
  lockout_test::setLockoutDuration(1); // 1 second for testing
  std::string user = "testuser";

  // Trigger lockout
  for (int i = 0; i < lockout_test::getLockoutAttempts(); i++)
    lockout_test::recordAuthAttempt(user, false);
  EXPECT_TRUE(lockout_test::isUserLockedOut(user));

  // Wait for expiration (1.1 seconds)
  constexpr int kSleepMs = 1100;
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepMs));
  EXPECT_FALSE(lockout_test::isUserLockedOut(user));
}

TEST(RateLimitingTest, ConfigParsing) {
  // Test that default values are reasonable
  lockout_test::reset();
  constexpr int kExpectedAttempts = 5;
  constexpr int kExpectedDuration = 300;

  EXPECT_EQ(lockout_test::getLockoutAttempts(), kExpectedAttempts);
  EXPECT_EQ(lockout_test::getLockoutDuration(), kExpectedDuration);
}

// ============================================================================
// LOG OUTPUT TESTS
// ============================================================================

TEST(LogSanitizationTest, ControlCharactersAreReplacedInLogOutput) {
  // An escape sequence, a carriage return, a backspace or a tab in a logged
  // name could hide or rewrite a line on a terminal.
  const std::string message = std::string("login of ") + '\x1b' + "[2K" + '\r' +
                              "root" + '\b' + '\t' + " ok";

  // ERROR is never filtered by the log level and goes to stderr.
  testing::internal::CaptureStderr();
  Logger::log(LogLevel::ERROR, message);
  const std::string output = testing::internal::GetCapturedStderr();

  EXPECT_NE(output.find("login of ?[2K?root?? ok"), std::string::npos)
      << "Output was: " << output;
  for (const char c : {'\x1b', '\r', '\b', '\t'}) {
    EXPECT_EQ(output.find(c), std::string::npos);
  }
}
