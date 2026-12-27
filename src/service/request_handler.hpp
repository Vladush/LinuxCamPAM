#pragma once

#include "../common/user_lookup.hpp"
#include "auth_engine.hpp"

#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <sys/types.h>
#include <unordered_map>

namespace linuxcampam {

// Minimum gap between two requests of one non-root UID that use the camera.
// The other commands are not counted.
class RequestRateLimiter {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kMinRequestGap = std::chrono::milliseconds(250);

  // True when a request of this UID may run at the time `when`. Root is never
  // limited. A refused request does not move the window.
  [[nodiscard]] bool allow(uid_t uid, Clock::time_point when);

private:
  std::mutex mutex_;
  std::unordered_map<uid_t, Clock::time_point> last_request_;
};

// A growing pause for one user after verifications that failed for another
// reason than the face (AuthFailureKind::Capture). These failures do not count
// toward the lockout, and root, which most PAM services run as, is not rate
// limited. Without the pause every such request could hold the camera for the
// whole deadline again at once.
class CaptureFailureBackoff {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kFirstPause = std::chrono::seconds(1);
  static constexpr auto kMaxPause = std::chrono::seconds(30);
  // A user whose last pause ended this long ago starts with kFirstPause again.
  static constexpr auto kForgetAfter = std::chrono::minutes(10);

  // True while the pause of this user lasts at the time `when`.
  [[nodiscard]] bool paused(const std::string &user, Clock::time_point when);
  // A verification of this user ended at `when` with a capture failure. Each
  // failure in a row doubles the pause, up to kMaxPause.
  void recordFailure(const std::string &user, Clock::time_point when);
  // The verification of this user succeeded, or it failed in a way that
  // counts toward the lockout: the row of failures is over.
  void clear(const std::string &user);

private:
  struct State {
    Clock::duration next_pause = kFirstPause;
    Clock::time_point until{};
  };
  std::mutex mutex_;
  std::unordered_map<std::string, State> states_;
};

// What the request handler needs besides the engine. The daemon fills it
// once; tests replace the parts that depend on the machine.
struct RequestContext {
  RequestRateLimiter limiter;
  CaptureFailureBackoff capture_backoff;
  // False while the proximity sensor reports that nobody is present. Only
  // read when proximity_enforce is on. The default fails closed, so a context
  // that was never connected to the sensor state cannot pass the enforcement.
  std::function<bool()> human_present = [] { return false; };
  std::function<std::optional<uid_t>(const std::string &)> uid_for_username =
      [](const std::string &name) { return getUidForUsername(name); };
  std::function<RequestRateLimiter::Clock::time_point()> now = [] {
    return RequestRateLimiter::Clock::now();
  };
  std::string ir_emitter_version;
};

// Handles one request of a client that runs as `caller_uid` and returns the
// reply. The rate limit and all permission checks of the daemon are in here.
[[nodiscard]] std::string handleRequest(const std::string &request,
                                        uid_t caller_uid, AuthEngine &engine,
                                        RequestContext &context);

} // namespace linuxcampam
