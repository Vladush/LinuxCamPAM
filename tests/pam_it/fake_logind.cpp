// Stands in for libsystemd in the PAM integration test. Environment variables
// hold the answers:
//   FAKE_LOGIND_OWN    the session of the calling process
//   FAKE_LOGIND_CLASS  the class of that session; "user" when unset
//   FAKE_LOGIND_USER   the one online session of the user
// Unset means that there is none, as in a container. A session named "remote"
// is remote. A session named "job" has no seat, like that of an at job; every
// other session has one. FAKE_LOGIND_ASKED is set to the UID that the module
// asked about.
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/types.h>
#include <unistd.h>

extern "C" {
int sd_pid_get_session(pid_t pid, char **session) {
  const char *own = std::getenv("FAKE_LOGIND_OWN");
  if (pid != 0 || own == nullptr) return -ENODATA;
  *session = strdup(own);
  return *session != nullptr ? 0 : -ENOMEM;
}

int sd_session_is_remote(const char *session) {
  return std::strcmp(session, "remote") == 0 ? 1 : 0;
}

int sd_session_get_service(const char *, char **service) {
  *service = strdup("login");
  return *service != nullptr ? 0 : -ENOMEM;
}

int sd_session_get_class(const char *, char **session_class) {
  const char *value = std::getenv("FAKE_LOGIND_CLASS");
  *session_class = strdup(value != nullptr ? value : "user");
  return *session_class != nullptr ? 0 : -ENOMEM;
}

int sd_session_get_seat(const char *session, char **seat) {
  if (std::strcmp(session, "job") == 0) return -ENODATA;
  *seat = strdup("seat0");
  return *seat != nullptr ? 0 : -ENOMEM;
}

int sd_uid_get_sessions(uid_t uid, int require_active, char ***sessions) {
  setenv("FAKE_LOGIND_ASKED", std::to_string(uid).c_str(), 1);
  const char *name = std::getenv("FAKE_LOGIND_USER");
  if (name == nullptr || uid != getuid() || require_active != 0) return 0;
  auto **list = static_cast<char **>(calloc(2, sizeof(char *)));
  if (list == nullptr) return -ENOMEM;
  list[0] = strdup(name);
  if (list[0] == nullptr) {
    free(list);
    return -ENOMEM;
  }
  *sessions = list;
  return 1;
}
}
