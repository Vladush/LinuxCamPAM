#include "utils.hpp"

#include "constants.hpp"
#include "../common/spawn_guards.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/videodev2.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern char **environ;

namespace fs = std::filesystem;

namespace linuxcampam {

// --- RealCameraBackend Implementation ---

std::vector<std::string> RealCameraBackend::getDevicePaths() const {
  std::vector<std::string> paths;
  if (!fs::exists("/dev"))
    return paths;

  for (const auto &entry : fs::directory_iterator("/dev")) {
    std::string name = entry.path().filename().string();
    if (name.rfind("video", 0) == 0) {
      paths.push_back(entry.path().string());
    }
  }
  return paths;
}

bool RealCameraBackend::isVideoCaptureDevice(std::string_view path) const {
  FileDescriptor fd(open(std::string(path).c_str(), O_RDONLY | O_NONBLOCK));
  if (!fd.isValid())
    return false;

  struct v4l2_capability cap = {};
  if (ioctl(fd.get(), VIDIOC_QUERYCAP, &cap) < 0)
    return false;
  return (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE);
}

std::vector<uint32_t>
RealCameraBackend::getPixelFormats(std::string_view path) const {
  std::vector<uint32_t> formats;
  FileDescriptor fd(open(std::string(path).c_str(), O_RDONLY | O_NONBLOCK));
  if (!fd.isValid())
    return formats;

  struct v4l2_fmtdesc fmt = {};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  while (ioctl(fd.get(), VIDIOC_ENUM_FMT, &fmt) == 0) {
    formats.push_back(fmt.pixelformat);
    fmt.index++;
  }
  return formats;
}

// --- Core Logic with Dependency Injection ---

std::string classifyCameraType(std::string_view device_path,
                               const ICameraBackend &backend) {
  if (!backend.isVideoCaptureDevice(device_path)) {
    return "";
  }

  bool has_grey = false;
  bool has_color = false;
  auto formats = backend.getPixelFormats(device_path);

  for (auto fmt : formats) {
    if (fmt == V4L2_PIX_FMT_GREY || fmt == V4L2_PIX_FMT_Y10 ||
        fmt == V4L2_PIX_FMT_Y12 || fmt == V4L2_PIX_FMT_Y16)
      has_grey = true;
    if (fmt == V4L2_PIX_FMT_MJPEG || fmt == V4L2_PIX_FMT_YUYV ||
        fmt == V4L2_PIX_FMT_RGB24 || fmt == V4L2_PIX_FMT_BGR24)
      has_color = true;
  }

  if (has_grey && !has_color)
    return "ir";
  if (has_color)
    return "rgb";
  if (has_grey)
    return "ir";
  return "generic";
}

std::vector<std::pair<std::string, std::string>>
enumerateCameras(const ICameraBackend &backend) {
  std::vector<std::pair<std::string, std::string>> cameras;
  auto paths = backend.getDevicePaths();

  for (const auto &path : paths) {
    std::string type = classifyCameraType(path, backend);
    if (!type.empty()) {
      cameras.emplace_back(path, type);
    }
  }
  std::sort(cameras.begin(), cameras.end());
  return cameras;
}

// --- Default Overloads ---

std::string classifyCameraType(std::string_view device_path) {
  RealCameraBackend backend;
  return classifyCameraType(device_path, backend);
}

std::vector<std::pair<std::string, std::string>> enumerateCameras() {
  RealCameraBackend backend;
  return enumerateCameras(backend);
}

int poll_remaining_ms(std::chrono::steady_clock::time_point deadline,
                      std::chrono::steady_clock::time_point now) {
  if (now >= deadline)
    return 0;
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
          .count();
  if (remaining > INT_MAX)
    return INT_MAX;
  return static_cast<int>(remaining);
}

namespace {

bool hasValidIdentifierCharset(std::string_view value, bool allow_dollar) {
  if (value.empty() || value.front() == '.') {
    return false;
  }
  if (std::adjacent_find(value.begin(), value.end(), [](char a, char b) {
        return a == '.' && b == '.';
      }) != value.end()) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [allow_dollar](char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '.' || c == '-' ||
           (allow_dollar && c == '$');
  });
}

bool waitForChildWithDeadline(pid_t pid,
                              std::chrono::steady_clock::time_point deadline,
                              int &wait_status) {
  pid_t waited = waitpid(pid, &wait_status, WNOHANG);
  if (waited == pid) {
    return true;
  }
  if (waited < 0 && errno != EINTR) {
    return false;
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  FileDescriptor pidfd(static_cast<int>(syscall(SYS_pidfd_open, pid, 0)));
  if (pidfd.isValid()) {
    while (true) {
      const int remaining =
          poll_remaining_ms(deadline, std::chrono::steady_clock::now());
      if (remaining <= 0) {
        return false;
      }
      pollfd pfd{pidfd.get(), POLLIN, 0};
      const int ret = poll(&pfd, 1, remaining);
      if (ret < 0 && errno == EINTR) {
        continue;
      }
      if (ret <= 0) {
        return false;
      }
      while ((waited = waitpid(pid, &wait_status, 0)) < 0 && errno == EINTR) {}
      return waited == pid;
    }
  }

  constexpr int kFallbackPollMs = 5;
  while (true) {
    waited = waitpid(pid, &wait_status, WNOHANG);
    if (waited == pid) {
      return true;
    }
    if (waited < 0 && errno != EINTR) {
      return false;
    }
    const int remaining =
        poll_remaining_ms(deadline, std::chrono::steady_clock::now());
    if (remaining <= 0) {
      return false;
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(std::min(remaining, kFallbackPollMs)));
  }
}

void reapProcessGroup(pid_t pid) {
  if (pid <= 0) {
    return;
  }
  (void)kill(-pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

} // namespace

std::string getIREmitterVersion(std::string_view path, int timeout_ms) {
  if (path.empty() || timeout_ms <= 0 || path.front() != '/' ||
      path.find("..") != std::string_view::npos) {
    return {};
  }

  auto is_safe_path_char = [](char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '/' || c == '.' || c == '_' ||
           c == '-';
  };
  if (!std::all_of(path.begin(), path.end(), is_safe_path_char)) {
    return {};
  }

  std::string path_str(path);
  std::error_code ec;
  if (!fs::is_regular_file(path_str, ec) || ec) {
    return {};
  }
  if (::access(path_str.c_str(), X_OK) != 0) {
    return {};
  }

  std::array<int, 2> pipefd{};
  if (pipe2(pipefd.data(), O_CLOEXEC) != 0) {
    return {};
  }
  FileDescriptor read_fd(pipefd.at(0));
  FileDescriptor write_fd(pipefd.at(1));
  if (!spawn::ensureAboveStdFds(read_fd) ||
      !spawn::ensureAboveStdFds(write_fd)) {
    return {};
  }

  const int read_flags = fcntl(read_fd.get(), F_GETFL, 0);
  if (read_flags < 0 ||
      fcntl(read_fd.get(), F_SETFL, read_flags | O_NONBLOCK) < 0) {
    return {};
  }

  spawn::SpawnFileActionsGuard actions;
  spawn::SpawnAttrGuard attr;
  if (!actions.init() || !attr.init()) {
    return {};
  }

  int spawn_err = posix_spawn_file_actions_addopen(
      actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  if (spawn_err == 0) {
    spawn_err = posix_spawn_file_actions_addopen(
        actions.get(), STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  }
  if (spawn_err == 0) {
    spawn_err = posix_spawn_file_actions_adddup2(
        actions.get(), write_fd.get(), STDOUT_FILENO);
  }
  if (spawn_err == 0) {
    spawn_err = spawn::addCloseFrom(actions.get(), STDERR_FILENO + 1);
  }
  if (spawn_err == 0) {
    spawn_err = posix_spawnattr_setflags(attr.get(), POSIX_SPAWN_SETPGROUP);
  }
  if (spawn_err == 0) {
    spawn_err = posix_spawnattr_setpgroup(attr.get(), 0);
  }
  if (spawn_err != 0) {
    return {};
  }

  std::string flag = "-V";
  std::array<char *, 3> argv = {path_str.data(), flag.data(), nullptr};
  pid_t pid = -1;
  spawn_err = posix_spawn(&pid, path_str.c_str(), actions.get(), attr.get(),
                          argv.data(), environ);
  write_fd = FileDescriptor{};
  if (spawn_err != 0 || pid <= 0) {
    return {};
  }

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  constexpr size_t kMaxVersionBytes = 128;
  std::string output;
  bool timed_out = false;

  while (output.size() < kMaxVersionBytes) {
    const int remaining =
        poll_remaining_ms(deadline, std::chrono::steady_clock::now());
    if (remaining <= 0) {
      timed_out = true;
      break;
    }

    pollfd pfd{read_fd.get(), POLLIN, 0};
    const int ready = poll(&pfd, 1, remaining);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (ready == 0) {
      timed_out = true;
      break;
    }
    if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
      std::array<char, kMaxVersionBytes> buf{};
      const size_t to_read =
          std::min(buf.size(), kMaxVersionBytes - output.size());
      const ssize_t n = read(read_fd.get(), buf.data(), to_read);
      if (n > 0) {
        output.append(buf.data(), static_cast<size_t>(n));
        continue;
      }
      if (n == 0) {
        break;
      }
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      break;
    }
    if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
      break;
    }
  }
  read_fd = FileDescriptor{};

  int wait_status = 0;
  if (timed_out || !waitForChildWithDeadline(pid, deadline, wait_status)) {
    reapProcessGroup(pid);
    return {};
  }
  if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
    return {};
  }

  while (!output.empty() &&
         (output.back() == '\n' || output.back() == '\r')) {
    output.pop_back();
  }
  if (output.empty()) {
    return {};
  }
  const bool has_ctrl = std::any_of(output.begin(), output.end(), [](char c) {
    return std::iscntrl(static_cast<unsigned char>(c)) != 0;
  });
  if (has_ctrl) {
    return {};
  }
  return output;
}

int execute_command_spawn(const std::string& command_line) {
  constexpr size_t MAX_COMMAND_LENGTH = 4096;
  if (command_line.empty() || command_line.length() > MAX_COMMAND_LENGTH) {
    return -1;
  }

  // Simple string tokenizer respecting single and double quotes
  std::vector<std::string> args;
  std::string current_arg;
  bool in_single_quote = false;
  bool in_double_quote = false;
  bool escape_next = false;

  for (char c : command_line) {
    // Basic sanitization: reject unprintable control characters (except whitespace)
    if (std::iscntrl(static_cast<unsigned char>(c)) && !std::isspace(static_cast<unsigned char>(c))) {
      return -1;
    }

    if (escape_next) {
      current_arg += c;
      escape_next = false;
      continue;
    }
    if (c == '\\') {
      escape_next = true;
      continue;
    }
    if (c == '\'' && !in_double_quote) {
      in_single_quote = !in_single_quote;
      continue;
    }
    if (c == '"' && !in_single_quote) {
      in_double_quote = !in_double_quote;
      continue;
    }
    if (std::isspace(c) && !in_single_quote && !in_double_quote) {
      if (!current_arg.empty()) {
        args.push_back(current_arg);
        current_arg.clear();
      }
      continue;
    }
    current_arg += c;
  }
  if (!current_arg.empty()) {
    args.push_back(current_arg);
  }

  if (args.empty()) return -1;

  struct ArgvGuard {
    std::vector<char*> ptrs;
    ~ArgvGuard() { std::for_each(ptrs.begin(), ptrs.end(), free); }
    ArgvGuard() = default;
    ArgvGuard(const ArgvGuard&) = delete;
    ArgvGuard& operator=(const ArgvGuard&) = delete;
    ArgvGuard(ArgvGuard&&) = delete;
    ArgvGuard& operator=(ArgvGuard&&) = delete;
  } argv;

  argv.ptrs.reserve(args.size() + 1);
  std::transform(args.begin(), args.end(), std::back_inserter(argv.ptrs),
                 [](const std::string& arg) { return strdup(arg.c_str()); });
  argv.ptrs.push_back(nullptr);

  pid_t pid = -1;
  int status = posix_spawnp(&pid, argv.ptrs.front(), nullptr, nullptr,
                            argv.ptrs.data(), environ);

  if (status != 0) {
    return status;
  }

  int wait_status = 0;
  if (waitpid(pid, &wait_status, 0) != -1) {
    if (WIFEXITED(wait_status)) {
      return WEXITSTATUS(wait_status);
    }
  }
  return -1;
}

bool isValidUsername(std::string_view username) {
  return username.length() <= linuxcampam::MAX_USERNAME_LENGTH &&
         hasValidIdentifierCharset(username, /*allow_dollar=*/true);
}

bool isValidLabel(std::string_view label) {
  return label.length() <= linuxcampam::MAX_LABEL_LENGTH &&
         hasValidIdentifierCharset(label, /*allow_dollar=*/false);
}

bool isValidEmbedding(const std::vector<float> &embedding) {
  if (embedding.size() != linuxcampam::SFACE_EMBEDDING_DIM) {
    return false;
  }
  return std::all_of(embedding.begin(), embedding.end(),
                     [](float v) { return std::isfinite(v); });
}

std::optional<std::filesystem::path> getHomeDir(uid_t uid) {
  struct passwd pwd{};
  struct passwd *result = nullptr;
  constexpr size_t GETPWUID_BUFFER_SIZE = 16384;
  std::vector<char> buf(GETPWUID_BUFFER_SIZE);
  if (getpwuid_r(uid, &pwd, buf.data(), buf.size(), &result) == 0 && result) {
    return std::filesystem::path(result->pw_dir);
  }
  return std::nullopt;
}


} // namespace linuxcampam
