/**
 * @file switching_proxy.h
 * @brief In-process TCP proxy that stands in for a virtual IP in replication tests
 *
 * One loopback listener forwards bytes to a settable upstream without parsing
 * them; the test decides when to switch. A connection keeps the upstream it
 * was opened with until either side closes, as behind an L4 load balancer
 * after a VIP move. DropAll() instead closes every live connection at once,
 * as a VIP move that resets established flows does. Both behaviours exist.
 * DropAfterUpstreamBytes() cuts one connection at an exact byte offset of the
 * upstream's stream and partitions the proxy until the next SetUpstream().
 */

#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nvecd::test {

/**
 * @brief Loopback TCP proxy with a switchable upstream
 *
 * Start() binds 127.0.0.1 on an OS-chosen port. Every accepted client is
 * connected to the upstream current at accept time and pumped by its own
 * thread. Stop() (also run by the destructor) closes the listener and every
 * connection and joins every thread.
 */
class SwitchingProxy {
 public:
  SwitchingProxy() = default;
  ~SwitchingProxy() { Stop(); }

  SwitchingProxy(const SwitchingProxy&) = delete;
  SwitchingProxy& operator=(const SwitchingProxy&) = delete;
  SwitchingProxy(SwitchingProxy&&) = delete;
  SwitchingProxy& operator=(SwitchingProxy&&) = delete;

  /// Bind the listener and start accepting; false when a socket call fails.
  bool Start() {
    if (accept_thread_.joinable()) {
      return true;
    }
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return false;
    }
    const int enable = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(listen_fd_, kListenBacklog) < 0 ||
        getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0 || pipe(wake_pipe_.data()) < 0) {
      CloseListener();
      return false;
    }
    port_ = ntohs(addr.sin_port);
    accept_thread_ = std::thread([this] { AcceptLoop(); });
    return true;
  }

  /// Close the listener and every connection, then join every thread. Idempotent.
  void Stop() {
    if (accept_thread_.joinable()) {
      const char wake = 1;
      (void)write(wake_pipe_[1], &wake, 1);
      accept_thread_.join();
    }
    DropAll();
    CloseListener();
  }

  /// Port clients connect to; 0 before Start().
  uint16_t port() const { return port_; }

  /// Where connections accepted from now on go. Live connections keep their upstream.
  void SetUpstream(const std::string& host, uint16_t port) {
    std::lock_guard<std::mutex> lock(mutex_);
    upstream_host_ = host;
    upstream_port_ = port;
  }

  /**
   * @brief Arm a one-shot cut at byte @p bytes of an upstream's stream
   *
   * Applies to connections accepted from now on. The first of them whose
   * upstream sends more than @p bytes has exactly @p bytes forwarded to its
   * client; then both legs close and new clients are closed on accept, as
   * with no upstream, until SetUpstream() is called. The cut disarms itself.
   */
  void DropAfterUpstreamBytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    drop_after_bytes_ = bytes;
    drop_tripped_ = false;
  }

  /// Whether an armed cut has closed a connection.
  bool DropTripped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return drop_tripped_;
  }

  /// Bytes each connection has forwarded from its upstream so far, in accept order since Start().
  std::vector<uint64_t> UpstreamBytesPerConnection() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint64_t> bytes;
    bytes.reserve(upstream_bytes_.size());
    for (const auto& counter : upstream_bytes_) {
      bytes.push_back(counter->load());
    }
    return bytes;
  }

  /// Close every live client connection and its upstream leg, and wait for their pumps to exit.
  void DropAll() {
    std::list<std::unique_ptr<Connection>> dropped;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& conn : connections_) {
        ShutdownBoth(*conn);
      }
      dropped.swap(connections_);
    }
    for (auto& conn : dropped) {
      Finish(*conn);
    }
  }

  /// Connections whose pump is still running.
  size_t ActiveConnections() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t active = 0;
    for (const auto& conn : connections_) {
      active += conn->done.load() ? 0 : 1;
    }
    return active;
  }

  /// Clients accepted since Start(), whether or not the upstream connect succeeded.
  uint64_t TotalAccepted() const { return total_accepted_.load(); }

 private:
  static constexpr int kListenBacklog = 64;
  static constexpr size_t kPumpBufferBytes = 64 * 1024;

  struct Connection {
    int client_fd = -1;
    int upstream_fd = -1;
    uint64_t drop_after_bytes = 0;  ///< 0 = no cut armed for this connection
    std::shared_ptr<std::atomic<uint64_t>> upstream_bytes;
    std::thread pump;
    std::atomic<bool> done{false};
  };

  static void SuppressSigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    const int enable = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof(enable));
#else
    (void)fd;
