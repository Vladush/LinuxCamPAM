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
  EXPECT_EQ(config.confirmation_exempt_services.size(), 10);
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
  ASSERT_EQ(list.size(), 10);
  EXPECT_EQ(list.at(0), "gdm-password");
  EXPECT_EQ(list.at(1), "sddm");
  EXPECT_EQ(list.at(2), "lightdm");
  EXPECT_EQ(list.at(3), "login");
  EXPECT_EQ(list.at(4), "swaylock");
  EXPECT_EQ(list.at(5), "i3lock");
  EXPECT_EQ(list.at(6), "xscreensaver");
  EXPECT_EQ(list.at(7), "kscreenlocker");
  EXPECT_EQ(list.at(8), "kde");
  EXPECT_EQ(list.at(9), "systemd-user");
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

