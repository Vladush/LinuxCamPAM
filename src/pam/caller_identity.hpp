#pragma once

#include <optional>
#include <sys/types.h>
#include <unistd.h>

namespace linuxcampam::pam {

// The camera sees the person at this machine, so a face match only proves
// something about the user who asked for it. A setuid helper such as su runs
// with an effective UID of 0, which is all the daemon's SO_PEERCRED check can
// see; the real UID and PAM_RUSER still name the user who started it.
//
// caller_uid: real UID of the process that loaded the module.
// ruser_uid:  UID behind PAM_RUSER when the application set one (su and sudo
//             do), std::nullopt otherwise.
//
// Known limitation: a root service that authenticates on behalf of another
// user without setting PAM_RUSER looks like root here and is allowed.
[[nodiscard]] inline bool caller_may_use_face(uid_t caller_uid,
                                              uid_t target_uid,
                                              std::optional<uid_t> ruser_uid) {
  if (ruser_uid && *ruser_uid != 0 && *ruser_uid != target_uid) return false;
  return caller_uid == 0 || caller_uid == target_uid;
}

} // namespace linuxcampam::pam
