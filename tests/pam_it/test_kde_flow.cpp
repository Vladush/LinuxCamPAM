#include <gtest/gtest.h>
#include <security/pam_appl.h>
#include "../../src/common/ipc_protocol.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <pwd.h>
#include <dlfcn.h>
#include <poll.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>
#include <atomic>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#ifndef PAM_IT_DIR
#error "PAM_IT_DIR must be defined"
#endif

namespace {
// Users that exist only through the lookup below. The daemon can take the
// name of the first. It cannot take the name of the second. The third has
// another UID than the user who runs the tests.
constexpr const char *kLookupUser = "linuxcampam_it_user";
constexpr const char *kSpaceUser = "john smith";
constexpr const char *kOtherUser = "linuxcampam_it_other";
} // namespace

// The PAM module asks getpwnam_r() whether the user exists. The PAM library
// loads the module into this process, and this program is searched first for
// the function (it is linked with exported symbols), so the module calls the
// one below. It knows the two names above, with the IDs of the user who runs
// the tests, and passes every other name on to the C library.
extern "C" int getpwnam_r(const char *name, struct passwd *pwd, char *buf,
                          size_t buflen, struct passwd **result) {
  using Lookup = int (*)(const char *, struct passwd *, char *, size_t,
                         struct passwd **);
  static const auto next_lookup =
      reinterpret_cast<Lookup>(dlsym(RTLD_NEXT, "getpwnam_r")); // NOLINT
  const std::string_view wanted(name);
  if (wanted != kLookupUser && wanted != kSpaceUser && wanted != kOtherUser) {
    if (next_lookup == nullptr) {
      *result = nullptr;
      return ENOENT;
    }
    return next_lookup(name, pwd, buf, buflen, result);
  }
  if (wanted.size() + 1 > buflen) {
    *result = nullptr;
    return ERANGE;
  }
  static char empty[1] = {'\0'};
  std::memcpy(buf, name, wanted.size() + 1);
  *pwd = passwd{};
  pwd->pw_name = buf;
  pwd->pw_passwd = static_cast<char *>(empty);
  pwd->pw_uid = getuid() + (wanted == kOtherUser ? 1U : 0U);
  pwd->pw_gid = getgid();
  pwd->pw_gecos = static_cast<char *>(empty);
  pwd->pw_dir = static_cast<char *>(empty);
  pwd->pw_shell = static_cast<char *>(empty);
  *result = pwd;
  return 0;
}

// We define our own start_confdir for Linux-PAM 1.4+
extern "C" int pam_start_confdir(const char *service_name, const char *user,
                                 const struct pam_conv *pam_conversation,
                                 const char *confdir, pam_handle_t **pamh);

struct ScriptedConversation {
  // One answer for each prompt. Three values stand for something else:
  // "ABORT" is a conversation that fails, "EOF" is success with a NULL
  // response string (misc_conv() at the end of its input), and "NO_ARRAY" is
  // success without a response array.
  std::vector<std::string> responses;
  size_t index = 0;
  int prompts = 0;
  // The text of every prompt, in order.
  std::vector<std::string> prompt_texts{};

  // True when one of the prompts contained this text.
  bool saw_prompt(std::string_view part) const {
    return std::any_of(prompt_texts.begin(), prompt_texts.end(),
                       [part](const std::string &text) {
                         return text.find(part) != std::string::npos;
                       });
  }

  static int conv(int num_msg, const struct pam_message **msg,
                  struct pam_response **resp, void *appdata_ptr) {
    auto *self = static_cast<ScriptedConversation *>(appdata_ptr);
    auto *responses = static_cast<struct pam_response *>(calloc(num_msg, sizeof(struct pam_response))); // NOLINT
    for (int i = 0; i < num_msg; ++i) {
      if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF || msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
        self->prompts++;
        self->prompt_texts.emplace_back(msg[i]->msg != nullptr ? msg[i]->msg : "");
        if (self->index < self->responses.size()) {
          const auto &r = self->responses.at(self->index++);
          if (r == "ABORT") {
            free(responses); // NOLINT
            return PAM_CONV_ERR;
          }
          if (r == "NO_ARRAY") {
            free(responses); // NOLINT
            *resp = nullptr;
            return PAM_SUCCESS;
          }
          if (r != "EOF") {
            responses[i].resp = strdup(r.c_str());
          }
        }
      }
    }
    *resp = responses;
    return PAM_SUCCESS;
  }
};

