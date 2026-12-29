#include "../src/service/config.hpp"
#include "../src/service/utils.hpp"

#include <gtest/gtest.h>
#include <linux/videodev2.h>
#include <map>
#include <sstream>
#include <vector>

using namespace linuxcampam;

// Re-use mock backend logic
class MockConfigCameraBackend : public ICameraBackend {
public:
  std::vector<std::string> paths;
  std::map<std::string, bool> is_video;
  std::map<std::string, std::vector<uint32_t>> formats;

  std::vector<std::string> getDevicePaths() const override { return paths; }
  bool isVideoCaptureDevice(std::string_view path) const override {
    auto it = is_video.find(std::string(path));
    if (it != is_video.end())
      return it->second;
    return false;
  }
  std::vector<uint32_t> getPixelFormats(std::string_view path) const override {
    auto it = formats.find(std::string(path));
    if (it != formats.end())
      return {it->second.begin(), it->second.end()};
    return {};
  }
};

class ConfigDetectionTest : public ::testing::Test {
  // No file creating/tearing down needed anymore!
};

TEST_F(ConfigDetectionTest, DetectsIRAndRGB) {
  MockConfigCameraBackend mock;
  mock.paths = {"/dev/video0", "/dev/video1"};

  mock.is_video["/dev/video0"] = true;
  mock.formats["/dev/video0"] = {V4L2_PIX_FMT_GREY}; // IR

  mock.is_video["/dev/video1"] = true;
  mock.formats["/dev/video1"] = {V4L2_PIX_FMT_RGB24}; // RGB

  Configuration config;
  std::stringstream ss; // Empty config, triggers auto-detect
  EXPECT_TRUE(config.load(ss, &mock));

  ASSERT_EQ(config.camera_defs.size(), 2);

  EXPECT_EQ(config.camera_defs[0].id, "ir");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video0");

  EXPECT_EQ(config.camera_defs[1].id, "rgb");
  EXPECT_EQ(config.camera_defs[1].path, "/dev/video1");
}

TEST_F(ConfigDetectionTest, DetectsOnlyRGB) {
  MockConfigCameraBackend mock;
  mock.paths = {"/dev/video1"};
  mock.is_video["/dev/video1"] = true;
  mock.formats["/dev/video1"] = {V4L2_PIX_FMT_MJPEG}; // Color

  Configuration config;
  std::stringstream ss;
  EXPECT_TRUE(config.load(ss, &mock));

  ASSERT_EQ(config.camera_defs.size(), 1);
  EXPECT_EQ(config.camera_defs[0].id, "rgb");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video1");
}

TEST_F(ConfigDetectionTest, NoCamerasDetected) {
  MockConfigCameraBackend mock;
  // Empty backend

  Configuration config;
  std::stringstream ss;
  EXPECT_TRUE(config.load(ss, &mock));

  EXPECT_TRUE(config.camera_defs.empty());
}

TEST_F(ConfigDetectionTest, IgnoreAlreadyConfiguredCameras) {
  // If cameras are defined in INI, auto-detection should NOT run
  std::stringstream ss;
  ss << "[Cameras]\nnames=custom_cam\n\n[Camera.custom_cam]\npath=/dev/"
        "video99\n";

  MockConfigCameraBackend mock;
  mock.paths = {"/dev/video0"}; // Should be ignored
  mock.is_video["/dev/video0"] = true;
  mock.formats["/dev/video0"] = {V4L2_PIX_FMT_GREY};

  Configuration config;
  EXPECT_TRUE(config.load(ss, &mock));

  ASSERT_EQ(config.camera_defs.size(), 1);
  EXPECT_EQ(config.camera_defs[0].id, "custom_cam");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video99");
}

// --- Preferred cameras ---

namespace {
// Two colour cameras and two IR cameras, as with an external camera at a
// laptop. The numbers are the devices of the search, so no link is needed.
// A backend cannot be copied, so this is a class and not a function.
class TwoCamerasOfEachType : public MockConfigCameraBackend {
public:
  TwoCamerasOfEachType() {
    paths = {"/dev/video0", "/dev/video2", "/dev/video4", "/dev/video6"};
    is_video["/dev/video0"] = true;
    formats["/dev/video0"] = {V4L2_PIX_FMT_MJPEG};
    is_video["/dev/video2"] = true;
    formats["/dev/video2"] = {V4L2_PIX_FMT_GREY};
    is_video["/dev/video4"] = true;
    formats["/dev/video4"] = {V4L2_PIX_FMT_YUYV};
    is_video["/dev/video6"] = true;
    formats["/dev/video6"] = {V4L2_PIX_FMT_GREY};
  }
};
} // namespace

