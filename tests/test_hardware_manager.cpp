#include "../src/HardwareManager.hpp"
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {
std::string readWakeupFile(const fs::path &wakeup_path) {
  std::ifstream in(wakeup_path);
  std::string val;
  in >> val;
  return val;
}
} // namespace

class HardwareManagerTest : public ::testing::Test {
private:
  fs::path temp_dir_;
  fs::path sys_i2c_;
  fs::path sys_hid_;
  fs::path dev_dir_;
  fs::path state_dir_;

protected:
  fs::path get_temp_dir() const { return temp_dir_; }
  fs::path get_sys_i2c() const { return sys_i2c_; }
  fs::path get_sys_hid() const { return sys_hid_; }
  fs::path get_dev_dir() const { return dev_dir_; }
  // Stands for /run/linuxcampam.
  fs::path get_state_dir() const { return state_dir_; }
  fs::path stateFile(const std::string &addr) const {
    return state_dir_ / ("sensor_wakeup_" + addr);
  }

  fs::path setupMockI2cDevice(const std::string &addr,
                              const std::string &initial_wakeup) const {
    fs::path device_dir = sys_i2c_ / addr;
    fs::create_directories(device_dir / "power");
    std::ofstream(device_dir / "power" / "wakeup") << initial_wakeup;
    fs::create_directories(device_dir / "0018:ABCD:1234.0001");
    return device_dir / "power" / "wakeup";
  }

  void SetUp() override {
    std::error_code ec;
    temp_dir_ = fs::temp_directory_path() /
                ("linuxcampam_hw_test_" + std::to_string(getpid()));
    fs::remove_all(temp_dir_, ec);
    fs::create_directories(temp_dir_ / "sys/bus/i2c/devices");
    fs::create_directories(temp_dir_ / "sys/bus/hid/devices");
    fs::create_directories(temp_dir_ / "dev");
    fs::create_directories(temp_dir_ / "run");

    sys_i2c_ = temp_dir_ / "sys/bus/i2c/devices";
    sys_hid_ = temp_dir_ / "sys/bus/hid/devices";
    dev_dir_ = temp_dir_ / "dev";
    state_dir_ = temp_dir_ / "run";
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(temp_dir_, ec);
  }
};

TEST_F(HardwareManagerTest, ConstructorAndDestructor) {
  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir(),
                     get_state_dir());
}

TEST_F(HardwareManagerTest, SeizeSensorFailsIfPathMissing) {
  HardwareManager hm("missing_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir(),
                     get_state_dir());
  EXPECT_FALSE(hm.seize_sensor());
}

TEST_F(HardwareManagerTest, SeizeAndReleaseRestoresOriginalEnabledAndDisabled) {
  for (const std::string initial : {"enabled", "disabled"}) {
    SCOPED_TRACE(initial);
    const fs::path wakeup = setupMockI2cDevice("addr_" + initial, initial);
    {
      HardwareManager hm("addr_" + initial, get_sys_i2c(), get_sys_hid(),
                         get_dev_dir(), get_state_dir());
      EXPECT_TRUE(hm.seize_sensor());
      EXPECT_EQ(readWakeupFile(wakeup), "disabled");
      // Idempotent second seize succeeds without altering state
      EXPECT_TRUE(hm.seize_sensor());
      EXPECT_EQ(readWakeupFile(wakeup), "disabled");
    }
    EXPECT_EQ(readWakeupFile(wakeup), initial);
  }
}

TEST_F(HardwareManagerTest, SeizeFailureDoesNotCacheSuccessOrHidId) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "chmod 0444 does not block writes for root";
  }
  const fs::path wakeup = setupMockI2cDevice("ro_addr", "enabled");
  ASSERT_EQ(chmod(wakeup.c_str(), 0444), 0);
  struct RestorePerms {
    fs::path p;
    ~RestorePerms() { chmod(p.c_str(), 0644); }
    RestorePerms(const RestorePerms &) = delete;
    RestorePerms &operator=(const RestorePerms &) = delete;
    RestorePerms(RestorePerms &&) = delete;
    RestorePerms &operator=(RestorePerms &&) = delete;
  } restore{wakeup};

  fs::create_directories(get_sys_hid() / "0018:ABCD:1234.0001" / "hidraw" /
                         "hidraw0");

  HardwareManager hm("ro_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir(),
                     get_state_dir());
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");

  // Second attempt must still fail rather than returning cached success
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
}