class FakeDaemon {
public:
  FakeDaemon() : sock(socket(AF_UNIX, SOCK_STREAM, 0)), running(false) {
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::string path = std::string(PAM_IT_DIR) + "/socket";
    strncpy(static_cast<char*>(addr.sun_path), path.c_str(), sizeof(addr.sun_path) - 1);
    if (unlink(static_cast<const char*>(addr.sun_path)) < 0) {}
    if (bind(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {} // NOLINT
    constexpr int max_backlog = 5;
    if (listen(sock, max_backlog) < 0) {}
    running = true;
    t = std::thread(&FakeDaemon::run, this);
  }

  ~FakeDaemon() {
    running = false;
    shutdown(sock, SHUT_RDWR);
    close(sock);
    if (t.joinable()) t.join();
    std::string path = std::string(PAM_IT_DIR) + "/socket";
    if (unlink(path.c_str()) < 0) {}
  }

  FakeDaemon(const FakeDaemon&) = delete;
  FakeDaemon& operator=(const FakeDaemon&) = delete;
  FakeDaemon(FakeDaemon&&) = delete;
  FakeDaemon& operator=(FakeDaemon&&) = delete;

  void set_response(const std::string &r) { response = r; }
  // The daemon reads the request and closes the connection without a reply.
  void set_no_reply() { reply = false; }
  // The daemon answers with these bytes as they are, without a frame.
  void set_raw_reply(const std::string &bytes) { raw_reply = bytes; }
  // The daemon answers only after this time, and not at all when the client
  // has closed the connection before.
  void set_delay(int milliseconds) { delay_ms = milliseconds; }
  int get_requests() const { return requests; }
  // The text of the last request.
  std::string get_last_request() const {
    const std::scoped_lock lock(request_mutex);
    return last_request;
  }

private:
  static constexpr int kIpcTimeoutMs = 2000;

  void answer(int client) const {
    if (delay_ms > 0) {
      pollfd gone{client, POLLRDHUP, 0};
      if (poll(&gone, 1, delay_ms) > 0) return;
    }
    if (!raw_reply.empty()) {
      (void)send(client, raw_reply.data(), raw_reply.size(), MSG_NOSIGNAL);
      return;
    }
    if (reply) {
      linuxcampam::protocol::send_message(client, response, kIpcTimeoutMs);
    }
  }

  void run() {
    while (running) {
      int client = accept(sock, nullptr, nullptr);
      if (client >= 0) {
        requests++;
        std::string req;
        if (linuxcampam::protocol::recv_message(client, req, kIpcTimeoutMs)) {
          {
            const std::scoped_lock lock(request_mutex);
            last_request = req;
          }
          answer(client);
        }
        close(client);
      }
    }
  }

  int sock;
  std::thread t;
  std::atomic<bool> running;
  std::string response = "AUTH_SUCCESS";
  std::atomic<bool> reply{true};
  std::atomic<int> requests{0};
  std::atomic<int> delay_ms{0};
  std::string raw_reply;
  mutable std::mutex request_mutex;
  std::string last_request;
};

#include <filesystem>

class PamIntegrationTest : public ::testing::Test {
protected:
  void SetUp() override {
    std::filesystem::create_directories(std::string(PAM_IT_DIR) + "/etc");
    // Write fake stack to pam_it/etc/kde
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/kde");
    etc << "auth [success=2 default=ignore] " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
    etc << "auth [success=1 default=ignore] " << PAM_IT_DIR << "/modules/pam_fake_unix.so\n";
    etc << "auth requisite pam_deny.so\n";
    etc << "auth required  pam_permit.so\n";
    etc << "auth optional  " << PAM_IT_DIR << "/modules/pam_kwallet5.so\n";
    etc.close();
  }

  void TearDown() override {
    set_logind(nullptr, nullptr);
    unsetenv("FAKE_LOGIND_ASKED");
  }

  // What the fake logind library answers, see fake_logind.cpp. own: the
  // session of this process; of_user: the online session of the user;
  // own_class: the class of the own session. Null means that there is none,
  // and for the class that it is "user".
  static void set_logind(const char *own, const char *of_user,
                         const char *own_class = nullptr) {
    set_or_unset("FAKE_LOGIND_OWN", own);
    set_or_unset("FAKE_LOGIND_USER", of_user);
    set_or_unset("FAKE_LOGIND_CLASS", own_class);
  }

  static void set_or_unset(const char *name, const char *value) {
    if (value != nullptr) {
      setenv(name, value, 1);
    } else {
      unsetenv(name);
    }
  }

  // The face module alone: pam_authenticate() returns what the module returns.
  static void write_face_only_stack() {
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/face_only");
    etc << "auth [success=done default=die] " << PAM_IT_DIR
        << "/modules/pam_linuxcampam_it.so no_welcome\n";
  }

  static void write_sudo_stack() { write_stack("sudo"); }

  // The face module first and the password module after it.
  static void write_stack(const std::string &service) {
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/" + service);
    etc << "auth [success=2 default=ignore] " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
    etc << "auth [success=1 default=ignore] " << PAM_IT_DIR << "/modules/pam_fake_unix.so\n";
    etc << "auth requisite pam_deny.so\n";
    etc << "auth required  pam_permit.so\n";
  }

  void write_config(const std::string &kde_lockscreen, const std::string &extra = "",
                    uid_t min_uid = 0) {
    std::ofstream cfg(std::string(PAM_IT_DIR) + "/config.ini");
    cfg << "[Security]\nkde_lockscreen=" << kde_lockscreen
        << "\nmin_uid=" << min_uid << "\n" << extra;
  }

  void remove_kwallet_rule() {
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/kde");
    etc << "auth [success=2 default=ignore] " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
    etc << "auth [success=1 default=ignore] " << PAM_IT_DIR << "/modules/pam_fake_unix.so\n";
    etc << "auth requisite pam_deny.so\n";
    etc << "auth required  pam_permit.so\n";
  }

  static std::string current_user() {
    const struct passwd *pw = getpwuid(getuid());
    return pw ? pw->pw_name : "testuser";
  }

  // user_name: the user to authenticate; empty for the user who runs the test.
  int run_pam(ScriptedConversation &conv_data, const char *service = "kde",
              const char *ruser = nullptr, const std::string &user_name = "",
              const char *rhost = nullptr) {
    pam_handle_t *pamh = nullptr;
    struct pam_conv conv = {ScriptedConversation::conv, &conv_data};
    std::string confdir = std::string(PAM_IT_DIR) + "/etc";
    const std::string user = user_name.empty() ? current_user() : user_name;

    if (pam_start_confdir(service, user.c_str(), &conv, confdir.c_str(), &pamh) != PAM_SUCCESS) {
      return -1;
    }
    if (ruser != nullptr && pam_set_item(pamh, PAM_RUSER, ruser) != PAM_SUCCESS) {
      pam_end(pamh, PAM_SYSTEM_ERR);
      return -1;
    }
    if (rhost != nullptr && pam_set_item(pamh, PAM_RHOST, rhost) != PAM_SUCCESS) {
      pam_end(pamh, PAM_SYSTEM_ERR);
      return -1;
    }
    int ret = pam_authenticate(pamh, 0);
    const char *env = pam_getenv(pamh, "FAKE_KWALLET");
    last_kwallet_env = env ? env : "";
    pam_end(pamh, ret);
    return ret;
  }
  public:
  std::string last_kwallet_env;
};

TEST_F(PamIntegrationTest, AutoSingleEnterFaceSuccess) {
  write_config("auto");
  FakeDaemon d;
  ScriptedConversation c{{"", "secret"}}; // first prompt gets empty
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(c.prompts, 1);
  EXPECT_EQ(last_kwallet_env, "empty");
}

TEST_F(PamIntegrationTest, LegacyReproducesSecondPrompt) {
  write_config("legacy");
  FakeDaemon d;
  ScriptedConversation c{{"", "secret"}};
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(c.prompts, 1); // second prompt triggered by kwallet
  EXPECT_EQ(last_kwallet_env, "prompted");
}

TEST_F(PamIntegrationTest, AutoWithoutKwalletRuleIsLegacy) {
  write_config("auto");
  remove_kwallet_rule();
  FakeDaemon d;
  ScriptedConversation c{{"", "secret"}};
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(last_kwallet_env, ""); // No kwallet rule
  EXPECT_EQ(c.prompts, 0);

}

TEST_F(PamIntegrationTest, TypedPassword) {
  write_config("single_enter");
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0); // never queried daemon because we provided non-empty password
  EXPECT_EQ(last_kwallet_env, "password");
}

TEST_F(PamIntegrationTest, WrongPassword) {
  write_config("single_enter");
  FakeDaemon d;
  ScriptedConversation c{{"wrong"}};
  EXPECT_EQ(run_pam(c), PAM_AUTH_ERR);
  EXPECT_EQ(d.get_requests(), 0);
}

TEST_F(PamIntegrationTest, FaceFailFallsBackToPassword) {
  write_config("single_enter");
  FakeDaemon d;
  d.set_response("AUTH_FAILED");
  ScriptedConversation c{{"", "secret"}}; // first is empty to trigger face auth, it fails, so it falls back to unix prompt
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(last_kwallet_env, "password");
}

TEST_F(PamIntegrationTest, CancelledConfirmation) {
  write_config("single_enter");
  FakeDaemon d;
  ScriptedConversation c{{"ABORT"}};
  EXPECT_NE(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
}

TEST_F(PamIntegrationTest, MissingAnswerIsNotAConfirmation) {
  // In this stack "service not available" is ignored and pam_permit decides;
  // any other failure of the face module ends the stack with its own code.
  {
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/no_answer");
    etc << "auth [success=done authinfo_unavail=ignore default=die] "
        << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
    etc << "auth required pam_permit.so\n";
  }
  write_config("legacy");

  // The end of the input: success with a NULL response string.
  {
    FakeDaemon d;
    ScriptedConversation c{{"EOF"}};
    EXPECT_EQ(run_pam(c, "no_answer"), PAM_AUTH_ERR);
    EXPECT_EQ(d.get_requests(), 0);
    EXPECT_TRUE(c.saw_prompt("Press <Enter>"));
  }
  // Success without a response array.
  {
    FakeDaemon d;
    ScriptedConversation c{{"NO_ARRAY"}};
    EXPECT_EQ(run_pam(c, "no_answer"), PAM_AUTH_ERR);
    EXPECT_EQ(d.get_requests(), 0);
    EXPECT_TRUE(c.saw_prompt("Press <Enter>"));
  }
  // The control: Enter on an empty line is a confirmation.
  {
    FakeDaemon d;
    ScriptedConversation c{{""}};
    EXPECT_EQ(run_pam(c, "no_answer"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 1);
  }
}

TEST_F(PamIntegrationTest, MissingAnswerFallsBackToPassword) {
  write_config("single_enter");
  FakeDaemon d;
  // Nobody answers the face prompt. The daemon would accept the face, but it
  // is not asked; the password module prompts next and decides.
  ScriptedConversation c{{"EOF", "secret"}};
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 2);
  EXPECT_EQ(last_kwallet_env, "password");
}

TEST_F(PamIntegrationTest, NonKdeServiceUntouched) {
  write_config("single_enter");
  FakeDaemon d;
  // Write a sudo config for test
  std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/sudo");
  etc << "auth [success=2 default=ignore] " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
  etc << "auth [success=1 default=ignore] " << PAM_IT_DIR << "/modules/pam_fake_unix.so\n";
  etc << "auth requisite pam_deny.so\n";
  etc << "auth required  pam_permit.so\n";
  etc << "auth optional  " << PAM_IT_DIR << "/modules/pam_kwallet5.so\n";
  etc.close();

  // sudo is NOT exempt by default
  ScriptedConversation c{{"", "secret"}};
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  // because single_enter only affects kde, sudo still behaves as legacy: face success but no empty token for kwallet
  EXPECT_EQ(last_kwallet_env, "prompted");
}

TEST_F(PamIntegrationTest, KdeFaceServiceScansWithoutAPrompt) {
  write_config("auto");
  std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/kde-face");
  etc << "auth required " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so\n";
  etc.close();

  FakeDaemon d;
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "kde-face"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
  d.set_response("AUTH_FAIL");
  EXPECT_NE(run_pam(c, "kde-face"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 2);
  EXPECT_EQ(c.prompts, 0);
}

TEST_F(PamIntegrationTest, KdeFaceServiceStaysLockedWithoutAScan) {
  std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/kde-face");
  etc << "auth required " << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so\n";
  etc.close();
  ScriptedConversation c;

  // The daemon is not running.
  write_config("auto");
  EXPECT_NE(run_pam(c, "kde-face"), PAM_SUCCESS);

  // The module returns PAM_IGNORE, and nothing else in the service decides.
  std::ofstream cfg(std::string(PAM_IT_DIR) + "/config.ini");
  cfg << "[Security]\nmin_uid=4294967\n";
  cfg.close();
  FakeDaemon d;
  EXPECT_NE(run_pam(c, "kde-face"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
}

TEST_F(PamIntegrationTest, ExplicitListWithKde) {
  write_config("single_enter", "confirmation_exempt_services=kde\n");
  FakeDaemon d;
  // No confirmation prompt, daemon scanned immediately
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c), PAM_SUCCESS);
  EXPECT_EQ(last_kwallet_env, "empty");
}

TEST_F(PamIntegrationTest, RequestFromAnotherUserSkipsFace) {
  write_config("single_enter");
  FakeDaemon d;
  // "nobody" stands for a different user who started su for the target. A
  // name that does not resolve is treated the same way.
  const char *other = current_user() == "nobody" ? "daemon" : "nobody";
  // No confirmation prompt and no daemon request: only the password prompt.
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "kde", other), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1);
  EXPECT_EQ(last_kwallet_env, "password");
}

TEST_F(PamIntegrationTest, RequestFromTheSameUserStillUsesFace) {
  write_config("single_enter");
  FakeDaemon d;
  const std::string self = current_user();
  ScriptedConversation c{{"", "secret"}};
  EXPECT_EQ(run_pam(c, "kde", self.c_str()), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
}

// --- sudo inside a remote session ---
// The confirmation prompt is off, so every request that is allowed reaches the
// daemon at once and is counted.

TEST_F(PamIntegrationTest, SudoInsideARemoteSessionSkipsFace) {
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  set_logind("remote", nullptr);
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1); // the password
}

TEST_F(PamIntegrationTest, SudoOutsideASessionSkipsFaceWhileTheUserIsRemote) {
  // `systemd-run --user sudo` typed in an SSH session: the process itself is
  // in no session.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  set_logind(nullptr, "remote");
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1);
}

