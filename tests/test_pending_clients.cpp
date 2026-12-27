#include "service/pending_clients.hpp"

#include "ipc_protocol.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using linuxcampam::EventLogThrottle;
using linuxcampam::FileDescriptor;
using linuxcampam::PendingClients;
using linuxcampam::protocol::kHeaderSize;
using linuxcampam::protocol::PROTOCOL_VERSION;

constexpr uid_t kRoot = 0;
constexpr uid_t kAlice = 1000;
constexpr uid_t kBob = 1001;
constexpr auto kOneMillisecond = std::chrono::milliseconds(1);
constexpr int kSendTimeoutMs = 1000;

// A connection as the daemon gets it from accept(), and the end of the client.
struct Connection {
  FileDescriptor daemon_end;
  FileDescriptor client_end;
};

Connection makeConnection() {
  std::array<int, 2> fds{-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()) != 0) {
    return {};
  }
  Connection connection;
  connection.daemon_end = FileDescriptor(fds.at(0));
  connection.client_end = FileDescriptor(fds.at(1));
  return connection;
}

// The bytes of one frame, as send_message() writes them.
std::string frameOf(const std::string &payload) {
  std::string frame(kHeaderSize, '\0');
  frame.at(0) = static_cast<char>(PROTOCOL_VERSION);
  const uint32_t length = htonl(static_cast<uint32_t>(payload.size()));
  std::memcpy(frame.data() + 1, &length, sizeof(length));
  return frame + payload;
}

bool sendBytes(const FileDescriptor &fd, const std::string &bytes) {
  return write(fd.get(), bytes.data(), bytes.size()) ==
         static_cast<ssize_t>(bytes.size());
}

// Polls all waiting clients once, without waiting, as the daemon loop does.
std::vector<pollfd> pollOnce(const PendingClients &pending) {
  std::vector<pollfd> fds;
  pending.appendPollFds(fds);
  if (!fds.empty()) {
    (void)poll(fds.data(), fds.size(), 0);
  }
  return fds;
}

// True when the daemon has closed its end of this connection.
bool closedByDaemon(const FileDescriptor &client_end) {
  pollfd closed{client_end.get(), POLLIN, 0};
  return poll(&closed, 1, 0) >= 0 && (closed.revents & (POLLIN | POLLHUP)) != 0;
}
} // namespace

TEST(PendingClientsTest, OneUidCanHoldOnlyAFewConnectionsOpen) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();
  std::vector<FileDescriptor> client_ends;

  for (std::size_t i = 0; i < PendingClients::kMaxPerUid; ++i) {
    Connection connection = makeConnection();
    ASSERT_TRUE(connection.daemon_end.isValid());
    EXPECT_TRUE(pending.add(std::move(connection.daemon_end), kAlice, now));
    client_ends.push_back(std::move(connection.client_end));
  }
  // One more of the same user is refused, and its connection is closed.
  Connection extra = makeConnection();
  ASSERT_TRUE(extra.daemon_end.isValid());
  EXPECT_FALSE(pending.add(std::move(extra.daemon_end), kAlice, now));
  EXPECT_EQ(pending.size(), PendingClients::kMaxPerUid);
  EXPECT_TRUE(closedByDaemon(extra.client_end));

  // Another user is not affected by the connections of the first.
  Connection other = makeConnection();
  ASSERT_TRUE(other.daemon_end.isValid());
  EXPECT_TRUE(pending.add(std::move(other.daemon_end), kBob, now));
  client_ends.push_back(std::move(other.client_end));

  // Root, which most PAM services connect as, is not held to the limit of a
  // single user.
  for (std::size_t i = 0; i <= PendingClients::kMaxPerUid; ++i) {
    Connection connection = makeConnection();
    ASSERT_TRUE(connection.daemon_end.isValid());
    EXPECT_TRUE(pending.add(std::move(connection.daemon_end), kRoot, now));
    client_ends.push_back(std::move(connection.client_end));
  }
}

