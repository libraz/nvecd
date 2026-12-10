/**
 * @file nvecd_server.cpp
 * @brief Implementation of NvecdServer
 */

#include "server/nvecd_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cache/similarity_cache.h"
#include "server/connection_budget.h"
#include "server/handlers/dump_handler.h"
#include "server/http_server.h"
#include "server/refusal_log.h"
#include "server/replication/protocol.h"
#include "server/request_dispatcher.h"
#include "server/send_once.h"
#include "storage/wal_checkpoint.h"
#include "utils/error.h"
#include "utils/network_utils.h"
#include "utils/path_utils.h"
#include "utils/structured_log.h"
#include "version.h"

namespace nvecd::server {

namespace {
constexpr int kShutdownCheckIntervalMs = 10;
/// Snapshot WAL-off decay maintenance writes inside snapshot.dir.
constexpr const char* kMaintenanceSnapshotFilename = "maintenance.nvec";
/// Connection slots of the replication listener, separate from the client budget.
constexpr size_t kReplicationConnectionBudget = 16;
/// Where the client listeners (TCP, Unix socket) count accept-time refusals; HTTP counts into the same members.
constexpr ConnectionAcceptor::RefusalCounters kClientRefusalCounters{&ServerStats::connections_refused_limit,
                                                                     &ServerStats::connections_refused_acl,
                                                                     &ServerStats::connections_refused_per_ip};
/// Where the replication listener counts them; it has no per-address limit.
constexpr ConnectionAcceptor::RefusalCounters kReplicationRefusalCounters{
    &ServerStats::replication_connections_refused_limit, &ServerStats::replication_connections_refused_acl, nullptr};

/// Listener settings every listener shares.
ServerConfig BaseServerConfig(const config::Config& config) {
  ServerConfig server_config;
  server_config.recv_buffer_bytes = config.perf.recv_buffer_bytes;
  server_config.send_buffer_bytes = config.perf.send_buffer_bytes;
  return server_config;
}

/// Restrict @p server_config to the configured allow-list.
void ApplyAllowList(ServerConfig& server_config, const config::Config& config) {
  server_config.allow_cidrs = config.network.allow_cidrs;
  server_config.parsed_allow_cidrs = utils::ParseCidrList(config.network.allow_cidrs);
}

/// Whether an enabled listener admits by network.allow_cidrs: TCP, HTTP and the replication listener do, the Unix
/// socket relies on filesystem permissions.
bool AnyListenerAppliesAllowList(const config::Config& config) {
  return config.api.tcp.enabled || config.api.http.enabled || config.replication.listen.enabled;
}

/// Write listener_stopped for a listener bound to @p bind:@p port.
void LogListenerStopped(utils::LogListener listener, const std::string& bind, uint16_t port) {
  utils::StructuredLog()
      .Event(utils::kLogListenerStopped)
      .Listener(listener)
      .Field(utils::kLogFieldBind, bind)
      .Field(utils::kLogFieldPort, static_cast<uint64_t>(port))
      .Info();
}

/// Write listener_stopped for the Unix-socket listener at @p path.
void LogUnixListenerStopped(const std::string& path) {
  utils::StructuredLog()
      .Event(utils::kLogListenerStopped)
      .Listener(utils::kLogListenerUnixSocket)
      .Field(utils::kLogFieldPath, path)
      .Info();
}

/// Dotted IPv4 address of @p fd's peer, or empty when it cannot be read.
std::string PeerIpv4(int fd) {
  sockaddr_storage peer{};
  socklen_t peer_len = sizeof(peer);
  if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len) != 0 || peer.ss_family != AF_INET) {
    return {};
  }
  const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(&peer);
  return utils::IPv4ToString(ntohl(ipv4->sin_addr.s_addr));
}
}  // namespace

NvecdServer::NvecdServer(config::Config config, ServerOptions options)
    : config_(std::move(config)), options_(std::move(options)) {}

NvecdServer::~NvecdServer() {
  if (running_.load()) {
    Stop();
  } else {
    AbortStart();
  }
}

