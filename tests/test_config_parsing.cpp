#include "../src/service/config.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace linuxcampam;

class MockEmptyBackend : public linuxcampam::ICameraBackend {
public:
  [[nodiscard]] std::vector<std::string> getDevicePaths() const override {
    return {};
  }
  [[nodiscard]] bool isVideoCaptureDevice(std::string_view) const override {
    return false;
  }
  [[nodiscard]] std::vector<uint32_t> getPixelFormats(std::string_view) const override {
    return {};
  }
};

class ConfigParsingTest : public ::testing::Test {
public: // NOLINT(misc-non-private-member-variables-in-classes)
  Configuration config;
  MockEmptyBackend mock_backend;
  
  void loadConfig(std::string_view ini_content) {
    std::stringstream ss(std::string{ini_content});
    EXPECT_TRUE(config.load(ss, &mock_backend));
  }
  bool loadStream(std::istream &ss) {
    return config.load(ss, &mock_backend);
  }
};

TEST_F(ConfigParsingTest, FallbackFromAuthToGeneral) {
  loadConfig(R"(
[General]
threshold=0.85
detection_threshold=0.95
timeout_ms=5000
auth_method=strict
max_embeddings=10
  )");
  
  EXPECT_FLOAT_EQ(config.threshold, 0.85f);
  EXPECT_FLOAT_EQ(config.detection_threshold, 0.95f);
  EXPECT_EQ(config.timeout_ms, 5000);
  EXPECT_EQ(config.policy, Configuration::AuthPolicy::STRICT_ALL);
  EXPECT_EQ(config.max_embeddings, 10);
}

TEST_F(ConfigParsingTest, AuthOverridesGeneral) {
  loadConfig(R"(
[General]
threshold=0.5
detection_threshold=0.5
timeout_ms=1000
auth_method=lenient
max_embeddings=2

[Auth]
threshold=0.99
detection_threshold=0.99
timeout_ms=8000
policy=strict
max_embeddings=20
  )");
  
  EXPECT_FLOAT_EQ(config.threshold, 0.99f);
  EXPECT_FLOAT_EQ(config.detection_threshold, 0.99f);
  EXPECT_EQ(config.timeout_ms, 8000);
  EXPECT_EQ(config.policy, Configuration::AuthPolicy::STRICT_ALL);
  EXPECT_EQ(config.max_embeddings, 20);
}

