/**
 * @file nvecdclient.h
 * @brief C++ Client library for nvecd
 *
 * This library provides a high-level C++ interface for connecting to and
 * querying nvecd servers. Typed methods cover the data, search and
 * administration commands; SendCommand() sends any other command, such as
 * REPLICATION, as written.
 */

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "client/error.h"
#include "client/export.h"

namespace nvecd::client {

/// Ranking source of a SIM or REC search (mode=).
enum class SearchMode : std::uint8_t {
  kEvents,   ///< mode=events: co-occurrence only
  kVectors,  ///< mode=vectors: vector similarity only
  kFusion,   ///< mode=fusion: both, combined (the server default)
};

/// EVENT type.
enum class EventType : std::uint8_t {
  kAdd,  ///< ADD: add the score to the item's state
  kSet,  ///< SET: replace the item's state score
  kDel,  ///< DEL: remove the item from the context
};

/// How fusion combines the two rankings (fusion_method=).
enum class FusionMethod : std::uint8_t {
  kLinear,  ///< fusion_method=linear
  kRrf,     ///< fusion_method=rrf
};

/// Event score normalization (events_norm=).
enum class EventsNorm : std::uint8_t {
  kNone,        ///< events_norm=none
  kPopularity,  ///< events_norm=popularity
};

/// Per-value cap on results (diversify=<field>:<limit>).
struct Diversify {
  std::string field;   ///< Metadata field
  uint32_t limit = 0;  ///< Results kept per value of the field
};

/// Exploration slots of a REC search (explore=<ratio>:<max_popularity>).
struct Explore {
  float ratio = 0.0F;           ///< Share of the results given to exploration, 0 to 1
  float max_popularity = 0.0F;  ///< Items above this popularity are not explored
};

/**
 * @brief Options shared by every search command (TOP takes only these)
 *
 * @c filter is sent as written; quote values inside it yourself. Each
 * @c exclude element is quoted by the client when it needs quoting.
 */
struct FilterOptions {
  std::string filter;                  ///< Metadata filter expression; empty = none
  std::vector<std::string> exclude;    ///< Item IDs left out of the results
  std::optional<Diversify> diversify;  ///< Per-value result cap
};

/// SIMV options.
struct SimvOptions : FilterOptions {
  std::optional<float> min_score;  ///< Results scoring below this are dropped
};

/**
 * @brief SIM options
 *
 * @c adaptive and @c fusion_method take effect only with SearchMode::kFusion,
 * @c events_norm only with kEvents or kFusion; any other combination is
 * refused locally with kInvalidClientArgument and the server's text.
 */
struct SimOptions : SimvOptions {
  std::optional<bool> adaptive;               ///< adaptive=on|off
  bool explain = false;                       ///< Request the per-row score breakdown
  std::optional<EventsNorm> events_norm;      ///< events_norm=
  std::optional<FusionMethod> fusion_method;  ///< fusion_method=
};

/// REC options.
struct RecOptions : SimOptions {
  /// Seeds: at most this many context items with a positive score, newest first; unset = all of them (server default)
  std::optional<uint32_t> max_seeds;
  /// Leave out every item the context holds, score 0 included; unset = on (server default)
  std::optional<bool> exclude_seen;
  std::optional<Explore> explore;  ///< Exploration slots
};

/// EVENT options.
struct EventOptions {
  /// Event time in seconds; unset or 0 = the server stamps it, and a SET or DEL never older than the item's state
  std::optional<uint64_t> timestamp;
};

/**
 * @brief One metadata value; strings are sent quoted, numbers and booleans bare
 *
 * The constructors fix the held type, so a string literal is always a string:
 * text -> std::string, bool -> bool, an integral type that fits int64_t ->
 * int64_t (a 64-bit unsigned type does not compile), a floating type -> double.
 * Default-constructed it holds an empty string.
 */
class MetadataValue {
 public:
  /// The held value.
  using Variant = std::variant<std::string, int64_t, double, bool>;