utils::Expected<void, utils::Error> NvecdServer::Start() {
  if (running_.load()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kNetworkAlreadyRunning, "Server already running"));
  }

  // Initialize components
  auto init_result = InitializeComponents();
  if (!init_result) {
    AbortStart();
    return init_result;
  }

  // Resolve the worker count once; TCP and HTTP both size from it.
  int worker_threads = config_.perf.thread_pool_size;
  if (worker_threads <= 0) {
    worker_threads = static_cast<int>(std::thread::hardware_concurrency());
  }
  worker_threads = std::max(1, worker_threads);
  thread_pool_ = std::make_unique<ThreadPool>(static_cast<size_t>(worker_threads), 0,
                                              ThreadPoolGauges{&stats_.busy_workers, &stats_.queued_connections});

  // Start() can fail after worker/reactor construction (for example, an
  // unsupported poller or a bind failure). NvecdServer is not marked running
  // until the listener is live, so Stop() would intentionally be a no-op in
  // this path; AbortStart() tears down what was started instead.
  // Idle sockets are kept in the reactor, not on worker threads. Workers run
  // only the request callbacks extracted from readable connections.
  ReactorConfig reactor_config;
  reactor_config.idle_timeout_sec = config_.perf.connection_timeout_sec;
  reactor_config.initial_read_timeout_sec = config_.perf.connection_timeout_sec;
  reactor_config.max_total_buffered_bytes = static_cast<size_t>(config_.perf.reactor_max_total_buffered_bytes);
  reactor_ = std::make_unique<IoReactor>(reactor_config);
  reactor_->SetCloseCallback([this](int client_fd) {
    // A descriptor can belong to either listener; RemoveConnection is
    // idempotent, so this keeps both TCP and UDS accounting correct.
    if (acceptor_)
      acceptor_->RemoveConnection(client_fd);
    if (unix_acceptor_)
      unix_acceptor_->RemoveConnection(client_fd);
    stats_.active_connections.fetch_sub(1, std::memory_order_relaxed);
  });
  auto reactor_result = reactor_->Start();
  if (!reactor_result) {
    AbortStart();
    return reactor_result;
  }

  auto register_connection = [this](int client_fd) {
    IOConfig io_config;
    io_config.max_query_bytes = static_cast<size_t>(config_.perf.max_query_bytes);
    io_config.max_accumulated_bytes = static_cast<size_t>(config_.perf.max_query_bytes) * 2;
    io_config.refusal_log = &refusal_log_;
    io_config.stats = &stats_;
    // Increment before Register: the event loop may close a peer immediately
    // after registration and invoke the close callback on another thread.
    stats_.total_connections.fetch_add(1, std::memory_order_relaxed);
    stats_.active_connections.fetch_add(1, std::memory_order_relaxed);
    auto result = reactor_->Register(
        client_fd, thread_pool_.get(), io_config,
        [this](const std::string& request, ConnectionContext& context) { return ProcessRequest(request, context); });
    if (!result) {
      stats_.active_connections.fetch_sub(1, std::memory_order_relaxed);
      utils::StructuredLog()
          .Event(utils::kLogServerWarning)
          .Operation(utils::kLogOpIoReactorRegister)
          .Field(utils::kLogFieldFd, static_cast<int64_t>(client_fd))
          .Field(utils::kLogFieldError, result.error().message())
          .Warn();
      // Registration did not take the fd; the acceptor remains its only closer.
      return false;
    }
    return true;
  };

  if (AnyListenerAppliesAllowList(config_) && config_.network.allow_cidrs.empty()) {
    utils::StructuredLog()
        .Event(utils::kLogNetworkAclEmpty)
        .Field(utils::kLogFieldAction,
               "the TCP and replication listeners refuse every address, and the HTTP listener admits only "
               "addresses in network.monitoring_allow_cidrs, on the health and metrics routes; the Unix socket is "
               "not filtered by address")
        .Field(utils::kLogFieldHint, "Configure network.allow_cidrs to allow specific IP ranges")
        .Warn();
  }

  // TCP, Unix-socket and HTTP listeners admit against one connection budget and one per-address count.
  auto connection_budget =
      std::make_shared<ConnectionBudget>(static_cast<size_t>(std::max(0, config_.perf.max_connections)),
                                         static_cast<size_t>(std::max(0, config_.perf.max_connections_per_ip)));

  if (config_.api.tcp.enabled) {
    ServerConfig server_config = BaseServerConfig(config_);
    server_config.host = config_.api.tcp.bind;
    server_config.port = static_cast<uint16_t>(config_.api.tcp.port);
    server_config.max_connections = config_.perf.max_connections;
    server_config.worker_threads = worker_threads;
    ApplyAllowList(server_config, config_);

    acceptor_ = std::make_unique<ConnectionAcceptor>(server_config);
    acceptor_->SetConnectionBudget(connection_budget);
    acceptor_->SetRefusalCounters(&stats_, kClientRefusalCounters);
    acceptor_->SetReactorHandler(register_connection);

    auto start_result = acceptor_->Start();
    if (!start_result) {
      utils::StructuredLog()
          .Event(utils::kLogListenerStartFailed)
          .Listener(utils::kLogListenerTcp)
          .Field(utils::kLogFieldBind, config_.api.tcp.bind)
          .Field(utils::kLogFieldPort, static_cast<uint64_t>(config_.api.tcp.port))
          .Field(utils::kLogFieldError, start_result.error().message())
          .Error();
      AbortStart();
      return start_result;
    }
    utils::StructuredLog()
        .Event(utils::kLogListenerStarted)
        .Listener(utils::kLogListenerTcp)
        .Field(utils::kLogFieldBind, config_.api.tcp.bind)
        .Field(utils::kLogFieldPort, static_cast<uint64_t>(acceptor_->GetPort()))
        .Info();
  } else {
    utils::StructuredLog().Event(utils::kLogListenerDisabled).Listener(utils::kLogListenerTcp).Info();
  }

  running_.store(true);

  // A listener that fails to start is tolerated only while another one is up.
  std::optional<utils::Error> listener_error;

  // Start Unix domain socket acceptor (if configured)
  if (!config_.api.unix_socket.path.empty()) {
    ServerConfig uds_config = BaseServerConfig(config_);
    uds_config.unix_socket_path = config_.api.unix_socket.path;
    uds_config.max_connections = config_.perf.max_connections;

    unix_acceptor_ = std::make_unique<ConnectionAcceptor>(uds_config);
    unix_acceptor_->SetConnectionBudget(connection_budget);
    unix_acceptor_->SetRefusalCounters(&stats_, kClientRefusalCounters);
    unix_acceptor_->SetReactorHandler(register_connection);

    auto uds_result = unix_acceptor_->Start();
    if (!uds_result) {
      utils::StructuredLog()
          .Event(utils::kLogListenerStartFailed)
          .Listener(utils::kLogListenerUnixSocket)
          .Field(utils::kLogFieldPath, config_.api.unix_socket.path)
          .Field(utils::kLogFieldError, uds_result.error().message())
          .Error();
      unix_acceptor_.reset();
      listener_error = uds_result.error();
    } else {
      utils::StructuredLog()
          .Event(utils::kLogListenerStarted)
          .Listener(utils::kLogListenerUnixSocket)
          .Field(utils::kLogFieldPath, config_.api.unix_socket.path)
          .Info();
    }
  }

  // Start HTTP server if enabled
  if (config_.api.http.enabled) {
    HttpServerConfig http_config;
    http_config.bind = config_.api.http.bind;
    http_config.port = config_.api.http.port;
    http_config.read_timeout_sec = config_.api.http.timeout_sec;
    http_config.write_timeout_sec = config_.api.http.timeout_sec;
    http_config.cors_enabled = config_.api.http.cors_enabled;
    http_config.cors_allow_origin = config_.api.http.cors_allow_origin;
    http_config.allow_cidrs = config_.network.allow_cidrs;
    http_config.monitoring_allow_cidrs = config_.network.monitoring_allow_cidrs;
    http_config.requirepass = config_.security.requirepass;
    http_config.worker_threads = static_cast<size_t>(worker_threads);
    // A connection runs at most one request at a time, so with as many threads
    // as connections admitted no request waits for a worker.
    http_config.max_worker_threads = static_cast<size_t>(std::max(worker_threads, config_.perf.max_connections));
    http_config.keep_alive_timeout_sec = config_.perf.connection_timeout_sec;
    // Apply the same per-request query-length budget to HTTP and TCP.
    if (config_.perf.max_query_bytes > 0) {
      http_config.max_payload_bytes = static_cast<size_t>(config_.perf.max_query_bytes);
    }

    http_server_ = std::make_unique<HttpServer>(http_config, &handler_ctx_, rate_limiter_.get(), connection_budget);

    auto http_start_result = http_server_->Start();
    if (!http_start_result) {
      utils::StructuredLog()
          .Event(utils::kLogListenerStartFailed)
          .Listener(utils::kLogListenerHttp)
          .Field(utils::kLogFieldBind, config_.api.http.bind)
          .Field(utils::kLogFieldPort, static_cast<uint64_t>(config_.api.http.port))
          .Field(utils::kLogFieldError, http_start_result.error().message())
          .Error();
      listener_error = http_start_result.error();
      http_server_.reset();
    } else {
      utils::StructuredLog()
          .Event(utils::kLogListenerStarted)
          .Listener(utils::kLogListenerHttp)
          .Field(utils::kLogFieldBind, config_.api.http.bind)
          .Field(utils::kLogFieldPort, static_cast<uint64_t>(http_server_->GetPort()))
          .Info();
    }
  } else {
    utils::StructuredLog().Event(utils::kLogListenerDisabled).Listener(utils::kLogListenerHttp).Info();
  }

  // Configuration validation guarantees one listener is enabled, so having none up means one failed.
  if (!acceptor_ && !unix_acceptor_ && !http_server_ && listener_error) {
    running_.store(false);
    AbortStart();
    return utils::MakeUnexpected(*listener_error);
  }

  return {};
}