TEST_F(ConfigParsingTest, HandlesMalformedNumbers) {
  std::stringstream ss(std::string{R"(
[Auth]
threshold=bad_float
timeout_ms=not_an_int
max_embeddings=-invalid
  )"});
  
  // Should fail since parsing failed
  EXPECT_FALSE(config.load(ss, nullptr));
}

TEST_F(ConfigParsingTest, ProximitySensorSettings) {
  loadConfig(R"(
[Hardware]
proximity_sensor=enabled
proximity_sensor_id=TESTID
proximity_enforce=true

[Proximity]
wake_enabled=false
always_wake_on_presence_detected=false
wake_confidence_threshold=80
lock_enabled=true
lock_confidence_threshold=10
lock_timeout_seconds=5
lock_command=custom_lock
  )");
  
  EXPECT_EQ(config.proximity_sensor, Configuration::ProximitySensorMode::ENABLED);
  EXPECT_EQ(config.proximity_sensor_id, "TESTID");
  EXPECT_TRUE(config.proximity_enforce);
  
  EXPECT_FALSE(config.wake_enabled);
  EXPECT_FALSE(config.always_wake_on_presence_detected);
  EXPECT_EQ(config.wake_confidence_threshold, 80);
  
  EXPECT_TRUE(config.lock_enabled);
  EXPECT_EQ(config.lock_confidence_threshold, 10);
  EXPECT_EQ(config.lock_timeout_seconds, 5);
  EXPECT_EQ(config.lock_command, "custom_lock");
}

TEST_F(ConfigParsingTest, ProviderPriorityParsing) {
  loadConfig(R"(
[Hardware]
provider_priority=TensorRT, CUDA, CPU
  )");
  
  ASSERT_EQ(config.provider_priority.size(), 3);
  EXPECT_EQ(config.provider_priority.at(0), "TensorRT");
  EXPECT_EQ(config.provider_priority.at(1), "CUDA");
  EXPECT_EQ(config.provider_priority.at(2), "CPU");
}

TEST_F(ConfigParsingTest, EmptyProviderPriorityUsesDefault) {
  loadConfig(R"(
[Hardware]
provider_priority=
  )");
  
  ASSERT_EQ(config.provider_priority.size(), 2);
  EXPECT_EQ(config.provider_priority.at(0), "OpenCL");
  EXPECT_EQ(config.provider_priority.at(1), "CPU");
}

TEST_F(ConfigParsingTest, ExplicitCameraDefinitions) {
  loadConfig(R"(
[Cameras]
names=cam1, cam2

[Camera.cam1]
path=/dev/video1
type=rgb
mandatory=true
min_brightness=10

[Camera.cam2]
path=/dev/video2
type=ir
enroll_hdr=true
enroll_averaging=true
enroll_average_frames=5
  )");
  
  ASSERT_EQ(config.camera_defs.size(), 2);
  
  EXPECT_EQ(config.camera_defs.at(0).id, "cam1");
  EXPECT_EQ(config.camera_defs.at(0).path, "/dev/video1");
  EXPECT_EQ(config.camera_defs.at(0).type, "rgb");
  EXPECT_TRUE(config.camera_defs.at(0).mandatory);
  EXPECT_EQ(config.camera_defs.at(0).min_brightness, 10);
  
  EXPECT_EQ(config.camera_defs.at(1).id, "cam2");
  EXPECT_EQ(config.camera_defs.at(1).path, "/dev/video2");
  EXPECT_EQ(config.camera_defs.at(1).type, "ir");
  EXPECT_TRUE(config.camera_defs.at(1).mandatory);
  EXPECT_EQ(config.camera_defs.at(1).enroll_hdr, "on");
  EXPECT_EQ(config.camera_defs.at(1).enroll_averaging, std::optional<bool>(true));
  EXPECT_EQ(config.camera_defs.at(1).enroll_average_frames, 5);
}

TEST_F(ConfigParsingTest, CameraEnrollHdrNormalizesAndRejectsInvalid) {
  loadConfig(R"(
[Cameras]
names=cam1, cam2
[Camera.cam1]
path=/dev/video0
enroll_hdr=false
[Camera.cam2]
path=/dev/video1
enroll_hdr=auto
  )");
  ASSERT_EQ(config.camera_defs.size(), 2U);
  EXPECT_EQ(config.camera_defs.at(0).enroll_hdr, "off");
  EXPECT_EQ(config.camera_defs.at(1).enroll_hdr, "auto");

  std::istringstream invalid(R"(
[Cameras]
names=cam1
[Camera.cam1]
path=/dev/video0
enroll_hdr=bananas
  )");
  EXPECT_FALSE(loadStream(invalid));
}

TEST_F(ConfigParsingTest, ToStringOutputContainsKeyElements) {
  loadConfig(R"(
[General]
log_level=debug
[Auth]
policy=lenient
[Hardware]
proximity_sensor=disabled
  )");
  
  std::string out = config.toString();
  EXPECT_NE(out.find("Log Level: debug"), std::string::npos);
  EXPECT_NE(out.find("Lenient (Any Camera Match)"), std::string::npos);
  EXPECT_NE(out.find("Proximity Sensor: disabled"), std::string::npos);
}

TEST_F(ConfigParsingTest, MinUidParsing) {
  loadConfig(R"(
[Security]
min_uid=2000
  )");
  EXPECT_EQ(config.min_uid, 2000);
}

TEST_F(ConfigParsingTest, NegativeMinUidIsRejected) {
  std::istringstream input("[Security]\nmin_uid=-5\n");
  EXPECT_FALSE(loadStream(input));
}

TEST_F(ConfigParsingTest, EmitterPathMustHaveExecutablePathSyntax) {
  // The same rule that the camera applies before it starts the emitter. A
  // path that fails it must stop the load, not every later capture.
  for (const std::string value :
       {"/opt/my tools/emitter", "/opt/c++/emitter", "/opt/$dir/emitter",
        "\"/opt/emitter;id\""}) {
    SCOPED_TRACE(value);
    std::istringstream input("[Paths]\nir_emitter_path=" + value + "\n");
    EXPECT_FALSE(loadStream(input));
  }

  // The file does not have to exist: the tool may be installed later.
  loadConfig("[Paths]\nir_emitter_path=/opt/linuxcampam-test/no-such-emitter\n");
  EXPECT_EQ(config.ir_emitter_path.string(),
            "/opt/linuxcampam-test/no-such-emitter");
}

TEST_F(ConfigParsingTest, LockCommandMustBeAWellFormedCommandLine) {
  // Before, such a command was found only when the screen had to be locked.
  // The third one loses its end to the INI comment sign: nothing protects it.
  for (const std::string value :
       {"swaylock -c '000000", "loginctl lock-sessions \\",
        "swaylock -c \\#000000"}) {
    SCOPED_TRACE(value);
    std::istringstream input("[Proximity]\nlock_command=" + value + "\n");
    EXPECT_FALSE(loadStream(input));
  }

  loadConfig("[Proximity]\nlock_command=swaylock -f -c '00 00 00'\n");
  EXPECT_EQ(config.lock_command, "swaylock -f -c '00 00 00'");
  loadConfig("[Proximity]\nlock_command=swaylock -c \"#000000\"\n");
  EXPECT_EQ(config.lock_command, "swaylock -c \"#000000\"");
}

TEST_F(ConfigParsingTest, QuotesInLockCommandReachTheCommand) {
  struct Case {
    std::string value;
    std::vector<std::string> args;
  };
  const std::vector<Case> cases = {
      {"sh -c 'a; b' ; comment", {"sh", "-c", "a; b"}},
      {"swaylock -c '#000000'", {"swaylock", "-c", "#000000"}},
      {"swaylock --color='#000000'", {"swaylock", "--color=#000000"}},
      {"\"/path/my locker\" --arg \"x\"", {"/path/my locker", "--arg", "x"}},
      {"'/path/my locker'", {"/path/my locker"}},
      // Quotes around the whole value are not part of the command.
      {"\"loginctl lock-sessions\"", {"loginctl", "lock-sessions"}},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.value);
    loadConfig("[Proximity]\nlock_command=" + test.value + "\n");
    const auto args = linuxcampam::splitCommandLine(config.lock_command);
    ASSERT_TRUE(args.has_value());
    EXPECT_EQ(*args, test.args);
  }
}