  MetadataValue() = default;
  MetadataValue(const char* text) : value_(std::string(text)) {}       // NOLINT(google-explicit-constructor)
  MetadataValue(std::string text) : value_(std::move(text)) {}         // NOLINT(google-explicit-constructor)
  MetadataValue(std::string_view text) : value_(std::string(text)) {}  // NOLINT(google-explicit-constructor)
  // A template, so a pointer or an out-of-range integer cannot reach it by boolean conversion.
  template <typename T, std::enable_if_t<std::is_same_v<T, bool>, int> = 0>
  MetadataValue(T flag) : value_(flag) {}  // NOLINT(google-explicit-constructor)
  template <typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool> &&
                                             (std::is_signed_v<T> || sizeof(T) < sizeof(int64_t)),
                                         int> = 0>
  MetadataValue(T number) : value_(static_cast<int64_t>(number)) {}  // NOLINT(google-explicit-constructor)
  template <typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
  MetadataValue(T number) : value_(static_cast<double>(number)) {}  // NOLINT(google-explicit-constructor)

  /// The held value, for std::get / std::holds_alternative / std::visit.
  [[nodiscard]] const Variant& value() const { return value_; }

 private:
  Variant value_;
};

/// A complete metadata map for METASET.
using Metadata = std::map<std::string, MetadataValue>;

/// One result row.
struct SearchResultItem {
  std::string id;     ///< Item ID
  float score{0.0F};  ///< Score as the server rounded it
};

/// Score breakdown of one result row (# EXPLAIN block); components absent from the row are unset.
struct Explain {
  std::string id;                                ///< Item ID of the row
  std::optional<float> event_score;              ///< event_score
  std::optional<float> event_score_normalized;   ///< event_score_normalized
  std::optional<float> vector_score;             ///< vector_score
  std::optional<float> vector_score_normalized;  ///< vector_score_normalized
  float event_weight{0.0F};                      ///< event_weight
  float vector_weight{0.0F};                     ///< vector_weight
  std::vector<std::string> seeds;                ///< REC seeds that led to the row
};

/// Query diagnostics (# DEBUG block, present while debug mode is on).
struct DebugInfo {
  std::string mode;            ///< mode: the ranking that ran, as the server spells it
  uint64_t query_time_us = 0;  ///< query_time_us
  uint64_t candidates = 0;     ///< candidates
  uint64_t results = 0;        ///< results
};

/// Reply to SIM, SIMV, REC and TOP.
struct SearchResponse {
  std::vector<SearchResultItem> results;   ///< Rows, best first
  std::vector<Explain> explain;            ///< One per row when explain was requested, else empty
  std::vector<SearchResultItem> explored;  ///< REC exploration rows, else empty
  std::optional<DebugInfo> debug;          ///< Set while debug mode is on
};

/**
 * @brief One item state of a context (CTXGET row)
 */
struct ContextState {
  std::string id;         ///< Item ID
  int score{0};           ///< State score, 0-100; 0 is an item seen without a signal, as a DEL leaves it
  uint64_t timestamp{0};  ///< Time of the last change, seconds
};

/**
 * @brief Outcome of a DUMP SAVE request
 *
 * lock mode writes the snapshot before replying, so @c completed is true and
 * the file is loadable when Save() returns. fork mode (the default) replies
 * once a writer process is running: @c completed is false and the file is not
 * usable until GetDumpStatus() reports DumpState::kCompleted.
 */
struct SaveResult {
  std::string filepath;   ///< Snapshot path reported by the server
  bool completed{false};  ///< true if the snapshot is already complete and loadable
};

/// Background snapshot state (DUMP STATUS status:).
enum class DumpState : std::uint8_t {
  kIdle,        ///< idle
  kInProgress,  ///< in_progress
  kCompleted,   ///< completed
  kFailed,      ///< failed
};

/// Reply to DUMP STATUS; members are the reply's keys, unset when the state does not report them.
struct DumpStatus {
  DumpState status = DumpState::kIdle;  ///< status
  std::optional<std::string> filepath;  ///< filepath
  uint64_t pid = 0;                     ///< pid (in_progress)
  uint64_t start_time = 0;              ///< start_time
  uint64_t end_time = 0;                ///< end_time (completed, failed)
  uint64_t file_size = 0;               ///< file_size (completed)
  std::optional<std::string> error;     ///< error (failed)
};

/// Replication role (INFO role:).
enum class ReplicationRole : std::uint8_t {
  kPrimary,  ///< primary
  kReplica,  ///< replica
};

/// Handover state (INFO replication_handover_state:).
enum class HandoverState : std::uint8_t {
  kNone,        ///< none
  kInProgress,  ///< in_progress
  kUnresolved,  ///< unresolved
};

/// Memory health (INFO memory_health:).
enum class MemoryHealth : std::uint8_t {
  kHealthy,   ///< healthy
  kWarning,   ///< warning
  kCritical,  ///< critical
  kUnknown,   ///< unknown: the system memory could not be read
};

/// Reply to CACHE STATS; members are the reply's keys.
struct CacheStatistics {
  bool cache_enabled = false;
  uint64_t cache_entries = 0;
  uint64_t cache_memory_bytes = 0;
  double cache_memory_mb = 0.0;
  double min_query_cost_ms = 0.0;
  uint64_t ttl_sec = 0;
  bool compression_enabled = false;
  uint64_t eviction_batch_size = 0;
  uint64_t max_memory_mb = 0;
  uint64_t total_queries = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t cache_misses_invalidated = 0;
  uint64_t cache_misses_not_found = 0;
  double cache_hit_rate = 0.0;
  uint64_t evictions = 0;
  uint64_t ttl_expirations = 0;
  double avg_hit_latency_ms = 0.0;
  double avg_miss_latency_ms = 0.0;
  double total_time_saved_ms = 0.0;
};

/**
 * @brief Server information
 *
 * Members are the INFO keys they hold, one for every INFO row outside the
 * Cache section (GetCacheStatistics() reads those). A key the reply does not
 * carry keeps its default.
 */
struct ServerInfo {
  std::string version;                      ///< Server version
  uint64_t uptime_seconds = 0;              ///< Seconds since the server started
  uint64_t total_commands_processed = 0;    ///< Commands processed since start, refused ones included
  uint64_t failed_commands = 0;             ///< Commands answered with ERROR since start
  uint64_t total_connections_received = 0;  ///< TCP and Unix-socket connections accepted since start
  uint64_t active_connections = 0;          ///< TCP and Unix-socket connections open now
  /// Events that changed a context's state since start, deduplicated and no-op events excluded
  uint64_t total_events = 0;
  uint64_t vectors = 0;                      ///< Vectors stored
  uint64_t tracked_ids = 0;                  ///< Distinct co-occurrence IDs
  uint64_t contexts = 0;                     ///< Distinct event contexts
  uint64_t deleted_items = 0;                ///< IDs on the deleted list
  uint64_t deleted_item_events_dropped = 0;  ///< Events dropped for deleted items
  uint64_t http_connections_received = 0;    ///< HTTP connections accepted since start
  uint64_t http_active_connections = 0;      ///< HTTP connections open now
  /// TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
  uint64_t connections_refused_limit = 0;
  /// TCP and HTTP connections refused at accept by network.allow_cidrs (or, on HTTP, network.monitoring_allow_cidrs)
  uint64_t connections_refused_acl = 0;
  /// TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
  uint64_t connections_refused_per_ip = 0;
  uint64_t busy_workers = 0;                ///< Worker threads serving a TCP or Unix-socket connection
  uint64_t queued_connections = 0;          ///< TCP and Unix-socket connections with requests waiting for a worker
  uint64_t http_busy_workers = 0;           ///< HTTP worker threads serving a request
  uint64_t event_commands = 0;              ///< EVENT commands since start
  uint64_t sim_commands = 0;                ///< SIM and SIMV commands since start
  uint64_t vecset_commands = 0;             ///< VECSET commands since start
  uint64_t wal_replay_records_skipped = 0;  ///< WAL records startup replay skipped as an intended gap
  uint64_t dimension = 0;                   ///< Dimension of the stored vectors