void NvecdServer::Stop() {
  if (!running_.load()) {
    return;
  }

  utils::StructuredLog().Event(utils::kLogServerStopping).Info();

  running_.store(false);

  // Refuses new snapshot sessions before reaping the child, so none can start
  // while the request surfaces below are still draining.
  StopBackgroundWork();

  // Stop HTTP server; the bound port is read first because Stop() reports the configured one again.
  if (http_server_) {
    const uint16_t http_port = http_server_->GetPort();
    http_server_->Stop();
    LogListenerStopped(utils::kLogListenerHttp, config_.api.http.bind, http_port);
  }

  // Stop Unix domain socket acceptor
  if (unix_acceptor_) {
    unix_acceptor_->Stop();
    LogUnixListenerStopped(config_.api.unix_socket.path);
  }

  // Stop accepting new connections
  if (acceptor_) {
    acceptor_->Stop();
    LogListenerStopped(utils::kLogListenerTcp, config_.api.tcp.bind, acceptor_->GetPort());
  }
  if (replication_acceptor_) {
    replication_acceptor_->Stop();
    LogListenerStopped(utils::kLogListenerReplication, config_.replication.listen.bind,
                       replication_acceptor_->GetPort());
  }

  // The acceptors have stopped admitting sockets. Requests already read from
  // live connections finish and their responses flush while the event loop is
  // still running; only then are the connections unregistered.
  if (reactor_) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.perf.shutdown_timeout_ms);
    const auto drained = [this] {
      return in_flight_requests_.load() == 0 &&
             (!thread_pool_ || (thread_pool_->GetQueueSize() == 0 && thread_pool_->GetActiveWorkerCount() == 0)) &&
             reactor_->MemoryBudget()->UsedBytes() == 0;
    };
    while (!drained()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        utils::StructuredLog()
            .Event(utils::kLogServerWarning)
            .Operation(utils::kLogOpServerShutdown)
            .Type(utils::kLogTimeoutReached)
            .Field(utils::kLogFieldInFlightRequests, static_cast<uint64_t>(in_flight_requests_.load()))
            .Warn();
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownCheckIntervalMs));
    }
    // Unregister all reactor clients before worker shutdown so close callbacks
    // and queued responses still see valid server state.
    reactor_->Stop();
  }

  // Stop thread pool. Queued tasks hold raw pointers to the reactor and to the
  // stores destroyed below, so this wait is unbounded on purpose: the acceptors
  // and the reactor are already stopped, no new task can be submitted, and the
  // queue is finite. Returning from Stop() while a worker still runs would let
  // that worker read freed state.
  if (thread_pool_) {
    thread_pool_->Shutdown();
    thread_pool_.reset();
  }
  reactor_.reset();

  // Connection tasks capture their acceptor while removing/closing fds, so
  // keep the UDS acceptor alive until all worker tasks have stopped.
  unix_acceptor_.reset();
  replication_acceptor_.reset();

  // Close the WAL last: all surfaces (TCP worker threads, HTTP server) are now
  // stopped, and the fork child has been reaped with no new one admitted since
  // shutdown began, so no write can race the close.
  // Close() flushes pending writes and joins the background sync thread.
  if (wal_.IsOpen()) {
    wal_.Close();
  }

  utils::StructuredLog()
      .Event(utils::kLogServerStopped)
      .Field(utils::kLogFieldTotalCommandsProcessed, static_cast<uint64_t>(stats_.total_commands.load()))
      .Field(utils::kLogFieldTotalConnectionsReceived, static_cast<uint64_t>(stats_.total_connections.load()))
      .Info();
}