TEST_F(ConfigParsingTest, PerformanceSettings) {
  loadConfig(R"(
[Performance]
gpu_flush=off
gpu_throttle_ms=50
model_keep_alive_sec=120
  )");
  EXPECT_FALSE(config.gpu_flush);
  EXPECT_EQ(config.gpu_throttle_ms, 50);
  EXPECT_EQ(config.model_keep_alive_sec, 120);
}

TEST_F(ConfigParsingTest, RejectsMalformedSyntaxWithoutChangingActiveConfiguration) {
  loadConfig("[Hardware]\nproximity_enforce=true\n[Auth]\nthreshold=0.8\n");
  for (const std::string malformed : {"[Hardware\nproximity_enforce=false", "[ ]", "[Hardware]junk",
                                      "proximity_enforce true", "=false", "name=\"unclosed"}) {
    SCOPED_TRACE(malformed);
    std::istringstream input(malformed);
    EXPECT_FALSE(loadStream(input));
    EXPECT_TRUE(config.proximity_enforce);
    EXPECT_FLOAT_EQ(config.threshold, 0.8f);
  }
}

TEST_F(ConfigParsingTest, ReadFailurePreservesConfiguration) {
  constexpr float kCustomThreshold = 0.8F;
  config.threshold = kCustomThreshold;
  std::istringstream input;
  input.setstate(std::ios::badbit);
  EXPECT_FALSE(loadStream(input));
  EXPECT_FLOAT_EQ(config.threshold, kCustomThreshold);
}

TEST_F(ConfigParsingTest, LateValueErrorPreservesEntireConfiguration) {
  loadConfig("[Auth]\nthreshold=0.8\n[Hardware]\nproximity_enforce=true\n");
  std::istringstream input("[Auth]\nthreshold=0.2\n[Cameras]\nnames=x\n[Camera.x]\nmandatory=typo\n");
  EXPECT_FALSE(loadStream(input));
  EXPECT_FLOAT_EQ(config.threshold, 0.8f);
  EXPECT_TRUE(config.proximity_enforce);
}