TEST_F(PamIntegrationTest, SudoInsideALocalSessionUsesFace) {
  // Also while the same user has a remote session open somewhere else.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  set_logind("local", "remote");
  FakeDaemon d;
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
  EXPECT_EQ(c.prompts, 0);
}

TEST_F(PamIntegrationTest, SudoInACronSessionSkipsFaceWhileTheUserIsRemote) {
  // A cron or at job can have a session of its own, which logind calls
  // local. Started by somebody who is logged in over SSH, it must not count
  // as a local login.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  set_logind("local", "remote", "background");
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1);
}

TEST_F(PamIntegrationTest, SudoInASessionWithoutASeatSkipsFaceWhileTheUserIsRemote) {
  // The session of such a job can also have the class of a login of a
  // person. It has no seat, and only a login at the machine has one.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  set_logind("job", "remote");
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1);
}

TEST_F(PamIntegrationTest, LogindIsAskedAboutTheTargetUser) {
  // The sessions that count are those of the user who is to be authenticated,
  // not those of the user who runs the program: sudo and su run as root.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  unsetenv("FAKE_LOGIND_ASKED");
  FakeDaemon d;
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "sudo", nullptr, kOtherUser), PAM_SUCCESS);
  const char *asked = getenv("FAKE_LOGIND_ASKED");
  ASSERT_NE(asked, nullptr);
  EXPECT_EQ(std::to_string(getuid() + 1U), asked);
}

