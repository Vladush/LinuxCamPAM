#pragma once

#include "../common/resources.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <poll.h>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace linuxcampam {

// Clients that have connected and whose request has not arrived completely.
//
// The daemon serves one request at a time. Before this list it also waited
// for each new client in turn, so a few connections that sent nothing, or
// only a part of a request, held up everybody, and a client that was slow to
// send was dropped without a word. Now all waiting clients are polled
// together and their requests are read without waiting: a client gets the
// attention of the daemon only with a whole request. A UID can hold only a
// few such connections open, and a client whose request is not complete in
// time is dropped.
class PendingClients {
public:
  using Clock = std::chrono::steady_clock;
  // Connections without a whole request that one non-root UID may have.
  static constexpr std::size_t kMaxPerUid = 4;
  // The same for all non-root UIDs together, and for root. The two are
  // counted apart: most PAM services connect as root, and users who fill
  // their own part, with several accounts, must not keep those out.
  static constexpr std::size_t kMaxNonRoot = 64;
  static constexpr std::size_t kMaxRoot = 64;
  // A client whose request is not complete this long after it connected is
  // dropped.
  static constexpr auto kIdleLimit = std::chrono::seconds(2);
  // The longest request the daemon takes. A real request is a command with a
  // user name and one or two labels. The limit also bounds what the waiting
  // clients can make the daemon keep in memory.
  static constexpr std::uint32_t kMaxRequestBytes = 4096;

  // A client whose request has arrived completely.
  struct Ready {
    FileDescriptor fd;
    uid_t uid = 0;
    std::string request;
  };

  // What one look at the waiting clients found.
  struct Round {
    // In the order of arrival.
    std::vector<Ready> ready;
    // Left, or failed, before they were served.
    std::size_t hung_up = 0;
    // Sent a frame of another protocol version.
    std::size_t bad_version = 0;
    // Announced a request longer than kMaxRequestBytes.
    std::size_t too_long = 0;
  };

  // Takes the connection. Returns false when this UID, or its part of the
  // list (root or non-root), has too many waiting connections already; the
  // connection is closed then.
  [[nodiscard]] bool add(FileDescriptor fd, uid_t uid, Clock::time_point now);

  // Appends one pollfd for each client, in the order of arrival.
  void appendPollFds(std::vector<pollfd> &fds) const;

  // `fds` holds, from index `first` on, what appendPollFds() appended, after
  // poll() has filled it in. Reads, without waiting, what the clients have
  // sent. A client with a whole request leaves the list and is returned. A
  // client that hung up, or sent a frame the daemon does not take, leaves
  // the list too and is counted. The list must not have changed since
  // appendPollFds().
  [[nodiscard]] Round readReady(const std::vector<pollfd> &fds,
                                std::size_t first);

  // Removes the clients that connected kIdleLimit or longer before `now` and
  // returns how many. Call it right after readReady() with the time of the
  // same poll(): the clients that are left had no whole request by then.
  std::size_t dropIdle(Clock::time_point now);

  [[nodiscard]] std::size_t size() const noexcept { return clients_.size(); }

private:
  struct Client {
    FileDescriptor fd;
    uid_t uid = 0;
    Clock::time_point since{};
    // The bytes of the request frame received so far, header included.
    std::string received;
  };

  enum class Progress : std::uint8_t {
    Waiting,
    Complete,
    HungUp,
    BadVersion,
    TooLong
  };

  // Reads what has arrived of the frame of this client. Never waits.
  [[nodiscard]] static Progress readAvailable(Client &client);

  std::vector<Client> clients_;
};

// Limits how often one kind of event reaches the log. Any local user can
// cause the events counted with it, so a kind gets one line in kQuietPeriod,
// with the number of events since the line before.
class EventLogThrottle {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kQuietPeriod = std::chrono::seconds(60);

  // Adds `events` to the count. Returns the count to write to the log now,
  // or 0 when there is nothing to write or the last line is younger than
  // kQuietPeriod. Call it also with 0 events, so that a count that was held
  // back is written when the period is over.
  [[nodiscard]] std::size_t take(std::size_t events, Clock::time_point now) {
    count_ += events;
    if (count_ == 0 || (reported_ && now - last_report_ < kQuietPeriod)) {
      return 0;
    }
    reported_ = true;
    last_report_ = now;
    return std::exchange(count_, 0);
  }

private:
  std::size_t count_ = 0;
  bool reported_ = false;
  Clock::time_point last_report_{};
};

} // namespace linuxcampam
