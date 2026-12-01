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
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nvecd::testing {

/**
 * @brief Loopback TCP or Unix socket listener that replies to each request line from a fixed script
 *
 * Accepts a single connection. The n-th complete line received is answered
 * with the n-th scripted reply; once the script is exhausted the last reply is
 * repeated. The peer must disconnect before the server is destroyed. A non-zero
 * @c reply_delay holds every reply back for that long after its request line.
 * A non-empty @c unix_socket_path listens on that Unix socket path instead of TCP;
 * the path is unlinked before binding and when the server is destroyed.
 */
class CannedResponseServer {
 public:
  explicit CannedResponseServer(std::vector<std::string> replies, bool close_after_script = false,
                                std::chrono::milliseconds reply_delay = std::chrono::milliseconds::zero(),
                                std::string unix_socket_path = {})
      : replies_(std::move(replies)),
        close_after_script_(close_after_script),
        reply_delay_(reply_delay),
        unix_socket_path_(std::move(unix_socket_path)) {
    if (!unix_socket_path_.empty()) {
      ListenOnUnixSocket();
      return;
    }
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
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
    if (replies_.empty()) {
      return;
    }
    const int connection = ::accept(listener_, nullptr, nullptr);
    if (connection < 0) {
      return;
    }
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
        const std::string& reply = replies_[reply_index < replies_.size() ? reply_index : replies_.size() - 1];
        ++reply_index;
        if (reply_delay_ > std::chrono::milliseconds::zero()) {
          std::this_thread::sleep_for(reply_delay_);
        }
        if (::send(connection, reply.data(), reply.size(), 0) < 0) {
          ::close(connection);
          return;
        }
        if (close_after_script_ && reply_index >= replies_.size()) {
          ::close(connection);
          return;
        }
        line_end = pending.find('\n');
      }
    }
    ::close(connection);
  }

  std::vector<std::string> replies_;
  mutable std::mutex commands_mutex_;
  std::vector<std::string> commands_;
  int listener_ = -1;
  uint16_t port_ = 0;
  bool close_after_script_ = false;
  std::chrono::milliseconds reply_delay_;
  std::string unix_socket_path_;
  std::thread worker_;
};

}  // namespace nvecd::testing