TEST_F(ConfigParsingTest, ListsTrimBothSidesAndIgnoreEmptyItems) {
  loadConfig("[Hardware]\nprovider_priority= OpenCL , , CPU \n[Cameras]\nnames= a , , b \n"
             "[Camera.a]\npath=/dev/video0\n[Camera.b]\npath=/dev/video1\n");
  EXPECT_EQ(config.provider_priority, (std::vector<std::string>{"OpenCL", "CPU"}));
  ASSERT_EQ(config.camera_defs.size(), 2);
  EXPECT_EQ(config.camera_defs.at(0).id, "a");
  EXPECT_EQ(config.camera_defs.at(1).id, "b");
}

TEST_F(ConfigParsingTest, CameraNameNeedsItsSection) {
  // Before, "rgb" silently became /dev/video0, generic and not mandatory.
  for (const std::string sections :
       {"", "[Camera.rgb]\n", "[Camera.rgb2]\npath=/dev/video0\n",
        "[Camera.rg]\npath=/dev/video0\n"}) {
    SCOPED_TRACE(sections);
    std::istringstream input("[Cameras]\nnames=ir, rgb\n"
                             "[Camera.ir]\npath=/dev/video2\ntype=ir\n" +
                             sections);
    EXPECT_FALSE(loadStream(input));
  }

  loadConfig("[Cameras]\nnames=ir, rgb\n[Camera.ir]\npath=/dev/video2\n"
             "type=ir\n[Camera.rgb]\npath=/dev/video0\ntype=rgb\n");
  EXPECT_EQ(config.camera_defs.size(), 2U);
}

TEST_F(ConfigParsingTest, GpuFlushBooleanSpellings) {
  for (const std::string value : {"true", "on", "yes", "1", "false", "off", "no", "0"}) {
    loadConfig("[Performance]\ngpu_flush=" + value + "\n");
    EXPECT_EQ(config.gpu_flush, value == "true" || value == "on" || value == "yes" || value == "1");
  }
}

TEST_F(ConfigParsingTest, AuthenticationDeadlineMustBeBounded) {
  for (const std::string value : {"0", "-1", "60001", "2147483647"}) {
    std::istringstream input("[Auth]\ntimeout_ms=" + value);
    EXPECT_FALSE(loadStream(input));
  }
}

TEST_F(ConfigParsingTest, ThresholdsBelowTheMinimumAreRejected) {
  for (const std::string text : {"[Auth]\nthreshold=0.19", "[Auth]\nthreshold=0",
                                 "[General]\nthreshold=0.19",
                                 "[Auth]\ndetection_threshold=0.09",
                                 "[Auth]\ndetection_threshold=0",
                                 "[General]\ndetection_threshold=0.09"}) {
    SCOPED_TRACE(text);
    std::istringstream input(text);
    EXPECT_FALSE(loadStream(input));
  }
  // The minimum itself is still accepted.
  loadConfig("[Auth]\nthreshold=0.2\ndetection_threshold=0.1\n");
  EXPECT_FLOAT_EQ(config.threshold, linuxcampam::MIN_AUTH_THRESHOLD);
  EXPECT_FLOAT_EQ(config.detection_threshold,
                  linuxcampam::MIN_DETECTION_THRESHOLD);
}

TEST_F(ConfigParsingTest, ThresholdsAboveOneAndNonNumbersAreRejected) {
  for (const std::string value : {"1.01", "5", "-0.5", "nan", "inf"}) {
    SCOPED_TRACE(value);
    std::istringstream match("[Auth]\nthreshold=" + value);
    EXPECT_FALSE(loadStream(match));
    std::istringstream detection("[Auth]\ndetection_threshold=" + value);
    EXPECT_FALSE(loadStream(detection));
  }
  // The maximum itself is still accepted.
  loadConfig("[Auth]\nthreshold=1\ndetection_threshold=1\n");
  EXPECT_FLOAT_EQ(config.threshold, 1.0F);
  EXPECT_FLOAT_EQ(config.detection_threshold, 1.0F);
}

