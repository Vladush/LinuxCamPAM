#pragma once

#include "remote_session.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <memory>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>

namespace linuxcampam::pam {

// sudo inside an SSH session has the service name "sudo" and no PAM_RHOST, so
// is_remote_session() cannot see that it is remote. logind can. Its library is
// loaded at run time: the module builds and works without it, and elogind has
// the same functions.
#ifdef LINUXCAMPAM_TEST_LOGIND_LIBRARY
inline constexpr std::array<const char *, 1> LOGIND_LIBRARIES = {
    LINUXCAMPAM_TEST_LOGIND_LIBRARY};
#else
inline constexpr std::array<const char *, 2> LOGIND_LIBRARIES = {
    "libsystemd.so.0", "libelogind.so.0"};
#endif

// logind keeps the state of its sessions in this directory.
inline constexpr const char *LOGIND_STATE_DIR = "/run/systemd/sessions";

// Classes of sessions that a person opened at login. Other classes include
// "greeter", "lock-screen", "background", "manager" and "user-incomplete".
inline constexpr std::array<std::string_view, 2> USER_SESSION_CLASSES = {
    "user", "user-early"};

[[nodiscard]] inline bool is_user_session_class(std::string_view session_class) {
  return std::find(USER_SESSION_CLASSES.begin(), USER_SESSION_CLASSES.end(),
                   session_class) != USER_SESSION_CLASSES.end();
}

// The functions of sd-login that are used here, see sd-login(3).
struct LogindApi {
  int (*pid_get_session)(pid_t pid, char **session) = nullptr;
  int (*session_is_remote)(const char *session) = nullptr;
  int (*session_get_service)(const char *session, char **service) = nullptr;
  int (*session_get_class)(const char *session, char **session_class) = nullptr;
  int (*session_get_seat)(const char *session, char **seat) = nullptr;
  int (*uid_get_sessions)(uid_t uid, int require_active,
                          char ***sessions) = nullptr;

  [[nodiscard]] bool complete() const noexcept {
    return pid_get_session != nullptr && session_is_remote != nullptr &&
           session_get_service != nullptr && session_get_class != nullptr &&
           session_get_seat != nullptr && uid_get_sessions != nullptr;
  }
};

// sd-login returns memory that the caller must release with free().
struct LogindStringDeleter {
  // cppcheck-suppress constParameterPointer
  void operator()(char *text) const noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
    std::free(text);
  }
};
using LogindString = std::unique_ptr<char, LogindStringDeleter>;

// A list of strings that ends with a null pointer.
struct LogindListDeleter {
  void operator()(char **list) const noexcept {
    for (char **item = list; *item != nullptr; ++item) {
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      std::free(*item);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory,bugprone-multi-level-implicit-pointer-conversion)
    std::free(static_cast<void *>(list));
  }
};
using LogindList = std::unique_ptr<char *, LogindListDeleter>;

struct LibraryCloser {
  void operator()(void *library) const noexcept { (void)dlclose(library); }
};
using LogindLibrary = std::unique_ptr<void, LibraryCloser>;

template <typename Function>
[[nodiscard]] Function logind_symbol(const LogindLibrary &library,
                                     const char *name) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<Function>(dlsym(library.get(), name));
}

[[nodiscard]] inline LogindApi load_logind_api(const LogindLibrary &library) {
  LogindApi api;
  api.pid_get_session = logind_symbol<decltype(LogindApi::pid_get_session)>(
      library, "sd_pid_get_session");
  api.session_is_remote = logind_symbol<decltype(LogindApi::session_is_remote)>(
      library, "sd_session_is_remote");
  api.session_get_service =
      logind_symbol<decltype(LogindApi::session_get_service)>(
          library, "sd_session_get_service");
  api.session_get_class = logind_symbol<decltype(LogindApi::session_get_class)>(
      library, "sd_session_get_class");
  api.session_get_seat = logind_symbol<decltype(LogindApi::session_get_seat)>(
      library, "sd_session_get_seat");
  api.uid_get_sessions = logind_symbol<decltype(LogindApi::uid_get_sessions)>(
      library, "sd_uid_get_sessions");
  return api;
}

