#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace linuxcampam::pam {

// PAM services that only ever authenticate users who are not at the machine.
inline constexpr std::array<std::string_view, 4> REMOTE_SERVICES = {
    "sshd", "remote", "cockpit", "xrdp-sesman"};

[[nodiscard]] inline bool is_remote_service(std::string_view service) {
  return std::find(REMOTE_SERVICES.begin(), REMOTE_SERVICES.end(), service) !=
         REMOTE_SERVICES.end();
}

// PAM_RHOST values that still mean "this machine". sudo can set PAM_RHOST to
// the local hostname, so that counts as local too.
// Known limitation: with sudoers pam_rhost and fqdn enabled, sudo can pass a
// canonical name (mybox.example) that differs from gethostname() (mybox), so
// local sudo is treated as remote. The match stays exact on purpose: accepting
// any name with the same first label would also accept other hosts.
[[nodiscard]] inline bool is_local_rhost(std::string_view rhost,
                                         std::string_view hostname) {
  constexpr std::array<std::string_view, 6> loopback = {
      "localhost", "localhost.localdomain", "127.0.0.1",
      "::1",       "::ffff:127.0.0.1",      "0:0:0:0:0:0:0:1"};
  if (rhost.empty()) return true;
  if (std::find(loopback.begin(), loopback.end(), rhost) != loopback.end())
    return true;
  return !hostname.empty() && rhost == hostname;
}

// The camera can only see someone sitting at this machine, so a match during a
// remote login proves nothing about the remote party. Treat the session as
// remote if the service is remote-only or PAM_RHOST names another host.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] inline bool is_remote_session(std::string_view service,
                                            std::string_view rhost,
                                            std::string_view hostname) {
  if (is_remote_service(service)) return true;
  return !is_local_rhost(rhost, hostname);
}

} // namespace linuxcampam::pam