TEST_F(ConfigParsingTest, EveryPolicyNameHasItsMeaningAndOthersAreRejected) {
  using Policy = Configuration::AuthPolicy;
  const std::vector<std::pair<std::string, Policy>> names = {
      {"strict", Policy::STRICT_ALL},   {"strict_all", Policy::STRICT_ALL},
      {"2fa", Policy::STRICT_ALL},      {"lenient", Policy::LENIENT_ANY},
      {"lenient_any", Policy::LENIENT_ANY}, {"1fa", Policy::LENIENT_ANY},
      {"adaptive", Policy::ADAPTIVE}};
  for (const auto &[name, policy] : names) {
    SCOPED_TRACE(name);
    loadConfig("[Auth]\npolicy=" + name + "\n");
    EXPECT_EQ(config.policy, policy);
  }
  loadConfig("");
  EXPECT_EQ(config.policy, Policy::ADAPTIVE);

  // An unknown name must stop the load. It must not become some other policy.
  for (const std::string text :
       {"[Auth]\npolicy=no_such_policy", "[Auth]\npolicy=Strict",
        "[General]\nauth_method=no_such_policy",
        "[General]\npolicy=no_such_policy"}) {
    SCOPED_TRACE(text);
    std::istringstream input(text);
    EXPECT_FALSE(loadStream(input));
  }
}

TEST_F(ConfigParsingTest, NegativeMaxEmbeddingsIsRejected) {
  for (const std::string text : {"[Auth]\nmax_embeddings=-1",
                                 "[General]\nmax_embeddings=-1"}) {
    SCOPED_TRACE(text);
    std::istringstream input(text);
    EXPECT_FALSE(loadStream(input));
  }
  // 0 is accepted and means "no limit"; without the key there is a limit.
  loadConfig("[Auth]\nmax_embeddings=0\n");
  EXPECT_EQ(config.max_embeddings, 0);
  loadConfig("");
  EXPECT_EQ(config.max_embeddings, Configuration::DEFAULT_MAX_EMBEDDINGS);
}

TEST_F(ConfigParsingTest, PathsMustBeAbsoluteAndWithoutTraversal) {
  for (const std::string text :
       {"[Paths]\nusers_dir=users", "[Paths]\nusers_dir=",
        "[Paths]\nusers_dir=/etc/linuxcampam/../users",
        "[Paths]\nmodels_dir=./models",
        "[Paths]\nmodels_dir=/usr/share/../models",
        "[General]\nlog_file=linuxcampam.log",
        "[General]\nlog_file=/var/log/../../etc/passwd"}) {
    SCOPED_TRACE(text);
    std::istringstream input(text);
    EXPECT_FALSE(loadStream(input));
  }
  loadConfig("[Paths]\nusers_dir=/srv/faces\nmodels_dir=/srv/models\n");
  EXPECT_EQ(config.users_dir.string(), "/srv/faces");
  EXPECT_EQ(config.models_dir.string(), "/srv/models");
}

TEST_F(ConfigParsingTest, AverageFramesMustBeBounded) {
  for (const std::string value : {"0", "-1", "16", "1000"}) {
    std::istringstream input_enroll("[Capture]\nenroll_average_frames=" + value);
    EXPECT_FALSE(loadStream(input_enroll));

    std::istringstream input_verify("[Capture]\nverify_average_frames=" + value);
    EXPECT_FALSE(loadStream(input_verify));
  }

  std::istringstream valid("[Capture]\nenroll_average_frames=5\nverify_average_frames=3\n");
  EXPECT_TRUE(loadStream(valid));
  EXPECT_EQ(config.enroll_average_frames, 5);
  EXPECT_EQ(config.verify_average_frames, 3);

  // Both ends of the range are accepted; 0 and 16 above are the first values
  // outside it.
  std::istringstream lowest("[Capture]\nenroll_average_frames=1\nverify_average_frames=1\n");
  EXPECT_TRUE(loadStream(lowest));
  EXPECT_EQ(config.enroll_average_frames, linuxcampam::MIN_AVERAGE_FRAMES);
  EXPECT_EQ(config.verify_average_frames, linuxcampam::MIN_AVERAGE_FRAMES);
  std::istringstream highest("[Capture]\nenroll_average_frames=15\nverify_average_frames=15\n");
  EXPECT_TRUE(loadStream(highest));
  EXPECT_EQ(config.enroll_average_frames, linuxcampam::MAX_AVERAGE_FRAMES);
  EXPECT_EQ(config.verify_average_frames, linuxcampam::MAX_AVERAGE_FRAMES);
}

