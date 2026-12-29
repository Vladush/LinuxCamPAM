#include "../src/pam/caller_identity.hpp"
#include "../src/pam/pam_config.hpp"
#include "../src/pam/remote_session.hpp"
#include "../src/pam/logind_session.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

class PamConfigTest : public ::testing::Test {
protected:
  PamConfig loadConfig(const std::string &content) {
    PamConfigState state;
    std::stringstream ss(content);
    std::string line;
    while (std::getline(ss, line)) {
      process_pam_config_line(line, state);
    }
    return resolve_pam_config(state);
  }
};

TEST_F(PamConfigTest, DefaultValueWhenEmpty) {
  auto config = loadConfig("");
  EXPECT_EQ(config.min_uid, linuxcampam::DEFAULT_MIN_UID);
}

TEST_F(PamConfigTest, DefaultValueWhenKeyMissing) {
  auto config = loadConfig("[General]\nfoo=bar");
  EXPECT_EQ(config.min_uid, linuxcampam::DEFAULT_MIN_UID);
}

TEST_F(PamConfigTest, SecurityPriorityPrecedence) {
  // [Security] section should always override [General]
  auto config = loadConfig(R"(
[General]
min_uid = 500
[Security]
min_uid = 2000
    )");
  EXPECT_EQ(config.min_uid, 2000);
}

TEST_F(PamConfigTest, SecurityPriorityPrecedenceReverseOrder) {
  // Order shouldn't matter; [Security] still wins
  auto config = loadConfig(R"(
[Security]
min_uid = 2000
[General]
min_uid = 500
    )");
  EXPECT_EQ(config.min_uid, 2000);
}

TEST_F(PamConfigTest, FirstFoundFallback) {
  // If no [Security] section, take the first valid entry
  auto config = loadConfig(R"(
[General]
min_uid = 500
[Other]
min_uid = 300
    )");
  EXPECT_EQ(config.min_uid, 500);
}

TEST_F(PamConfigTest, WhitespaceHandling) {
  auto config = loadConfig("min_uid =  1234  ");
  EXPECT_EQ(config.min_uid, 1234);
}

TEST_F(PamConfigTest, InvalidNumbersAreRejected) {
  EXPECT_THROW(loadConfig("min_uid = abc"), std::invalid_argument);
}

