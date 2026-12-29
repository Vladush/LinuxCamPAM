#pragma once

#include <algorithm>
#include <cerrno>
#include <optional>
#include <pwd.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace linuxcampam {
inline std::optional<uid_t> getUidForUsername(std::string_view username) {
  if (username.empty() || username.front() == '\0' ||
      username.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }
  const std::string name(username);
  const long suggested = sysconf(_SC_GETPW_R_SIZE_MAX);
  constexpr size_t kDefaultBufferSize = 16384U;
  constexpr size_t kMaxBuffer = size_t{1} << 20;
  size_t size = suggested > 0 ? static_cast<size_t>(suggested)
                              : kDefaultBufferSize;
  size = std::min(size, kMaxBuffer);
  for (;;) {
    std::vector<char> buffer(size);
    passwd entry{};
    passwd *result = nullptr;
    int error = 0;
    while ((error = getpwnam_r(name.c_str(), &entry, buffer.data(),
                               buffer.size(), &result)) == EINTR) {
    }
    if (error == 0) {
      return result ? std::optional<uid_t>(entry.pw_uid) : std::nullopt;
    }
    if (error != ERANGE || size >= kMaxBuffer) break;
    size = std::min(size * 2U, kMaxBuffer);
  }
  return std::nullopt;
}
} // namespace linuxcampam
