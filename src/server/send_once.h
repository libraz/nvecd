/**
 * @file send_once.h
 * @brief Best-effort, single non-blocking send used before closing a refused connection
 */

#pragma once

#include <sys/socket.h>

#include <string_view>

namespace nvecd::server {

/**
 * @brief Write @p bytes with one non-blocking send that never raises SIGPIPE
 *
 * Whatever the kernel does not take at once is dropped: a peer that does not
 * read must not stall the thread that refuses it.
 */
inline void SendOnce(int socket_fd, std::string_view bytes) {
#ifdef SO_NOSIGPIPE
  int enabled = 1;
  (void)setsockopt(socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
#ifdef MSG_NOSIGNAL
  constexpr int kFlags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
  constexpr int kFlags = MSG_DONTWAIT;
#endif
  (void)::send(socket_fd, bytes.data(), bytes.size(), kFlags);
}

}  // namespace nvecd::server