void NvecdServer::StopBackgroundWork() {
  // The link and the source sessions write through the WAL and the stores.
  if (replication_manager_) {
    replication_manager_->Stop();
  }
  if (memory_guard_) {
    memory_guard_->Stop();
  }

  // Stop snapshot scheduler before waiting for fork child
  if (snapshot_scheduler_) {
    snapshot_scheduler_->Stop();
  }

  // Stop co-occurrence decay scheduler
  if (decay_scheduler_) {
    decay_scheduler_->Stop();
  }

  // Wait for any in-progress fork snapshot. The grace period is the operator's
  // configured shutdown budget rather than the writer's own default, so a
  // snapshot child cannot hold shutdown open past what the deployment allows.
  // The cast is safe because the schema constrains this key to 100..60000.
  // No DUMP SAVE or DUMP LOAD can start a session after BeginShutdown, so the
  // child waited for here is the last one.
  handler_ctx_.snapshot_coordinator.BeginShutdown();
  if (fork_writer_) {
    fork_writer_->WaitForChild(static_cast<uint32_t>(config_.perf.shutdown_timeout_ms));
  }
}

void NvecdServer::AbortStart() {
  // A listener that never opened wrote no listener_started, so it writes no listener_stopped.
  if (unix_acceptor_) {
    const bool was_running = unix_acceptor_->IsRunning();
    unix_acceptor_->Stop();
    unix_acceptor_.reset();
    if (was_running) {
      LogUnixListenerStopped(config_.api.unix_socket.path);
    }
  }
  if (acceptor_) {
    const bool was_running = acceptor_->IsRunning();
    acceptor_->Stop();
    if (was_running) {
      LogListenerStopped(utils::kLogListenerTcp, config_.api.tcp.bind, acceptor_->GetPort());
    }
    acceptor_.reset();
  }
  if (replication_acceptor_) {
    const bool was_running = replication_acceptor_->IsRunning();
    replication_acceptor_->Stop();
    if (was_running) {
      LogListenerStopped(utils::kLogListenerReplication, config_.replication.listen.bind,
                         replication_acceptor_->GetPort());
    }
  }
  if (reactor_) {
    reactor_->Stop();
    reactor_.reset();
  }
  if (thread_pool_) {
    thread_pool_->Shutdown(static_cast<uint32_t>(config_.perf.shutdown_timeout_ms));
    thread_pool_.reset();
  }
  // The schedulers reference the WAL, so they are joined before it closes.
  StopBackgroundWork();
  replication_acceptor_.reset();
  if (wal_.IsOpen()) {
    wal_.Close();
  }
}

