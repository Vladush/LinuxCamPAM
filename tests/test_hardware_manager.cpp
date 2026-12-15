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

protected:
  fs::path get_temp_dir() const { return temp_dir_; }
  fs::path get_sys_i2c() const { return sys_i2c_; }
  fs::path get_sys_hid() const { return sys_hid_; }
  fs::path get_dev_dir() const { return dev_dir_; }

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

    sys_i2c_ = temp_dir_ / "sys/bus/i2c/devices";
    sys_hid_ = temp_dir_ / "sys/bus/hid/devices";
    dev_dir_ = temp_dir_ / "dev";
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(temp_dir_, ec);
  }
};

TEST_F(HardwareManagerTest, ConstructorAndDestructor) {
  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir());
}

TEST_F(HardwareManagerTest, SeizeSensorFailsIfPathMissing) {
  HardwareManager hm("missing_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir());
  EXPECT_FALSE(hm.seize_sensor());
}

TEST_F(HardwareManagerTest, SeizeAndReleaseRestoresOriginalEnabledAndDisabled) {
  for (const std::string initial : {"enabled", "disabled"}) {
    SCOPED_TRACE(initial);
    const fs::path wakeup = setupMockI2cDevice("addr_" + initial, initial);
    {
      HardwareManager hm("addr_" + initial, get_sys_i2c(), get_sys_hid(),
                         get_dev_dir());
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

  HardwareManager hm("ro_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir());
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");

  // Second attempt must still fail rather than returning cached success
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
}

TEST_F(HardwareManagerTest, ReleaseFailureKeepsSeizedStateUntilRestoreSucceeds) {
  const fs::path wakeup = setupMockI2cDevice("restore_addr", "enabled");

  HardwareManager hm("restore_addr", get_sys_i2c(), get_sys_hid(),
                     get_dev_dir());
  ASSERT_TRUE(hm.seize_sensor());
  EXPECT_EQ(readWakeupFile(wakeup), "disabled");

  // Replace wakeup with a directory so restore write fails. Local state must
  // still be reset so a later seize does not report stale success.
  fs::remove(wakeup);
  fs::create_directory(wakeup);
  hm.release_sensor();
  EXPECT_FALSE(hm.seize_sensor());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());

  fs::remove(wakeup);
  std::ofstream(wakeup) << "enabled";
  EXPECT_EQ(readWakeupFile(wakeup), "enabled");
}

TEST_F(HardwareManagerTest, GetHidrawNodeReturnsNoneIfMissing) {
  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir());
  EXPECT_FALSE(hm.get_hidraw_node().has_value());
}

TEST_F(HardwareManagerTest, GetHidrawNodeSucceeds) {
  setupMockI2cDevice("test_addr", "enabled");

  HardwareManager hm("test_addr", get_sys_i2c(), get_sys_hid(), get_dev_dir());
  EXPECT_TRUE(hm.seize_sensor());

  fs::path hid_device_dir = get_sys_hid() / "0018:ABCD:1234.0001";
  fs::create_directories(hid_device_dir / "hidraw" / "hidraw0");

  auto node = hm.get_hidraw_node();
  ASSERT_TRUE(node.has_value());
  EXPECT_EQ(node.value(), (get_dev_dir() / "hidraw0").string());
}