TEST_F(PamConfigTest, DuplicateKeysAreRejected) {
  // Both values are valid on their own, so only the duplicate can be the
  // reason for the exception.
  EXPECT_THROW(loadConfig(R"(
min_uid = 1000
min_uid = 500
)"), std::invalid_argument);
}

TEST_F(PamConfigTest, CommentsIgnored) {
  auto config = loadConfig(R"(
; min_uid = 500
# min_uid = 600
min_uid = 1000
)");
  EXPECT_EQ(config.min_uid, 1000);
}

TEST_F(PamConfigTest, NegativeNumbersAreRejected) {
  EXPECT_THROW(loadConfig("min_uid = -5"), std::invalid_argument);
}

TEST_F(PamConfigTest, ExplicitZeroAllowed) {
  // 0 explicitly disables the check
  auto config = loadConfig("min_uid = 0");
  EXPECT_EQ(config.min_uid, 0U);
}

#ifndef DISABLE_WELCOME_MESSAGE
TEST_F(PamConfigTest, WelcomeDefaults) {
  auto config = loadConfig("");
  EXPECT_TRUE(config.show_welcome);
  EXPECT_EQ(config.welcome_message, "LinuxCamPAM: Welcome, %u!");
}

TEST_F(PamConfigTest, WelcomeMessageParsing) {
  auto config = loadConfig(R"(
[Security]
show_welcome = false
welcome_message = "Hello, %u!"
)");
  EXPECT_FALSE(config.show_welcome);
  EXPECT_EQ(config.welcome_message, "Hello, %u!");
}

TEST_F(PamConfigTest, WelcomeMessageUnquoted) {
  auto config = loadConfig(R"(
[Security]
welcome_message = Hello World
)");
  EXPECT_EQ(config.welcome_message, "Hello World");
}

TEST_F(PamConfigTest, WelcomeMessagePrecedence) {
  auto config = loadConfig(R"(
show_welcome = true
welcome_message = "Default"

[Security]
show_welcome = false
welcome_message = "Security"
)");
  EXPECT_FALSE(config.show_welcome);
  EXPECT_EQ(config.welcome_message, "Security");
}

TEST_F(PamConfigTest, ApostropheInAWordIsNotAQuote) {
  // An error here would turn face authentication off for every login.
  EXPECT_EQ(loadConfig("welcome_message = It's you ; don't show this")
                .welcome_message,
            "It's you");
  EXPECT_EQ(loadConfig("welcome_message = \"It's #1\"").welcome_message,
            "It's #1");
  EXPECT_EQ(loadConfig("welcome_message = Say 'a; b' now").welcome_message,
            "Say 'a; b' now");
  EXPECT_THROW(loadConfig("welcome_message = Say 'a; b"),
               std::invalid_argument);
}

TEST_F(PamConfigTest, InvalidShowWelcomeKeepsTheDefault) {
  // The key is cosmetic. A typo in it must not throw, because a throw turns
  // face authentication off for every login.
  PamConfig config;
  EXPECT_NO_THROW(config = loadConfig("[Security]\nshow_welcome = maybe\n"));
  EXPECT_TRUE(config.show_welcome);
  // A key that decides about security still fails closed.
  EXPECT_THROW(loadConfig("[Security]\nrequire_confirmation = maybe\n"),
               std::invalid_argument);
}
#endif

TEST_F(PamConfigTest, RequireConfirmationDefaults) {
  auto config = loadConfig("");
  EXPECT_TRUE(config.require_confirmation);
  EXPECT_EQ(config.confirmation_exempt_services.size(), 11);
  EXPECT_EQ(config.confirmation_exempt_services.at(0), "gdm-password");
}

TEST_F(PamConfigTest, RequireConfirmationParsing) {
  auto config = loadConfig(R"(
[Security]
require_confirmation = false
confirmation_exempt_services = sshd,su
)");
  EXPECT_FALSE(config.require_confirmation);
  ASSERT_EQ(config.confirmation_exempt_services.size(), 2);
  EXPECT_EQ(config.confirmation_exempt_services.at(0), "sshd");
  EXPECT_EQ(config.confirmation_exempt_services.at(1), "su");
}

TEST_F(PamConfigTest, RequireConfirmationPrecedence) {
  auto config = loadConfig(R"(
require_confirmation = true
confirmation_exempt_services = "none"

[Security]
require_confirmation = false
confirmation_exempt_services = sudo,login
)");
  EXPECT_FALSE(config.require_confirmation);
  ASSERT_EQ(config.confirmation_exempt_services.size(), 2);
  EXPECT_EQ(config.confirmation_exempt_services.at(0), "sudo");
  EXPECT_EQ(config.confirmation_exempt_services.at(1), "login");
}

TEST_F(PamConfigTest, KdeLockscreenDefaultsToAuto) {
  auto config = loadConfig("");
  EXPECT_EQ(config.kde_lockscreen, KdeLockscreenMode::Auto);
  EXPECT_FALSE(config.kde_lockscreen_invalid);
}

TEST_F(PamConfigTest, KdeLockscreenParsesAllValues) {
  EXPECT_EQ(loadConfig("kde_lockscreen = auto").kde_lockscreen, KdeLockscreenMode::Auto);
  EXPECT_EQ(loadConfig("kde_lockscreen = single_enter").kde_lockscreen, KdeLockscreenMode::SingleEnter);
  EXPECT_EQ(loadConfig("kde_lockscreen = legacy").kde_lockscreen, KdeLockscreenMode::Legacy);
}

TEST_F(PamConfigTest, KdeLockscreenQuotedValue) {
  EXPECT_EQ(loadConfig("kde_lockscreen = \"single_enter\"").kde_lockscreen, KdeLockscreenMode::SingleEnter);
}

TEST_F(PamConfigTest, KdeLockscreenInvalidFallsBackToLegacy) {
  auto config = loadConfig("kde_lockscreen = invalid_mode");
  EXPECT_EQ(config.kde_lockscreen, KdeLockscreenMode::Legacy);
  EXPECT_TRUE(config.kde_lockscreen_invalid);
}

TEST_F(PamConfigTest, KdeLockscreenInlineCommentIsValid) {
  auto config = loadConfig("kde_lockscreen = auto ; comment");
  EXPECT_EQ(config.kde_lockscreen, KdeLockscreenMode::Auto);
  EXPECT_FALSE(config.kde_lockscreen_invalid);
}

TEST_F(PamConfigTest, ExemptListDefaultIsNotExplicit) {
  auto config = loadConfig("");
  EXPECT_FALSE(config.exempt_services_explicit);
}

TEST_F(PamConfigTest, ExemptListSetIsExplicit) {
  auto config = loadConfig("confirmation_exempt_services = sudo");
  EXPECT_TRUE(config.exempt_services_explicit);
}

TEST_F(PamConfigTest, EmptyExemptListIsExplicit) {
  auto config = loadConfig("confirmation_exempt_services = ");
  EXPECT_TRUE(config.exempt_services_explicit);
  EXPECT_TRUE(config.confirmation_exempt_services.empty());
}

TEST_F(PamConfigTest, SecuritySectionWinsForKdeLockscreen) {
  auto config = loadConfig(R"(
kde_lockscreen = legacy

[Security]
kde_lockscreen = single_enter
)");
  EXPECT_EQ(config.kde_lockscreen, KdeLockscreenMode::SingleEnter);
}

TEST_F(PamConfigTest, DefaultExemptListContents) {
  auto config = loadConfig("");
  const auto& list = config.confirmation_exempt_services;
  ASSERT_EQ(list.size(), 11);
  EXPECT_EQ(list.at(0), "gdm-password");
  EXPECT_EQ(list.at(1), "sddm");
  EXPECT_EQ(list.at(2), "lightdm");
  EXPECT_EQ(list.at(3), "login");
  EXPECT_EQ(list.at(4), "swaylock");
  EXPECT_EQ(list.at(5), "i3lock");
  EXPECT_EQ(list.at(6), "xscreensaver");
  EXPECT_EQ(list.at(7), "kscreenlocker");
  EXPECT_EQ(list.at(8), "kde");
  EXPECT_EQ(list.at(9), "kde-face");
  EXPECT_EQ(list.at(10), "systemd-user");
}

TEST_F(PamConfigTest, SectionAndKeyNamesIgnoreTheCase) {
  const auto config = loadConfig("[security]\nMin_UID = 2000\n"
                                 "CONFIRMATION_exempt_services =\n");
  EXPECT_EQ(config.min_uid, 2000U);
  EXPECT_TRUE(config.confirmation_exempt_services.empty());
}

TEST_F(PamConfigTest, SettingNamesComeFromTheReadingCode) {
  const auto names = pam_setting_names();
  for (const char *expected :
       {"Security.require_confirmation", "Auth.allow_remote_sessions",
        "General.min_uid", "kde_lockscreen"}) {
    EXPECT_NE(std::find(names.begin(), names.end(), expected), names.end())
        << expected;
  }
}

TEST_F(PamConfigTest, RejectsMalformedSyntax) {
  EXPECT_THROW(loadConfig("[Security\nrequire_confirmation=false"), std::invalid_argument);
}

TEST_F(PamConfigTest, UnreadableFileIsRefusedAndTheMessageNamesTheMode) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root can read a file of any mode";
  }
  std::string path = "/tmp/linuxcampam-pam-config-XXXXXX";
  const int fd = mkstemp(path.data());
  ASSERT_GE(fd, 0);
  close(fd);
  ASSERT_EQ(chmod(path.c_str(), 0), 0);

  // A screen locker sees this for a file with mode 0600. The module must not
  // go on with defaults, and the log must say what to do.
  std::string message;
  try {
    (void)load_pam_config(path.c_str());
  } catch (const std::invalid_argument &error) {
    message = error.what();
  }
  (void)unlink(path.c_str());
  EXPECT_NE(message.find("0644"), std::string::npos) << message;
  EXPECT_NE(message.find(path), std::string::npos) << message;
}