utils::Expected<void, utils::Error> NvecdServer::InitializeComponents() {
  handler_ctx_.write_serialization_gate = &write_serialization_gate_;

  // Create EventStore
  event_store_ = std::make_unique<events::EventStore>(config_.events);
  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentEventStore)
      .Field(utils::kLogFieldContextBufferSize, static_cast<uint64_t>(config_.events.context_buffer_size))
      .Info();

  // Create CoOccurrenceIndex with the pruning policy configured alongside
  // the event store. Keeping this wiring here makes the YAML settings apply
  // to both TCP and HTTP ingestion paths through the shared index.
  co_index_ = std::make_unique<events::CoOccurrenceIndex>(handlers::MakeCoOccurrenceConfig(config_.events));
  utils::StructuredLog().Event(utils::kLogComponentInitialized).Component(utils::kLogComponentCooccurrenceIndex).Info();

  // Create VectorStore
  vector_store_ = std::make_unique<vectors::VectorStore>(config_.vectors);
  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentVectorStore)
      .Field(utils::kLogFieldIndexPresizeDimension, static_cast<uint64_t>(config_.vectors.index_presize_dimension))
      .Info();

  // Create MetadataStore
  metadata_store_ = std::make_unique<vectors::MetadataStore>();
  utils::StructuredLog().Event(utils::kLogComponentInitialized).Component(utils::kLogComponentMetadataStore).Info();

  // Create SimilarityEngine
  similarity_engine_ =
      std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                     config_.similarity, config_.vectors, metadata_store_.get());
  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentSimilarityEngine)
      .Field(utils::kLogFieldFusionVectorWeight, config_.similarity.fusion_vector_weight)
      .Field(utils::kLogFieldFusionEventWeight, config_.similarity.fusion_event_weight)
      .Info();

  // The controller owns a cache instance for the full server lifetime. A
  // disabled cache is retained but unpublished, so runtime re-enable is always
  // effective and keeps one source of truth across all control surfaces.
  cache_controller_ = std::make_unique<cache::SimilarityCacheController>(
      config_.cache.max_memory_bytes, config_.cache.min_query_cost_ms, config_.cache.ttl_sec,
      config_.cache.compression_enabled, static_cast<size_t>(config_.cache.eviction_batch_size), config_.cache.enabled,
      &handler_ctx_.cache);
  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentCache)
      .Field(utils::kLogFieldEnabled, config_.cache.enabled)
      .Field(utils::kLogFieldMaxMemoryMb,
             static_cast<uint64_t>(config_.cache.max_memory_bytes / config::defaults::kBytesPerMB))
      .Field(utils::kLogFieldMinQueryCostMs, config_.cache.min_query_cost_ms)
      .Field(utils::kLogFieldTtlSec, static_cast<int64_t>(config_.cache.ttl_sec))
      .Info();

  // Create RuntimeVariableManager
  auto variable_mgr_result = config::RuntimeVariableManager::Create(config_);
  if (!variable_mgr_result) {
    return utils::MakeUnexpected(variable_mgr_result.error());
  }
  variable_manager_ = std::move(*variable_mgr_result);

  variable_manager_->SetCacheController(cache_controller_.get());

  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentRuntimeVariableManager)
      .Info();

  // Update HandlerContext with initialized components
  handler_ctx_.event_store = event_store_.get();
  handler_ctx_.co_index = co_index_.get();
  handler_ctx_.vector_store = vector_store_.get();
  handler_ctx_.metadata_store = metadata_store_.get();
  handler_ctx_.similarity_engine = similarity_engine_.get();
  handler_ctx_.cache_controller = cache_controller_.get();
  handler_ctx_.variable_manager = variable_manager_.get();
  handler_ctx_.dump_dir = config_.snapshot.dir;
  handler_ctx_.config_dir = options_.config_dir;
  handler_ctx_.requirepass = config_.security.requirepass;
  handler_ctx_.refusal_log = &refusal_log_;

  // Create the storage directories (mode 0700) and prove they are writable.
  if (auto ensured = utils::EnsurePrivateDirectory("snapshot.dir", config_.snapshot.dir); !ensured) {
    return ensured;
  }
  if (config_.wal.enabled) {
    if (auto ensured = utils::EnsurePrivateDirectory("wal.dir", config_.wal.dir); !ensured) {
      return ensured;
    }
  }

  // Reclaim temporaries left by a previous run that was killed outright. No
  // destructor runs in that case, and the retention sweep that would otherwise
  // catch them only exists while the scheduler thread does, which the default
  // snapshot interval never starts.
  // No writer exists in this process yet, so a temporary carrying its PID is
  // one a previous run with the same PID left behind.
  ReclaimAbandonedTemporaries(config_.snapshot.dir, /*own_pid_is_abandoned=*/true);

  // Create ForkSnapshotWriter (always create, even in lock mode, for DUMP STATUS)
  fork_writer_ = std::make_unique<storage::ForkSnapshotWriter>();
  handler_ctx_.fork_snapshot_writer = fork_writer_.get();
  utils::StructuredLog()
      .Event(utils::kLogComponentInitialized)
      .Component(utils::kLogComponentSnapshotWriter)
      .Field(utils::kLogFieldMode, config_.snapshot.mode)
      .Field(utils::kLogFieldDirectory, config_.snapshot.dir)
      .Info();

  // Create RequestDispatcher
  dispatcher_ = std::make_unique<RequestDispatcher>(handler_ctx_);
  utils::StructuredLog().Event(utils::kLogComponentInitialized).Component(utils::kLogComponentRequestDispatcher).Info();

  // Crash recovery (durability) once the stores are populated.
  //
  // Ordering is load-bearing, and handler_ctx_.wal stays null through both the
  // snapshot load AND the WAL replay so neither re-appends to the WAL:
  //   1. Load the latest checkpointed snapshot (if any) into the stores. This
  //      restores all state up to the snapshot's WAL checkpoint sequence; the
  //      WAL was truncated against that snapshot, so its records alone would not
  //      reconstruct the pre-snapshot state. With no checkpointed snapshot, a
  //      sidecar-less one is adopted at checkpoint 0 only if the WAL is empty,
  //      which needs the WAL opened first.
  //   2. Open() recovers CurrentSequence from existing WAL files, floored at
  //      the loaded checkpoint.
  //   3. Replay() re-applies records strictly after the snapshot's checkpoint
  //      (from = ReadWalCheckpoint + 1, or 1 when no snapshot was loaded), so
  //      no event the snapshot already absorbed is double-counted.
  //   4. Only after replay is handler_ctx_.wal published, so live writes append
  //      sequences strictly greater than the recovered maximum.
  //
  // The fork-snapshot writer is also given the WAL pointer so it can write the
  // checkpoint sidecar and truncate the WAL once a background snapshot lands.
  auto load_snapshot = [this](const std::string& snapshot_path) -> utils::Expected<void, utils::Error> {
    handlers::StagedStores staged(config_, handler_ctx_.metadata_store != nullptr);
    auto load = staged.Read(snapshot_path);
    if (!load) {
      utils::StructuredLog()
          .Event(utils::kLogRecoverySnapshotSkipped)
          .Field(utils::kLogFieldFilepath, snapshot_path)
          .Field(utils::kLogFieldError, staged.Describe(load.error()))
          .Warn();
      return utils::MakeUnexpected(load.error());
    }
    staged.Publish(handler_ctx_, /*rebuild_ann=*/false);
    utils::StructuredLog()
        .Event(utils::kLogRecoverySnapshotLoaded)
        .Field(utils::kLogFieldFilepath, snapshot_path)
        .Info();
    return {};
  };

  struct RecoverySnapshot {
    std::string path;
    uint64_t checkpoint = 0;
  };
  auto load_newest_valid_snapshot = [&](bool require_checkpoint) -> utils::Expected<RecoverySnapshot, utils::Error> {
    std::optional<utils::Error> last_error;
    for (const auto& candidate : storage::ListRecoveryCandidates(config_.snapshot.dir, require_checkpoint)) {
      auto checkpoint = storage::RecoveryCheckpoint(candidate, require_checkpoint);
      if (!checkpoint) {
        utils::StructuredLog()
            .Event(utils::kLogRecoverySnapshotSkipped)
            .Field(utils::kLogFieldFilepath, candidate)
            .Field(utils::kLogFieldError, checkpoint.error().message())
            .Warn();
        last_error = checkpoint.error();
        continue;
      }
      auto loaded = load_snapshot(candidate);
      if (loaded) {
        return RecoverySnapshot{candidate, *checkpoint};
      }
      last_error = loaded.error();
    }
    if (last_error.has_value()) {
      return utils::MakeUnexpected(*last_error);
    }
    return RecoverySnapshot{};
  };

  // Replication streams WAL records, so it exists only where they carry the vectors.
  const bool replication_enabled = config_.wal.enabled && config_.wal.include_vectors;
  if (options_.standby && !replication_enabled) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "--standby requires wal.enabled and wal.include_vectors to be true"));
  }
  if (replication_enabled) {
    auto opened = OpenReplicationManager();
    if (!opened) {
      return opened;
    }
  }
  // An interrupted full sync left data of no known history; the manager discards it at Start().
  const bool sync_pending = replication_manager_ && replication_manager_->SyncPending();
  if (sync_pending) {
    utils::StructuredLog().Event(utils::kLogRecoverySkipped).Reason(utils::kLogReasonFullSyncInterrupted).Warn();
  }

  if (config_.wal.enabled) {
    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = config_.wal.dir;
    wal_config.max_file_size_bytes = config_.wal.max_file_size_bytes;
    wal_config.sync_on_write = config_.wal.sync_on_write;
    wal_config.sync_interval_ms = config_.wal.sync_interval_ms;

    // The checkpoint floors the sequence so a WAL emptied by truncation never
    // reissues numbers the snapshot already covers.
    auto open_wal = [&](uint64_t floor) -> utils::Expected<void, utils::Error> {
      auto wal_open = wal_.Open(wal_config, floor);
      if (!wal_open) {
        // Durability was requested but the WAL is unavailable: fail startup rather
        // than silently degrading to non-durable operation.
        utils::StructuredLog()
            .Event(utils::kLogWalOpenFailed)
            .Field(utils::kLogFieldDirectory, config_.wal.dir)
            .Field(utils::kLogFieldError, wal_open.error().message())
            .Error();
      }
      return wal_open;
    };

    // 1. Load the latest checkpointed snapshot, if one exists.
    RecoverySnapshot loaded_snapshot;
    bool wal_opened = false;
    if (!sync_pending) {
      auto loaded = load_newest_valid_snapshot(/*require_checkpoint=*/true);
      if (!loaded) {
        return utils::MakeUnexpected(loaded.error());
      }
      loaded_snapshot = *loaded;

      if (loaded_snapshot.path.empty()) {
        const auto unbound = storage::ListRecoveryCandidates(config_.snapshot.dir, /*require_checkpoint=*/false);
        if (!unbound.empty()) {
          if (auto opened = open_wal(0); !opened) {
            return opened;
          }
          wal_opened = true;
          if (wal_.CurrentSequence() > 0) {
            wal_.Close();
            return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kSnapshotLoadFailed,
                                                          "snapshot " + unbound.front() +
                                                              " has no WAL checkpoint and wal.dir " + config_.wal.dir +
                                                              " holds records; move one of them aside"));
          }
          auto adopted = load_newest_valid_snapshot(/*require_checkpoint=*/false);
          if (!adopted) {
            return utils::MakeUnexpected(adopted.error());
          }
          if (auto bound = storage::WriteWalCheckpoint(adopted->path, 0); !bound) {
            return bound;
          }
          loaded_snapshot = *adopted;
        }
      }
    }

    // 2. Open the WAL (recovers CurrentSequence from existing files).
    const uint64_t checkpoint = loaded_snapshot.checkpoint;
    if (!wal_opened) {
      if (auto opened = open_wal(checkpoint); !opened) {
        return opened;
      }
    }

    // 3. Replay only records beyond the loaded snapshot's checkpoint. Without a
    // snapshot the floor is sequence 1, so a log whose prefix was truncated
    // against a snapshot that is now missing fails instead of replaying a tail.
    const uint64_t from = checkpoint + 1;

    // Replay BEFORE publishing handler_ctx_.wal so replayed records are not
    // re-appended.
    if (!sync_pending) {
      auto replayed =
          wal_.Replay(from, [this](const storage::WalRecord& record) { return dispatcher_->ReplayRecord(record); });
      if (!replayed) {
        utils::StructuredLog()
            .Event(utils::kLogWalReplayFailed)
            .Field(utils::kLogFieldFirstSequence, from)
            .Field(utils::kLogFieldError, replayed.error().message())
            .Error();
        return utils::MakeUnexpected(replayed.error());
      }
      utils::StructuredLog()
          .Event(utils::kLogWalReplayed)
          .Field(utils::kLogFieldRecords, static_cast<uint64_t>(*replayed))
          .Field(utils::kLogFieldFirstSequence, from)
          .Info();
    }

    // 4. Publish the WAL so both surfaces append live writes, and wire it into
    // the fork writer for post-snapshot checkpoint + truncate.
    handler_ctx_.wal = &wal_;
    fork_writer_->SetWal(&wal_);
    // Replicas that fall behind resume from the WAL kept past the checkpoint.
    if (config_.replication.listen.enabled) {
      wal_.SetRetainBytes(config_.replication.wal_retain_mb * config::defaults::kBytesPerMB);
    }
  } else {
    // WAL-off is the default configuration. Its snapshots have no checkpoint
    // sidecar, so recover the latest snapshot directly instead of starting
    // every restart from an empty in-memory store.
    auto loaded_snapshot = load_newest_valid_snapshot(/*require_checkpoint=*/false);
    if (!loaded_snapshot) {
      return utils::MakeUnexpected(loaded_snapshot.error());
    }
  }

  // Snapshot load and WAL replay repopulate the VectorStore directly, bypassing
  // the incremental NotifyVectorAdded path, so the ANN index would otherwise be
  // empty (or hold only replayed tail vectors) after recovery. Rebuild it from
  // the fully restored store so ANN searches cover the entire corpus. No-op for
  // the flat index or an empty store.
  if (similarity_engine_) {
    similarity_engine_->RebuildAnnFromStore();
  }

  // Create and start SnapshotScheduler. With interval_sec 0 Start() logs that it is disabled and runs no thread.
  snapshot_scheduler_ = std::make_unique<SnapshotScheduler>(config_.snapshot, handler_ctx_);
  snapshot_scheduler_->Start();
  if (config_.wal.enabled && config_.snapshot.interval_sec == 0) {
    utils::StructuredLog()
        .Event(utils::kLogWalWithoutSnapshots)
        .Field(utils::kLogFieldAction,
               "WAL segments are reclaimed only by a snapshot (DUMP SAVE, DUMP LOAD) or a replica's full sync, so the "
               "log and the replay at the next startup grow until one runs")
        .Field(utils::kLogFieldHint, "Set snapshot.interval_sec above 0, or run DUMP SAVE periodically")
        .Warn();
  }

  // Create and start DecayScheduler. The sweep runs even when decay is disabled.
  decay_scheduler_ = std::make_unique<DecayScheduler>(
      co_index_.get(), static_cast<int>(config_.events.decay_interval_sec), config_.events.decay_factor,
      [this](double alpha, uint64_t decay_time_sec) -> utils::Expected<void, utils::Error> {
        {
          auto snapshot_access = handler_ctx_.snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
          const auto write_guard = handler_ctx_.LockWriteGate();
          if (!EvaluateWriteAdmission(CommandClass::kDeleteWrite, WriteOrigin::kClient,
                                      ReadAdmissionState(handler_ctx_))
                   .admitted) {
            return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventDecayFailed,
                                                          "Server is read-only; decay maintenance skipped"));
          }

          auto applied = ApplyMaintenanceLocked(handler_ctx_, MaintenanceRecord{alpha, false, decay_time_sec},
                                                WriteOrigin::kClient);
          if (!applied) {
            return applied;
          }
        }

        // Without a WAL, persist a decay through a fork snapshot taken outside
        // the write gates. A time stamp alone (alpha 1) takes none.
        if (handler_ctx_.wal != nullptr || alpha >= 1.0) {
          return {};
        }
        const auto maintenance_path =
            (std::filesystem::path(config_.snapshot.dir) / kMaintenanceSnapshotFilename).string();
        auto started = handlers::StartForkSnapshot(handler_ctx_, maintenance_path);
        // Scores are already decayed in memory; the next decay persists them.
        if (!started && started.error().code() == utils::ErrorCode::kSnapshotAlreadyInProgress) {
          utils::StructuredLog()
              .Event(utils::kLogSnapshotDeferred)
              .Field(utils::kLogFieldFilepath, maintenance_path)
              .Field(utils::kLogFieldError, started.error().message())
              .Info();
        } else if (!started) {
          utils::StructuredLog()
              .Event(utils::kLogServerError)
              .Operation(utils::kLogOpSnapshotSave)
              .Field(utils::kLogFieldFilepath, maintenance_path)
              .Field(utils::kLogFieldError, started.error().message())
              .Error();
        }
        return {};
      },
      /*now_sec=*/std::function<uint64_t()>{},
      [this]() {
        return fork_writer_->IsChildRunning() || read_only_.load(std::memory_order_acquire) ||
               handler_ctx_.durability_failed.load(std::memory_order_acquire);
      });

  memory_guard_ = std::make_unique<MemoryGuard>(&handler_ctx_.memory_limited);
  memory_guard_->SetLimitBytes(config_.memory.limit_mb * config::defaults::kBytesPerMB);
  memory_guard_->Start();
  variable_manager_->SetChangeListener(
      [this](const std::string& name, const std::string& value) { OnVariableChanged(name, value); });

  // The manager takes a replica's decay off before the first tick can run.
  if (replication_manager_) {
    auto started = StartReplication();
    if (!started) {
      return started;
    }
  } else {
    // replication.listen.enabled requires the WAL the manager needs, so no manager means no listener.
    utils::StructuredLog().Event(utils::kLogListenerDisabled).Listener(utils::kLogListenerReplication).Info();
  }
  decay_scheduler_->Start();

  // Create RateLimiter if enabled
  if (config_.api.rate_limiting.enabled) {
    rate_limiter_ =
        std::make_unique<RateLimiter>(config_.api.rate_limiting.capacity, config_.api.rate_limiting.refill_rate,
                                      config_.api.rate_limiting.max_clients);
    utils::StructuredLog()
        .Event(utils::kLogComponentInitialized)
        .Component(utils::kLogComponentRateLimiter)
        .Field(utils::kLogFieldCapacity, static_cast<int64_t>(config_.api.rate_limiting.capacity))
        .Field(utils::kLogFieldRefillRate, static_cast<int64_t>(config_.api.rate_limiting.refill_rate))
        .Field(utils::kLogFieldMaxClients, static_cast<int64_t>(config_.api.rate_limiting.max_clients))
        .Info();
  }

  return {};
}

