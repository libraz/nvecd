/**
 * @file canned_response_server.h
 * @brief Minimal TCP peer that answers each received line with a scripted reply
 *
 * Some wire responses only appear under a server configuration that is
 * awkward to drive from a unit test (the asynchronous DUMP SAVE reply needs a
 * forking snapshot writer, for example). Serving the exact bytes lets the
 * client-side parsing of those responses be pinned deterministically.
 */

#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nvecd::testing {

/**
 * @brief Loopback TCP or Unix socket listener that replies to each request line from a fixed script
 *
 * Serves one scripted session per accepted connection, in order; the default
 * constructor scripts a single session. Within a session the n-th complete line
 * received is answered with the n-th reply; once the script is exhausted the
 * last reply is repeated. A session ends when the peer disconnects, or after its
 * last reply when it closes after the script. The peer must disconnect before
 * the server is destroyed; sessions never connected are skipped. A non-zero
 * @c reply_delay holds every reply back for that long after its request line.
 * A non-empty @c unix_socket_path listens on that Unix socket path instead of TCP;
 * the path is unlinked before binding and when the server is destroyed.
 */
class CannedResponseServer {
 public:
  /// The script of one accepted connection.
  struct Session {
    std::vector<std::string> replies;
    bool close_after_script = false;
  };

  /// Takes a braced list of replies; without it GCC finds such a list ambiguous between the two vector overloads.
  explicit CannedResponseServer(std::initializer_list<std::string> replies, bool close_after_script = false,
                                std::chrono::milliseconds reply_delay = std::chrono::milliseconds::zero(),
                                std::string unix_socket_path = {})
      : CannedResponseServer(std::vector<std::string>(replies), close_after_script, reply_delay,
                             std::move(unix_socket_path)) {}

  explicit CannedResponseServer(std::vector<std::string> replies, bool close_after_script = false,
                                std::chrono::milliseconds reply_delay = std::chrono::milliseconds::zero(),
                                std::string unix_socket_path = {})
      : CannedResponseServer(std::vector<Session>{Session{std::move(replies), close_after_script}}, reply_delay,
                             std::move(unix_socket_path)) {}

  explicit CannedResponseServer(std::vector<Session> sessions,
                                std::chrono::milliseconds reply_delay = std::chrono::milliseconds::zero(),
                                std::string unix_socket_path = {})
      : sessions_(std::move(sessions)), reply_delay_(reply_delay), unix_socket_path_(std::move(unix_socket_path)) {
    if (!unix_socket_path_.empty()) {
      ListenOnUnixSocket();
      return;
    }
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    ::fcntl(listener_, F_SETFD, FD_CLOEXEC);  // not inherited by a forked client
    if (listener_ < 0) {
      return;
    }
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
    if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener_, 1) != 0) {
      ::close(listener_);
      listener_ = -1;
      return;
    }
    socklen_t address_length = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
    ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &address_length);
    port_ = ntohs(address.sin_port);
    worker_ = std::thread([this]() { Serve(); });
  }

  ~CannedResponseServer() {
    stopping_.store(true);
    if (worker_.joinable()) {
      worker_.join();
    }
    if (listener_ >= 0) {
      ::close(listener_);
    }
    if (!unix_socket_path_.empty()) {
      ::unlink(unix_socket_path_.c_str());
    }
  }

  CannedResponseServer(const CannedResponseServer&) = delete;
  CannedResponseServer& operator=(const CannedResponseServer&) = delete;
  CannedResponseServer(CannedResponseServer&&) = delete;
  CannedResponseServer& operator=(CannedResponseServer&&) = delete;

  [[nodiscard]] uint16_t Port() const { return port_; }

  /// Whether the listener is up, over either transport.
  [[nodiscard]] bool Listening() const { return worker_.joinable(); }

  /// A short path under /tmp, unique per process and call (sun_path is about 104 bytes on macOS).
  static std::string UniqueUnixSocketPath() {
    static std::atomic<int> counter{0};
    return "/tmp/nvecd-canned-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1)) + ".sock";
  }

  [[nodiscard]] std::vector<std::string> Commands() const {
    std::lock_guard lock(commands_mutex_);
    return commands_;
  }

  /// Connections accepted so far.
  [[nodiscard]] size_t Accepted() const { return accepted_.load(); }

 private:
  void ListenOnUnixSocket() {
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    if (unix_socket_path_.size() >= sizeof(address.sun_path)) {
      return;
    }
    std::memcpy(address.sun_path, unix_socket_path_.c_str(), unix_socket_path_.size() + 1);
    ::unlink(unix_socket_path_.c_str());
    listener_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ::fcntl(listener_, F_SETFD, FD_CLOEXEC);  // not inherited by a forked client
    if (listener_ < 0) {
      return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
    if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener_, 1) != 0) {
      ::close(listener_);
      listener_ = -1;
      return;
    }
    worker_ = std::thread([this]() { Serve(); });
  }

  void Serve() {
    for (const Session& session : sessions_) {
      if (session.replies.empty()) {
        return;
      }
      const int connection = AcceptUnlessStopping();
      if (connection < 0) {
        return;
      }
      accepted_.fetch_add(1);
      ServeSession(connection, session);
    }
  }

  // Wait for a connection in short polls so the destructor can end an unused session.
  int AcceptUnlessStopping() {
    pollfd listening = {listener_, POLLIN, 0};
    while (!stopping_.load()) {
      const int ready = ::poll(&listening, 1, kAcceptPollMs);
      if (ready > 0) {
        return ::accept(listener_, nullptr, nullptr);
      }
      if (ready < 0 && errno != EINTR) {
        return -1;
      }
    }
    return -1;
  }

  void ServeSession(int connection, const Session& session) {
    const std::vector<std::string>& replies = session.replies;
    std::string pending;
    size_t reply_index = 0;
    while (true) {
      char buffer[512] = {};
      const ssize_t received = ::recv(connection, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        break;
      }
      pending.append(buffer, static_cast<size_t>(received));
      size_t line_end = pending.find('\n');
      while (line_end != std::string::npos) {
        {
          std::lock_guard lock(commands_mutex_);
          commands_.emplace_back(pending.data(), line_end + 1);
        }
        pending.erase(0, line_end + 1);
        const std::string& reply = replies[reply_index < replies.size() ? reply_index : replies.size() - 1];
        ++reply_index;
        if (reply_delay_ > std::chrono::milliseconds::zero()) {
          std::this_thread::sleep_for(reply_delay_);
        }
        if (::send(connection, reply.data(), reply.size(), 0) < 0) {
          ::close(connection);
          return;
        }
        if (session.close_after_script && reply_index >= replies.size()) {
          ::close(connection);
          return;
        }
        line_end = pending.find('\n');
      }
    }
    ::close(connection);
  }

  static constexpr int kAcceptPollMs = 20;

  std::vector<Session> sessions_;
  mutable std::mutex commands_mutex_;
  std::vector<std::string> commands_;
  int listener_ = -1;
  uint16_t port_ = 0;
  std::chrono::milliseconds reply_delay_;
  std::string unix_socket_path_;
  std::atomic<bool> stopping_{false};
  std::atomic<size_t> accepted_{0};
  std::thread worker_;
};

