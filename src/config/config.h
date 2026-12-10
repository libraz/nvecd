/**
 * @file config.h
 * @brief Configuration structures and YAML parser for nvecd
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::config {

// Default values for configuration
namespace defaults {

// Event store defaults
constexpr uint32_t kContextBufferSize = 50;
constexpr uint32_t kDecayIntervalSec = 3600;
constexpr double kDecayFactor = 0.99;
constexpr uint32_t kDedupWindowSec = 60;     // 60 seconds deduplication window
constexpr uint32_t kDedupCacheSize = 10000;  // 10k entries in dedup cache
constexpr double kSeedRecencyFloor = 1e-6;   // Lower bound of a seed's recency factor

// Vector store defaults
constexpr uint32_t kIndexPresizeDimension = 768;
// vectors.distance_metric words; vectors::DistanceMetricName asserts it spells the same
constexpr const char* kVectorsDistanceMetricCosine = "cosine";
constexpr const char* kVectorsDistanceMetricDot = "dot";
constexpr const char* kVectorsDistanceMetricL2 = "l2";
constexpr const char* kVectorsDistanceMetric = kVectorsDistanceMetricCosine;

// Similarity search defaults
constexpr uint32_t kDefaultTopK = 100;
constexpr uint32_t kMaxTopK = 1000;
constexpr double kFusionVectorWeight = 0.6;
constexpr double kFusionEventWeight = 0.4;
constexpr uint32_t kSampleSize = 0;  ///< Default sample size for approximate search (0 = exact)

// Cache defaults
constexpr size_t kBytesPerMB = 1024 * 1024;  // Bytes in one megabyte
constexpr double kBytesPerMBDouble = 1024.0 * 1024.0;
constexpr uint64_t kDefaultWalSegmentBytes = 64ULL * kBytesPerMB;  // Default WAL file size cap

// Snapshot defaults
constexpr int kSnapshotIntervalSec = 0;  // 0 = disabled
// Must carry a storage::snapshot_format::kRecoverableExtensions suffix, or an
// argument-less DUMP SAVE would write a file that startup never picks up.
constexpr const char* kSnapshotDefaultFilename = "nvecd.nvec";

// API defaults
constexpr int kTcpPort = 11017;
constexpr int kHttpPort = 8080;

// Performance defaults
constexpr int kThreadPoolSize = 8;
constexpr int kMaxConnections = 1000;
constexpr int kMaxConnectionsPerIp = 100;
constexpr int kConnectionTimeoutSec = 300;
constexpr int kRecvBufferBytes = 4096;
constexpr int kSendBufferBytes = 65536;
constexpr int kMaxQueryBytes = static_cast<int>(kBytesPerMB);  // 1MB
constexpr int kShutdownTimeoutMs = 5000;
constexpr int kReactorMaxTotalBufferedBytes = 256 * static_cast<int>(kBytesPerMB);  // 256MB

// HTTP defaults
constexpr int kHttpTimeoutSec = 5;

// Replication defaults
constexpr int kReplicationPort = 11019;
constexpr uint32_t kReplicationTimeoutMs = 10000;
constexpr uint32_t kReplicationTimeoutMinMs = 1000;
constexpr uint32_t kReplicationTimeoutMaxMs = 600000;
constexpr uint64_t kReplicationWalRetainMb = 1024;
constexpr uint64_t kReplicationMaxLagMb = 4096;
constexpr uint64_t kReplicationMbMax = 1048576;  ///< Upper bound of wal_retain_mb and max_lag_mb
/// replication.initial_role words; server/replication/control.h pins them to its role words.
constexpr const char* kReplicationRolePrimary = "primary";
constexpr const char* kReplicationRoleReplica = "replica";
constexpr const char* kReplicationInitialRole = kReplicationRolePrimary;

// snapshot.mode words
constexpr const char* kSnapshotModeFork = "fork";
constexpr const char* kSnapshotModeLock = "lock";
constexpr const char* kSnapshotMode = kSnapshotModeFork;

// similarity.index_type words; vectors::AnnIndexTypeName asserts it spells the same
constexpr const char* kSimilarityIndexTypeFlat = "flat";
constexpr const char* kSimilarityIndexTypeHnsw = "hnsw";
constexpr const char* kSimilarityIndexTypeIvf = "ivf";
constexpr const char* kSimilarityIndexType = kSimilarityIndexTypeFlat;

/// logging.level default; config_validation.cpp asserts it is one of utils::kLogLevelWords
constexpr const char* kLoggingLevel = "info";

// Memory guard defaults
constexpr uint64_t kMemoryLimitMbMax = 16777216;

}  // namespace defaults

/**
 * @brief Event store configuration
 */