TEST_F(ConfigParsingTest, EnrollHdrStrictParsing) {
  loadConfig("[Capture]\nenroll_hdr=on\n");
  EXPECT_EQ(config.enroll_hdr, "on");

  loadConfig("[Capture]\nenroll_hdr=auto\n");
  EXPECT_EQ(config.enroll_hdr, "auto");

  loadConfig("[Capture]\nenroll_hdr=off\n");
  EXPECT_EQ(config.enroll_hdr, "off");

  loadConfig("[Capture]\nenroll_hdr=true\n");
  EXPECT_EQ(config.enroll_hdr, "on");

  loadConfig("[Capture]\nenroll_hdr=false\n");
  EXPECT_EQ(config.enroll_hdr, "off");

  std::istringstream invalid("[Capture]\nenroll_hdr=bananas\n");
  EXPECT_FALSE(loadStream(invalid));
}

TEST_F(ConfigParsingTest, CameraEnrollAveragingBooleanStrictParsing) {
  std::istringstream invalid(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
enroll_averaging=bananas
)");
  EXPECT_FALSE(loadStream(invalid));

  std::istringstream valid_on(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
enroll_averaging=on
)");
  EXPECT_TRUE(loadStream(valid_on));
  EXPECT_EQ(config.camera_defs.at(0).enroll_averaging, std::optional<bool>(true));

  std::istringstream valid_off(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
enroll_averaging=off
)");
  EXPECT_TRUE(loadStream(valid_off));
  EXPECT_EQ(config.camera_defs.at(0).enroll_averaging, std::optional<bool>(false));

  std::istringstream unset(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
)");
  EXPECT_TRUE(loadStream(unset));
  EXPECT_EQ(config.camera_defs.at(0).enroll_averaging, std::nullopt);
}

TEST_F(ConfigParsingTest, CameraEnrollAverageFramesBounded) {
  for (const std::string value : {"0", "-1", "16", "1000"}) {
    std::istringstream invalid(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
enroll_average_frames=)" + value + "\n");
    EXPECT_FALSE(loadStream(invalid));
  }

  std::istringstream valid(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
enroll_average_frames=5
)");
  EXPECT_TRUE(loadStream(valid));
  EXPECT_EQ(config.camera_defs.at(0).enroll_average_frames, std::optional<int>(5));

  std::istringstream unset(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
)");
  EXPECT_TRUE(loadStream(unset));
  EXPECT_EQ(config.camera_defs.at(0).enroll_average_frames, std::nullopt);
}

TEST_F(ConfigParsingTest, AmbientSubtractionDefaultsToDisabledInToString) {
  std::istringstream stream(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
type=ir
)");
  EXPECT_TRUE(loadStream(stream));
  EXPECT_NE(config.toString().find("Ambient Subtraction: Disabled (deferred)"),
            std::string::npos);
}

TEST_F(ConfigParsingTest, CameraAmbientSubtractionStrictParsing) {
  std::istringstream invalid(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
ambient_subtraction=invalid_val
)");
  EXPECT_FALSE(loadStream(invalid));

  std::istringstream valid_off(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
ambient_subtraction=off
)");
  EXPECT_TRUE(loadStream(valid_off));

  // Requests to enable ambient subtraction are explicitly rejected since feature is deferred
  std::istringstream rejected_on(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
ambient_subtraction=true
)");
  EXPECT_FALSE(loadStream(rejected_on));
}

TEST_F(ConfigParsingTest, AmbientSubtractionAliasesAndValidation) {
  // Canonical only
  std::istringstream canonical(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Capture]
ir_ambient_subtraction=false
)");
  EXPECT_TRUE(loadStream(canonical));

  // Alias only
  std::istringstream alias(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Hardware]
ir_ambient_subtraction=false
)");
  EXPECT_TRUE(loadStream(alias));

  // Equal duplicate
  std::istringstream duplicate(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Capture]