TEST_F(PamConfigTest, AuthTimeoutMatchesDaemonPrecedence) {
  EXPECT_EQ(loadConfig("[General]\ntimeout_ms=7000\n[Auth]\ntimeout_ms=10000").auth_timeout_ms, 10000);
  EXPECT_EQ(loadConfig("[Auth]\ntimeout_ms=10000\n[General]\ntimeout_ms=7000").auth_timeout_ms, 10000);
  EXPECT_EQ(loadConfig("[General]\ntimeout_ms=invalid\n[Auth]\ntimeout_ms=9000").auth_timeout_ms, 9000);
  EXPECT_THROW(loadConfig("[Auth]\ntimeout_ms=0"), std::invalid_argument);
}

TEST_F(PamConfigTest, AllowRemoteSessionsDefaultsOff) {
  EXPECT_FALSE(loadConfig("").allow_remote_sessions);
  EXPECT_TRUE(loadConfig("[Security]\nallow_remote_sessions = true").allow_remote_sessions);
  EXPECT_FALSE(loadConfig("[Security]\nallow_remote_sessions = bogus").allow_remote_sessions);
}

TEST(RemoteSessionTest, RemoteOnlyServicesAreRemote) {
  using linuxcampam::pam::is_remote_session;
  EXPECT_TRUE(is_remote_session("sshd", "", "mybox"));
  EXPECT_TRUE(is_remote_session("sshd", "127.0.0.1", "mybox"));
  EXPECT_TRUE(is_remote_session("remote", "", "mybox"));
  EXPECT_TRUE(is_remote_session("cockpit", "", "mybox"));
  EXPECT_TRUE(is_remote_session("xrdp-sesman", "", "mybox"));
}