  // # Memory. The process_* rows are missing when the process figures cannot be read, and the
  // *system_memory* rows when the system figures cannot be read (system_memory_usage_ratio also when
  // the total reads as 0); such a member is std::nullopt.
  uint64_t used_memory_bytes = 0;                         ///< Memory held by the event, vector and co-occurrence stores
  std::string used_memory_human;                          ///< used_memory_bytes as text, e.g. 1.63KB
  uint64_t vector_matrix_bytes = 0;                       ///< Vector matrix only: vectors x dimension x 4 bytes
  uint64_t events_bytes = 0;                              ///< Event store
  uint64_t vectors_bytes = 0;                             ///< Vector store
  uint64_t cooccurrence_bytes = 0;                        ///< Co-occurrence index
  uint64_t ann_index_bytes = 0;                           ///< ANN index structure
  uint64_t ann_stash_bytes = 0;                           ///< ANN rows kept for replaced vectors
  uint64_t memory_limit_bytes = 0;                        ///< Runtime memory limit (0 = none)
  bool memory_limited = false;                            ///< Growing writes are refused at the memory limit
  MemoryHealth memory_health = MemoryHealth::kUnknown;    ///< memory_health
  std::optional<uint64_t> process_rss_bytes;              ///< Resident set size of the server process
  std::optional<std::string> process_rss_human;           ///< process_rss_bytes as text
  std::optional<uint64_t> process_rss_peak_bytes;         ///< Peak resident set size
  std::optional<std::string> process_rss_peak_human;      ///< process_rss_peak_bytes as text
  std::optional<uint64_t> total_system_memory_bytes;      ///< Physical memory of the host or cgroup
  std::optional<std::string> total_system_memory_human;   ///< total_system_memory_bytes as text
  std::optional<uint64_t> available_system_memory_bytes;  ///< Physical memory available
  std::optional<std::string> available_system_memory_human;  ///< available_system_memory_bytes as text
  std::optional<double> system_memory_usage_ratio;           ///< 1 - available / total, four decimals

