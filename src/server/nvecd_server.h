/**
 * @file nvecd_server.h
 * @brief Main nvecd server
 */

#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/connection_acceptor.h"
#include "server/decay_scheduler.h"
#include "server/http_server.h"
#include "server/io_reactor.h"
#include "server/memory_guard.h"
#include "server/rate_limiter.h"
#include "server/refusal_log.h"
#include "server/replication/manager.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "server/snapshot_scheduler.h"
#include "server/thread_pool.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_fork.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {

/// Start-up options that come from the command line rather than the configuration file.
struct ServerOptions {
  /// Start as a replica with no source, overwriting the replication state (`--standby`).
  bool standby = false;
  /// Absolute directory of the configuration file; empty when started without one.
  std::string config_dir;
};

/**
 * @brief Main nvecd TCP server
 *
 * Coordinates all server components:
 * - EventStore: Event history management
 * - CoOccurrenceIndex: Co-occurrence tracking
 * - VectorStore: Vector storage
 * - SimilarityEngine: Similarity search
 * - RequestDispatcher: Command routing
 * - ConnectionAcceptor: Network handling
 * - ThreadPool: Connection handling
 *
 * Thread-safety:
 * - Start/Stop methods are not thread-safe (call from main thread only)
 * - All other methods are thread-safe
 *
 * Example:
 * @code
 * config::Config config = LoadConfig("config.yaml");
 * NvecdServer server(config);
 * auto result = server.Start();
 * if (!result) {
 *   std::cerr << "Failed to start: " << result.error().message() << std::endl;
 *   return 1;
 * }
 * // ... server runs ...
 * server.Stop();
 * @endcode
 */
class NvecdServer {
 public:
  /**
   * @brief Construct nvecd server
   * @param config Server configuration
   * @param options Command-line start-up options
   */
  explicit NvecdServer(config::Config config, ServerOptions options = {});

  /**
   * @brief Destructor (calls Stop if running)
   */
  ~NvecdServer();

  // Non-copyable and non-movable
  NvecdServer(const NvecdServer&) = delete;
  NvecdServer& operator=(const NvecdServer&) = delete;
  NvecdServer(NvecdServer&&) = delete;
  NvecdServer& operator=(NvecdServer&&) = delete;

  /**
   * @brief Start server
   *
   * Initializes all components and starts accepting connections.
   *
   * @return Expected<void, Error> Success or error details
   */
  utils::Expected<void, utils::Error> Start();

  /**
   * @brief Stop server
   *
   * Stops accepting new connections and waits for existing connections
   * to complete (with timeout).
   */
  void Stop();

  /**
   * @brief Check if server is running
   */
  bool IsRunning() const { return running_.load(); }

  /**
   * @brief Get the TCP port (0 when TCP is disabled)
   */
  uint16_t GetPort() const { return acceptor_ ? acceptor_->GetPort() : 0; }

  /**
   * @brief Get HTTP server port (0 when HTTP is disabled)
   */
  uint16_t GetHttpPort() const { return http_server_ ? static_cast<uint16_t>(http_server_->GetPort()) : 0; }

  /**
   * @brief Port the replication listener is bound to (0 when it is disabled)
   */
  uint16_t GetReplicationPort() const { return replication_acceptor_ ? replication_acceptor_->GetPort() : 0; }

  /**
   * @brief Get active connection count
   */
  size_t GetConnectionCount() const { return stats_.active_connections.load(); }

  /**
   * @brief Get total commands processed
   */
  uint64_t GetTotalCommands() const { return stats_.total_commands.load(); }

  /**
   * @brief Get server statistics
   */
  const ServerStats& GetStats() const { return stats_; }

 private:
  /**
   * @brief Initialize all server components
   * @return Expected<void, Error> Success or error
   */
  utils::Expected<void, utils::Error> InitializeComponents();