TEST_F(PamIntegrationTest, AllowRemoteSessionsCoversTheLogindCheck) {
  write_config("legacy",
               "require_confirmation=false\nallow_remote_sessions=true\n");
  write_sudo_stack();
  set_logind("remote", "remote");
  FakeDaemon d;
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "sudo"), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
}

// --- A reply that is not about the face ---

TEST_F(PamIntegrationTest, RefusedRequestIsServiceUnavailableNotAuthError) {
  // This stack tells the two results apart: "service not available" is
  // ignored and the next module decides; any other failure ends the stack.
  {
    std::ofstream etc(std::string(PAM_IT_DIR) + "/etc/refusal");
    etc << "auth [success=done authinfo_unavail=ignore default=die] "
        << PAM_IT_DIR << "/modules/pam_linuxcampam_it.so no_welcome\n";
    etc << "auth required pam_permit.so\n";
  }
  write_config("legacy");

  // The daemon did not take the request, for example because of its rate
  // limit. Nobody failed an authentication.
  {
    FakeDaemon d;
    d.set_response("ERROR Rate limited");
    ScriptedConversation c{{""}};
    EXPECT_EQ(run_pam(c, "refusal"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 1);
  }
  // The daemon closed the connection without a reply, as it does for a
  // client over its connection limit or of another protocol version.
  {
    FakeDaemon d;
    d.set_no_reply();
    ScriptedConversation c{{""}};
    EXPECT_EQ(run_pam(c, "refusal"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 1);
  }
  // A face that did not match stays an authentication error.
  {
    FakeDaemon d;
    d.set_response("AUTH_FAIL");
    ScriptedConversation c{{""}};
    EXPECT_EQ(run_pam(c, "refusal"), PAM_AUTH_ERR);
    EXPECT_EQ(d.get_requests(), 1);
  }
}

// --- Requests that must not reach the daemon ---

TEST_F(PamIntegrationTest, RequestFromAnotherHostSkipsFace) {
  // The fake logind knows no session here, so only PAM_RHOST and the name of
  // the service can say that a request is remote.
  write_config("legacy", "require_confirmation=false\n");
  write_sudo_stack();
  {
    FakeDaemon d;
    ScriptedConversation c{{"secret"}};
    EXPECT_EQ(run_pam(c, "sudo", nullptr, "", "203.0.113.7"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 0);
    EXPECT_EQ(c.prompts, 1); // the password
  }
  // The control: this machine under the name that some programs set.
  {
    FakeDaemon d;
    ScriptedConversation c;
    EXPECT_EQ(run_pam(c, "sudo", nullptr, "", "localhost"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 1);
    EXPECT_EQ(c.prompts, 0);
  }
  // sshd is remote also when it names no host.
  write_stack("sshd");
  {
    FakeDaemon d;
    ScriptedConversation c{{"secret"}};
    EXPECT_EQ(run_pam(c, "sshd"), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 0);
    EXPECT_EQ(c.prompts, 1);
  }
}

TEST_F(PamIntegrationTest, UserBelowMinUidSkipsFace) {
  // The user of the lookup has the UID of the user who runs the tests.
  write_config("legacy", "require_confirmation=false\n", getuid() + 1U);
  write_sudo_stack();
  {
    FakeDaemon d;
    ScriptedConversation c{{"secret"}};
    EXPECT_EQ(run_pam(c, "sudo", nullptr, kLookupUser), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 0);
    EXPECT_EQ(c.prompts, 1);
  }
  // A UID that is equal to the limit is allowed. For root the limit is then
  // 0, which turns the check off.
  write_config("legacy", "require_confirmation=false\n", getuid());
  {
    FakeDaemon d;
    ScriptedConversation c;
    EXPECT_EQ(run_pam(c, "sudo", nullptr, kLookupUser), PAM_SUCCESS);
    EXPECT_EQ(d.get_requests(), 1);
    EXPECT_EQ(c.prompts, 0);
  }
}

TEST_F(PamIntegrationTest, UnknownUserIsRefused) {
  write_config("legacy", "require_confirmation=false\n");
  write_face_only_stack();
  FakeDaemon d;
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "face_only", nullptr, "linuxcampam_it_nobody"),
            PAM_USER_UNKNOWN);
  EXPECT_EQ(d.get_requests(), 0);
}

TEST_F(PamIntegrationTest, RequestNamesTheUserToAuthenticate) {
  write_config("legacy", "require_confirmation=false\n");
  write_face_only_stack();
  FakeDaemon d;
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "face_only", nullptr, kLookupUser), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
  EXPECT_EQ(d.get_last_request(), std::string("AUTH_REQUEST ") + kLookupUser);
}

// --- A daemon that is absent, talks nonsense or hangs ---

TEST_F(PamIntegrationTest, MissingDaemonIsServiceUnavailable) {
  write_config("legacy", "require_confirmation=false\n");
  write_face_only_stack();
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "face_only"), PAM_AUTHINFO_UNAVAIL);
}