TEST_F(HardwareManagerTest, ReleaseFailureResetsLocalState) {
  const fs::path wakeup = setupMockI2cDevice("restore_addr", "enabled");

  HardwareManager hm("restore_addr", get_sys_i2c(), get_sys_hid(),
                     get_dev_dir(), get_state_dir());
  ASSERT_TRUE(hm.seize_sensor());
  EXPECT_EQ(readWakeupFile(wakeup), "disabled");

  // Replace wakeup with a directory so restore write fails. Local state must
  // still be reset so a later seize does not report stale success.
  fs::remove(wakeup);
  fs::create_directory(wakeup);
  hm.release_sensor();
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
  // The original is still known for a later start.
  EXPECT_EQ(readWakeupFile(stateFile("restore_addr")), "enabled");
}

TEST_F(HardwareManagerTest, OriginalIsKeptInAStateFileWhileSeized) {
  const fs::path wakeup = setupMockI2cDevice("kept_addr", "enabled");
  {
    HardwareManager hm("kept_addr", get_sys_i2c(), get_sys_hid(),
                       get_dev_dir(), get_state_dir());
    ASSERT_TRUE(hm.seize_sensor());
    EXPECT_EQ(readWakeupFile(stateFile("kept_addr")), "enabled");
  }
  // A clean release restores the value and needs the file no longer.
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");
  EXPECT_FALSE(fs::exists(stateFile("kept_addr")));
}

TEST_F(HardwareManagerTest, SeizeAfterAnUncleanExitRestoresTheFirstOriginal) {
  // What a daemon leaves that ended without a release: its own "disabled"
  // in sysfs, and the original it had found in the state file.
  const fs::path wakeup = setupMockI2cDevice("crash_addr", "disabled");
  std::ofstream(stateFile("crash_addr")) << "enabled";
  {
    HardwareManager hm("crash_addr", get_sys_i2c(), get_sys_hid(),
                       get_dev_dir(), get_state_dir());
    ASSERT_TRUE(hm.seize_sensor());
    EXPECT_EQ(readWakeupFile(wakeup), "disabled");
  }
  // Not the "disabled" that the dead daemon wrote.
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");
  EXPECT_FALSE(fs::exists(stateFile("crash_addr")));
}

TEST_F(HardwareManagerTest, AStateFileOlderThanTheSettingInSysfsIsNotUsed) {
  // The daemon only writes "disabled". So "enabled" in sysfs was set after
  // the run that left the file, and it is the value to restore.
  const fs::path wakeup = setupMockI2cDevice("stale_addr", "enabled");
  std::ofstream(stateFile("stale_addr")) << "disabled";
  {
    HardwareManager hm("stale_addr", get_sys_i2c(), get_sys_hid(),
                       get_dev_dir(), get_state_dir());
    ASSERT_TRUE(hm.seize_sensor());
    EXPECT_EQ(readWakeupFile(wakeup), "disabled");
    // The file now holds what sysfs showed, for the next unclean exit.
    EXPECT_EQ(readWakeupFile(stateFile("stale_addr")), "enabled");
  }
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");
  EXPECT_FALSE(fs::exists(stateFile("stale_addr")));
}

TEST_F(HardwareManagerTest, AStateFileWithAnotherContentIsNotUsed) {
  const fs::path wakeup = setupMockI2cDevice("junk_addr", "disabled");
  std::ofstream(stateFile("junk_addr")) << "always";
  {
    HardwareManager hm("junk_addr", get_sys_i2c(), get_sys_hid(),
                       get_dev_dir(), get_state_dir());
    ASSERT_TRUE(hm.seize_sensor());
  }
  EXPECT_EQ(readWakeupFile(wakeup), "disabled");
}

TEST_F(HardwareManagerTest, GetHidrawNodeReturnsNoneIfMissing) {
  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir(),
                     get_state_dir());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
}

TEST_F(HardwareManagerTest, GetHidrawNodeSucceeds) {
  setupMockI2cDevice("test_addr", "enabled");

  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir(),
                     get_state_dir());
  EXPECT_TRUE(hm.seize_sensor());

  fs::path hid_device_dir = get_sys_hid() / "0018:ABCD:1234.0001";
  fs::create_directories(hid_device_dir / "hidraw" / "hidraw0");

  auto node = hm.get_hidraw_node();
  ASSERT_TRUE(node.has_value());
  EXPECT_EQ(node.value(), (get_dev_dir() / "hidraw0").string());
}
