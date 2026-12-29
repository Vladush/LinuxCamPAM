#pragma once

#include "config.hpp"
#include "constants.hpp"
#include "logger.hpp"
#include "utils.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

// How a failed lock command is run again while the user stays away.
struct LockRetry {
  std::chrono::milliseconds first_delay{linuxcampam::LOCK_RETRY_FIRST_DELAY_MS};
  std::chrono::milliseconds max_delay{linuxcampam::LOCK_RETRY_MAX_DELAY_MS};
  int max_tries = linuxcampam::LOCK_MAX_TRIES;
};

// The lock deadline is independent of the socket/camera thread. Callbacks run
// without the state mutex so a lock command cannot hold up sensor readings.
class PresenceActions {
public:
  using Action = std::function<void()>;
  // Returns the status of execute_command_spawn().
  using LockAction = std::function<int()>;
  PresenceActions(const Configuration &config, Action wake, LockAction lock,
                  LockRetry retry = {})
      : config_(config), wake_(std::move(wake)), lock_(std::move(lock)),
        retry_(retry), worker_([this] { run(); }) {}
  ~PresenceActions() {
    { std::lock_guard<std::mutex> guard(mutex_); stopping_ = true; }
    changed_.notify_all();
    worker_.join();
  }
  PresenceActions(const PresenceActions &) = delete;
  PresenceActions &operator=(const PresenceActions &) = delete;
  PresenceActions(PresenceActions &&) = delete;
  PresenceActions &operator=(PresenceActions &&) = delete;

  void observe(bool present, int confidence) {
    bool wake = false;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      wake = present && config_.wake_enabled && confidence >= config_.wake_confidence_threshold &&
             (away_ || (config_.always_wake_on_presence_detected && !last_present_));
      last_present_ = present;
      if (present && confidence >= config_.lock_confidence_threshold) {
        // Tracking presence must work even when wake_enabled is false.
        away_ = false;
        deadline_.reset();
      } else if (config_.lock_enabled) {
        if (!away_ && !deadline_)
          deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(config_.lock_timeout_seconds);
      } else {
        away_ = true;
      }
    }
    changed_.notify_all();
    if (wake) wake_();
  }

private:
  void run() {
    std::unique_lock<std::mutex> guard(mutex_);
    while (!stopping_) {
      if (!deadline_) {
        changed_.wait(guard, [this] { return stopping_ || deadline_.has_value(); });
        continue;
      }
      const auto deadline = *deadline_;
      if (changed_.wait_until(guard, deadline, [this, deadline] {
            return stopping_ || !deadline_ || *deadline_ != deadline;
          })) continue;
      // away_ is false only before the first try of an absence.
      if (!away_) {
        failed_tries_ = 0;
        next_delay_ = retry_.first_delay;
      }
      away_ = true;
      deadline_.reset();
      guard.unlock();
      int status = -1;
      try { status = lock_(); } catch (const std::exception &error) { log_error(error.what()); }
      guard.lock();
      // A command that is still running may be the locker that holds the screen,
      // so no second one is started. away_ is false when the user was seen while
      // the command ran.
      if (status != 0 && status != linuxcampam::COMMAND_STILL_RUNNING && away_)
        scheduleRetry();
    }
  }
  // Sets the deadline of the next try. The mutex is held.
  void scheduleRetry() {
    if (++failed_tries_ >= retry_.max_tries) {
      log_error("Walk-away lock failed " + std::to_string(failed_tries_) +
                " times; the screen is not locked. No more tries until the "
                "user has been seen again.");
      return;
    }
    deadline_ = std::chrono::steady_clock::now() + next_delay_;
    next_delay_ = std::min(next_delay_ * 2, retry_.max_delay);
  }
  const Configuration config_;
  Action wake_;
  LockAction lock_;
  const LockRetry retry_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stopping_ = false;
  bool away_ = true;
  bool last_present_ = false;
  std::optional<std::chrono::steady_clock::time_point> deadline_;
  int failed_tries_ = 0;
  std::chrono::milliseconds next_delay_{0};
  std::thread worker_;
};
