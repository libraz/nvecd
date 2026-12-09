/**
 * @file connection_acceptor.h
 * @brief Network connection acceptor
 */

#pragma once

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>

#include "server/connection_budget.h"
#include "server/refusal_log.h"
#include "server/server_types.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

/**
 * @brief Network connection acceptor
 *
 * This class handles socket creation, accept loop, and connection dispatch.
 * It is isolated from application logic for independent testing.
 *
 * Key responsibilities:
 * - Create and configure server socket
 * - Accept incoming connections
 * - Hand accepted connections to the reactor
 * - Track active connections
 * - Handle graceful shutdown
 *
 * Design principles:
 * - Single responsibility: network I/O only
 * - Testable without real network (can mock handler)
 * - Reusable for HTTP server, gRPC, etc.
 * - Thread-safe connection tracking
 */
class ConnectionAcceptor {
 public:
  /// Invoked inline by the accept thread; true transfers fd ownership to the handler, false leaves it with the
  /// acceptor.
  using ReactorHandler = std::function<bool(int client_fd)>;

  /**
   * Writes a refusal to a connection the acceptor is about to close: an ACL
   * denial or a connection limit. Called on the accept thread, so it must not
   * block; delivery is best effort and the acceptor closes the socket after.
   */
  using RefusalWriter = std::function<void(int client_fd, const utils::Error& refusal)>;

  /// The ServerStats member each accept-time refusal reason adds one to; a null member counts nothing.
  struct RefusalCounters {
    std::atomic<uint64_t> ServerStats::*limit = nullptr;
    std::atomic<uint64_t> ServerStats::*acl = nullptr;
    std::atomic<uint64_t> ServerStats::*per_ip = nullptr;
  };

  /**
   * @brief Construct a ConnectionAcceptor
   * @param config Server configuration
   */
  explicit ConnectionAcceptor(ServerConfig config);

  // Disable copy and move
  ConnectionAcceptor(const ConnectionAcceptor&) = delete;
  ConnectionAcceptor& operator=(const ConnectionAcceptor&) = delete;
  ConnectionAcceptor(ConnectionAcceptor&&) = delete;
  ConnectionAcceptor& operator=(ConnectionAcceptor&&) = delete;

  ~ConnectionAcceptor();

  /**
   * @brief Start accepting connections
   * @return Expected<void, Error> - Success or error details
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Start();

  /**
   * @brief Stop accepting connections
   *
   * Closes the listening socket and joins the accept thread. Accepted client
   * descriptors are never closed here: each one is owned by its reactor
   * connection.
   */
  void Stop();

  /** Install the reactor registration callback before Start(). */
  void SetReactorHandler(ReactorHandler handler);

  /** Replace the default refusal, one `ERROR <TOKEN> <text>` line, before Start(). */
  void SetRefusalWriter(RefusalWriter writer) { refusal_writer_ = std::move(writer); }

  /**
   * @brief Admit connections against a budget shared with other acceptors
   *
   * Without it the acceptor enforces max_connections and max_connections_per_ip on its own
   * connections only. Install before Start(). The slot and the address count are returned by
   * RemoveConnection().
   */
  void SetConnectionBudget(std::shared_ptr<ConnectionBudget> budget) { budget_ = std::move(budget); }

  /**
   * Count each refused connection in @p stats, in the member @p counters names for its reason. A null @p stats (the
   * default) or a null member counts nothing. Before Start().
   */
  void SetRefusalCounters(ServerStats* stats, RefusalCounters counters) {
    stats_ = stats;
    refusal_counters_ = counters;
  }

  /** Remove a connection from accounting after the reactor releases it. */
  void RemoveConnection(int socket_fd);

  /**
   * @brief Get actual port being listened on
   * @return Port number (useful when config.port = 0)
   */
  uint16_t GetPort() const { return actual_port_; }

  /**
   * @brief Check if acceptor is running
   * @return true if accepting connections
   */
  bool IsRunning() const { return running_; }

  /**
   * @brief Check if this acceptor is in Unix domain socket mode
   * @return true if listening on a Unix socket
   */
  bool IsUnixSocket() const { return !unix_socket_path_.empty(); }

 private:
  /**
   * @brief Accept loop (runs in separate thread)
   */
  void AcceptLoop();

  /**
   * @brief Set socket options (SO_REUSEADDR, SO_KEEPALIVE, etc.)
   * @param socket_fd Socket file descriptor
   * @return true if successful
   */
  bool SetSocketOptions(int socket_fd) const;

  /** Apply receive/send buffer settings to an accepted client socket. */
  void SetClientSocketOptions(int socket_fd) const;

  /// Add one to @p counter of the installed ServerStats, if any.
  void CountRefusal(std::atomic<uint64_t> ServerStats::*counter);

  ServerConfig config_;
  ReactorHandler reactor_handler_;
  RefusalWriter refusal_writer_;
  std::shared_ptr<ConnectionBudget> budget_;
  ServerStats* stats_ = nullptr;
  RefusalCounters refusal_counters_;
  RefusalLog refusal_log_;

  /// Listening socket. Atomic because Stop() swaps it out and closes it while
  /// the accept thread is reading it; the thread must never pass a stale (and
  /// possibly already reused) descriptor number to accept().
  std::atomic<int> server_fd_{-1};
  uint16_t actual_port_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> should_stop_{false};
  std::unique_ptr<std::thread> accept_thread_;

  std::set<int> active_fds_;
  std::mutex fds_mutex_;
  std::unordered_map<int, std::string> fd_to_ip_;  ///< Map fd to client IP for cleanup

  std::string unix_socket_path_;  ///< Non-empty when in UDS mode
  int unix_socket_parent_fd_ = -1;
  std::string unix_socket_filename_;
  dev_t unix_socket_device_ = 0;
  ino_t unix_socket_inode_ = 0;
};

}  // namespace nvecd::server