  // # Maintenance
  uint64_t decay_runs = 0;                  ///< Decays applied with events.decay_factor below 1
  double decay_last_duration_ms = 0.0;      ///< Time the newest decay held the co-occurrence index
  uint64_t decay_last_timestamp = 0;        ///< Unix time of the newest decay (0 = none)
  uint64_t cooccurrence_pairs = 0;          ///< Stored directed co-occurrence edges
  uint64_t cooccurrence_sweep_passes = 0;   ///< Full passes the background sweep completed
  uint64_t cooccurrence_sweep_removed = 0;  ///< Directed edges the background sweep removed
  uint64_t contexts_evicted = 0;            ///< Contexts evicted by events.max_contexts
  uint64_t context_states_evicted = 0;      ///< Item states dropped by events.context_buffer_size
  uint64_t snapshot_last_size_bytes = 0;    ///< Size of the newest successful snapshot
  uint64_t snapshot_last_duration_ms = 0;   ///< Time the newest successful snapshot took

  // # Replication. Text rows are never missing; an empty one is not set on this node.
  ReplicationRole role = ReplicationRole::kPrimary;  ///< role
  std::string replication_history_id;                ///< History ID, empty without persistent replication state
  uint64_t wal_sequence = 0;                         ///< Last sequence written to the WAL
  uint64_t wal_durable_sequence = 0;                 ///< Last WAL sequence known to be on disk
  std::string replication_source;                    ///< host:port of the primary, empty when none
  std::string replication_link_state;                ///< Link to the primary, e.g. streaming or refused_<code>
  uint64_t replication_applied_sequence = 0;         ///< Last primary sequence this replica applied
  uint64_t replication_lag_records = 0;              ///< Records this replica is behind the primary
  uint64_t replication_lag_ms = 0;                   ///< Time since this replica was last caught up
  uint64_t replication_replicas = 0;                 ///< Replicas connected to this primary
  bool replication_config_mismatch = false;          ///< A peer reports a different events configuration
  uint64_t replication_records_skipped = 0;          ///< Replicated records skipped as startup replay skips them
  uint64_t replication_full_syncs = 0;               ///< Full syncs loaded or served since start
  /// Replication-listener connections refused at accept because its 16 connection slots were taken
  uint64_t replication_connections_refused_limit = 0;
  /// Replication-listener connections refused at accept because network.allow_cidrs does not admit the address
  uint64_t replication_connections_refused_acl = 0;
  uint64_t replication_handshakes_refused = 0;  ///< Handshakes the replication listener answered with a refuse frame
  HandoverState replication_handover_state = HandoverState::kNone;  ///< replication_handover_state
  std::string replication_last_handover_result;  ///< Outcome of the last handover, empty until one ran
  /// TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or
  /// performance.reactor_max_total_buffered_bytes
  uint64_t connections_closed_response_buffer_limit = 0;
  /// HTTP requests refused because the allow-list of their route does not admit the address
  uint64_t requests_refused_acl = 0;
  /// TCP and HTTP requests that found their rate-limit bucket empty
  uint64_t requests_refused_rate_limit = 0;
  /// TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request
  /// target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_buffer_limit = 0;
  /// TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
  uint64_t requests_refused_busy = 0;
  /// TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password
  /// or a wrong one
  uint64_t requests_refused_auth = 0;
};

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) - Default nvecd client
// settings
inline constexpr std::string_view kDefaultHost = "127.0.0.1";  ///< Default server address
inline constexpr uint16_t kDefaultPort = 11017;                ///< Default port for nvecd protocol