  /// Read the replication state before recovery (wal.enabled and wal.include_vectors only).
  utils::Expected<void, utils::Error> OpenReplicationManager();

  /// Bind the replication listener (when configured), start the manager and publish it.
  utils::Expected<void, utils::Error> StartReplication();

  /// Apply a runtime SET to the component that holds the value outside the configuration.
  void OnVariableChanged(const std::string& name, const std::string& value);

  /**
   * @brief Stop replication and the memory guard, refuse new snapshot sessions,
   *        join the snapshot and decay schedulers, and reap any snapshot child
   */
  void StopBackgroundWork();

  /**
   * @brief Tear down whatever a failed Start() brought up
   *
   * Runs on every Start() failure and from the destructor of a server that is
   * not running: network components first, then the background work, and the
   * WAL last, so no thread outlives a component it references.
   */
  void AbortStart();

  /**
   * @brief Process single request
   * @param request Request string
   * @param conn_ctx Connection context
   * @return Response string
   */
  std::string ProcessRequest(const std::string& request, ConnectionContext& conn_ctx);

  // Configuration
  config::Config config_;
  ServerOptions options_;

  // Server state
  std::atomic<bool> running_{false};
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};         // Set to true during snapshot save
  std::atomic<size_t> in_flight_requests_{0};  // TCP requests inside ProcessRequest
  std::mutex write_serialization_gate_;

  // Statistics
  ServerStats stats_;

  // Core components (owned)
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCacheController> cache_controller_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;

  // Handler context (must be declared before dispatcher_ to ensure proper initialization order)
  HandlerContext handler_ctx_{
      nullptr,     // event_store
      nullptr,     // co_index
      nullptr,     // vector_store
      nullptr,     // metadata_store
      nullptr,     // similarity_engine
      nullptr,     // cache
      nullptr,     // variable_manager
      stats_,      // stats
      &config_,    // config
      loading_,    // loading
      read_only_,  // read_only
      "",          // dump_dir - Will be initialized from config in InitializeComponents
      "",          // requirepass - Will be initialized from config in InitializeComponents
      ""           // config_dir - Will be initialized from options in InitializeComponents
  };

  // Server components (owned)
  std::unique_ptr<RequestDispatcher> dispatcher_;
  std::unique_ptr<ThreadPool> thread_pool_;
  std::unique_ptr<IoReactor> reactor_;
  std::unique_ptr<ConnectionAcceptor> acceptor_;
  std::unique_ptr<ConnectionAcceptor> unix_acceptor_;         ///< Unix domain socket acceptor (optional)
  std::unique_ptr<HttpServer> http_server_;                   // HTTP API server (optional)
  std::unique_ptr<RateLimiter> rate_limiter_;                 // Per-client rate limiter (optional)
  RefusalLog refusal_log_;                                    ///< Requests the TCP rate limit refused
  std::unique_ptr<storage::ForkSnapshotWriter> fork_writer_;  ///< Fork-based snapshot writer
  std::unique_ptr<SnapshotScheduler> snapshot_scheduler_;     ///< Background auto-snapshot scheduler
  std::unique_ptr<DecayScheduler> decay_scheduler_;           ///< Background co-occurrence decay scheduler
  std::unique_ptr<ConnectionAcceptor> replication_acceptor_;  ///< Replication listener (optional)

  /// Write-Ahead Log for durability (owned). Opened after stores are populated
  /// when config.wal.enabled; closed by Stop() or AbortStart() only after the
  /// schedulers that reference it are joined (flushes pending writes and joins
  /// its background sync thread).
  storage::WriteAheadLog wal_;

  /// Replication role, source and link (null when replication is not configured). Declared after
  /// the WAL and the handler context it uses, so it is destroyed first.
  std::unique_ptr<replication::Manager> replication_manager_;
  std::unique_ptr<MemoryGuard> memory_guard_;  ///< RSS watchdog behind memory.limit_mb
};

}  // namespace nvecd::server