TEST(RemoteSessionTest, ForeignRhostIsRemote) {
  using linuxcampam::pam::is_remote_session;
  EXPECT_TRUE(is_remote_session("login", "203.0.113.7", "mybox"));
  EXPECT_TRUE(is_remote_session("sudo", "attacker.example", "mybox"));
  EXPECT_TRUE(is_remote_session("sudo", "mybox.example", "mybox"));
  EXPECT_TRUE(is_remote_session("sudo", "otherhost", ""));
}

TEST(RemoteSessionTest, LocalSessionsAreNotRemote) {
  using linuxcampam::pam::is_remote_session;
  EXPECT_FALSE(is_remote_session("sudo", "", "mybox"));
  EXPECT_FALSE(is_remote_session("sudo", "mybox", "mybox"));
  EXPECT_FALSE(is_remote_session("gdm-password", "", "mybox"));
  EXPECT_FALSE(is_remote_session("login", "localhost", "mybox"));
  EXPECT_FALSE(is_remote_session("su", "127.0.0.1", "mybox"));
  EXPECT_FALSE(is_remote_session("su", "::1", "mybox"));
  EXPECT_FALSE(is_remote_session("", "", ""));
}

namespace {
constexpr uid_t kLogindUser = 1000;

// Stands in for logind. The name of a session says what it is.
struct FakeLogind {
  static inline std::string own; // empty: the process is in no session
  static inline std::vector<std::string> of_user;
  static inline bool list_fails = false; // logind gives no list of sessions

  static int pid_get_session(pid_t pid, char **session) {
    if (pid != 0 || own.empty()) return -ENODATA;
    *session = strdup(own.c_str());
    return 0;
  }

  static int session_is_remote(const char *session) {
    const std::string_view name(session);
    if (name == "gone") return -ENXIO;
    if (name == "err") return -EIO;
    return (name == "remote" || name == "remote-cron") ? 1 : 0;
  }

  static int session_get_service(const char *session, char **service) {
    const std::string_view name(session);
    if (name == "no-service") return -ENODATA;
    *service = strdup(name == "ssh-loopback" ? "sshd" : "gdm-password");
    return 0;
  }

  static int session_get_class(const char *session, char **session_class) {
    const std::string_view name(session);
    if (name == "no-class") return -ENXIO;
    const char *value = "user";
    if (name == "cron" || name == "remote-cron") value = "background";
    if (name == "early") value = "user-early";
    if (name == "incomplete") value = "user-incomplete";
    *session_class = strdup(value);
    return 0;
  }

  // Only a login at the machine has a seat.
  static int session_get_seat(const char *session, char **seat) {
    const std::string_view name(session);
    if (name == "cron" || name == "at-job") return -ENODATA;
    if (name == "empty-seat") {
      *seat = strdup("");
      return 0;
    }
    *seat = strdup("seat0");
    return 0;
  }

  static int uid_get_sessions(uid_t uid, int require_active,
                              char ***sessions) {
    if (list_fails) return -EIO;
    if (uid != kLogindUser || require_active != 0) return 0;
    auto **list =
        static_cast<char **>(calloc(of_user.size() + 1, sizeof(char *)));
    if (list == nullptr) return -ENOMEM;
    for (size_t i = 0; i < of_user.size(); ++i) {
      list[i] = strdup(of_user.at(i).c_str());
    }
    *sessions = list;
    return static_cast<int>(of_user.size());
  }