/**
 * @brief Client configuration
 */
struct ClientConfig {
  std::string host{kDefaultHost};  ///< Server hostname or IPv4 address
  uint16_t port = kDefaultPort;    ///< Server port
  /// Send and receive deadline of each command in milliseconds; 0 = default. DUMP SAVE, DUMP LOAD, DUMP VERIFY and
  /// every REPLICATION subcommand except STATUS wait for their reply for one hour, or for timeout_ms when it is longer.
  uint32_t timeout_ms = 5000;
  uint32_t recv_buffer_bytes = 65536;  ///< Receive buffer size in bytes; 0 = default
  std::string unix_socket_path;        ///< Unix socket path (empty = use TCP)
  /**
   * How long a command refused with the `READONLY` class (replica, role change,
   * lock-mode snapshot) keeps being retried, in milliseconds; 0 = return the
   * refusal at once.
   *
   * On such a refusal the client closes the connection, waits (50 ms doubling
   * up to 500 ms), reconnects, repeats the last successful Auth() and DEBUG ON
   * if it was on, and resends the command. A refusal precedes any apply, so
   * the resend cannot apply a write twice. Past the deadline the command fails
   * with ErrorCode::kReadOnly, whose message ends with " (retried for <n> ms)", and
   * the client is left disconnected. Every other class (`LOADING`,
   * `PERSISTENCE`, ...) and a transport failure after the resend are returned
   * as they are. Changing it needs a new client. Disconnect() waits for a retry
   * in progress, its backoff included.
   */
  uint32_t readonly_retry_ms = 0;
};
// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

/**
 * @brief nvecd client
 *
 * Each instance maintains a single connection to the server.
 *
 * Concurrency: concurrent calls on one instance are safe. Every command is a
 * request/response round trip and the instance serializes them internally, so
 * sharing one connected instance between threads is supported and does not
 * require one connection per thread. Concurrent calls do not run in parallel:
 * a slow command delays the others queued behind it.
 *
 * Moved-from state: a moved-from instance stays valid and destructible.
 * IsConnected() reports false on it, Disconnect() is a no-op, and every
 * command returns ErrorCode::kNotConnected instead of dereferencing the
 * implementation it gave away.
 *
 * Example usage:
 * @code
 *   ClientConfig config;
 *   config.host = "localhost";
 *   config.port = 11017;
 *
 *   NvecdClient client(config);
 *   auto conn_result = client.Connect();
 *   if (!conn_result) {
 *     std::cerr << "Connection failed: " << conn_result.error().message() << std::endl;
 *     return;
 *   }
 *
 *   if (auto added = client.Event("ctx123", EventType::kAdd, "vec456", 95); !added) {
 *     std::cerr << "EVENT failed: " << added.error().message() << std::endl;
 *   }
 *
 *   std::vector<float> vec = {0.1F, 0.2F, 0.3F};
 *   (void)client.Vecset("vec456", vec);
 *
 *   auto result = client.Sim("vec456", 10, SearchMode::kFusion);
 *   if (!result) {
 *     std::cerr << "Search failed: " << result.error().message() << std::endl;
 *   } else {
 *     auto& resp = *result;
 *     for (const auto& item : resp.results) {
 *       std::cout << item.id << " " << item.score << "\n";
 *     }
 *   }
 * @endcode
 */
class NVECDCLIENT_API NvecdClient {
 public:
  /**
   * @brief Construct client with configuration
   * @param config Client configuration
   */
  explicit NvecdClient(ClientConfig config);

  /**
   * @brief Destructor - automatically disconnects
   */
  ~NvecdClient();

  // Non-copyable
  NvecdClient(const NvecdClient&) = delete;
  NvecdClient& operator=(const NvecdClient&) = delete;

