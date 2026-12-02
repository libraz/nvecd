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
#include "server/server_types.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

// Forward declarations
class ThreadPool;

/**
 * @brief Network connection acceptor
 *
 * This class handles socket creation, accept loop, and connection dispatch.
 * It is isolated from application logic for independent testing.
 *
 * Key responsibilities:
 * - Create and configure server socket
 * - Accept incoming connections
 * - Dispatch connections to thread pool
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
  /**
   * @brief Connection handler callback type
   *
   * Invoked on a pool worker for each accepted connection. The acceptor keeps
   * ownership of the descriptor and closes it once the handler returns, so the
   * handler must not close it.
   */
  using ConnectionHandler = std::function<void(int client_fd)>;

  /// Invoked inline by the accept thread; true transfers fd ownership to the reactor.
  using ReactorHandler = std::function<bool(int client_fd)>;

  /**
   * Writes a refusal to a connection the acceptor is about to close: an ACL
   * denial or a connection limit. Called on the accept thread, so it must not
   * block; delivery is best effort and the acceptor closes the socket after.
   */
  using RefusalWriter = std::function<void(int client_fd, const utils::Error& refusal)>;

  /**
   * @brief Construct a ConnectionAcceptor
   * @param config Server configuration
   * @param thread_pool Thread pool for connection handling
   */
  ConnectionAcceptor(ServerConfig config, ThreadPool* thread_pool);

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
   * descriptors are shut down but never closed here: each one is owned either
   * by the reactor connection or by the worker task that is handling it.
   */
  void Stop();

  /**
   * @brief Set connection handler callback
   * @param handler Callback to handle accepted connections
   */
  void SetConnectionHandler(ConnectionHandler handler);

  /** Install the reactor registration callback before Start(). */
  void SetReactorHandler(ReactorHandler handler);

  /** Replace the default refusal, one `ERROR <TOKEN> <text>` line, before Start(). */
  void SetRefusalWriter(RefusalWriter writer) { refusal_writer_ = std::move(writer); }

  /**
   * @brief Admit connections against a budget shared with other acceptors
   *
   * Without it the acceptor enforces max_connections on its own connections only.
   * Install before Start(). The slot is returned by RemoveConnection().
   */
  void SetConnectionBudget(std::shared_ptr<ConnectionBudget> budget) { budget_ = std::move(budget); }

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

  ServerConfig config_;
  ThreadPool* thread_pool_;
  ConnectionHandler connection_handler_;
  ReactorHandler reactor_handler_;
  RefusalWriter refusal_writer_;
  std::shared_ptr<ConnectionBudget> budget_;

  /// Listening socket. Atomic because Stop() swaps it out and closes it while
  /// the accept thread is reading it; the thread must never pass a stale (and
  /// possibly already reused) descriptor number to accept().
  std::atomic<int> server_fd_{-1};
  uint16_t actual_port_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> should_stop_{false};
  std::unique_ptr<std::thread> accept_thread_;

  std::set<int> active_fds_;
  std::unordered_map<std::string, int> per_ip_connections_;  ///< Active connections per IP
  std::mutex fds_mutex_;
  std::unordered_map<int, std::string> fd_to_ip_;  ///< Map fd to client IP for cleanup

  std::string unix_socket_path_;  ///< Non-empty when in UDS mode
  int unix_socket_parent_fd_ = -1;
  std::string unix_socket_filename_;
  dev_t unix_socket_device_ = 0;
  ino_t unix_socket_inode_ = 0;
};

}  // namespace nvecd::server