TEST_F(PamIntegrationTest, OnlyTheExactSuccessReplyIsASuccess) {
  write_config("legacy", "require_confirmation=false\n");
  write_face_only_stack();
  for (const char *reply :
       {"AUTH_SUCCESSFUL", "AUTH_SUCCESS ", "auth_success", "garbage", ""}) {
    SCOPED_TRACE(reply);
    FakeDaemon d;
    d.set_response(reply);
    ScriptedConversation c;
    EXPECT_EQ(run_pam(c, "face_only"), PAM_AUTH_ERR);
    EXPECT_EQ(d.get_requests(), 1);
  }
  // The right words, but not in a frame of the protocol.
  {
    FakeDaemon d;
    d.set_raw_reply("AUTH_SUCCESS");
    ScriptedConversation c;
    EXPECT_EQ(run_pam(c, "face_only"), PAM_AUTHINFO_UNAVAIL);
    EXPECT_EQ(d.get_requests(), 1);
  }
}

TEST_F(PamIntegrationTest, HangingDaemonDoesNotHoldTheLogin) {
  // The module waits for the timeout of the config and four seconds more. The
  // daemon would accept the face, but only long after that.
  constexpr int kMuchLaterMs = 60000;
  write_config("legacy",
               "require_confirmation=false\n[Auth]\ntimeout_ms=1\n");
  write_face_only_stack();
  FakeDaemon d;
  d.set_delay(kMuchLaterMs);
  ScriptedConversation c;
  EXPECT_EQ(run_pam(c, "face_only"), PAM_AUTHINFO_UNAVAIL);
  EXPECT_EQ(d.get_requests(), 1);
}

