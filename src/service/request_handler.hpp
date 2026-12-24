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

// Minimum gap between two requests of one non-root UID.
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

// What the request handler needs besides the engine. The daemon fills it
// once; tests replace the parts that depend on the machine.
struct RequestContext {
  RequestRateLimiter limiter;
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