TEST(PendingClientsTest, ManyUsersTogetherCannotKeepRootOut) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();
  std::vector<FileDescriptor> client_ends;
  // Many accounts, each at its own limit, fill the part of the non-root
  // users. One user with a range of subordinate UIDs can do this alone.
  for (std::size_t i = 0; i < PendingClients::kMaxNonRoot; ++i) {
    const auto uid =
        static_cast<uid_t>(kAlice + i / PendingClients::kMaxPerUid);
    Connection connection = makeConnection();
    ASSERT_TRUE(connection.daemon_end.isValid());
    ASSERT_TRUE(pending.add(std::move(connection.daemon_end), uid, now));
    client_ends.push_back(std::move(connection.client_end));
  }
  // An account that has no connection yet finds no place.
  const auto next_uid = static_cast<uid_t>(
      kAlice + PendingClients::kMaxNonRoot / PendingClients::kMaxPerUid);
  Connection extra = makeConnection();
  ASSERT_TRUE(extra.daemon_end.isValid());
  EXPECT_FALSE(pending.add(std::move(extra.daemon_end), next_uid, now));
  EXPECT_EQ(pending.size(), PendingClients::kMaxNonRoot);

  // Root still does: sudo and the login managers connect as root.
  Connection from_root = makeConnection();
  ASSERT_TRUE(from_root.daemon_end.isValid());
  EXPECT_TRUE(pending.add(std::move(from_root.daemon_end), kRoot, now));
  EXPECT_EQ(pending.size(), PendingClients::kMaxNonRoot + 1);
}

TEST(PendingClientsTest, RootHasALimitOfItsOwn) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();
  std::vector<FileDescriptor> client_ends;
  for (std::size_t i = 0; i < PendingClients::kMaxRoot; ++i) {
    Connection connection = makeConnection();
    ASSERT_TRUE(connection.daemon_end.isValid());
    ASSERT_TRUE(pending.add(std::move(connection.daemon_end), kRoot, now));
    client_ends.push_back(std::move(connection.client_end));
  }
  Connection extra = makeConnection();
  ASSERT_TRUE(extra.daemon_end.isValid());
  EXPECT_FALSE(pending.add(std::move(extra.daemon_end), kRoot, now));
  EXPECT_EQ(pending.size(), PendingClients::kMaxRoot);

  // The connections of root take no place from the other users.
  Connection from_user = makeConnection();
  ASSERT_TRUE(from_user.daemon_end.isValid());
  EXPECT_TRUE(pending.add(std::move(from_user.daemon_end), kAlice, now));
}

TEST(PendingClientsTest, ClientsWithAWholeRequestAreServedInTheOrderOfArrival) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();
  Connection first = makeConnection();
  Connection silent = makeConnection();
  Connection third = makeConnection();
  ASSERT_TRUE(first.daemon_end.isValid());
  ASSERT_TRUE(silent.daemon_end.isValid());
  ASSERT_TRUE(third.daemon_end.isValid());
  const int first_fd = first.daemon_end.get();
  const int third_fd = third.daemon_end.get();
  ASSERT_TRUE(pending.add(std::move(first.daemon_end), kAlice, now));
  ASSERT_TRUE(pending.add(std::move(silent.daemon_end), kBob, now));
  ASSERT_TRUE(pending.add(std::move(third.daemon_end), kRoot, now));

  // The third sends before the first; the second sends nothing. Before, the
  // daemon waited for each client in turn, so a silent one held up the rest.
  // One request goes out through the sender of the real clients.
  ASSERT_TRUE(sendBytes(third.client_end, frameOf("LIST_EMBEDDINGS carol")));
  ASSERT_TRUE(linuxcampam::protocol::send_message(first.client_end.get(),
                                                  "GET_VERSION", kSendTimeoutMs));

  const PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  ASSERT_EQ(round.ready.size(), 2U);
  EXPECT_EQ(round.ready.at(0).fd.get(), first_fd);
  EXPECT_EQ(round.ready.at(0).uid, kAlice);
  EXPECT_EQ(round.ready.at(0).request, "GET_VERSION");
  EXPECT_EQ(round.ready.at(1).fd.get(), third_fd);
  EXPECT_EQ(round.ready.at(1).uid, kRoot);
  EXPECT_EQ(round.ready.at(1).request, "LIST_EMBEDDINGS carol");
  EXPECT_EQ(round.hung_up, 0U);
  // The silent one keeps waiting.
  EXPECT_EQ(pending.size(), 1U);
}