utils::Expected<void, utils::Error> NvecdServer::OpenReplicationManager() {
  replication::ManagerOptions options;
  options.standby = options_.standby;
  options.listen_port = [this] { return GetReplicationPort(); };
  options.set_decay_enabled = [this](bool enabled) {
    if (decay_scheduler_) {
      decay_scheduler_->SetDecayEnabled(enabled);
    }
  };
  options.release_connection = [this](int client_fd) {
    if (replication_acceptor_) {
      replication_acceptor_->RemoveConnection(client_fd);
    }
  };
  options.node_version = Version::String();
  auto opened = replication::Manager::Open(&handler_ctx_, std::move(options));
  if (!opened) {
    utils::StructuredLog()
        .Event(utils::kLogReplicationStateOpenFailed)
        .Field(utils::kLogFieldDirectory, config_.wal.dir)
        .Field(utils::kLogFieldError, opened.error().message())
        .Error();
    return utils::MakeUnexpected(opened.error());
  }
  replication_manager_ = std::move(*opened);
  return {};
}

utils::Expected<void, utils::Error> NvecdServer::StartReplication() {
  const auto& replication = config_.replication;
  // The listener is up before the manager starts so a replica's first HELLO carries the bound port.
  if (replication.listen.enabled) {
    ServerConfig listen_config = BaseServerConfig(config_);
    listen_config.host = replication.listen.bind;
    listen_config.port = static_cast<uint16_t>(replication.listen.port);
    listen_config.max_connections = static_cast<int>(kReplicationConnectionBudget);
    ApplyAllowList(listen_config, config_);

    replication_acceptor_ = std::make_unique<ConnectionAcceptor>(listen_config);
    replication_acceptor_->SetConnectionBudget(std::make_shared<ConnectionBudget>(kReplicationConnectionBudget));
    replication_acceptor_->SetRefusalCounters(&stats_, kReplicationRefusalCounters);
    replication_acceptor_->SetReactorHandler(
        [this](int client_fd) { return replication_manager_->AcceptReplica(client_fd, PeerIpv4(client_fd)); });
    // A replica reads handshake frames, never an ERROR line: the refusal is a REFUSE frame.
    replication_acceptor_->SetRefusalWriter([](int client_fd, const utils::Error& refusal) {
      const std::vector<uint8_t> bytes = replication::EncodeFrame(replication::AcceptRefusalFrame(refusal));
      SendOnce(client_fd, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    });
    auto listening = replication_acceptor_->Start();
    if (!listening) {
      utils::StructuredLog()
          .Event(utils::kLogListenerStartFailed)
          .Listener(utils::kLogListenerReplication)
          .Field(utils::kLogFieldBind, replication.listen.bind)
          .Field(utils::kLogFieldPort, static_cast<uint64_t>(replication.listen.port))
          .Field(utils::kLogFieldError, listening.error().message())
          .Error();
      return listening;
    }
    utils::StructuredLog()
        .Event(utils::kLogListenerStarted)
        .Listener(utils::kLogListenerReplication)
        .Field(utils::kLogFieldBind, replication.listen.bind)
        .Field(utils::kLogFieldPort, static_cast<uint64_t>(GetReplicationPort()))
        .Info();
  } else {
    utils::StructuredLog().Event(utils::kLogListenerDisabled).Listener(utils::kLogListenerReplication).Info();
  }

  auto started = replication_manager_->Start();
  if (!started) {
    return started;
  }
  handler_ctx_.replication = replication_manager_.get();
  return {};
}

void NvecdServer::OnVariableChanged(const std::string& name, const std::string& value) {
  if (name == "memory.limit_mb") {
    memory_guard_->SetLimitBytes(std::stoull(value) * config::defaults::kBytesPerMB);
  } else if (name == "replication.max_lag_mb") {
    if (replication_manager_) {
      replication_manager_->SetMaxLagBytes(std::stoull(value) * config::defaults::kBytesPerMB);
    }
  } else if (name == "replication.wal_retain_mb") {
    // Retention is kept only for a node that serves replicas.
    if (config_.replication.listen.enabled && wal_.IsOpen()) {
      wal_.SetRetainBytes(std::stoull(value) * config::defaults::kBytesPerMB);
    }
  }
}

std::string NvecdServer::ProcessRequest(const std::string& request, ConnectionContext& conn_ctx) {
  class InFlightRequestGuard {
   public:
    explicit InFlightRequestGuard(std::atomic<size_t>& count) : count_(count) {
      count_.fetch_add(1, std::memory_order_relaxed);
    }
    ~InFlightRequestGuard() { count_.fetch_sub(1, std::memory_order_relaxed); }

    InFlightRequestGuard(const InFlightRequestGuard&) = delete;
    InFlightRequestGuard& operator=(const InFlightRequestGuard&) = delete;

   private:
    std::atomic<size_t>& count_;
  } in_flight(in_flight_requests_);

  // Rate limit check
  const auto rate_limit_key = RateLimitKey(conn_ctx.client_ip);
  if (rate_limiter_ && rate_limit_key && !rate_limiter_->Allow(std::string(*rate_limit_key))) {
    refusal_log_.RequestRateLimited(conn_ctx.client_ip);
    return dispatcher_->RefuseRateLimited(request);
  }

  return dispatcher_->Dispatch(request, conn_ctx);
}

}  // namespace nvecd::server
