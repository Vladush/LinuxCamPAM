#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace linuxcampam {

inline constexpr size_t kMaxCameraPathLength = 256;

struct CameraPathInfo {
  std::string canonical_path;
  int device_id = -1;
};

struct DevicePathOps {
  std::function<std::optional<std::string>(std::string_view)> canonicalize;
  std::function<std::optional<mode_t>(std::string_view)> stat_mode;
};

// Check if string matches /dev/video[0-9]+
[[nodiscard]] inline bool isStandardVideoDeviceString(std::string_view str) {
  constexpr std::string_view prefix = "/dev/video";
  if (str.rfind(prefix, 0) != 0 || str.size() <= prefix.size()) {
    return false;
  }
  return std::all_of(str.begin() + prefix.size(), str.end(), [](unsigned char c) {
    return std::isdigit(c) != 0;
  });
}

// Extract the integer index from /dev/video[0-9]+
[[nodiscard]] inline std::optional<int> extractVideoDeviceId(std::string_view video_path) {
  if (!isStandardVideoDeviceString(video_path)) {
    return std::nullopt;
  }
  constexpr std::string_view prefix = "/dev/video";
  const auto suffix = video_path.substr(prefix.size());
  int id = 0;
  const auto [ptr, ec] =
      std::from_chars(suffix.data(), suffix.data() + suffix.size(), id);
  if (ec != std::errc{} || ptr != suffix.data() + suffix.size()) {
    return std::nullopt;
  }
  return id;
}

// Validates camera device paths without requiring hardware presence.
// Accepts /dev/video[0-9]+ and persistent udev symlink prefixes.
[[nodiscard]] inline bool isValidCameraPath(std::string_view path) {
  if (path.empty() || path.size() > kMaxCameraPathLength) {
    return false;
  }
  if (path.find("..") != std::string_view::npos ||
      path.find('\0') != std::string_view::npos ||
      path.find(';') != std::string_view::npos ||
      path.find('|') != std::string_view::npos ||
      path.find('&') != std::string_view::npos) {
    return false;
  }

  if (isStandardVideoDeviceString(path)) {
    return true;
  }

  constexpr std::string_view by_id_prefix = "/dev/v4l/by-id/";
  constexpr std::string_view by_path_prefix = "/dev/v4l/by-path/";

  auto is_valid_udev_leaf = [](std::string_view leaf) {
    if (leaf.empty() || leaf == "." || leaf == "..") {
      return false;
    }
    return std::all_of(leaf.begin(), leaf.end(), [](char c) {
      const auto uc = static_cast<unsigned char>(c);
      return std::isalnum(uc) != 0 || c == '.' || c == '_' || c == ':' ||
             c == '-';
    });
  };

  if (path.rfind(by_id_prefix, 0) == 0) {
    return is_valid_udev_leaf(path.substr(by_id_prefix.size()));
  }
  if (path.rfind(by_path_prefix, 0) == 0) {
    return is_valid_udev_leaf(path.substr(by_path_prefix.size()));
  }

  return false;
}

// Resolves a camera path (canonicalizing symlinks if present and existing).
// If require_char_device is true, verifies that the target node exists and is S_ISCHR.
[[nodiscard]] inline std::optional<CameraPathInfo> resolveCameraPath(
    std::string_view raw_path, bool require_char_device = false,
    const DevicePathOps *ops = nullptr) {
  if (!isValidCameraPath(raw_path)) {
    return std::nullopt;
  }

  std::optional<std::string> canon_opt;
  if (ops && ops->canonicalize) {
    canon_opt = ops->canonicalize(raw_path);
  } else {
    std::error_code ec;
    std::filesystem::path p(raw_path);
    const auto status = std::filesystem::status(p, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
      return std::nullopt;
    }
    if (!ec && std::filesystem::exists(status)) {
      std::filesystem::path canonical = std::filesystem::canonical(p, ec);
      if (ec) {
        return std::nullopt;
      }
      canon_opt = canonical.string();
    }
  }

  if (canon_opt.has_value()) {
    const std::string &canon_str = *canon_opt;
    std::optional<mode_t> mode;
    if (ops && ops->stat_mode) {
      mode = ops->stat_mode(canon_str);
    } else {
      struct stat st {};
      if (stat(canon_str.c_str(), &st) == 0) {
        mode = st.st_mode;
      }
    }

    if (!mode.has_value()) {
      return std::nullopt;
    }
    if (require_char_device && !S_ISCHR(*mode)) {
      return std::nullopt;
    }
    if (!isStandardVideoDeviceString(canon_str)) {
      return std::nullopt;
    }

    auto id = extractVideoDeviceId(canon_str);
    if (!id) {
      return std::nullopt;
    }

    return CameraPathInfo{canon_str, *id};
  }

  // Path does not exist in filesystem (e.g. unit test or offline validation)
  if (require_char_device) {
    return std::nullopt;
  }

  if (isStandardVideoDeviceString(raw_path)) {
    auto id = extractVideoDeviceId(raw_path);
    if (id) {
      return CameraPathInfo{std::string(raw_path), *id};
    }
  }

  return std::nullopt;
}

} // namespace linuxcampam
