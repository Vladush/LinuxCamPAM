#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <arpa/inet.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <time.h>
#include <utility>
#include <vector>

namespace linuxcampam {
namespace protocol {

enum class Command : std::uint8_t {
  AUTH_REQUEST,
  ADD_USER,
  TRAIN_USER,
  TEST_AUTH,
  SET_LABEL,
  DISCARD_PENDING,
  TRAIN_NEW,
  LIST_EMBEDDINGS,
  REMOVE_EMBEDDING,
  GET_CONFIG,
  SET_LOG_LEVEL,
  GET_LOG_LEVEL,
  GET_VERSION,
  UNKNOWN
};

inline std::string commandToString(Command cmd) {
  switch (cmd) {
  case Command::AUTH_REQUEST:
    return "AUTH_REQUEST";
  case Command::ADD_USER:
    return "ADD_USER";
  case Command::TRAIN_USER:
    return "TRAIN_USER";
  case Command::TEST_AUTH:
    return "TEST_AUTH";
  case Command::SET_LABEL:
    return "SET_LABEL";
  case Command::DISCARD_PENDING:
    return "DISCARD_PENDING";
  case Command::TRAIN_NEW:
    return "TRAIN_NEW";
  case Command::LIST_EMBEDDINGS:
    return "LIST_EMBEDDINGS";
  case Command::REMOVE_EMBEDDING:
    return "REMOVE_EMBEDDING";
  case Command::GET_CONFIG:
    return "GET_CONFIG";
  case Command::SET_LOG_LEVEL:
    return "SET_LOG_LEVEL";
  case Command::GET_LOG_LEVEL:
    return "GET_LOG_LEVEL";
  case Command::GET_VERSION:
    return "GET_VERSION";
  default:
    return "UNKNOWN";
  }
}

inline Command stringToCommand(std::string_view str) {
  if (str == "AUTH_REQUEST")
    return Command::AUTH_REQUEST;
  if (str == "ADD_USER")
    return Command::ADD_USER;
  if (str == "TRAIN_USER")
    return Command::TRAIN_USER;
  if (str == "TEST_AUTH")
    return Command::TEST_AUTH;
  if (str == "SET_LABEL")
    return Command::SET_LABEL;
  if (str == "DISCARD_PENDING")
    return Command::DISCARD_PENDING;
  if (str == "TRAIN_NEW")
    return Command::TRAIN_NEW;
  if (str == "LIST_EMBEDDINGS")
    return Command::LIST_EMBEDDINGS;
  if (str == "REMOVE_EMBEDDING")
    return Command::REMOVE_EMBEDDING;
  if (str == "GET_CONFIG")
    return Command::GET_CONFIG;
  if (str == "SET_LOG_LEVEL")
    return Command::SET_LOG_LEVEL;
  if (str == "GET_LOG_LEVEL")
    return Command::GET_LOG_LEVEL;
  if (str == "GET_VERSION")
    return Command::GET_VERSION;
  return Command::UNKNOWN;
}

struct Request {
  Command cmd = Command::UNKNOWN;
  std::vector<std::string> args;

  [[nodiscard]] std::string serialize() const {
    std::string out = commandToString(cmd);
    for (const auto &arg : args) {
      if (std::any_of(arg.begin(), arg.end(), [](char c) {
            const auto uc = static_cast<unsigned char>(c);
            return std::iscntrl(uc) != 0 || c == '\0';
          })) {
        throw std::invalid_argument("IPC argument contains control characters");
      }
      // The space separates the arguments: "john smith" would arrive as two,
      // and the daemon would act on "john".
      if (arg.find(' ') != std::string::npos) {
        throw std::invalid_argument("IPC argument contains a space");
      }
      out += " " + arg;
    }
    return out;
  }