  static linuxcampam::pam::LogindApi api() {
    linuxcampam::pam::LogindApi result;
    result.pid_get_session = pid_get_session;
    result.session_is_remote = session_is_remote;
    result.session_get_service = session_get_service;
    result.session_get_class = session_get_class;
    result.session_get_seat = session_get_seat;
    result.uid_get_sessions = uid_get_sessions;
    return result;
  }

  static bool says_remote(const std::string &own_session,
                          const std::vector<std::string> &user_sessions,
                          bool no_list = false) {
    own = own_session;
    of_user = user_sessions;
    list_fails = no_list;
    return linuxcampam::pam::logind_says_remote(api(), kLogindUser);
  }
};
} // namespace

TEST(LogindSessionTest, TheSessionOfTheCallerDecides) {
  EXPECT_TRUE(FakeLogind::says_remote("remote", {}));
  EXPECT_FALSE(FakeLogind::says_remote("local", {}));
  EXPECT_FALSE(FakeLogind::says_remote("no-service", {}));
  // Another session of the same user does not change the answer.
  EXPECT_TRUE(FakeLogind::says_remote("remote", {"local"}));
  EXPECT_FALSE(FakeLogind::says_remote("local", {"local", "remote"}));
  // "user-early" is a class for persons too.
  EXPECT_FALSE(FakeLogind::says_remote("early", {"early", "remote"}));
  // "user-incomplete" and an empty seat do not count as a login at the desk.
  EXPECT_TRUE(FakeLogind::says_remote("incomplete", {"incomplete", "remote"}));
  EXPECT_TRUE(FakeLogind::says_remote("empty-seat", {"empty-seat", "remote"}));
}

TEST(LogindSessionTest, SshThroughLoopbackIsRemote) {
  // logind reports Remote=no for a login from "localhost".
  EXPECT_TRUE(FakeLogind::says_remote("ssh-loopback", {}));
  EXPECT_TRUE(FakeLogind::says_remote("", {"local", "ssh-loopback"}));
}

TEST(LogindSessionTest, SessionThatCannotBeReadIsRemote) {
  EXPECT_TRUE(FakeLogind::says_remote("gone", {}));
  EXPECT_TRUE(FakeLogind::says_remote("no-class", {}));
}

TEST(LogindSessionTest, SessionThatNoPersonOpenedDoesNotDecide) {
  // A cron job with a session of its own, started by a user who is logged in
  // over SSH. logind calls the session of the job local.
  EXPECT_TRUE(FakeLogind::says_remote("cron", {"cron", "remote"}));
  EXPECT_TRUE(FakeLogind::says_remote("cron", {"cron", "ssh-loopback"}));
  // Without a remote session of the user the job is local.
  EXPECT_FALSE(FakeLogind::says_remote("cron", {"cron", "local"}));
  // The session of an at job can have the class of a login of a person. It
  // has no seat, and only a login at the machine has one.
  EXPECT_TRUE(FakeLogind::says_remote("at-job", {"at-job", "remote"}));
  EXPECT_FALSE(FakeLogind::says_remote("at-job", {"at-job"}));
  // A session that logind calls remote is remote, whatever its class. This
  // one is closing, so it is not in the list of the sessions that are online.
  EXPECT_TRUE(FakeLogind::says_remote("remote-cron", {}));
}

TEST(LogindSessionTest, ListOfSessionsThatCannotBeReadIsRemote) {
  EXPECT_TRUE(FakeLogind::says_remote("", {}, true));
  // The session of the caller, when a person opened it, decides before that.
  EXPECT_FALSE(FakeLogind::says_remote("local", {}, true));
}

TEST(LogindSessionTest, WithoutALibraryTheStateDirectoryOfLogindDecides) {
  using linuxcampam::pam::remote_without_library;
  // No logind on this machine: nothing to base a refusal on.
  EXPECT_FALSE(remote_without_library("/nonexistent/linuxcampam-no-logind"));
  // logind is there, but its library could not be loaded.
  EXPECT_TRUE(remote_without_library("/"));
  // A file in place of a directory also means that logind is absent.
  EXPECT_FALSE(remote_without_library("/dev/null/sessions"));
  // Any other error does not. This name is too long, also for root.
  constexpr size_t kTooLongForAName = 5000;
  const std::string too_long(kTooLongForAName, 'a');
  EXPECT_TRUE(remote_without_library(too_long.c_str()));
}