/**
 * @brief Loopback peer that answers one request with "OK " and @c filler_bytes bytes and no line end
 *
 * A client that stops reading and closes mid-send makes the remaining sends
 * fail; they are ignored rather than raising SIGPIPE in the test process.
 */
class FloodingPeer {
 public:
  explicit FloodingPeer(size_t filler_bytes) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    // A forked client must not inherit the listener.
    ::fcntl(listener_, F_SETFD, FD_CLOEXEC);
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t address_length = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
    if (listener_ < 0 || ::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener_, 1) != 0 ||
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &address_length) != 0) {
      return;
    }
    port_ = ntohs(address.sin_port);
    worker_ = std::thread([this, filler_bytes]() {
      const int connection = ::accept(listener_, nullptr, nullptr);
      ::close(listener_);
      if (connection < 0) {
        return;
      }
#ifdef SO_NOSIGPIPE
      const int enabled = 1;
      (void)::setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
      int flags = 0;
#ifdef MSG_NOSIGNAL
      flags |= MSG_NOSIGNAL;
#endif
      char request[256] = {};
      (void)::recv(connection, request, sizeof(request), 0);
      const std::string payload = "OK " + std::string(filler_bytes, 'x');
      size_t offset = 0;
      while (offset < payload.size()) {
        const ssize_t sent = ::send(connection, payload.data() + offset, payload.size() - offset, flags);
        if (sent < 0 && errno == EINTR) {
          continue;
        }
        if (sent <= 0) {
          break;
        }
        offset += static_cast<size_t>(sent);
      }
      (void)::recv(connection, request, sizeof(request), 0);  // Wait for the client to close
      ::close(connection);
    });
  }

  ~FloodingPeer() {
    if (worker_.joinable()) {
      worker_.join();
    } else if (listener_ >= 0) {
      ::close(listener_);
    }
  }

  FloodingPeer(const FloodingPeer&) = delete;
  FloodingPeer& operator=(const FloodingPeer&) = delete;
  FloodingPeer(FloodingPeer&&) = delete;
  FloodingPeer& operator=(FloodingPeer&&) = delete;

  [[nodiscard]] uint16_t Port() const { return port_; }

 private:
  int listener_ = -1;
  uint16_t port_ = 0;
  std::thread worker_;
};

}  // namespace nvecd::testing