  // Movable
  NvecdClient(NvecdClient&&) noexcept;
  NvecdClient& operator=(NvecdClient&&) noexcept;

  /**
   * @brief Connect to nvecd server
   */
  [[nodiscard]] Expected<void> Connect();

  /**
   * @brief Disconnect from server
   *
   * Serialized like a command: it waits for the call in flight to finish (up to
   * one hour for DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except STATUS, up to
   * readonly_retry_ms during a read-only retry) and cannot abort it.
   */
  void Disconnect();

  /**
   * @brief Check if connected to server
   */
  [[nodiscard]] bool IsConnected() const;

  //
  // nvecd-specific commands
  //

  /**
   * @brief Record an ADD or SET event (EVENT command)
   *
   * @param ctx Context ID
   * @param type EventType::kAdd or EventType::kSet; kDel takes the overload without a score
   * @param id Item ID
   * @param score Event score, 0-100
   * @param options Optional event time
   */
  [[nodiscard]] Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, int score,
                                     const EventOptions& options = {}) const;

  /**
   * @brief Record a DEL event (EVENT command)
   *
   * @param ctx Context ID
   * @param type EventType::kDel; kAdd and kSet need a score
   * @param id Item ID
   * @param options Optional event time
   */
  [[nodiscard]] Expected<void> Event(const std::string& ctx, EventType type, const std::string& id,
                                     const EventOptions& options = {}) const;

  /**
   * @brief Register vector (VECSET command)
   *
   * @param id Item ID
   * @param vector Vector data (dimension must match server config)
   */
  [[nodiscard]] Expected<void> Vecset(const std::string& id, const std::vector<float>& vector) const;

  /**
   * @brief Delete a vector (VECDEL command)
   *
   * Removes the vector and its ANN entry; the item's metadata and events stay.
   * Idempotent: an item without a vector also succeeds.
   */
  [[nodiscard]] Expected<void> Vecdel(const std::string& id) const;

  /**
   * @brief Permanently delete an item and its associated server state (ITEMDEL command).
   *
   * The server refuses later VECSET/METASET writes to the id and drops its events.
   */
  [[nodiscard]] Expected<void> Itemdel(const std::string& id) const;

  /**
   * @brief Delete a context and retract its contribution (CTXDEL command).
   *
   * The server removes the context's per-item state and subtracts what it added to
   * co-occurrence and popularity. Idempotent: an unknown context also succeeds.
   * The cost grows with the square of the context's state count.
   */
  [[nodiscard]] Expected<void> Ctxdel(const std::string& ctx) const;

  /**
   * @brief Read a context's item states (CTXGET command).
   *
   * @return States, oldest change first; empty for an unknown context
   */
  [[nodiscard]] Expected<std::vector<ContextState>> Ctxget(const std::string& ctx) const;

  /**
   * @brief Replace an item's metadata map (METASET command)
   *
   * The item needs no vector. An empty map clears the item's metadata.
   *
   * @param id Item ID
   * @param metadata The complete new map
   */
  [[nodiscard]] Expected<void> Metaset(const std::string& id, const Metadata& metadata) const;

  /**
   * @brief Similarity search by ID (SIM command)
   *
   * @param id Item ID
   * @param top_k Number of results
   * @param mode Ranking source
   * @param options Optional filters and ranking options
   */
  [[nodiscard]] Expected<SearchResponse> Sim(const std::string& id, uint32_t top_k, SearchMode mode,
                                             const SimOptions& options = {}) const;

  /**
   * @brief Similarity search by vector (SIMV command)
   *
   * @param vector Query vector
   * @param top_k Number of results
   * @param options Optional filters
   */
  [[nodiscard]] Expected<SearchResponse> Simv(const std::vector<float>& vector, uint32_t top_k,
                                              const SimvOptions& options = {}) const;

  /**
   * @brief Recommend items from a context's event history (REC command).
   *
   * @param ctx Context ID
   * @param top_k Number of results
   * @param mode Ranking source
   * @param options Optional seed, filter and ranking options
   */
  [[nodiscard]] Expected<SearchResponse> Rec(const std::string& ctx, uint32_t top_k, SearchMode mode,
                                             const RecOptions& options = {}) const;

  /**
   * @brief Search items by popularity (TOP command).
   *
   * @param top_k Number of results
   * @param options Optional filters
   */
  [[nodiscard]] Expected<SearchResponse> Top(uint32_t top_k, const FilterOptions& options = {}) const;

  //
  // MygramDB-compatible commands
  //

  /**
   * @brief Authenticate the connection (AUTH command)
   *
   * Required when the server is configured with @c security.requirepass. Must be
   * called after Connect() and before issuing write/admin commands. Read
   * commands work without authentication. The client keeps the password of
   * the last successful call so a read-only retry can authenticate its new
   * connection; Connect() and Disconnect() forget it.
   */
  [[nodiscard]] Expected<void> Auth(const std::string& password) const;

  /**
   * @brief Get server information (INFO command)
   *
   * A value that does not read as its member's type fails the call with ErrorCode::kProtocolError.
   */
  [[nodiscard]] Expected<ServerInfo> Info() const;

  /**
   * @brief Get server configuration (CONFIG SHOW command), as the raw reply body
   */
  [[nodiscard]] Expected<std::string> GetConfig() const;

  /**
   * @brief Save snapshot to disk (DUMP SAVE command)
   *
   * Under the default @c snapshot.mode: "fork" a successful return does not
   * mean the file is readable; see SaveResult.
   *
   * @param filepath Optional filepath (empty for default)
   */
  [[nodiscard]] Expected<SaveResult> Save(const std::string& filepath = "") const;

  /**
   * @brief Load snapshot from disk (DUMP LOAD command)
   * @return The loaded filepath
   */
  [[nodiscard]] Expected<std::string> Load(const std::string& filepath) const;

  /**
   * @brief Verify snapshot integrity (DUMP VERIFY command)
   *
   * Fails with ErrorCode::kCorrupt when the file is unusable.
   */
  [[nodiscard]] Expected<void> DumpVerify(const std::string& filepath) const;

  /**
   * @brief Get snapshot metadata (DUMP INFO command), as the raw reply body
   */
  [[nodiscard]] Expected<std::string> DumpInfo(const std::string& filepath) const;

  /**
   * @brief Background snapshot status (DUMP STATUS command), as the raw reply body
   *
   * GetDumpStatus() returns the same reply parsed.
   */
  [[nodiscard]] Expected<std::string> DumpStatus() const;

  /**
   * @brief Background snapshot status (DUMP STATUS command)
   */
  [[nodiscard]] Expected<nvecd::client::DumpStatus> GetDumpStatus() const;

  /**
   * @brief Cache statistics (CACHE STATS command), as the raw reply body
   *
   * GetCacheStatistics() returns the same reply parsed.
   */
  [[nodiscard]] Expected<std::string> CacheStats() const;

  /**
   * @brief Cache statistics (CACHE STATS command)
   */
  [[nodiscard]] Expected<CacheStatistics> GetCacheStatistics() const;

  /**
   * @brief Clear all cache entries (CACHE CLEAR command)
   */
  [[nodiscard]] Expected<void> CacheClear() const;

  /**
   * @brief Enable the query result cache (CACHE ENABLE command)
   */
  [[nodiscard]] Expected<void> CacheEnable() const;

  /**
   * @brief Disable the query result cache (CACHE DISABLE command)
   */
  [[nodiscard]] Expected<void> CacheDisable() const;

  /**
   * @brief Enable debug mode for this connection (DEBUG ON command)
   *
   * Search replies then carry SearchResponse::debug.
   */
  [[nodiscard]] Expected<void> EnableDebug() const;

  /**
   * @brief Disable debug mode for this connection (DEBUG OFF command)
   */
  [[nodiscard]] Expected<void> DisableDebug() const;

  /**
   * @brief Send raw command to server
   *
   * A low-level interface for commands without a typed method. An ERROR reply
   * is returned as an Error like any other. DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except
   * STATUS wait for their reply for one hour, or for timeout_ms when it is longer.
   *
   * @param command Command string (without \r\n terminator)
   * @return The raw reply
   */
  [[nodiscard]] Expected<std::string> SendCommand(const std::string& command) const;

 private:
  class NVECDCLIENT_LOCAL Impl;  // Forward declaration for PIMPL
  // Null only after this object has been moved from. Every public method has
  // to tolerate that state; see the moved-from contract above.
  mutable std::unique_ptr<Impl> impl_;
};

}  // namespace nvecd::client
