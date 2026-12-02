#include "server/replication/socket_io.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <string>

namespace nvecd::server::replication {

namespace {

using Clock = std::chrono::steady_clock;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

}  // namespace

utils::Error LinkLost(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kReplicationLinkLost, message);
}

std::string ErrnoText(int error) {
  return std::string(std::strerror(error));
}

int PollTimeoutMs(Clock::time_point deadline) {
  // Rounded up: a truncated sub-millisecond remainder would expire before the deadline.
  const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
  return static_cast<int>(std::clamp<int64_t>(remaining, 0, std::numeric_limits<int>::max()));
}

utils::Expected<void, utils::Error> ReadExact(int fd, uint8_t* data, size_t size, Clock::time_point deadline) {
  size_t done = 0;
  while (done < size) {
    const int timeout_ms = PollTimeoutMs(deadline);
    if (timeout_ms <= 0) {
      return utils::MakeUnexpected(LinkLost("No frame from the peer within the replication timeout"));
    }
    pollfd pfd{fd, POLLIN, 0};
    const int ready = ::poll(&pfd, 1, timeout_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      return utils::MakeUnexpected(LinkLost("poll failed: " + ErrnoText(errno)));
    }
    if (ready == 0) {
      continue;
    }
    const ssize_t got = ::recv(fd, data + done, size - done, 0);
    if (got > 0) {
      done += static_cast<size_t>(got);
      continue;
    }
    if (got == 0) {
      return utils::MakeUnexpected(LinkLost("Peer closed the connection"));
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
      continue;
    }
    return utils::MakeUnexpected(LinkLost("recv failed: " + ErrnoText(errno)));
  }
  return {};
}

utils::Expected<Frame, utils::Error> ReadFrame(int fd, Clock::time_point deadline) {
  std::array<uint8_t, kFrameHeaderSize> header_bytes{};
  auto read = ReadExact(fd, header_bytes.data(), header_bytes.size(), deadline);
  if (!read) {
    return utils::MakeUnexpected(read.error());
  }
  auto header = DecodeFrameHeader(header_bytes.data());
  if (!header) {
    return utils::MakeUnexpected(header.error());
  }
  Frame frame;
  frame.type = header->type;
  frame.payload.resize(header->length);
  read = ReadExact(fd, frame.payload.data(), frame.payload.size(), deadline);
  if (!read) {
    return utils::MakeUnexpected(read.error());
  }
  auto verified = VerifyPayload(*header, frame.payload.data(), frame.payload.size());
  if (!verified) {
    return utils::MakeUnexpected(verified.error());
  }
  return frame;
}

utils::Expected<void, utils::Error> SendAll(int fd, const std::vector<uint8_t>& bytes) {
  size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t sent = ::send(fd, bytes.data() + offset, bytes.size() - offset, kSendFlags);
    if (sent > 0) {
      offset += static_cast<size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    const int error = sent == 0 ? EPIPE : errno;
    return utils::MakeUnexpected(LinkLost("send failed: " + ErrnoText(error)));
  }
  return {};
}

void ConfigureSocket(int fd, uint32_t timeout_ms) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
#ifdef SO_NOSIGPIPE
  const int enabled = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  timeval send_timeout{};
  send_timeout.tv_sec = static_cast<time_t>(timeout_ms / 1000);
  send_timeout.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
}

}  // namespace nvecd::server::replication