TEST_F(ConfigDetectionTest, PreferredCamerasAreTakenAmongSeveralOfAType) {
  const TwoCamerasOfEachType mock;

  // The control: without a preference the search takes the first of a type.
  Configuration plain;
  std::stringstream empty;
  ASSERT_TRUE(plain.load(empty, &mock));
  ASSERT_EQ(plain.camera_defs.size(), 2U);
  EXPECT_EQ(plain.camera_defs[0].path, "/dev/video2");
  EXPECT_EQ(plain.camera_defs[1].path, "/dev/video0");

  Configuration config;
  std::stringstream ss("[Hardware]\npreferred_camera_ir=/dev/video6\n"
                       "preferred_camera_rgb=/dev/video4\n");
  ASSERT_TRUE(config.load(ss, &mock));
  // The preference does not name the cameras. The search and its checks stay.
  EXPECT_TRUE(config.cameras_auto_detected);
  EXPECT_TRUE(config.unused_settings.empty());
  ASSERT_EQ(config.camera_defs.size(), 2U);
  EXPECT_EQ(config.camera_defs[0].type, "ir");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video6");
  EXPECT_TRUE(config.camera_defs[0].mandatory);
  EXPECT_EQ(config.camera_defs[1].type, "rgb");
  EXPECT_EQ(config.camera_defs[1].path, "/dev/video4");
  EXPECT_FALSE(config.camera_defs[1].mandatory);

  // A later search uses the preference again.
  config.detectCameras(&mock);
  ASSERT_EQ(config.camera_defs.size(), 2U);
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video6");
  EXPECT_EQ(config.camera_defs[1].path, "/dev/video4");
}

TEST_F(ConfigDetectionTest, PreferredCameraOfTheOtherTypeOrAbsentIsNotUsed) {
  const TwoCamerasOfEachType mock;

  // A colour camera as the preferred IR camera, and a colour camera that is
  // not there.
  Configuration config;
  std::stringstream ss("[Hardware]\npreferred_camera_ir=/dev/video4\n"
                       "preferred_camera_rgb=/dev/video8\n");
  ASSERT_TRUE(config.load(ss, &mock));
  ASSERT_EQ(config.camera_defs.size(), 2U);
  EXPECT_EQ(config.camera_defs[0].type, "ir");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video2");
  EXPECT_EQ(config.camera_defs[1].type, "rgb");
  EXPECT_EQ(config.camera_defs[1].path, "/dev/video0");

  // An IR camera as the preferred colour camera.
  Configuration swapped;
  std::stringstream other("[Hardware]\npreferred_camera_rgb=/dev/video6\n");
  ASSERT_TRUE(swapped.load(other, &mock));
  ASSERT_EQ(swapped.camera_defs.size(), 2U);
  EXPECT_EQ(swapped.camera_defs[1].type, "rgb");
  EXPECT_EQ(swapped.camera_defs[1].path, "/dev/video0");
}

TEST_F(ConfigDetectionTest, PreferenceDoesNotStandInForACameraThatIsAbsent) {
  // Only a colour camera is connected. The preferred IR camera is not put into
  // the list, so the list is that of a search without an IR camera.
  MockConfigCameraBackend mock;
  mock.paths = {"/dev/video0"};
  mock.is_video["/dev/video0"] = true;
  mock.formats["/dev/video0"] = {V4L2_PIX_FMT_MJPEG};

  Configuration config;
  std::stringstream ss("[Hardware]\npreferred_camera_ir=/dev/video2\n"
                       "preferred_camera_rgb=/dev/video0\n");
  ASSERT_TRUE(config.load(ss, &mock));
  EXPECT_TRUE(config.cameras_auto_detected);
  ASSERT_EQ(config.camera_defs.size(), 1U);
  EXPECT_EQ(config.camera_defs[0].type, "rgb");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video0");
}

TEST_F(ConfigDetectionTest, PreferredCameraMustBeACameraPath) {
  const TwoCamerasOfEachType mock;
  for (const char *key : {"preferred_camera_ir", "preferred_camera_rgb"}) {
    SCOPED_TRACE(key);
    Configuration config;
    std::stringstream ss(std::string("[Hardware]\n") + key + "=/etc/passwd\n");
    EXPECT_FALSE(config.load(ss, &mock));
  }
}