struct EventsConfig {
  uint32_t context_buffer_size = defaults::kContextBufferSize;  ///< Item states kept per context
  uint32_t max_contexts = 0;            ///< Contexts retained, least recently written evicted first (0 = unlimited)
  bool retract_on_evict = false;        ///< Retract the contribution of states the two caps above drop
  uint32_t max_neighbors_per_item = 0;  ///< Co-occurrence neighbors per item (0 = unlimited)
  double min_support = 0.0;             ///< Prune co-occurrence edges below this score (0 = disabled)
  uint32_t decay_interval_sec = defaults::kDecayIntervalSec;  ///< Decay interval in seconds
  double decay_factor = defaults::kDecayFactor;               ///< Decay factor (0.0-1.0)
  uint32_t dedup_window_sec = defaults::kDedupWindowSec;      ///< Deduplication time window in seconds
  uint32_t dedup_cache_size = defaults::kDedupCacheSize;      ///< Deduplication cache size (LRU)
  bool temporal_cooccurrence = false;                         ///< Enable time-decay for co-occurrence updates
  double temporal_half_life_sec = 86400.0;  ///< Half-life in seconds for temporal decay (default: 1 day)
  double seed_recency_floor = defaults::kSeedRecencyFloor;  ///< Lower bound of a seed's recency factor (1e-6-1)
  bool negative_signals = false;                            ///< Enable negative signal on DEL events
  double negative_weight = 0.5;                             ///< Reduction weight for negative signals (0.0-1.0)
};

/**
 * @brief Vector store configuration
 */
struct VectorsConfig {
  uint32_t index_presize_dimension = defaults::kIndexPresizeDimension;  ///< Default vector dimension
  std::string distance_metric = defaults::kVectorsDistanceMetric;       ///< Distance metric: "cosine", "dot", "l2"
};

/**
 * @brief Similarity search configuration
 */
struct SimilarityConfig {
  uint32_t default_top_k = defaults::kDefaultTopK;              ///< Result count for an HTTP search body without top_k
  uint32_t max_top_k = defaults::kMaxTopK;                      ///< Maximum number of results
  double fusion_vector_weight = defaults::kFusionVectorWeight;  ///< Weight for vector similarity in fusion mode
  double fusion_event_weight = defaults::kFusionEventWeight;    ///< Weight for co-occurrence in fusion mode
  uint32_t sample_size = defaults::kSampleSize;  ///< Random sampling size for approximate search (0 = exact)
  bool adaptive_fusion = false;                  ///< Enable adaptive weight computation based on item maturity
  double adaptive_min_vector_weight = 0.2;       ///< Min vector weight (for mature items with many co-occurrences)
  double adaptive_max_vector_weight = 0.9;       ///< Max vector weight (for new items with few co-occurrences)
  uint32_t adaptive_maturity_threshold = 50;     ///< Co-occurrence neighbor count considered "mature"

  // ANN index settings
  std::string index_type = defaults::kSimilarityIndexType;  ///< Index type: "hnsw", "ivf", or "flat" (brute-force)