TEST(LogindSessionTest, WithoutAUsableLibraryTheStateDirectoryDecides) {
  using linuxcampam::pam::caller_session_is_remote_with;
  const char *const no_logind = "/nonexistent/linuxcampam-no-logind";
  // The first cannot be loaded. The second has none of the functions.
  for (const char *name : {"/nonexistent/liblogind.so", "libc.so.6"}) {
    const std::array<const char *, 1> libraries = {name};
    EXPECT_TRUE(caller_session_is_remote_with(libraries, "/", kLogindUser))
        << name;
    EXPECT_FALSE(
        caller_session_is_remote_with(libraries, no_logind, kLogindUser))
        << name;
  }
}

TEST(LogindSessionTest, WithoutASessionTheSessionsOfTheUserDecide) {
  EXPECT_TRUE(FakeLogind::says_remote("", {"remote"}));
  EXPECT_TRUE(FakeLogind::says_remote("", {"local", "remote"}));
  EXPECT_FALSE(FakeLogind::says_remote("", {"local", "no-service"}));
  // A session that ended between the two questions is not a remote one.
  EXPECT_FALSE(FakeLogind::says_remote("", {"gone", "local"}));
  // Any other error from logind counts as remote.
  EXPECT_TRUE(FakeLogind::says_remote("", {"err", "local"}));
  // No session at all, as in a container without logind.
  EXPECT_FALSE(FakeLogind::says_remote("", {}));
}

TEST(LogindSessionTest, LibraryWithAMissingFunctionIsNotUsed) {
  using linuxcampam::pam::LogindApi;
  EXPECT_TRUE(FakeLogind::api().complete());

  LogindApi without_own = FakeLogind::api();
  without_own.pid_get_session = nullptr;
  EXPECT_FALSE(without_own.complete());

  LogindApi without_remote = FakeLogind::api();
  without_remote.session_is_remote = nullptr;
  EXPECT_FALSE(without_remote.complete());

  LogindApi without_service = FakeLogind::api();
  without_service.session_get_service = nullptr;
  EXPECT_FALSE(without_service.complete());

  LogindApi without_class = FakeLogind::api();
  without_class.session_get_class = nullptr;
  EXPECT_FALSE(without_class.complete());

  LogindApi without_seat = FakeLogind::api();
  without_seat.session_get_seat = nullptr;
  EXPECT_FALSE(without_seat.complete());

  LogindApi without_list = FakeLogind::api();
  without_list.uid_get_sessions = nullptr;
  EXPECT_FALSE(without_list.complete());
}

TEST(CallerIdentityTest, TargetUserAndRootMayUseFace) {
  using linuxcampam::pam::caller_may_use_face;
  constexpr uid_t root = 0;
  constexpr uid_t alice = 1000;
  // A screen locker or sudo started by alice for alice.
  EXPECT_TRUE(caller_may_use_face(alice, alice, std::nullopt));
  EXPECT_TRUE(caller_may_use_face(alice, alice, alice));
  // A display manager or login running as root, with or without PAM_RUSER.
  EXPECT_TRUE(caller_may_use_face(root, alice, std::nullopt));
  EXPECT_TRUE(caller_may_use_face(root, alice, root));
  EXPECT_TRUE(caller_may_use_face(root, alice, alice));
}

TEST(CallerIdentityTest, OtherUserMayNotUseFace) {
  using linuxcampam::pam::caller_may_use_face;
  constexpr uid_t root = 0;
  constexpr uid_t alice = 1000;
  constexpr uid_t bob = 1001;
  // `su alice` started by bob: the real UID stays bob.
  EXPECT_FALSE(caller_may_use_face(bob, alice, std::nullopt));
  EXPECT_FALSE(caller_may_use_face(bob, alice, bob));
  // A helper that became root but still names bob in PAM_RUSER.
  EXPECT_FALSE(caller_may_use_face(root, alice, bob));
  // The real UID still decides when PAM_RUSER names the target or root.
  EXPECT_FALSE(caller_may_use_face(bob, alice, alice));
  EXPECT_FALSE(caller_may_use_face(bob, alice, root));
}
