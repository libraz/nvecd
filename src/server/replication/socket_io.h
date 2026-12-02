/**
 * @file socket_io.h
 * @brief Deadline-bounded frame I/O on a blocking replication socket
 *
 * A failure of the link itself (peer closed, deadline passed, poll/recv/send
 * error) is kReplicationLinkLost. A frame that fails validation keeps the
 * protocol's kReplicationProtocolError. Either way the caller drops the
 * connection.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "server/replication/protocol.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::replication {

/// One received frame; its payload has been checked against the header length and CRC.
struct Frame {
  FrameType type = FrameType::kHello;
  std::vector<uint8_t> payload;
};

/// A kReplicationLinkLost error carrying @p message.
utils::Error LinkLost(const std::string& message);

/// strerror() text of @p error.
std::string ErrnoText(int error);

/// Milliseconds until @p deadline as a poll() timeout, clamped to [0, INT_MAX].
int PollTimeoutMs(std::chrono::steady_clock::time_point deadline);

/// Run a payload decoder over @p frame's payload.
template <typename T>
utils::Expected<T, utils::Error> DecodePayload(utils::Expected<T, utils::Error> (*decode)(const uint8_t*, size_t),
                                               const Frame& frame) {
  return decode(frame.payload.data(), frame.payload.size());
}

/**
 * @brief Read exactly @p size bytes from @p fd
 *
 * Short reads and EINTR are retried. Fails with kReplicationLinkLost once
 * @p deadline passes, the peer closes, or poll/recv fails.
 */
utils::Expected<void, utils::Error> ReadExact(int fd, uint8_t* data, size_t size,
                                              std::chrono::steady_clock::time_point deadline);

/**
 * @brief Read one whole frame before @p deadline
 *
 * The header is decoded before any payload byte is read, so an unknown type
 * or a length above kMaxFramePayload fails without reading the payload
 * (kReplicationProtocolError), as does a payload whose CRC does not match.
 */
utils::Expected<Frame, utils::Error> ReadFrame(int fd, std::chrono::steady_clock::time_point deadline);

/**
 * @brief Write all of @p bytes to @p fd
 *
 * Retries short writes and EINTR, and never raises SIGPIPE where MSG_NOSIGNAL
 * exists (elsewhere the socket needs SO_NOSIGPIPE). Bounded by the socket's
 * SO_SNDTIMEO. A timeout, a closed peer or any other error is
 * kReplicationLinkLost.
 */
utils::Expected<void, utils::Error> SendAll(int fd, const std::vector<uint8_t>& bytes);

/// Clears O_NONBLOCK, sets SO_NOSIGPIPE where present, and sets SO_SNDTIMEO to @p timeout_ms.
void ConfigureSocket(int fd, uint32_t timeout_ms);

}  // namespace nvecd::server::replication
