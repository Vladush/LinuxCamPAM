#include "pending_clients.hpp"

#include "ipc_protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <iterator>
#include <sys/socket.h>
#include <utility>

namespace linuxcampam {

namespace {
constexpr std::size_t kReadChunkBytes = 512;
} // namespace

bool PendingClients::add(FileDescriptor fd, uid_t uid, Clock::time_point now) {
  if (!fd.isValid()) {
    return false;
  }
  const auto same_uid = static_cast<std::size_t>(
      std::count_if(clients_.begin(), clients_.end(),
                    [uid](const Client &client) { return client.uid == uid; }));
  const auto root_clients = static_cast<std::size_t>(
      std::count_if(clients_.begin(), clients_.end(),
                    [](const Client &client) { return client.uid == 0; }));
  // Root has its own part of the list, with no limit for a single UID.
  const bool has_room =
      (uid == 0) ? (root_clients < kMaxRoot)
                 : (same_uid < kMaxPerUid &&
                    clients_.size() - root_clients < kMaxNonRoot);
  if (!has_room) {
    return false;
  }
  Client client;
  client.fd = std::move(fd);
  client.uid = uid;
  client.since = now;
  clients_.push_back(std::move(client));
  return true;
}

void PendingClients::appendPollFds(std::vector<pollfd> &fds) const {
  std::transform(clients_.begin(), clients_.end(), std::back_inserter(fds),
                 [](const Client &client) {
                   return pollfd{client.fd.get(), POLLIN, 0};
                 });
}

PendingClients::Progress PendingClients::readAvailable(Client &client) {
  std::array<char, kReadChunkBytes> chunk{};
  for (;;) {
    const protocol::FrameCheck frame =
        protocol::checkFrame(client.received, kMaxRequestBytes);
    switch (frame.state) {
    case protocol::FrameState::Complete:
      return Progress::Complete;
    case protocol::FrameState::BadVersion:
      return Progress::BadVersion;
    case protocol::FrameState::TooLong:
      return Progress::TooLong;
    case protocol::FrameState::Incomplete:
      break;
    }
    // Never more than this frame: the size of the buffer stays bounded, and
    // the answer to "is it complete" stays exact.
    const std::size_t want =
        std::min(chunk.size(), frame.total - client.received.size());
    const ssize_t got = recv(client.fd.get(), chunk.data(), want, MSG_DONTWAIT);
    if (got > 0) {
      client.received.append(chunk.data(), static_cast<std::size_t>(got));
      continue;
    }
    if (got == 0) {
      // The end of the stream before the end of the request.
      return Progress::HungUp;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      // All that has arrived is read. The rest may still come.
      return Progress::Waiting;
    }
    return Progress::HungUp;
  }
}

PendingClients::Round PendingClients::readReady(const std::vector<pollfd> &fds,
                                                std::size_t first) {
  Round round;
  // Without one entry for each client the answers cannot be matched.
  if (first > fds.size() || fds.size() - first < clients_.size()) {
    return round;
  }
  std::vector<Client> waiting;
  waiting.reserve(clients_.size());
  for (std::size_t i = 0; i < clients_.size(); ++i) {
    const auto events = fds.at(first + i).revents;
    Client &client = clients_.at(i);
    Progress progress = Progress::Waiting;
    if ((events & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
      // The client is gone, so nobody is left to get an answer. A closed
      // connection is also readable, so this must be looked at first.
      progress = Progress::HungUp;
    } else if ((events & POLLIN) != 0) {
      progress = readAvailable(client);
    }
    switch (progress) {
    case Progress::Waiting:
      waiting.push_back(std::move(client));
      break;
    case Progress::Complete: {
      Ready ready;
      ready.uid = client.uid;
      ready.request = client.received.substr(protocol::kHeaderSize);
      ready.fd = std::move(client.fd);
      round.ready.push_back(std::move(ready));
      break;
    }
    case Progress::HungUp:
      ++round.hung_up;
      break;
    case Progress::BadVersion:
      ++round.bad_version;
      break;
    case Progress::TooLong:
      ++round.too_long;
      break;
    }
  }
  // This also closes the connections that are neither waiting nor ready.
  clients_ = std::move(waiting);
  return round;
}

std::size_t PendingClients::dropIdle(Clock::time_point now) {
  const auto before = clients_.size();
  clients_.erase(std::remove_if(clients_.begin(), clients_.end(),
                                [now](const Client &client) {
                                  return now - client.since >= kIdleLimit;
                                }),
                 clients_.end());
  return before - clients_.size();
}

} // namespace linuxcampam
