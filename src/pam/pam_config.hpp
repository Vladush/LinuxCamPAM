#pragma once
#include "constants.hpp"
#include "../common/resources.hpp"
#include "../common/config_parser.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

enum class KdeLockscreenMode : std::uint8_t { Auto, SingleEnter, Legacy };

struct PamConfig {
  int auth_timeout_ms = linuxcampam::DEFAULT_AUTH_TIMEOUT_MS;
  uid_t min_uid = linuxcampam::DEFAULT_MIN_UID;
  bool require_confirmation = true;
  bool allow_remote_sessions = false;
  std::vector<std::string> confirmation_exempt_services = {
      "gdm-password", "sddm",     "lightdm",      "login",
      "swaylock",     "i3lock",   "xscreensaver", "kscreenlocker",
      "kde",          "kde-face", "systemd-user"};
  bool exempt_services_explicit = false;
  KdeLockscreenMode kde_lockscreen = KdeLockscreenMode::Auto;
  bool kde_lockscreen_invalid = false;
#ifndef DISABLE_WELCOME_MESSAGE
  bool show_welcome = true;
  std::string welcome_message = "LinuxCamPAM: Welcome, %u!";
#endif
};

struct PamConfigState {
  std::string current_section;
  config_parser::IniData data;
};

[[nodiscard]] inline std::optional<KdeLockscreenMode>
parse_kde_lockscreen(std::string_view value) {
  value = config_parser::trim(config_parser::unquote(config_parser::trim(value)));
  if (value == "auto") return KdeLockscreenMode::Auto;
  if (value == "single_enter") return KdeLockscreenMode::SingleEnter;
  if (value == "legacy") return KdeLockscreenMode::Legacy;
  return std::nullopt;
}

[[nodiscard]] inline const char *to_string(KdeLockscreenMode mode) {
  switch (mode) {
  case KdeLockscreenMode::Auto: return "auto";
  case KdeLockscreenMode::SingleEnter: return "single_enter";
  case KdeLockscreenMode::Legacy: return "legacy";
  }
  return "legacy";
}

inline void process_pam_config_line(std::string_view line,
                                    PamConfigState &state) {
  config_parser::parse_ini_line(line, state.current_section, state.data);
}

// asked: when given, receives every name that is looked up, as "Section.key".
[[nodiscard]] inline PamConfig
resolve_pam_config(const PamConfigState &state,
                   std::vector<std::string> *asked = nullptr) {
  PamConfig config;

  // Match daemon precedence: [Security] > [Auth] > [General].
  auto get_value = [&](const std::string &key) -> std::optional<std::string> {
    for (const char *section : {"Security", "Auth", "General", ""}) {
      if (asked != nullptr) {
        std::string name = section;
        if (!name.empty()) name += '.';
        name += key;
        asked->push_back(std::move(name));
      }
      auto sec_it = state.data.find(section);
      if (sec_it == state.data.end()) continue;
      auto kv_it = sec_it->second.find(key);
      if (kv_it != sec_it->second.end()) {
        return kv_it->second;
      }
    }
    return std::nullopt;
  };

  // Match daemon precedence for the authentication deadline.
  for (const char *section : {"Auth", "General"}) {
    auto it = state.data.find(section);
    if (it == state.data.end()) continue;
    auto timeout = it->second.find("timeout_ms");
    if (timeout == it->second.end()) continue;
    auto value = config_parser::parse_int_strict(timeout->second, 1, linuxcampam::MAX_AUTH_TIMEOUT_MS);
    if (!value) throw std::invalid_argument("Invalid authentication timeout");
    config.auth_timeout_ms = *value;
    break;
  }

  // --- min_uid ---
  if (auto uid_opt = get_value("min_uid")) {
    const auto parsed = config_parser::parse_uint32_strict(
        *uid_opt, 0,
        static_cast<uint32_t>(std::numeric_limits<uid_t>::max() - 1));
    if (!parsed) {
      throw std::invalid_argument("Invalid min_uid");
    }
    config.min_uid = static_cast<uid_t>(*parsed);
  }

  // --- require_confirmation ---
  if (auto rc_opt = get_value("require_confirmation")) {
    const auto b = config_parser::parse_bool_strict(*rc_opt);
    if (!b) {
      throw std::invalid_argument("Invalid require_confirmation");
    }
    config.require_confirmation = *b;
  }

  // --- allow_remote_sessions ---
  if (auto ar_opt = get_value("allow_remote_sessions")) {
    if (auto b = config_parser::parse_bool_strict(*ar_opt)) {
      config.allow_remote_sessions = *b;
    }
  }

  // --- confirmation_exempt_services ---
  if (auto ces_opt = get_value("confirmation_exempt_services")) {
    config.confirmation_exempt_services = config_parser::split_trimmed(*ces_opt, ',');
    config.exempt_services_explicit = true;
  }

  // --- kde_lockscreen ---
  if (auto kl_opt = get_value("kde_lockscreen")) {
    if (auto mode = parse_kde_lockscreen(*kl_opt)) {
      config.kde_lockscreen = *mode;
    } else {
      config.kde_lockscreen = KdeLockscreenMode::Legacy;
      config.kde_lockscreen_invalid = true;
    }
  }

#ifndef DISABLE_WELCOME_MESSAGE
  // --- show_welcome ---
  // Only the greeting depends on this key. A typo in it keeps the default and
  // must not turn face authentication off.
  if (auto sw_opt = get_value("show_welcome")) {
    if (auto b = config_parser::parse_bool_strict(*sw_opt)) {
      config.show_welcome = *b;
    }
  }

  // --- welcome_message ---
  if (auto wm_opt = get_value("welcome_message")) {
    config.welcome_message = *wm_opt;
  }
#endif

  return config;
}