  // IVF (Inverted File) index settings
  uint32_t ivf_nlist = 256;              ///< Number of Voronoi cells/clusters
  uint32_t ivf_nprobe = 8;               ///< Number of clusters to probe at query time
  uint32_t ivf_train_threshold = 10000;  ///< Minimum vectors before auto-training IVF index
  uint32_t ivf_seal_threshold = 100000;  ///< Seal write buffer when it reaches this size

  // HNSW index settings
  uint32_t hnsw_m = 16;                 ///< Number of connections per node
  uint32_t hnsw_ef_construction = 200;  ///< Search width during construction
  uint32_t hnsw_ef_search = 50;         ///< Search width during query
  uint32_t hnsw_max_elements = 0;       ///< Pre-allocate capacity (0 = dynamic)
};

/**
 * @brief Snapshot configuration
 */
struct SnapshotConfig {
  std::string dir = "/var/lib/nvecd/snapshots";                       ///< Snapshot directory
  std::string default_filename = defaults::kSnapshotDefaultFilename;  ///< Default snapshot filename
  int interval_sec = defaults::kSnapshotIntervalSec;                  ///< Auto-snapshot interval (0 = disabled)
  int retain = 3;                                                     ///< Number of snapshots to retain
  std::string mode = defaults::kSnapshotMode;  ///< Snapshot mode: "fork" (COW) or "lock" (global write lock)
};

/**
 * @brief Performance configuration
 */
struct PerformanceConfig {
  int thread_pool_size = defaults::kThreadPoolSize;              ///< Worker thread pool size
  int max_connections = defaults::kMaxConnections;               ///< Maximum concurrent connections
  int max_connections_per_ip = defaults::kMaxConnectionsPerIp;   ///< Maximum connections per IP (0 = unlimited)
  int connection_timeout_sec = defaults::kConnectionTimeoutSec;  ///< Connection timeout
  int recv_buffer_bytes = defaults::kRecvBufferBytes;            ///< TCP receive buffer size in bytes
  int send_buffer_bytes = defaults::kSendBufferBytes;            ///< TCP send buffer size in bytes
  int max_query_bytes = defaults::kMaxQueryBytes;                ///< Maximum query length in bytes
  int shutdown_timeout_ms = defaults::kShutdownTimeoutMs;        ///< Graceful shutdown timeout in milliseconds
  int reactor_max_total_buffered_bytes = defaults::kReactorMaxTotalBufferedBytes;  ///< Reactor buffer cap
};

/**
 * @brief API configuration
 */
struct ApiConfig {
  // Rate limiting defaults
  static constexpr int kDefaultRateLimitCapacity = 100;      ///< Default burst size
  static constexpr int kDefaultRateLimitRefillRate = 10;     ///< Default tokens per second
  static constexpr int kDefaultRateLimitMaxClients = 10000;  ///< Default max tracked clients

  struct {
    bool enabled = true;  ///< false = no TCP listener
    std::string bind = "127.0.0.1";
    int port = defaults::kTcpPort;
  } tcp;

  struct {
    bool enabled = false;  // Disabled by default
    std::string bind = "127.0.0.1";
    int port = defaults::kHttpPort;
    bool cors_enabled = false;
    std::string cors_allow_origin;
    int timeout_sec = defaults::kHttpTimeoutSec;  ///< HTTP read/write timeout in seconds
  } http;

  struct {
    std::string path;  ///< Unix socket path (empty = disabled)
  } unix_socket;

  /**
   * @brief Rate limiting configuration (token bucket algorithm)
   */
  struct {
    bool enabled = false;                           ///< Enable rate limiting (default: false)
    int capacity = kDefaultRateLimitCapacity;       ///< Maximum tokens per client (burst size)
    int refill_rate = kDefaultRateLimitRefillRate;  ///< Tokens added per second per client
    int max_clients = kDefaultRateLimitMaxClients;  ///< Maximum number of tracked clients
  } rate_limiting;
};

/**
 * @brief Network security configuration
 */
