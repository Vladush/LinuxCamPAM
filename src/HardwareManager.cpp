#include "HardwareManager.hpp"
#include "service/logger.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#include <thread>

namespace {
[[nodiscard]] bool is_valid_i2c_address(std::string_view addr) {
  constexpr size_t kMaxI2cAddrLen = 64;
  if (addr.empty() || addr.size() > kMaxI2cAddrLen || addr.front() == '.' ||
      addr.find("..") != std::string_view::npos) {
    return false;
  }
  return std::all_of(addr.begin(), addr.end(), [](char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '-' || c == ':' ||
           c == '.';
  });
}
} // namespace

bool HardwareManager::write_sysfs(const std::string& path, std::string_view value) {
    if (std::ofstream file{path}) {
        file << value;
        file.close(); // Force flush
        return !file.fail(); // Check for any stream errors
    }
    return false;
}

bool HardwareManager::resolve_hid_device() {
    auto path = sys_i2c_path_ / i2c_address;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }

    std::filesystem::directory_iterator dir(path, ec);
    std::filesystem::directory_iterator end;
    if (ec) {
        return false;
    }

    auto it = std::find_if(dir, end, [](const auto& entry) {
        constexpr std::string_view kPrefix = "0018:";
        return entry.path().filename().string().rfind(kPrefix, 0) == 0;
    });
    if (it != end) {
        hid_id = it->path().filename().string();
        return true;
    }
    return false;
}

void HardwareManager::resolve_current_driver() {
    auto driver_link = sys_hid_path_ / hid_id / "driver";
    std::error_code ec;
    if (std::filesystem::exists(driver_link, ec) && std::filesystem::is_symlink(driver_link, ec)) {
        auto target = std::filesystem::read_symlink(driver_link, ec);
        if (!ec) {
            previous_hid_driver = target.filename().string();
        } else {
            previous_hid_driver.clear();
        }
    } else {
        previous_hid_driver.clear();
    }
}

HardwareManager::HardwareManager(std::string addr, std::filesystem::path sys_i2c_path, std::filesystem::path sys_hid_path, std::filesystem::path dev_path, std::filesystem::path state_dir)
    : i2c_address(std::move(addr)), sys_i2c_path_(std::move(sys_i2c_path)), sys_hid_path_(std::move(sys_hid_path)), dev_path_(std::move(dev_path)), state_dir_(std::move(state_dir)) {
    if (!is_valid_i2c_address(i2c_address)) {
        throw std::invalid_argument("Invalid I2C address");
    }
}

std::filesystem::path HardwareManager::wakeup_state_file() const {
    // The address was checked in the constructor: no path separator, no "..".
    return state_dir_ / ("sensor_wakeup_" + i2c_address);
}

HardwareManager::~HardwareManager() noexcept {
    try {
        release_sensor();
    } catch (...) { // NOLINT(bugprone-empty-catch)
        // Suppress any exceptions during destruction
    }
}

bool HardwareManager::seize_sensor() {
    if (seized_) return true;
    if (!resolve_hid_device()) return false;
    resolve_current_driver();

    const auto wakeup = sys_i2c_path_ / i2c_address / "power" / "wakeup";
    std::string original;
    {
        std::ifstream file(wakeup);
        if (!(file >> original) || (original != "enabled" && original != "disabled")) {
            hid_id.clear();
            previous_hid_driver.clear();
            return false;
        }
    }
    // A state file means that an earlier run seized the sensor and ended
    // without a release. Then sysfs still shows the "disabled" of that run,
    // and the real original is in the file. The daemon only ever writes
    // "disabled": when sysfs shows "enabled", somebody set it after that run,
    // so the file is out of date and sysfs holds the original.
    const auto state_file = wakeup_state_file();
    bool use_kept_value = false;
    if (original == "disabled") {
        std::ifstream kept(state_file);
        std::string value;
        if ((kept >> value) && (value == "enabled" || value == "disabled")) {
            original = value;
            use_kept_value = true;
        }
    }
    // Keep the original before it is overwritten; this also replaces a file
    // that is out of date. Without the file only the case of an unclean exit
    // is lost, so a failure here is not fatal.
    const bool wrote_state_file =
        !use_kept_value && write_sysfs(state_file.string(), original);
    if (!write_sysfs(wakeup.string(), "disabled")) {
        if (wrote_state_file) {
            std::error_code ec;
            std::filesystem::remove(state_file, ec);
        }
        hid_id.clear();
        previous_hid_driver.clear();
        return false;
    }
    original_wakeup_ = std::move(original);
    seized_ = true;
    return true;
}

void HardwareManager::release_sensor() {
    if (!seized_) return;
    const auto wakeup = sys_i2c_path_ / i2c_address / "power" / "wakeup";
    const bool restored =
        original_wakeup_ && write_sysfs(wakeup.string(), *original_wakeup_);
    if (!restored) {
        // The state file stays: the next seize takes the original from it.
        log_warn("Failed to restore sensor wakeup state; resetting local state");
    } else {
        std::error_code ec;
        std::filesystem::remove(wakeup_state_file(), ec);
    }
    seized_ = false;
    original_wakeup_.reset();
    hid_id.clear();
    previous_hid_driver.clear();
}

std::optional<std::string> HardwareManager::get_hidraw_node() const {
    if (hid_id.empty()) return std::nullopt;
    auto parent_path = sys_hid_path_ / hid_id;
    auto search_path = parent_path / "hidraw";
    std::error_code ec;

    if (!std::filesystem::exists(parent_path, ec)) {
        return std::nullopt;
    }

    for (int i = 0; i < MAX_HIDRAW_RETRIES; ++i) { // Allow udev latency mapping
        if (std::filesystem::exists(search_path, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(search_path, ec)) {
                return (dev_path_ / entry.path().filename()).string();
            }
        }
        std::this_thread::sleep_for(UDEV_LATENCY_DELAY);
    }
    return std::nullopt;
}
