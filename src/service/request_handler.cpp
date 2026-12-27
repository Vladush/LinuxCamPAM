#include "request_handler.hpp"

#include "ipc_protocol.hpp"
#include "logger.hpp"

#include <algorithm>
#include <exception>
#include <string_view>
#include <vector>

namespace linuxcampam {

namespace {
std::string joinTailArgs(const std::vector<std::string> &args, size_t start_idx,
                         std::string_view fallback = "") {
  if (start_idx >= args.size()) {
    return std::string(fallback);
  }
  std::string joined = args.at(start_idx);
  for (size_t i = start_idx + 1; i < args.size(); ++i) {
    joined += ' ';
    joined += args.at(i);
  }
  return joined;
}

const char *const kPausedReason = "Paused after failed captures";

// Keeps the pause of a user in step with a verification that has just ended.
void noteVerificationResult(RequestContext &context, const std::string &user,
                            const AuthResult &result) {
  switch (classifyAuthFailure(result)) {
  case AuthFailureKind::Capture:
    context.capture_backoff.recordFailure(user, context.now());
    break;
  case AuthFailureKind::None:
  case AuthFailureKind::Credential:
    context.capture_backoff.clear(user);
    break;
  case AuthFailureKind::NotAttempted:
    break;
  }
}
} // namespace

bool CaptureFailureBackoff::paused(const std::string &user,
                                   Clock::time_point when) {
  std::scoped_lock lock(mutex_);
  const auto it = states_.find(user);
  return it != states_.end() && when < it->second.until;
}

void CaptureFailureBackoff::recordFailure(const std::string &user,
                                          Clock::time_point when) {
  std::scoped_lock lock(mutex_);
  // Forget every user whose last pause ended long ago. This also keeps the
  // map small.
  for (auto it = states_.begin(); it != states_.end();) {
    if (when - it->second.until >= kForgetAfter) {
      it = states_.erase(it);
    } else {
      ++it;
    }
  }
  State &state = states_[user];
  state.until = when + state.next_pause;
  state.next_pause =
      std::min<Clock::duration>(state.next_pause * 2, kMaxPause);
}

void CaptureFailureBackoff::clear(const std::string &user) {
  std::scoped_lock lock(mutex_);
  states_.erase(user);
}

bool RequestRateLimiter::allow(uid_t uid, Clock::time_point when) {
  if (uid == 0) return true;
  std::scoped_lock lock(mutex_);
  auto &last = last_request_[uid];
  if (last.time_since_epoch().count() != 0 && when - last < kMinRequestGap) {
    return false;
  }
  last = when;
  return true;
}

std::string handleRequest(const std::string &request, uid_t caller_uid,
                          AuthEngine &engine, RequestContext &context) {
  // Protocol: COMMAND argument via ipc_protocol.hpp
  // e.g. AUTH_REQUEST john | ADD_USER john | TRAIN_USER john default |
  // TEST_AUTH

  std::string response = "ERROR Unknown Command";
  using namespace linuxcampam::protocol;
  std::string cmd = "UNKNOWN";

  try {
    Request req = Request::deserialize(request);
    cmd = commandToString(req.cmd);
    log_debug("Command: " + commandToString(req.cmd));

    auto check_permission = [&](const std::string& target_user) -> bool {
      if (caller_uid == 0) return true; // root always allowed
      auto target_uid = context.uid_for_username(target_user);
      if (!target_uid) return false; // invalid user
      return caller_uid == *target_uid;
    };

    // The limit protects the camera, so only the commands that use it count.
    // With one bucket for all commands, "list" right before "test" made the
    // second one fail.
    const bool uses_camera =
        req.cmd == Command::AUTH_REQUEST || req.cmd == Command::TEST_AUTH ||
        req.cmd == Command::ADD_USER || req.cmd == Command::TRAIN_USER ||
        req.cmd == Command::TRAIN_NEW;
    if (uses_camera && !context.limiter.allow(caller_uid, context.now())) {
      response = "ERROR Rate limited";
      req.cmd = Command::UNKNOWN;
    }

    // Adding or refining an embedding creates a new credential for the
    // account, so it needs the same privilege as setting one: root. A matching
    // UID alone would let anyone at an unlocked session enroll their own face
    // and then pass face-authenticated sudo.
    auto check_enroll_permission = [&]() -> bool { return caller_uid == 0; };

    // Command Dispatch
    switch (req.cmd) {
    case Command::AUTH_REQUEST: {
      if (req.args.empty())
        break;
      if (req.args.size() != 1) {
        // The protocol splits on spaces, so a name with a space arrives as
        // several arguments. Never verify only its first word.
        response = "AUTH_FAIL";
        log_warn("AUTH_REQUEST with more than one argument refused.");
        break;
      }
      if (!check_permission(req.args.front())) {
        // Enforce SO_PEERCRED validation. Unprivileged cross-user requests are dropped
        // to prevent local DoS attacks from tying up the camera hardware.
        response = "AUTH_FAIL";
        break;
      }

      if (engine.getConfig().proximity_enforce && !context.human_present()) {
        response = "AUTH_FAIL: Proximity sensor reports no human present";
        log_warn("Authentication rejected by proximity sensor enforcement.");
        break;
      }

      const std::string &user = req.args.front();
      if (context.capture_backoff.paused(user, context.now())) {
        response = std::string("AUTH_FAIL: ") + kPausedReason;
        log_warn("Authentication refused: pause after failed captures.");
        break;
      }
      const AuthResult result = engine.verifyUserWithDetails(user, false);
      noteVerificationResult(context, user, result);
      response = result.success ? "AUTH_SUCCESS" : "AUTH_FAIL";
      break;
    }
    case Command::ADD_USER: {
      if (req.args.empty())
        break;
      if (!check_enroll_permission()) {
        response = "ERROR Permission Denied";
        break;
      }
      auto Result = engine.enrollUser(req.args.front());
      response =
          Result.first ? "ENROLL_SUCCESS" : ("ENROLL_FAIL " + Result.second);
      break;
    }
    case Command::TRAIN_USER: {
      if (req.args.empty())
        break;
      if (!check_enroll_permission()) {
        response = "ERROR Permission Denied";
        break;
      }
      const std::string label = joinTailArgs(req.args, 1, "default");
      bool success = engine.trainUser(req.args.front(), label, false);
      response = success ? "TRAIN_SUCCESS" : "TRAIN_FAIL";
      break;
    }
    case Command::GET_VERSION: {
      std::string ir_append =
          context.ir_emitter_version.empty()
              ? ""
              : " (IR Emitter: " + context.ir_emitter_version + ")";
#ifdef LINUXCAMPAM_VERSION
      response = std::string(LINUXCAMPAM_VERSION) + ir_append;
#else
      response = "Unknown" + ir_append;
#endif
      break;
    }
    case Command::TEST_AUTH: {
      if (req.args.size() > 1) {
        // As for AUTH_REQUEST: never test only the first word of a name.
        response = "ERROR Invalid Arguments";
        break;
      }
      std::string user = req.args.empty() ? "" : req.args.front();
      if (!user.empty()) {
        if (!check_permission(user)) {
          response = "ERROR Permission Denied";
          break;
        }
        if (context.capture_backoff.paused(user, context.now())) {
          response = std::string("HW_OK | AUTH_FAIL: ") + kPausedReason;
          break;
        }
        log_info("Testing Auth for user: " + user);
        AuthResult result = engine.verifyUserWithDetails(user);
        noteVerificationResult(context, user, result);
        std::string hw_status = "HW_OK";
        std::string auth_status =
            result.success ? "AUTH_SUCCESS" : ("AUTH_FAIL: " + result.reason);
        response = hw_status + " | " + auth_status;
      } else if (caller_uid == 0) {
        bool hw_success = engine.testCameraAndAuth();
        response = hw_success ? "HW_OK" : "HW_FAIL";
      } else {
        response = "ERROR Permission Denied";
      }
      break;
    }
    case Command::SET_LABEL: {
      if (req.args.size() < 2) {
        response = "ERROR Missing user or label";
      } else {
        // Labeling commits the pending capture from ADD_USER into a live embedding.
        if (!check_enroll_permission()) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1);
        bool success = engine.setLabel(req.args.front(), label);
        response = success ? "LABEL_SET" : "LABEL_FAIL";
      }
      break;
    }
    case Command::DISCARD_PENDING: {
      if (req.args.size() != 1) {
        response = "ERROR Invalid Arguments";
        break;
      }
      // Part of the enrollment that SET_LABEL completes: the same privilege.
      if (!check_enroll_permission()) {
        response = "ERROR Permission Denied";
        break;
      }
      response = engine.discardPending(req.args.front()) ? "DISCARDED"
                                                         : "DISCARD_FAIL";
      break;
    }
    case Command::TRAIN_NEW: {
      if (req.args.empty()) {
        response = "ERROR Missing user";
      } else {
        if (!check_enroll_permission()) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1, "default");
        bool success = engine.trainUser(req.args.front(), label, true);
        response = success ? "TRAIN_SUCCESS" : "TRAIN_FAIL";
      }
      break;
    }

    case Command::LIST_EMBEDDINGS: {
      if (req.args.empty()) {
        response = "ERROR Missing user";
      } else {
        if (!check_permission(req.args.front())) {
          response = "ERROR Permission Denied";
          break;
        }
        auto labels = engine.listEmbeddings(req.args.front());
        if (labels.empty()) {
          response = "No embeddings found";
        } else {
          response = "Labels:";
          for (const auto &l : labels) {
            response += " " + l;
          }
        }
      }
      break;
    }
    case Command::REMOVE_EMBEDDING: {
      if (req.args.size() < 2) {
        response = "ERROR Missing user or label";
      } else {
        if (!check_permission(req.args.front())) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1);
        bool success = engine.removeEmbedding(req.args.front(), label);
        response = success ? "REMOVED" : "REMOVE_FAIL";
      }
      break;
    }
    case Command::GET_CONFIG: {
      if (caller_uid != 0) {
        response = "ERROR Permission Denied";
        break;
      }
      response = engine.getConfigString();
      break;
    }
    case Command::SET_LOG_LEVEL: {
      if (req.args.empty())
        break;
      if (caller_uid != 0) {
        response = "ERROR Permission Denied";
        break;
      }
      std::string levelStr = req.args.front();
      if (levelStr == "DEBUG") {
        Logger::setLevel(LogLevel::DEBUG);
        response = "LOG_LEVEL_DEBUG";
        log_info("Log level set to DEBUG via socket.");
      } else if (levelStr == "INFO") {
        Logger::setLevel(LogLevel::INFO);
        response = "LOG_LEVEL_INFO";
        log_info("Log level set to INFO via socket.");
      } else {
        response = "ERROR Invalid Log Level";
      }
      break;
    }
    case Command::GET_LOG_LEVEL: {
      auto lvl = Logger::getLevel();
      if (lvl == LogLevel::DEBUG)
        response = "DEBUG";
      else if (lvl == LogLevel::INFO)
        response = "INFO";
      else if (lvl == LogLevel::WARN)
        response = "WARN";
      else
        response = "ERROR";
      break;
    }
    default: {
      // response already set to unknown
      break;
    }
    }
  } catch (const std::exception &e) {
    log_error("Exception handling " + cmd + ": " + e.what());
    response = "ERROR Exception";
  } catch (...) {
    log_error("Unknown exception handling " + cmd);
    response = "ERROR Unknown Exception";
  }

  return response;
}

} // namespace linuxcampam