struct NetworkConfig {
  /// Allowed CIDR ranges (default loopback only; an explicit empty list denies all)
  std::vector<std::string> allow_cidrs = {"127.0.0.1/32"};
  /// Extra CIDR ranges admitted to the HTTP health probes and /metrics only (empty = none)
  std::vector<std::string> monitoring_allow_cidrs;
};

/**
 * @brief Logging configuration
 */
struct LoggingConfig {
  std::string level = defaults::kLoggingLevel;  ///< Log level: trace, debug, info, warn, error
  bool json = true;                             ///< Use structured JSON logging
  std::string file;                             ///< Log file path (empty = stdout)
};

/**
 * @brief Cache configuration
 */
struct CacheConfig {
  bool enabled = true;                                   ///< Enable/disable cache (default: true)
  size_t max_memory_bytes = 32 * defaults::kBytesPerMB;  ///< Maximum cache memory in bytes (default: 32MB)  // NOLINT
  double min_query_cost_ms = 10.0;                       ///< Minimum query cost to cache (default: 10ms)  // NOLINT
  int ttl_sec = 3600;                                    ///< Cache entry TTL (default: 1 hour, 0 = no TTL)  // NOLINT

  // Advanced tuning
  bool compression_enabled = true;  ///< Enable LZ4 compression (default: true)
  int eviction_batch_size = 10;     ///< Number of entries to evict at once (default: 10)  // NOLINT
};

/**
 * @brief Security configuration
 */
struct SecurityConfig {
  std::string requirepass;  ///< Required password for write/admin commands (empty = no auth)
};

/**
 * @brief Write-Ahead Log (WAL) configuration
 */
struct WalConfig {
  bool enabled = false;                    ///< Enable WAL-based crash recovery (default: disabled)
  std::string dir = "/var/lib/nvecd/wal";  ///< Directory holding WAL segment files
  /// Maximum size per WAL file in bytes (default: 64MB)
  uint64_t max_file_size_bytes = defaults::kDefaultWalSegmentBytes;
  bool sync_on_write = false;       ///< fsync after every write (high durability, lower throughput)
  uint32_t sync_interval_ms = 100;  ///< Batch fsync interval in milliseconds
  bool include_vectors = true;      ///< Persist vector bodies in VECSET WAL records
};

/**
 * @brief Replication configuration
 */
struct ReplicationConfig {
  struct {
    bool enabled = false;  ///< Open the replication listener
    std::string bind = "127.0.0.1";
    int port = defaults::kReplicationPort;  ///< 0 = the OS picks a free port
  } listen;
  std::string password;                                          ///< Shared secret replicas present (empty = no check)
  uint32_t timeout_ms = defaults::kReplicationTimeoutMs;         ///< Silence after which a link is dropped
  uint64_t wal_retain_mb = defaults::kReplicationWalRetainMb;    ///< WAL kept past the checkpoint (0 = none)
  uint64_t max_lag_mb = defaults::kReplicationMaxLagMb;          ///< WAL a replica may pin (0 = unlimited)
  std::string initial_role = defaults::kReplicationInitialRole;  ///< Role when no replication state exists
};

/**
 * @brief Memory guard configuration
 */
struct MemoryConfig {
  uint64_t limit_mb = 0;  ///< RSS at which growing writes are refused (0 = disabled)
};

/**
 * @brief Root configuration
 */
struct Config {
  EventsConfig events;            ///< Event store configuration
  VectorsConfig vectors;          ///< Vector store configuration
  SimilarityConfig similarity;    ///< Similarity search configuration
  SnapshotConfig snapshot;        ///< Snapshot configuration
  PerformanceConfig perf;         ///< Performance configuration
  ApiConfig api;                  ///< API configuration
  NetworkConfig network;          ///< Network security configuration
  LoggingConfig logging;          ///< Logging configuration
  CacheConfig cache;              ///< Cache configuration
  SecurityConfig security;        ///< Security configuration
  WalConfig wal;                  ///< Write-Ahead Log configuration
  ReplicationConfig replication;  ///< Replication configuration
  MemoryConfig memory;            ///< Memory guard configuration
};

