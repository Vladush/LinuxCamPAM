#include "service/presence_actions.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <stdexcept>
#include <thread>

namespace {
// Short waits, so that the tries of a test take milliseconds.
constexpr LockRetry kQuickRetry{std::chrono::milliseconds(10),
                                std::chrono::milliseconds(20), 4};
constexpr auto kTestWait = std::chrono::seconds(5);
// Long enough for several more tries with kQuickRetry.
constexpr auto kNoMoreTries = std::chrono::milliseconds(200);

Configuration lockAtOnce() {
  Configuration config;
  config.lock_enabled = true;
  config.lock_timeout_seconds = 0;
  return config;
}
} // namespace

TEST(PresenceActionsTest, LocksWithoutWaitingForClientWorkOrWakeEnabled) {
  Configuration config;
  config.lock_enabled = true;
  config.wake_enabled = false;
  config.lock_timeout_seconds = 0;
  std::promise<void> locked;
  auto future = locked.get_future();
  PresenceActions actions(config, [] { FAIL() << "Wake is disabled"; }, [&] { locked.set_value(); return 0; });
  actions.observe(true, 100);
  actions.observe(false, 0);
  // No socket-loop iteration or authentication completion is needed to lock.
  EXPECT_EQ(future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
}

TEST(PresenceActionsTest, ReturnCancelsPendingLockAndNextAbsenceRestartsIt) {
  Configuration config;
  config.lock_enabled = true;
  config.lock_timeout_seconds = 1;
  std::promise<void> locked;
  auto future = locked.get_future();
  PresenceActions actions(config, [] {}, [&] { locked.set_value(); return 0; });
  actions.observe(true, 100);
  actions.observe(false, 0);
  actions.observe(true, 100);
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(1100)), std::future_status::timeout);
  actions.observe(false, 0);
  EXPECT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
}

TEST(PresenceActionsTest, TriesAFailedLockAgainUntilItWorks) {
  std::atomic<int> calls{0};
  std::promise<void> locked;
  auto future = locked.get_future();
  PresenceActions actions(lockAtOnce(), [] {}, [&] {
    const int call = ++calls;
    if (call == 1) throw std::runtime_error("no lock");
    if (call == 2) return -1; // Ended by a signal, or not started.
    if (call == 3) return 1;  // Exit status, or the error number of the spawn.
    if (call == 4) locked.set_value();
    return 0;
  }, kQuickRetry);
  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(future.wait_for(kTestWait), std::future_status::ready);
  std::this_thread::sleep_for(kNoMoreTries);
  EXPECT_EQ(calls.load(), 4);
}

TEST(PresenceActionsTest, GivesUpAfterTheLastTryAndStartsOverAfterAReturn) {
  std::atomic<int> calls{0};
  std::promise<void> first_round;
  std::promise<void> second_round;
  auto first_future = first_round.get_future();
  auto second_future = second_round.get_future();
  PresenceActions actions(lockAtOnce(), [] {}, [&] {
    const int call = ++calls;
    if (call == kQuickRetry.max_tries) first_round.set_value();
    if (call == 2 * kQuickRetry.max_tries) second_round.set_value();
    return 1;
  }, kQuickRetry);
  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(first_future.wait_for(kTestWait), std::future_status::ready);
  std::this_thread::sleep_for(kNoMoreTries);
  EXPECT_EQ(calls.load(), kQuickRetry.max_tries);

  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(second_future.wait_for(kTestWait), std::future_status::ready);
  std::this_thread::sleep_for(kNoMoreTries);
  EXPECT_EQ(calls.load(), 2 * kQuickRetry.max_tries);
}

TEST(PresenceActionsTest, ReturnWhileTheLockCommandRunsStopsTheRetry) {
  std::atomic<int> calls{0};
  std::promise<void> running;
  std::promise<void> finish;
  auto running_future = running.get_future();
  auto finish_future = finish.get_future();
  PresenceActions actions(lockAtOnce(), [] {}, [&] {
    if (++calls == 1) {
      running.set_value();
      finish_future.wait();
    }
    return 1;
  }, kQuickRetry);
  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(running_future.wait_for(kTestWait), std::future_status::ready);
  actions.observe(true, 100);
  finish.set_value();
  std::this_thread::sleep_for(kNoMoreTries);
  EXPECT_EQ(calls.load(), 1);
}

TEST(PresenceActionsTest, ReturnCancelsAPendingRetry) {
  std::atomic<int> calls{0};
  std::promise<void> tried;
  auto future = tried.get_future();
  // The default waits: the second try would come after one second.
  PresenceActions actions(lockAtOnce(), [] {}, [&] {
    if (++calls == 1) tried.set_value();
    return 1;
  });
  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(future.wait_for(kTestWait), std::future_status::ready);
  actions.observe(true, 100);
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_EQ(calls.load(), 1);
}

TEST(PresenceActionsTest, DoesNotRepeatACommandThatIsStillRunning) {
  std::atomic<int> calls{0};
  std::promise<void> tried;
  auto future = tried.get_future();
  PresenceActions actions(lockAtOnce(), [] {}, [&] {
    if (++calls == 1) tried.set_value();
    return linuxcampam::COMMAND_STILL_RUNNING;
  }, kQuickRetry);
  actions.observe(true, 100);
  actions.observe(false, 0);
  EXPECT_EQ(future.wait_for(kTestWait), std::future_status::ready);
  std::this_thread::sleep_for(kNoMoreTries);
  EXPECT_EQ(calls.load(), 1);
}
