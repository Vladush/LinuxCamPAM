#pragma once

#include "resources.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <spawn.h>
#include <string_view>
#include <unistd.h>

namespace linuxcampam::spawn {

class SpawnFileActionsGuard {
public:
  SpawnFileActionsGuard() = default;
  ~SpawnFileActionsGuard() {
    if (active_) {
      posix_spawn_file_actions_destroy(&actions_);
    }
  }
  SpawnFileActionsGuard(const SpawnFileActionsGuard &) = delete;
  SpawnFileActionsGuard &operator=(const SpawnFileActionsGuard &) = delete;
  SpawnFileActionsGuard(SpawnFileActionsGuard &&) = delete;
  SpawnFileActionsGuard &operator=(SpawnFileActionsGuard &&) = delete;

  [[nodiscard]] bool init() {
    if (active_) {
      posix_spawn_file_actions_destroy(&actions_);
      active_ = false;
    }
    if (posix_spawn_file_actions_init(&actions_) != 0) {
      return false;
    }
    active_ = true;
    return true;
  }

  [[nodiscard]] posix_spawn_file_actions_t *get() noexcept {
    return active_ ? &actions_ : nullptr;
  }

private:
  posix_spawn_file_actions_t actions_{};
  bool active_ = false;
};

class SpawnAttrGuard {
public:
  SpawnAttrGuard() = default;
  ~SpawnAttrGuard() {
    if (active_) {
      posix_spawnattr_destroy(&attr_);
    }
  }
  SpawnAttrGuard(const SpawnAttrGuard &) = delete;
  SpawnAttrGuard &operator=(const SpawnAttrGuard &) = delete;
  SpawnAttrGuard(SpawnAttrGuard &&) = delete;
  SpawnAttrGuard &operator=(SpawnAttrGuard &&) = delete;

  [[nodiscard]] bool init() {
    if (active_) {
      posix_spawnattr_destroy(&attr_);
      active_ = false;
    }
    if (posix_spawnattr_init(&attr_) != 0) {
      return false;
    }
    active_ = true;
    return true;
  }

  [[nodiscard]] posix_spawnattr_t *get() noexcept {
    return active_ ? &attr_ : nullptr;
  }

private:
  posix_spawnattr_t attr_{};
  bool active_ = false;
};

[[nodiscard]] inline bool ensureAboveStdFds(FileDescriptor &fd) {
  if (!fd.isValid()) {
    return false;
  }
  if (fd.get() > STDERR_FILENO) {
    return true;
  }
  const int moved = fcntl(fd.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
  if (moved < 0) {
    return false;
  }
  fd = FileDescriptor(moved);
  return true;
}

[[nodiscard]] inline int
addCloseInheritedFdsFallback(posix_spawn_file_actions_t *actions, int min_fd) {
  if (actions == nullptr || min_fd < 0) {
    return EINVAL;
  }
  struct DirCloser {
    void operator()(DIR *dir) const noexcept {
      if (dir != nullptr) {
        (void)closedir(dir);
      }
    }
  };

  std::unique_ptr<DIR, DirCloser> proc_fds(opendir("/proc/self/fd"));
  if (proc_fds) {
    const int self_dir_fd = dirfd(proc_fds.get());
    while (const dirent *entry = readdir(proc_fds.get())) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
      const std::string_view name(entry->d_name);
      if (name.empty() ||
          !std::all_of(name.begin(), name.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c)) != 0;
          })) {
        continue;
      }
      int fd = -1;
      const auto [ptr, ec] =
          std::from_chars(name.data(), name.data() + name.size(), fd);
      if (ec != std::errc{} || ptr != name.data() + name.size() ||
          fd < min_fd || fd == self_dir_fd) {
        continue;
      }
      const int flags = fcntl(fd, F_GETFD);
      if (flags >= 0 && (flags & FD_CLOEXEC) == 0) {
        const int err = posix_spawn_file_actions_addclose(actions, fd);
        if (err != 0) {
          return err;
        }
      }
    }
    return 0;
  }

  constexpr long kDefaultOpenMax = 1024;
  constexpr long kMaxFallbackScanFd = 4096;
  long open_max = sysconf(_SC_OPEN_MAX);
  if (open_max <= 0) {
    open_max = kDefaultOpenMax;
  }
  const int limit = static_cast<int>(std::min(open_max, kMaxFallbackScanFd));
  for (int fd = min_fd; fd < limit; ++fd) {
    const int flags = fcntl(fd, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC) == 0) {
      const int err = posix_spawn_file_actions_addclose(actions, fd);
      if (err != 0) {
        return err;
      }
    }
  }
  return 0;
}

[[nodiscard]] inline int addCloseFrom(posix_spawn_file_actions_t *actions,
                                      int min_fd) {
  if (actions == nullptr || min_fd < 0) {
    return EINVAL;
  }
#if defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
  return posix_spawn_file_actions_addclosefrom_np(actions, min_fd);
#else
  return addCloseInheritedFdsFallback(actions, min_fd);
#endif
}

} // namespace linuxcampam::spawn