/// Reads one environment variable; std::nullopt when unset.
using EnvironmentLookup = std::function<std::optional<std::string>(const char* name)>;

/// The process environment (std::getenv).
std::optional<std::string> ProcessEnvironment(const char* name);

/// One secret taken from the environment: the config path and the variable name, never the value.
struct EnvironmentSecret {
  std::string key;
  std::string source;

  bool operator==(const EnvironmentSecret& other) const { return key == other.key && source == other.source; }
};

/**
 * @brief Overlay secrets from the environment
 *
 * NVECD_SECURITY_REQUIREPASS sets security.requirepass and NVECD_REPLICATION_PASSWORD
 * sets replication.password. An unset or empty variable keeps the current value.
 * Logs nothing; pass the result to LogEnvironmentSecrets once logging is configured.
 *
 * @param config Configuration to modify
 * @param lookup Environment reader
 * @return The secrets that were applied, in the order above
 */
std::vector<EnvironmentSecret> ApplyEnvironmentSecrets(Config& config,
                                                       const EnvironmentLookup& lookup = ProcessEnvironment);

/// One INFO config_secret_from_env event per entry (key and source fields).
void LogEnvironmentSecrets(const std::vector<EnvironmentSecret>& secrets);

/**
 * @brief Load configuration from YAML file
 *
 * Environment secrets are applied before validation.
 *
 * @param path Path to YAML configuration file
 * @param lookup Environment reader for secrets
 * @param secrets_used When non-null, receives the secrets taken from the environment
 * @return Expected<Config, Error> with configuration or error
 */
utils::Expected<Config, utils::Error> LoadConfig(const std::string& path,
                                                 const EnvironmentLookup& lookup = ProcessEnvironment,
                                                 std::vector<EnvironmentSecret>* secrets_used = nullptr);

/**
 * @brief Validate configuration
 *
 * @param config Configuration to validate
 * @return Expected<void, Error> with success or validation error
 */
utils::Expected<void, utils::Error> ValidateConfig(const Config& config);

/**
 * @brief Read a YAML boolean scalar: true/false, yes/no or on/off
 *
 * Each word is accepted in lower, Capitalised or UPPER case, the YAML 1.1
 * spellings yaml-cpp reads as bool. Only the config file's scalar typing uses
 * it; a bare 1 or 0 in YAML stays an integer.
 *
 * @param text Scalar text
 * @return The boolean, or std::nullopt when @p text is not a boolean word
 */
std::optional<bool> ParseBoolLiteral(std::string_view text);

/// The boolean spellings every TCP option and SET accept, true and false alternating.
inline constexpr std::array<std::string_view, 8> kBooleanWords = {"true", "false", "on", "off", "yes", "no", "1", "0"};

/**
 * @brief Read a boolean option or SET value: one of kBooleanWords, ASCII case-insensitive
 *
 * @return The boolean, or std::nullopt for any other spelling
 */
std::optional<bool> ParseBooleanWord(std::string_view text);

/// "Invalid <name> value: <given> (must be a, b or c)": a value outside a closed set.
std::string InvalidEnumText(std::string_view name, std::string_view given,
                            const std::vector<std::string_view>& allowed);

/// InvalidEnumText over kBooleanWords.
std::string InvalidBooleanText(std::string_view name, std::string_view given);

/**
 * @brief "Invalid <name>: <given> (must be <lo> to <hi>)": a value outside a numeric range
 *
 * With @p hi empty the bound reads "(must be <lo> or greater)". A value that
 * is not a number at all gets the same text.
 */
std::string InvalidRangeText(std::string_view name, std::string_view given, std::string_view lo,
                             std::string_view hi = {});

}  // namespace nvecd::config