#endif
  }

  static int SendFlags() {
#ifdef MSG_NOSIGNAL
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
  }

  /// Blocking connect; the upstream is a loopback node, so refusal is immediate.
  static int ConnectUpstream(const std::string& host, uint16_t port) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
      close(fd);
      return -1;
    }
    SuppressSigpipe(fd);
    return fd;
  }

  static bool SendAll(int fd, const char* data, size_t size) {
    while (size > 0) {
      const ssize_t sent = send(fd, data, size, SendFlags());
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent <= 0) {
        return false;
      }
      data += sent;
      size -= static_cast<size_t>(sent);
    }
    return true;
  }

  /// Wake a pump by shutting both legs; the fds stay open until Finish() so they cannot be reused meanwhile.
  static void ShutdownBoth(Connection& conn) {
    shutdown(conn.client_fd, SHUT_RDWR);
    shutdown(conn.upstream_fd, SHUT_RDWR);
  }

  static void Finish(Connection& conn) {
    if (conn.pump.joinable()) {
      conn.pump.join();
    }
    close(conn.client_fd);
    close(conn.upstream_fd);
  }

  /// Forward bytes both ways until either side closes or errors, then shut both legs.
  void Pump(Connection* conn) {
    std::array<char, kPumpBufferBytes> buffer{};
    std::array<pollfd, 2> fds{pollfd{conn->client_fd, POLLIN, 0}, pollfd{conn->upstream_fd, POLLIN, 0}};
    bool open = true;
    while (open) {
      if (poll(fds.data(), fds.size(), -1) < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      for (size_t side = 0; side < fds.size() && open; ++side) {
        if (fds[side].revents == 0) {
          continue;
        }
        const ssize_t received = recv(fds[side].fd, buffer.data(), buffer.size(), 0);
        if (received < 0 && errno == EINTR) {
          continue;
        }
        if (received <= 0) {
          open = false;
          break;
        }
        size_t forward = static_cast<size_t>(received);
        bool cut = false;
        if (fds[side].fd == conn->upstream_fd) {
          const uint64_t sent_before = conn->upstream_bytes->load();
          if (conn->drop_after_bytes != 0 && sent_before + forward > conn->drop_after_bytes && ClaimCut()) {
            forward = static_cast<size_t>(conn->drop_after_bytes - sent_before);
            cut = true;
          }
          conn->upstream_bytes->store(sent_before + forward);
        }
        open = SendAll(fds[1 - side].fd, buffer.data(), forward) && !cut;
      }
    }
    ShutdownBoth(*conn);
    conn->done.store(true);
  }

  /// Take the armed cut for the calling connection and partition the proxy; false when another took it.
  bool ClaimCut() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (drop_after_bytes_ == 0) {
      return false;
    }
    drop_after_bytes_ = 0;
    drop_tripped_ = true;
    upstream_port_ = 0;
    return true;
  }

  void AcceptLoop() {
    std::array<pollfd, 2> fds{pollfd{listen_fd_, POLLIN, 0}, pollfd{wake_pipe_[0], POLLIN, 0}};
    while (true) {
      if (poll(fds.data(), fds.size(), -1) < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (fds[1].revents != 0) {
        return;
      }
      if (fds[0].revents == 0) {
        continue;
      }
      const int client_fd = accept(listen_fd_, nullptr, nullptr);
      if (client_fd < 0) {
        continue;
      }
      total_accepted_.fetch_add(1);
      SuppressSigpipe(client_fd);
      Admit(client_fd);
      ReapFinished();
    }
  }

  void Admit(int client_fd) {
    std::string host;
    uint16_t port = 0;
    uint64_t drop_after_bytes = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      host = upstream_host_;
      port = upstream_port_;
      drop_after_bytes = drop_after_bytes_;
    }
    const int upstream_fd = port == 0 ? -1 : ConnectUpstream(host, port);
    if (upstream_fd < 0) {
      close(client_fd);
      return;
    }
    auto conn = std::make_unique<Connection>();
    conn->client_fd = client_fd;
    conn->upstream_fd = upstream_fd;
    conn->drop_after_bytes = drop_after_bytes;
    conn->upstream_bytes = std::make_shared<std::atomic<uint64_t>>(0);
    Connection* raw = conn.get();
    std::lock_guard<std::mutex> lock(mutex_);
    upstream_bytes_.push_back(conn->upstream_bytes);
    connections_.push_back(std::move(conn));
    raw->pump = std::thread([this, raw] { Pump(raw); });
  }

  void ReapFinished() {
    std::list<std::unique_ptr<Connection>> finished;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto it = connections_.begin(); it != connections_.end();) {
        if ((*it)->done.load()) {
          finished.push_back(std::move(*it));
          it = connections_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& conn : finished) {
      Finish(*conn);
    }
  }

  void CloseListener() {
    for (int* fd : {&listen_fd_, &wake_pipe_[0], &wake_pipe_[1]}) {
      if (*fd >= 0) {
        close(*fd);
        *fd = -1;
      }
    }
  }

  int listen_fd_ = -1;
  std::array<int, 2> wake_pipe_{-1, -1};
  uint16_t port_ = 0;
  std::thread accept_thread_;
  std::atomic<uint64_t> total_accepted_{0};

  mutable std::mutex mutex_;  ///< Guards the upstream, the armed cut and the connection lists
  std::string upstream_host_ = "127.0.0.1";
  uint16_t upstream_port_ = 0;
  uint64_t drop_after_bytes_ = 0;
  bool drop_tripped_ = false;
  std::list<std::unique_ptr<Connection>> connections_;
  std::vector<std::shared_ptr<std::atomic<uint64_t>>> upstream_bytes_;  ///< Per connection, accept order
};

}  // namespace nvecd::test
