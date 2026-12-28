#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>
#include "../src/common/device_validator.hpp"
#include "../src/service/logger.hpp"
#include "../src/service/utils.hpp"

namespace {
constexpr size_t kEmbeddingDim = 128;
constexpr float kDefaultEmbeddingVal = 0.5f;
} // namespace

// ============================================================================
// INPUT VALIDATION TESTS
// ============================================================================

// Use the production validator from device_validator.hpp
bool isValidCameraPath(const std::string &path) {
  return linuxcampam::isValidCameraPath(path);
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

// ============================================================================
// EMBEDDING SECURITY TESTS
// ============================================================================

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

  // Nothing at all, and a vector without a direction to compare
  EXPECT_FALSE(linuxcampam::isValidEmbedding(std::vector<float>{}));
  EXPECT_FALSE(linuxcampam::isValidEmbedding(
      std::vector<float>(kEmbeddingDim, 0.0F)));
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