  [[nodiscard]] static Request deserialize(std::string_view data) {
    auto cmd_end = data.find(' ');
    auto cmd_sv = (cmd_end == std::string_view::npos) ? data : data.substr(0, cmd_end);
    Request req{stringToCommand(cmd_sv), {}};

    if (cmd_end != std::string_view::npos) {
      auto rest = data.substr(cmd_end + 1);
      size_t start = 0;
      while (start < rest.size()) {
        auto pos = rest.find(' ', start);
        auto token = rest.substr(start, (pos == std::string_view::npos) ? std::string_view::npos : pos - start);
        if (!token.empty()) {
          req.args.emplace_back(token);
        }
        if (pos == std::string_view::npos) break;
        start = pos + 1;
      }
    }
    return req;
  }
};

// Version 2: the frame length is in network byte order. Version 1 sent it in
// host order, so a daemon and a client of different versions must not read
// each other's frames; they fail with EPROTO.
constexpr uint8_t PROTOCOL_VERSION = 2;
constexpr int64_t kMsPerSec = 1000;
constexpr int64_t kNsPerMs = 1000000;
constexpr int kDefaultIpcTimeoutMs = 2000;
constexpr size_t kHeaderSize = 5;
constexpr uint32_t kMaxFrameSize = 1024 * 1024;

// How far a frame that arrives piece by piece has come.
enum class FrameState : std::uint8_t {
  Incomplete, // more bytes are needed
  Complete,   // header and payload are there
  BadVersion, // the first byte is not PROTOCOL_VERSION
  TooLong     // the payload is longer than the reader takes
};

struct FrameCheck {
  FrameState state = FrameState::Incomplete;
  // The size of the whole frame as far as it is known: the header alone
  // until the length has arrived.
  size_t total = kHeaderSize;
};

// Looks at the first bytes of a frame and reads nothing itself. A reader that
// must not wait for a slow sender collects the bytes without blocking and
// asks here how many it still needs. Another version shows at the first byte.
inline FrameCheck checkFrame(std::string_view received,
                             uint32_t max_payload = kMaxFrameSize) {
  FrameCheck check;
  if (received.empty()) {
    return check;
  }
  if (static_cast<uint8_t>(received.front()) != PROTOCOL_VERSION) {
    check.state = FrameState::BadVersion;
    return check;
  }
  if (received.size() < kHeaderSize) {
    return check;
  }
  uint32_t len_net = 0;
  std::memcpy(&len_net, received.data() + 1, sizeof(len_net));
  const uint32_t len = ntohl(len_net);
  if (len > max_payload) {
    check.state = FrameState::TooLong;
    return check;
  }
  check.total = kHeaderSize + len;
  if (received.size() >= check.total) {
    check.state = FrameState::Complete;
  }
  return check;
}

inline int64_t _now_ms() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * kMsPerSec + ts.tv_nsec / kNsPerMs;
}

inline bool send_message(int fd, std::string_view msg,
                         int timeout_ms = kDefaultIpcTimeoutMs) {
    if (msg.size() > kMaxFrameSize) {
        errno = EMSGSIZE;
        return false;
    }
    const int64_t deadline = _now_ms() + timeout_ms;
    std::array<char, kHeaderSize> header{};
    header.at(0) = static_cast<char>(PROTOCOL_VERSION);
    const auto len = static_cast<uint32_t>(msg.size());
    const uint32_t len_net = htonl(len);
    std::memcpy(header.data() + 1, &len_net, sizeof(len_net));

    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif

    auto send_all = [&](const char *buf, size_t length) -> bool {
        size_t sent = 0;
        while (sent < length) {
            const int64_t remaining = deadline - _now_ms();
            if (remaining <= 0) {
                errno = ETIMEDOUT;
                return false;
            }
            struct pollfd pfd{fd, POLLOUT, 0};
            const int timeout =
                static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
            const int ret = poll(&pfd, 1, timeout);
            if (ret < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (ret == 0) {
                errno = ETIMEDOUT;
                return false;
            }
            const ssize_t n = send(fd, buf + sent, length - sent, flags);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return false;
            }
            if (n == 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    };

    return send_all(header.data(), header.size()) &&
           send_all(msg.data(), len);
}

inline bool recv_message(int fd, std::string &out_msg,
                         int timeout_ms = kDefaultIpcTimeoutMs) {
    const int64_t deadline = _now_ms() + timeout_ms;
    auto recv_all = [&](char *buf, size_t length) -> bool {
        size_t received = 0;
        while (received < length) {
            const int64_t remaining = deadline - _now_ms();
            if (remaining <= 0) {
                errno = ETIMEDOUT;
                return false;
            }
            struct pollfd pfd{fd, POLLIN, 0};
            const int timeout =
                static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
            const int ret = poll(&pfd, 1, timeout);
            if (ret < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (ret == 0) {
                errno = ETIMEDOUT;
                return false;
            }
            const ssize_t n = recv(fd, buf + received, length - received,
                                   MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return false;
            }
            if (n == 0) return false;
            received += static_cast<size_t>(n);
        }
        return true;
    };

    std::array<char, kHeaderSize> header{};
    if (!recv_all(header.data(), header.size())) return false;

    if (static_cast<uint8_t>(header.at(0)) != PROTOCOL_VERSION) {
        errno = EPROTO;
        return false;
    }
    uint32_t len_net = 0;
    std::memcpy(&len_net, header.data() + 1, sizeof(len_net));
    const uint32_t len = ntohl(len_net);

    if (len > kMaxFrameSize) {
        errno = EMSGSIZE;
        return false;
    }

    std::string payload(len, '\0');
    if (!recv_all(payload.data(), len)) return false;
    out_msg = std::move(payload);
    return true;
}

} // namespace protocol
} // namespace linuxcampam