// The settings that the PAM module reads. They come from the code that reads
// them, so this list cannot get out of date. The daemon needs it to find the
// settings that nothing reads.
[[nodiscard]] inline std::vector<std::string> pam_setting_names() {
  std::vector<std::string> names;
  (void)resolve_pam_config(PamConfigState{}, &names);
  return names;
}

// Avoid iostream in the PIC PAM module; read through a checked descriptor.
[[nodiscard]] inline PamConfig load_pam_config(const char *path) {
  PamConfigState state;
  if (path == nullptr || path[0] == '\0' ||
      std::string_view(path).find('\0') != std::string_view::npos) {
    throw std::invalid_argument("Invalid PAM configuration path");
  }

  linuxcampam::FileDescriptor fd(
      open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (!fd.isValid()) {
    if (errno == ENOENT) {
      return resolve_pam_config(state);
    }
    if (errno == EACCES) {
      // Screen lockers run this module as the user. Defaults are not used here:
      // they could be weaker than what the file says.
      std::string message = "Cannot read ";
      message += path;
      message += " as this user. The file must have mode 0644 and its"
                 " directory mode 0755";
      throw std::invalid_argument(message);
    }
    throw std::invalid_argument("Cannot open PAM configuration");
  }

  struct stat st {};
  if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    throw std::invalid_argument("PAM configuration is not a regular file");
  }
  constexpr off_t kMaxConfigBytes = static_cast<off_t>(1024) * 1024;
  if (st.st_size > kMaxConfigBytes) {
    throw std::invalid_argument("PAM configuration is too large");
  }
#ifndef LINUXCAMPAM_TEST_CONFIG_PATH
  // As in the daemon: root's group may write the file, another group may not.
  const bool foreign_group_can_write =
      (st.st_mode & S_IWGRP) != 0 && st.st_gid != 0;
  if (geteuid() == 0 && (st.st_uid != 0 || (st.st_mode & S_IWOTH) != 0 ||
                         foreign_group_can_write)) {
    throw std::invalid_argument("PAM configuration ownership is unsafe");
  }
#endif

  // Accumulate complete lines so long exemption lists are never parsed in pieces.
  std::string line;
  std::string buffer(static_cast<size_t>(std::max<off_t>(st.st_size, 0)), '\0');
  size_t total = 0;
  while (total < buffer.size()) {
    const ssize_t n = read(fd.get(), buffer.data() + total,
                           buffer.size() - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      throw std::invalid_argument("Cannot read PAM configuration");
    }
    if (n == 0) break;
    total += static_cast<size_t>(n);
  }
  buffer.resize(total);

  for (char c : buffer) {
    if (c == '\n') {
      process_pam_config_line(line, state);
      line.clear();
    } else {
      constexpr size_t kMaxConfigLineLength = 64ULL * 1024ULL;
      if (line.size() >= kMaxConfigLineLength) {
        throw std::invalid_argument("Configuration line too long");
      }
      line += c;
    }
  }
  if (!line.empty()) process_pam_config_line(line, state);

  return resolve_pam_config(state);
}