ir_ambient_subtraction=false
[Hardware]
ir_ambient_subtraction=false
)");
  EXPECT_TRUE(loadStream(duplicate));

  // Malformed shadowed alias must NOT be ignored
  std::istringstream malformed_shadowed(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Capture]
ir_ambient_subtraction=false
[Hardware]
ir_ambient_subtraction=bananas
)");
  EXPECT_FALSE(loadStream(malformed_shadowed));

  // Explicit enable request must be rejected
  std::istringstream enable_req(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Capture]
ir_ambient_subtraction=true
)");
  EXPECT_FALSE(loadStream(enable_req));

  // Alias enable request must also be rejected
  std::istringstream alias_enable_req(R"(
[Cameras]
names=ir
[Camera.ir]
path=/dev/video0
[Hardware]
ir_ambient_subtraction=true
)");
  EXPECT_FALSE(loadStream(alias_enable_req));
}

TEST_F(ConfigParsingTest, AdaptiveRejectsExplicitlyOptionalIr) {
  std::istringstream input("[Auth]\npolicy=adaptive\n[Cameras]\nnames=ir\n"
                           "[Camera.ir]\npath=/dev/video0\ntype=ir\nmandatory=false\n");
  EXPECT_FALSE(loadStream(input));
}

TEST_F(ConfigParsingTest, SectionAndKeyNamesIgnoreTheCase) {
  // Before, both lines were ignored and the weaker defaults stayed in force.
  loadConfig("[auth]\nPolicy=strict\nTHRESHOLD=0.8\n");
  EXPECT_EQ(config.policy, Configuration::AuthPolicy::STRICT_ALL);
  EXPECT_FLOAT_EQ(config.threshold, 0.8f);
  EXPECT_TRUE(config.unused_settings.empty());

  loadConfig("[CAMERAS]\nNames=Front\n[camera.front]\nPath=/dev/video3\n");
  ASSERT_EQ(config.camera_defs.size(), 1U);
  EXPECT_EQ(config.camera_defs.front().id, "Front");
  EXPECT_EQ(config.camera_defs.front().path, "/dev/video3");

  // Two spellings of one name are the same setting twice.
  std::istringstream twice("[Auth]\nthreshold=0.8\n[AUTH]\nThreshold=0.5\n");
  EXPECT_FALSE(loadStream(twice));
}

TEST_F(ConfigParsingTest, SettingsThatNothingReadsAreListed) {
  loadConfig("[Auth]\npolcy=strict\n"
             "[Security]\nrequire_confirmation=true\nmin_uid=1000\n"
             "[Proximity]\nrequire_confirmation=true\n"
             "[Cameras]\nnames=cam\n"
             "[Camera.cam]\npath=/dev/video0\nmandatry=true\n"
             "[Camera.old]\npath=/dev/video1\n");
  // The PAM module reads require_confirmation, but only in its own sections.
  EXPECT_EQ(config.unused_settings,
            (std::vector<std::string>{"Auth.polcy", "Camera.cam.mandatry",
                                      "Camera.old.path",
                                      "Proximity.require_confirmation"}));

  // The next load starts with an empty list.
  loadConfig("[Auth]\npolicy=strict\n");
  EXPECT_TRUE(config.unused_settings.empty());
}

#ifdef LINUXCAMPAM_TEST_MODELS_DIR
TEST_F(ConfigParsingTest, EverySettingOfTheShippedFileIsUsed) {
  const std::filesystem::path shipped =
      std::filesystem::path(LINUXCAMPAM_TEST_MODELS_DIR).parent_path() /
      "config" / "config.ini";
  std::ifstream input(shipped);
  ASSERT_TRUE(input.is_open()) << shipped;
  EXPECT_TRUE(loadStream(input));
  EXPECT_EQ(config.unused_settings, std::vector<std::string>{});
}
#endif

TEST_F(ConfigParsingTest, LenientAllowsExplicitlyOptionalIr) {
  std::istringstream input("[Auth]\npolicy=lenient\n[Cameras]\nnames=ir\n"
                           "[Camera.ir]\npath=/dev/video0\ntype=ir\nmandatory=false\n");
  ASSERT_TRUE(loadStream(input));
  ASSERT_EQ(config.camera_defs.size(), 1U);
  EXPECT_FALSE(config.camera_defs.front().mandatory);
}