// logind calls a login from "localhost" local. An SSH login through a tunnel
// looks like that, so the service that opened the session counts as well.
[[nodiscard]] inline bool has_remote_service(const LogindApi &api,
                                             const char *session) {
  char *raw_service = nullptr;
  const int result = api.session_get_service(session, &raw_service);
  const LogindString service(raw_service);
  return result >= 0 && service != nullptr && is_remote_service(service.get());
}

// A login at the machine has a seat: a console, an X or a Wayland session.
// An SSH login has none, and the session of a cron or at job has none either.
[[nodiscard]] inline bool has_seat(const LogindApi &api, const char *session) {
  char *raw_seat = nullptr;
  const int result = api.session_get_seat(session, &raw_seat);
  const LogindString seat(raw_seat);
  return result >= 0 && seat != nullptr && seat.get()[0] != '\0';
}

// True if the calling process belongs to a remote session.
//
// Only a login of a person at the machine says "local" by itself: a session
// with a class for persons and with a seat. A process can be in no such
// session: a terminal or a screen locker that the user manager started, a
// login screen, `systemd-run --user sudo` typed in an SSH session, and a cron
// or at job, which can get a session of its own that logind calls local.
// These cannot be told apart, so one remote session of the target user is
// enough to say "remote".
//
// Known limitation: a program that the remote user leaves behind can wait
// until the remote session has ended, or use a local session of the same user
// (for example its tmux server).
[[nodiscard]] inline bool logind_says_remote(const LogindApi &api,
                                             uid_t target_uid) {
  char *raw_session = nullptr;
  const int own_result = api.pid_get_session(0, &raw_session);
  const LogindString own_session(raw_session);
  if (own_result >= 0 && own_session != nullptr) {
    // First, for a session of any class. An error is not zero and counts as
    // remote: a session that logind cannot describe is not shown to be local.
    if (api.session_is_remote(own_session.get()) != 0 ||
        has_remote_service(api, own_session.get())) {
      return true;
    }
    char *raw_class = nullptr;
    const int class_result =
        api.session_get_class(own_session.get(), &raw_class);
    const LogindString session_class(raw_class);
    if (class_result < 0 || session_class == nullptr) return true;
    const bool of_a_person = is_user_session_class(session_class.get());
    if (of_a_person && has_seat(api, own_session.get())) return false;
  }

  char **raw_sessions = nullptr;
  // 0: all sessions that are online; a session that is closing is left out.
  const int count = api.uid_get_sessions(target_uid, 0, &raw_sessions);
  const LogindList sessions(raw_sessions);
  // logind is there, but it gave no list.
  if (count < 0) return true;
  if (count == 0 || sessions == nullptr) return false;
  return std::any_of(sessions.get(), sessions.get() + count,
                     [&api](const char *session) {
                       if (session == nullptr) return true;
                       const int remote = api.session_is_remote(session);
                       if (remote > 0) return true;
                       if (remote < 0 && remote != -ENOENT &&
                           remote != -ENXIO) {
                         return true;
                       }
                       return has_remote_service(api, session);
                     });
}

// The answer when no logind library could be loaded. On a system that runs
// logind this is not "local": the caller can make the load fail, for example
// with a memory limit. Without logind there is no answer, and the service
// name and PAM_RHOST decide alone.
[[nodiscard]] inline bool remote_without_library(const char *state_dir) {
  struct stat state {};
  if (stat(state_dir, &state) == 0) return true;
  // Only "there is no such directory" says that logind is absent. Any other
  // error leaves that open, and then the answer must not be "local".
  return errno != ENOENT && errno != ENOTDIR;
}

// The names of the libraries and the directory are parameters for the tests.
template <typename Libraries>
[[nodiscard]] bool caller_session_is_remote_with(const Libraries &libraries,
                                                 const char *state_dir,
                                                 uid_t target_uid) {
  for (const char *name : libraries) {
    // The library stays loaded. The program around this module may use it
    // too, and unloading it would gain nothing.
    const LogindLibrary library(
        dlopen(name, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE));
    if (library != nullptr) {
      const LogindApi api = load_logind_api(library);
      if (api.complete()) return logind_says_remote(api, target_uid);
    }
  }
  return remote_without_library(state_dir);
}

[[nodiscard]] inline bool caller_session_is_remote(uid_t target_uid) {
  return caller_session_is_remote_with(LOGIND_LIBRARIES, LOGIND_STATE_DIR,
                                       target_uid);
}

} // namespace linuxcampam::pam