TEST(PendingClientsTest, APartOfARequestDoesNotMakeAClientReady) {
  PendingClients pending;
  Connection slow = makeConnection();
  ASSERT_TRUE(slow.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(slow.daemon_end), kAlice,
                          PendingClients::Clock::now()));
  const std::string frame = frameOf("GET_VERSION");

  // One byte. Before, this was enough to make the daemon wait for the rest
  // of the request, and everybody else with it.
  ASSERT_TRUE(sendBytes(slow.client_end, frame.substr(0, 1)));
  PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(pending.size(), 1U);

  // All but the last byte.
  ASSERT_TRUE(sendBytes(slow.client_end, frame.substr(1, frame.size() - 2)));
  round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(pending.size(), 1U);

  // What has arrived was read, so the connection is not readable any more
  // and the loop of the daemon can sleep.
  const std::vector<pollfd> quiet = pollOnce(pending);
  ASSERT_EQ(quiet.size(), 1U);
  EXPECT_EQ(quiet.front().revents & POLLIN, 0);

  ASSERT_TRUE(sendBytes(slow.client_end, frame.substr(frame.size() - 1)));
  round = pending.readReady(pollOnce(pending), 0);
  ASSERT_EQ(round.ready.size(), 1U);
  EXPECT_EQ(round.ready.front().request, "GET_VERSION");
  EXPECT_EQ(round.ready.front().uid, kAlice);
  EXPECT_EQ(pending.size(), 0U);
}

TEST(PendingClientsTest, ConnectionsWithAPartOfARequestStillCountForTheirUser) {
  PendingClients pending;
  const auto connected = PendingClients::Clock::now();
  const std::string frame = frameOf("GET_VERSION");
  std::vector<FileDescriptor> client_ends;
  for (std::size_t i = 0; i < PendingClients::kMaxPerUid; ++i) {
    Connection connection = makeConnection();
    ASSERT_TRUE(connection.daemon_end.isValid());
    ASSERT_TRUE(pending.add(std::move(connection.daemon_end), kAlice, connected));
    ASSERT_TRUE(sendBytes(connection.client_end, frame.substr(0, 1)));
    client_ends.push_back(std::move(connection.client_end));
  }
  EXPECT_TRUE(pending.readReady(pollOnce(pending), 0).ready.empty());
  EXPECT_EQ(pending.size(), PendingClients::kMaxPerUid);

  // Sending a byte frees no place: the user is still at the limit.
  Connection extra = makeConnection();
  ASSERT_TRUE(extra.daemon_end.isValid());
  EXPECT_FALSE(pending.add(std::move(extra.daemon_end), kAlice, connected));

  // And the time of each runs from its connect, whatever it has sent.
  EXPECT_EQ(pending.dropIdle(connected + PendingClients::kIdleLimit),
            PendingClients::kMaxPerUid);
  EXPECT_EQ(pending.size(), 0U);
  EXPECT_TRUE(closedByDaemon(client_ends.front()));
}

TEST(PendingClientsTest, AClientThatHungUpIsRemoved) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();
  Connection gone = makeConnection();
  Connection waiting = makeConnection();
  ASSERT_TRUE(gone.daemon_end.isValid());
  ASSERT_TRUE(waiting.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(gone.daemon_end), kAlice, now));
  ASSERT_TRUE(pending.add(std::move(waiting.daemon_end), kAlice, now));

  ASSERT_EQ(close(gone.client_end.release()), 0);

  const PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(round.hung_up, 1U);
  EXPECT_EQ(pending.size(), 1U);
}

TEST(PendingClientsTest, AStreamThatEndsInsideARequestIsRemoved) {
  PendingClients pending;
  Connection half = makeConnection();
  ASSERT_TRUE(half.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(half.daemon_end), kAlice,
                          PendingClients::Clock::now()));
  constexpr std::size_t kSomeBytes = 3;
  ASSERT_TRUE(sendBytes(half.client_end,
                        frameOf("GET_VERSION").substr(0, kSomeBytes)));
  // The client stops sending and keeps its end open for an answer. The end
  // of a stream stays readable for ever: the client must leave the list.
  ASSERT_EQ(shutdown(half.client_end.get(), SHUT_WR), 0);

  const PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(round.hung_up, 1U);
  EXPECT_EQ(pending.size(), 0U);
}

TEST(PendingClientsTest, AClientThatStopsSendingAfterItsRequestIsServed) {
  PendingClients pending;
  Connection done = makeConnection();
  ASSERT_TRUE(done.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(done.daemon_end), kAlice,
                          PendingClients::Clock::now()));
  ASSERT_TRUE(sendBytes(done.client_end, frameOf("GET_VERSION")));
  ASSERT_EQ(shutdown(done.client_end.get(), SHUT_WR), 0);

  const PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  ASSERT_EQ(round.ready.size(), 1U);
  EXPECT_EQ(round.ready.front().request, "GET_VERSION");
  EXPECT_EQ(round.hung_up, 0U);
}

