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

HardwareManager::HardwareManager(std::string addr, std::filesystem::path sys_i2c_path, std::filesystem::path sys_hid_path, std::filesystem::path dev_path)
    : i2c_address(std::move(addr)), sys_i2c_path_(std::move(sys_i2c_path)), sys_hid_path_(std::move(sys_hid_path)), dev_path_(std::move(dev_path)) {
    if (!is_valid_i2c_address(i2c_address)) {
        throw std::invalid_argument("Invalid I2C address");
    }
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
    if (!write_sysfs(wakeup.string(), "disabled")) {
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
        log_warn("Failed to restore sensor wakeup state; resetting local state");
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