TEST_F(ConfigDetectionTest, PreferenceHasNoEffectWhenTheFileNamesCameras) {
  const TwoCamerasOfEachType mock;
  Configuration config;
  std::stringstream ss("[Hardware]\ncamera_path_rgb=/dev/video0\n"
                       "preferred_camera_ir=/dev/video6\n");
  ASSERT_TRUE(config.load(ss, &mock));
  EXPECT_FALSE(config.cameras_auto_detected);
  ASSERT_EQ(config.camera_defs.size(), 1U);
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video0");
  // The daemon says so in its warning for settings that are not used.
  EXPECT_EQ(config.unused_settings,
            std::vector<std::string>{"Hardware.preferred_camera_ir"});
}

// --- preferred_camera_strict ---

TEST_F(ConfigDetectionTest, StrictPreferenceLetsNoOtherCameraStandIn) {
  const TwoCamerasOfEachType mock;

  // The control: the preferred IR camera is not connected, and without the
  // option the other IR camera stands in.
  Configuration fallback;
  std::stringstream plain("[Hardware]\npreferred_camera_ir=/dev/video8\n");
  ASSERT_TRUE(fallback.load(plain, &mock));
  ASSERT_EQ(fallback.camera_defs.size(), 2U);
  EXPECT_EQ(fallback.camera_defs[0].type, "ir");
  EXPECT_EQ(fallback.camera_defs[0].path, "/dev/video2");

  // With the option the list is that of a search without an IR camera.
  Configuration config;
  std::stringstream ss("[Hardware]\npreferred_camera_ir=/dev/video8\n"
                       "preferred_camera_strict=true\n");
  ASSERT_TRUE(config.load(ss, &mock));
  EXPECT_TRUE(config.cameras_auto_detected);
  EXPECT_TRUE(config.unused_settings.empty());
  ASSERT_EQ(config.camera_defs.size(), 1U);
  EXPECT_EQ(config.camera_defs[0].type, "rgb");
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video0");

  // The same for a preferred camera of the other type: a colour camera does
  // not count as the preferred IR camera.
  Configuration wrong_type;
  std::stringstream other("[Hardware]\npreferred_camera_ir=/dev/video4\n"
                          "preferred_camera_strict=true\n");
  ASSERT_TRUE(wrong_type.load(other, &mock));
  ASSERT_EQ(wrong_type.camera_defs.size(), 1U);
  EXPECT_EQ(wrong_type.camera_defs[0].type, "rgb");

  // Both preferred cameras are absent: no camera at all. The first camera is
  // not taken as a generic one either.
  Configuration none;
  std::stringstream both("[Hardware]\npreferred_camera_ir=/dev/video8\n"
                         "preferred_camera_rgb=/dev/video9\n"
                         "preferred_camera_strict=true\n");
  ASSERT_TRUE(none.load(both, &mock));
  EXPECT_TRUE(none.cameras_auto_detected);
  EXPECT_TRUE(none.camera_defs.empty());
}

TEST_F(ConfigDetectionTest, StrictPreferenceChangesNothingElse) {
  const TwoCamerasOfEachType mock;

  // A preferred camera that is connected is taken, and a type without a
  // preference is searched as before.
  Configuration config;
  std::stringstream ss("[Hardware]\npreferred_camera_ir=/dev/video6\n"
                       "preferred_camera_strict=true\n");
  ASSERT_TRUE(config.load(ss, &mock));
  ASSERT_EQ(config.camera_defs.size(), 2U);
  EXPECT_EQ(config.camera_defs[0].path, "/dev/video6");
  EXPECT_EQ(config.camera_defs[1].path, "/dev/video0");

  // The option without a preferred camera has no effect.
  Configuration alone;
  std::stringstream only("[Hardware]\npreferred_camera_strict=true\n");
  ASSERT_TRUE(alone.load(only, &mock));
  ASSERT_EQ(alone.camera_defs.size(), 2U);
  EXPECT_EQ(alone.camera_defs[0].path, "/dev/video2");
  EXPECT_EQ(alone.camera_defs[1].path, "/dev/video0");

  // It is off by default, and it must be a boolean.
  EXPECT_FALSE(Configuration().preferred_camera_strict);
  Configuration invalid;
  std::stringstream bad("[Hardware]\npreferred_camera_strict=maybe\n");
  EXPECT_FALSE(invalid.load(bad, &mock));
}
