#include "../common/socket_client.hpp"
#include "../common/user_lookup.hpp"
#include "constants.hpp"
#include "ipc_protocol.hpp"
#include "pam_config.hpp"
#include "kde_lockscreen.hpp"
#include "remote_session.hpp"
#include "logind_session.hpp"
#include "caller_identity.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <security/pam_ext.h>
#include <security/pam_modules.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <strings.h>
#include <syslog.h>

namespace {
namespace kde = linuxcampam::kde;

std::string errno_message(int error) {
  constexpr size_t kErrnoBufferSize = 256;
  std::array<char, kErrnoBufferSize> buffer{};
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
  const char *message = strerror_r(error, buffer.data(), buffer.size());
  return message != nullptr ? std::string(message) : std::string("unknown error");
#else
  if (strerror_r(error, buffer.data(), buffer.size()) == 0) {
    return std::string(buffer.data());
  }
  return std::string("unknown error");
#endif
}


#ifdef LINUXCAMPAM_TEST_SOCKET_PATH
constexpr const char *PAM_SOCKET_PATH = LINUXCAMPAM_TEST_SOCKET_PATH;
constexpr const char *PAM_CONFIG_PATH = LINUXCAMPAM_TEST_CONFIG_PATH;
#else
constexpr const char *PAM_SOCKET_PATH = linuxcampam::SOCKET_PATH;
constexpr const char *PAM_CONFIG_PATH = linuxcampam::CONFIG_PATH;
#endif

// pam_kwallet5 prompts when PAM_AUTHTOK is NULL and skips an empty token.
void set_empty_authtok_if_unset(pam_handle_t *pamh) {
  const void *tok = nullptr;
  if (pam_get_item(pamh, PAM_AUTHTOK, &tok) != PAM_SUCCESS ||
      tok != nullptr) {
    return;
  }
  if (pam_set_item(pamh, PAM_AUTHTOK, "") != PAM_SUCCESS) {
    pam_syslog(pamh, LOG_WARNING, "Could not set empty PAM_AUTHTOK for kde");
  }
}

void secure_zero(char *ptr, size_t len) noexcept {
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 25)
  explicit_bzero(ptr, len);
  return;
#endif
#endif
  volatile char *p = ptr;
  for (size_t i = 0; i < len; ++i) {
    *p++ = 0;
  }
}

struct PamResponseDeleter {
  void operator()(struct pam_response *resp) const noexcept {
    if (resp) {
      if (resp[0].resp) {
        const size_t len = std::strlen(resp[0].resp);
        secure_zero(resp[0].resp, len);
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
        free(resp[0].resp);
      }
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      free(resp);
    }
  }
};
using PamResponsePtr = std::unique_ptr<struct pam_response, PamResponseDeleter>;
} // namespace

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
PAM_EXTERN int pam_sm_setcred([[maybe_unused]] pam_handle_t *pamh,
                              [[maybe_unused]] int flags,
                              [[maybe_unused]] int argc,
                              [[maybe_unused]] const char **argv) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  return PAM_SUCCESS;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