TEST(PendingClientsTest, AFrameOfAnotherVersionIsRefusedAtItsFirstByte) {
  PendingClients pending;
  Connection old_client = makeConnection();
  ASSERT_TRUE(old_client.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(old_client.daemon_end), kAlice,
                          PendingClients::Clock::now()));
  const std::string first_byte(1, static_cast<char>(PROTOCOL_VERSION - 1));
  ASSERT_TRUE(sendBytes(old_client.client_end, first_byte));

  const PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(round.bad_version, 1U);
  EXPECT_EQ(round.hung_up, 0U);
  EXPECT_EQ(pending.size(), 0U);
  EXPECT_TRUE(closedByDaemon(old_client.client_end));
}

TEST(PendingClientsTest, ARequestOverTheLimitIsRefusedByItsHeader) {
  PendingClients pending;
  const auto now = PendingClients::Clock::now();

  // The longest request that is taken.
  Connection longest = makeConnection();
  ASSERT_TRUE(longest.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(longest.daemon_end), kAlice, now));
  const std::string at_limit(PendingClients::kMaxRequestBytes, 'a');
  ASSERT_TRUE(sendBytes(longest.client_end, frameOf(at_limit)));
  PendingClients::Round round = pending.readReady(pollOnce(pending), 0);
  ASSERT_EQ(round.ready.size(), 1U);
  EXPECT_EQ(round.ready.front().request, at_limit);
  EXPECT_EQ(round.too_long, 0U);

  // One byte more is refused when the header is there. Nothing of the
  // request itself is waited for or kept.
  Connection too_long = makeConnection();
  ASSERT_TRUE(too_long.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(too_long.daemon_end), kAlice, now));
  const std::string over_limit(PendingClients::kMaxRequestBytes + 1, 'a');
  ASSERT_TRUE(sendBytes(too_long.client_end,
                        frameOf(over_limit).substr(0, kHeaderSize)));
  round = pending.readReady(pollOnce(pending), 0);
  EXPECT_TRUE(round.ready.empty());
  EXPECT_EQ(round.too_long, 1U);
  EXPECT_EQ(pending.size(), 0U);
  EXPECT_TRUE(closedByDaemon(too_long.client_end));
}

TEST(PendingClientsTest, ASilentClientIsDroppedByItsAge) {
  PendingClients pending;
  const auto connected = PendingClients::Clock::now();
  Connection old_one = makeConnection();
  Connection new_one = makeConnection();
  ASSERT_TRUE(old_one.daemon_end.isValid());
  ASSERT_TRUE(new_one.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(old_one.daemon_end), kAlice, connected));
  ASSERT_TRUE(pending.add(std::move(new_one.daemon_end), kBob,
                          connected + PendingClients::kIdleLimit));

  // Just before the limit nobody is dropped.
  EXPECT_EQ(pending.dropIdle(connected + PendingClients::kIdleLimit -
                             kOneMillisecond),
            0U);
  // At the limit the old one goes; the one that came later stays.
  EXPECT_EQ(pending.dropIdle(connected + PendingClients::kIdleLimit), 1U);
  EXPECT_EQ(pending.size(), 1U);
  // Its connection was closed, so the client sees the end of the stream.
  EXPECT_TRUE(closedByDaemon(old_one.client_end));
}

TEST(PendingClientsTest, AnswersThatDoNotFitTheListAreNotUsed) {
  PendingClients pending;
  Connection connection = makeConnection();
  ASSERT_TRUE(connection.daemon_end.isValid());
  ASSERT_TRUE(pending.add(std::move(connection.daemon_end), kAlice,
                          PendingClients::Clock::now()));
  // No entry for the client: nothing is matched, and nobody is removed.
  const std::vector<pollfd> none;
  EXPECT_TRUE(pending.readReady(none, 0).ready.empty());
  EXPECT_TRUE(pending.readReady(none, 1).ready.empty());
  EXPECT_EQ(pending.size(), 1U);
}

TEST(EventLogThrottleTest, OneLineInAQuietPeriodWithTheCountSinceTheLast) {
  EventLogThrottle throttle;
  const auto start = EventLogThrottle::Clock::now();
  const auto period_over = start + EventLogThrottle::kQuietPeriod;

  // Nothing happened: nothing to write.
  EXPECT_EQ(throttle.take(0, start), 0U);
  // The first events are written at once.
  EXPECT_EQ(throttle.take(2, start), 2U);
  // More of them inside the period are held back,
  EXPECT_EQ(throttle.take(3, start + kOneMillisecond), 0U);
  EXPECT_EQ(throttle.take(4, period_over - kOneMillisecond), 0U);
  // and written together when it is over, also without a new event.
  EXPECT_EQ(throttle.take(0, period_over), 7U);
  // Then the next period runs.
  EXPECT_EQ(throttle.take(1, period_over + kOneMillisecond), 0U);
}