// --- A user name that the daemon cannot take ---

TEST_F(PamIntegrationTest, UserOfTheTestLookupUsesFace) {
  // The control for the next test. This user exists only in the lookup of
  // this program. If the module did not use that lookup, it would not know
  // the user and would never ask the daemon, and the next test would pass
  // for the wrong reason.
  write_config("single_enter");
  FakeDaemon d;
  ScriptedConversation c{{"", "secret"}};
  EXPECT_EQ(run_pam(c, "kde", nullptr, kLookupUser), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 1);
  EXPECT_TRUE(c.saw_prompt("Press <Enter>"));
}

TEST_F(PamIntegrationTest, NameWithASpaceIsSkippedBeforeThePrompt) {
  write_config("single_enter");
  FakeDaemon d;
  // The daemon cannot take this name. Only the password module asks: no
  // prompt for a face login that cannot happen, and no request to the daemon.
  ScriptedConversation c{{"secret"}};
  EXPECT_EQ(run_pam(c, "kde", nullptr, kSpaceUser), PAM_SUCCESS);
  EXPECT_EQ(d.get_requests(), 0);
  EXPECT_EQ(c.prompts, 1);
  EXPECT_FALSE(c.saw_prompt("Press <Enter>"));
  EXPECT_EQ(last_kwallet_env, "password");
}