PAM_EXTERN int pam_sm_acct_mgmt([[maybe_unused]] pam_handle_t *pamh,
                                [[maybe_unused]] int flags,
                                [[maybe_unused]] int argc,
                                [[maybe_unused]] const char **argv) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  return PAM_IGNORE;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh,
                                   [[maybe_unused]] int flags,
                                   [[maybe_unused]] int argc,
                                   [[maybe_unused]] const char **argv)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
  try {
    const char *user = nullptr;
    int retval = pam_get_user(pamh, &user, nullptr);
    if (retval != PAM_SUCCESS) {
      return retval;
    }
    if (user == nullptr || user[0] == '\0') {
      return PAM_USER_UNKNOWN;
    }

    PamConfig config = load_pam_config(PAM_CONFIG_PATH);

    const void *service_ptr = nullptr;
    if (pam_get_item(pamh, PAM_SERVICE, &service_ptr) != PAM_SUCCESS) {
      service_ptr = nullptr;
    }
    const char *service = static_cast<const char *>(service_ptr);

    kde::Decision kde_mode;
    if (service != nullptr && std::string_view{service} == kde::SERVICE) {
      kde::StackInfo stack;
      if (config.kde_lockscreen == KdeLockscreenMode::Auto) {
        stack = kde::scan_effective_stack();
      }
      kde_mode = kde::decide(config, stack);
      pam_syslog(pamh, config.kde_lockscreen_invalid ? LOG_WARNING : LOG_DEBUG,
             "kde_lockscreen: %s -> %s (%s%s%s)",
             to_string(config.kde_lockscreen),
             kde_mode.single_enter ? "single_enter" : "legacy",
             kde_mode.reason, stack.path ? ", " : "",
             stack.path ? stack.path : "");
    }

#ifndef DISABLE_WELCOME_MESSAGE
    if (argv != nullptr && argc > 0 &&
        std::any_of(argv, argv + argc, [](const char *arg) {
          return arg != nullptr && std::strcmp(arg, "no_welcome") == 0;
        })) {
      config.show_welcome = false;
    }
#endif

    const auto uid = linuxcampam::getUidForUsername(user);
    if (uid) {
      // If min_uid is 0, the check is disabled.
      // Otherwise, skip authentication for any user with UID < min_uid.
      if (config.min_uid > 0 && *uid < config.min_uid) {
        pam_syslog(pamh, LOG_INFO,
                   "Skipping auth for system user: %s (UID %u < %u)", user,
                   static_cast<unsigned>(*uid),
                   static_cast<unsigned>(config.min_uid));
        return PAM_IGNORE;
      }
    } else {
      // User doesn't exist locally (or NSS failed).
      // Since we can't verify the UID, we have to assume they aren't allowed.
      pam_syslog(pamh, LOG_WARNING, "User not found in system database: %s", user);
      return PAM_USER_UNKNOWN;
    }
    // Remote logins (SSH and friends) must never be satisfied by whoever is
    // sitting in front of the local camera.
    if (!config.allow_remote_sessions) {
      const void *rhost_ptr = nullptr;
      if (pam_get_item(pamh, PAM_RHOST, &rhost_ptr) != PAM_SUCCESS) {
        rhost_ptr = nullptr;
      }
      const char *rhost = static_cast<const char *>(rhost_ptr);
      std::array<char, HOST_NAME_MAX + 1> hostname{};
      if (gethostname(hostname.data(), hostname.size() - 1) != 0) {
        hostname.front() = '\0';
      }
      const bool remote_request = linuxcampam::pam::is_remote_session(
          service ? service : "", rhost ? rhost : "", hostname.data());
      // sudo inside an SSH session names no remote host; logind knows it.
      if (remote_request || linuxcampam::pam::caller_session_is_remote(*uid)) {
        pam_syslog(pamh, LOG_INFO,
                   "Skipping face auth for remote session: service=%s rhost=%s%s",
                   service ? service : "unknown", rhost ? rhost : "",
                   remote_request ? "" : " (remote session found by logind)");
        return PAM_IGNORE;
      }
    }

    // Only the user at the camera (or root) may ask for a face match. su and
    // polkit helpers run with an effective UID of 0, so the daemon cannot tell
    // that another user started them; the real UID and PAM_RUSER can.
    {
      const void *ruser_ptr = nullptr;
      if (pam_get_item(pamh, PAM_RUSER, &ruser_ptr) != PAM_SUCCESS) {
        ruser_ptr = nullptr;
      }
      const char *ruser = static_cast<const char *>(ruser_ptr);
      const bool has_ruser = ruser != nullptr && ruser[0] != '\0';
      std::optional<uid_t> ruser_uid;
      if (has_ruser) {
        ruser_uid = linuxcampam::getUidForUsername(ruser);
      }
      // A PAM_RUSER that cannot be resolved is treated as another user.
      if ((has_ruser && !ruser_uid) ||
          !linuxcampam::pam::caller_may_use_face(getuid(), *uid, ruser_uid)) {
        pam_syslog(pamh, LOG_INFO,
                   "Skipping face auth for %s: requested by another user "
                   "(uid=%u ruser=%s)",
                   user, static_cast<unsigned>(getuid()),
                   has_ruser ? ruser : "");
        return PAM_IGNORE;
      }
    }

    // Build the request before the user is asked anything. A name that the
    // protocol cannot carry (a space, a control character) is left to the
    // other PAM modules: the prompt would promise a face login that cannot
    // happen.
    std::string reqStr;
    try {
      const linuxcampam::protocol::Request req{
          linuxcampam::protocol::Command::AUTH_REQUEST, {user}};
      reqStr = req.serialize();
    } catch (const std::invalid_argument &) {
      pam_syslog(pamh, LOG_INFO,
                 "Skipping face auth for %s: the name cannot be sent to "
                 "linuxcampamd",
                 user);
      return PAM_IGNORE;
    }

    // Create a socket to the authentication service
    if (flags & PAM_SILENT) {
      // If Silent, just debug log the version.
      pam_syslog(pamh, LOG_DEBUG, "pam_linuxcampam version %s", LINUXCAMPAM_VERSION);
    } else {
      // Otherwise, log the version.
      pam_syslog(pamh, LOG_INFO, "pam_linuxcampam version %s", LINUXCAMPAM_VERSION);
    }

    if (config.require_confirmation) {
      if (service == nullptr) {
        pam_syslog(pamh, LOG_WARNING, "PAM_SERVICE unavailable; applying confirmation prompt as fallback");
      }

      if (service == nullptr || 
          !kde::is_confirmation_exempt(config, service, kde_mode)) {
        constexpr const char *msg_text =
            "Press <Enter> to authenticate with face, or type password:";
        struct pam_message msg{};
        msg.msg_style = PAM_PROMPT_ECHO_OFF;
        msg.msg = msg_text;
        const struct pam_message *msgp = &msg;
        struct pam_response *resp_pam = nullptr;

        const void *conv_ptr = nullptr;
        if (int ret = pam_get_item(pamh, PAM_CONV, &conv_ptr);
            ret == PAM_SUCCESS && conv_ptr != nullptr &&
            static_cast<const struct pam_conv *>(conv_ptr)->conv != nullptr) {
          const struct pam_conv *conv = static_cast<const struct pam_conv *>(conv_ptr);
          int conv_ret = conv->conv(1, &msgp, &resp_pam, conv->appdata_ptr);
          PamResponsePtr resp_ptr(resp_pam);
          if (conv_ret != PAM_SUCCESS) {
            pam_syslog(pamh, LOG_ERR, "Authentication confirmation failed or canceled for service: %s", service ? service : "unknown");
            return PAM_AUTH_ERR;
          }
          // Enter on an empty line gives an empty string. No string at all
          // means that nobody answered: misc_conv() (su, chsh) reports
          // success with a NULL response at the end of its input, for example
          // after Ctrl+D or with </dev/null. That is not a confirmation.
          const char *answer = resp_pam != nullptr ? resp_pam[0].resp : nullptr;
          if (answer == nullptr) {
            pam_syslog(pamh, LOG_NOTICE,
                       "No answer to the confirmation prompt for service: %s; "
                       "skipping face auth",
                       service ? service : "unknown");
            return PAM_AUTH_ERR;
          }
          if (answer[0] != '\0') {
            pam_syslog(pamh, LOG_INFO, "User provided password input, skipping face auth to allow fallback.");
            if (pam_set_item(pamh, PAM_AUTHTOK, answer) != PAM_SUCCESS) {
              pam_syslog(pamh, LOG_ERR, "Failed to relay password token to PAM stack");
              return PAM_AUTH_ERR;
            }
            return PAM_IGNORE;
          }
        } else {
          pam_syslog(pamh, LOG_ERR, "Failed to get PAM_CONV for confirmation");
          return PAM_AUTHINFO_UNAVAIL;
        }
      }
    }

    const int response_timeout_ms = config.auth_timeout_ms + linuxcampam::AUTH_IPC_MARGIN_MS;
    auto sock = linuxcampam::connectUnixSocket(PAM_SOCKET_PATH, response_timeout_ms);
    if (!sock.isValid()) {
      pam_syslog(pamh, LOG_INFO, "Could not connect to linuxcampamd: %s",
                 errno_message(errno).c_str());
      return PAM_AUTHINFO_UNAVAIL;
    }

    if (!linuxcampam::protocol::send_message(sock.get(), reqStr, response_timeout_ms)) {
      pam_syslog(pamh, LOG_ERR, "Failed to send auth request: %s",
                 errno_message(errno).c_str());
      return PAM_AUTHINFO_UNAVAIL;
    }

    std::string resp;
    if (linuxcampam::protocol::recv_message(sock.get(), resp, response_timeout_ms)) {
      if (resp == "AUTH_SUCCESS") {
        if (kde_mode.single_enter) {
          set_empty_authtok_if_unset(pamh);
        }
#ifndef DISABLE_WELCOME_MESSAGE
        if (config.show_welcome && ((flags & PAM_SILENT) == 0)) {
          std::string welcome_msg = config.welcome_message;
          for (size_t pos = welcome_msg.find("%u");
               pos != std::string::npos;
               pos = welcome_msg.find("%u", pos + std::strlen(user))) {
            welcome_msg.replace(pos, 2, user);
          }

          if (!welcome_msg.empty()) {
            struct pam_message msg{};
            msg.msg_style = PAM_TEXT_INFO;
            msg.msg = welcome_msg.c_str();
            const struct pam_message *msgp = &msg;
            struct pam_response *resp_pam = nullptr;

            const void *conv_ptr = nullptr;
            int ret = pam_get_item(pamh, PAM_CONV, &conv_ptr);
            if (ret == PAM_SUCCESS && conv_ptr != nullptr &&
                static_cast<const struct pam_conv *>(conv_ptr)->conv != nullptr) {
              const struct pam_conv *conv =
                  static_cast<const struct pam_conv *>(conv_ptr);
              conv->conv(1, &msgp, &resp_pam, conv->appdata_ptr);
              PamResponsePtr resp_ptr(resp_pam);
            }
          }
        }
#endif // DISABLE_WELCOME_MESSAGE

        pam_syslog(pamh, LOG_INFO, "Authentication successful for user: %s", user);
        return PAM_SUCCESS;
      } else if (resp.rfind("ERROR", 0) == 0) {
        // The daemon did not carry out the request (rate limit, malformed
        // request, an error of its own). No face was compared, so this is
        // "service not available", not "authentication error".
        pam_syslog(pamh, LOG_NOTICE,
                   "linuxcampamd did not process the request for user: %s (Response: %s)",
                   user, resp.c_str());
        return PAM_AUTHINFO_UNAVAIL;
      } else {
        pam_syslog(pamh, LOG_NOTICE, "Authentication failed for user: %s (Response: %s)",
               user, resp.c_str());
      }
    } else {
      // No answer: the daemon closed the connection (too many connections,
      // another protocol version) or did not answer in time. No face was
      // compared here either, as when the connection or the send fails.
      pam_syslog(pamh, LOG_ERR, "Failed to read response from service");
      return PAM_AUTHINFO_UNAVAIL;
    }
  } catch (const std::exception &e) {
    pam_syslog(pamh, LOG_ERR, "LinuxCamPAM: Exception during authentication: %s",
           e.what());
    return PAM_AUTHINFO_UNAVAIL;
  } catch (...) {
    pam_syslog(pamh, LOG_ERR, "LinuxCamPAM: Unknown exception during authentication");
    return PAM_AUTHINFO_UNAVAIL;
  }
  return PAM_AUTH_ERR;
}
