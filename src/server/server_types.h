/**
 * @file server_types.h
 * @brief Common server type definitions for nvecd
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/config.h"
#include "server/command_types.h"
#include "server/snapshot_coordinator.h"
#include "utils/network_utils.h"

// Forward declarations (must be outside nvecd::server namespace)
namespace nvecd {
namespace events {
class EventStore;
class CoOccurrenceIndex;
}  // namespace events

namespace vectors {
class VectorStore;
class MetadataStore;
}  // namespace vectors

namespace similarity {
class SimilarityEngine;
}  // namespace similarity

namespace cache {
class SimilarityCache;
class SimilarityCacheController;
}  // namespace cache

namespace config {
class RuntimeVariableManager;
}  // namespace config

namespace storage {
class ForkSnapshotWriter;
class WriteAheadLog;
}  // namespace storage

namespace server::replication {
class Control;
}  // namespace server::replication
}  // namespace nvecd

namespace nvecd::server {

class RefusalLog;

/// client_ip of a Unix-domain-socket peer, which has no IP address.
inline constexpr std::string_view kUnixPeer = "unix";

/// True when @p client_ip is an address rather than empty or the Unix-socket marker.
constexpr bool IsIpPeer(std::string_view client_ip) {
  return !client_ip.empty() && client_ip != kUnixPeer;
}

/**
 * The rate-limit bucket of a peer: its address, the one bucket shared by every peer whose address could not be read
 * (empty @p client_ip), or none for a Unix-socket peer, which is not rate-limited.
 */
constexpr std::optional<std::string_view> RateLimitKey(std::string_view client_ip) {
  if (client_ip == kUnixPeer) {
    return std::nullopt;
  }
  return client_ip.empty() ? utils::kUnknownPeer : client_ip;
}

// Default constants
constexpr uint16_t kDefaultPort = 11017;  // nvecd default port

/**
 * @brief TCP server configuration
 */
struct ServerConfig {
  std::string host = "127.0.0.1";
  uint16_t port = kDefaultPort;
  int max_connections = config::defaults::kMaxConnections;
  int max_connections_per_ip = config::defaults::kMaxConnectionsPerIp;  ///< Maximum connections per IP (0 = unlimited)
  int worker_threads = 0;                                               // Number of worker threads (0 = CPU count)
  int recv_buffer_bytes = config::defaults::kRecvBufferBytes;
  int send_buffer_bytes = config::defaults::kSendBufferBytes;
  std::vector<std::string> allow_cidrs;
  std::vector<utils::CIDR> parsed_allow_cidrs;
  std::string unix_socket_path;  ///< Unix socket path (empty = TCP mode)
};

/**
 * @brief Per-connection context
 */
struct ConnectionContext {
  int client_fd = -1;
  bool debug_mode = false;     ///< Debug mode flag
  bool authenticated = false;  ///< Whether client has authenticated
  std::string client_ip;       ///< Client IP address (for rate limiting and logging)
  /// Set by a handler whose reply must be the last one on this connection.
  bool close_after_reply = false;
};

/**
 * @brief Per-command accounting buckets reported by INFO, /info and /metrics
 *
 * Every command type belongs to exactly one group, so the group counters sum to
 * ServerStats::total_commands.
 */
enum class CommandGroup : uint8_t {
  kEvent,
  kSim,
  kVecset,
  kVecdel,
  kMetaset,
  kItemdel,
  kCtxdel,
  kCtxget,
  kRec,
  kTop,
  kInfo,
  kConfig,
  kDump,
  kCache,
  kReplication,
  kOther,  ///< DEBUG, AUTH and requests that did not parse
  kCount
};

inline constexpr size_t kCommandGroupCount = static_cast<size_t>(CommandGroup::kCount);

/// Index of @p group into the per-group arrays of ServerStats.
constexpr size_t GroupIndex(CommandGroup group) {
  return static_cast<size_t>(group);
}

/// Label used for a group on every surface (INFO cmdstat_<name>, metrics command="<name>").
constexpr std::string_view CommandGroupName(CommandGroup group) {
  switch (group) {
    case CommandGroup::kEvent:
      return "event";
    case CommandGroup::kSim:
      return "sim";
    case CommandGroup::kVecset:
      return "vecset";
    case CommandGroup::kVecdel:
      return "vecdel";
    case CommandGroup::kMetaset:
      return "metaset";
    case CommandGroup::kItemdel:
      return "itemdel";
    case CommandGroup::kCtxdel:
      return "ctxdel";
    case CommandGroup::kCtxget:
      return "ctxget";
    case CommandGroup::kRec:
      return "rec";
    case CommandGroup::kTop:
      return "top";
    case CommandGroup::kInfo:
      return "info";
    case CommandGroup::kConfig:
      return "config";
    case CommandGroup::kDump:
      return "dump";
    case CommandGroup::kCache:
      return "cache";
    case CommandGroup::kReplication:
      return "replication";
    case CommandGroup::kOther:
    case CommandGroup::kCount:
      return "other";
  }
  return "other";
}

/// Group a command is accounted under. Listed exhaustively so a new command type forces a decision here.
constexpr CommandGroup CommandGroupOf(CommandType type) {
  switch (type) {
    case CommandType::kEvent:
      return CommandGroup::kEvent;
    case CommandType::kVecset:
      return CommandGroup::kVecset;
    case CommandType::kVecdel:
      return CommandGroup::kVecdel;
    case CommandType::kMetaset:
      return CommandGroup::kMetaset;
    case CommandType::kItemdel:
      return CommandGroup::kItemdel;
    case CommandType::kCtxdel:
      return CommandGroup::kCtxdel;
    case CommandType::kCtxget:
      return CommandGroup::kCtxget;
    case CommandType::kSim:
    case CommandType::kSimv:
      return CommandGroup::kSim;
    case CommandType::kRec:
      return CommandGroup::kRec;
    case CommandType::kTop:
      return CommandGroup::kTop;
    case CommandType::kInfo:
      return CommandGroup::kInfo;
    case CommandType::kConfigHelp:
    case CommandType::kConfigShow:
    case CommandType::kConfigVerify:
    case CommandType::kSet:
    case CommandType::kGet:
    case CommandType::kShowVariables:
      return CommandGroup::kConfig;
    case CommandType::kDumpSave:
    case CommandType::kDumpLoad:
    case CommandType::kDumpVerify:
    case CommandType::kDumpInfo:
    case CommandType::kDumpStatus:
      return CommandGroup::kDump;
    case CommandType::kCacheStats:
    case CommandType::kCacheClear:
    case CommandType::kCacheEnable:
    case CommandType::kCacheDisable:
      return CommandGroup::kCache;
    case CommandType::kReplicationStatus:
    case CommandType::kReplicationFollow:
    case CommandType::kReplicationPromote:
    case CommandType::kReplicationHandover:
      return CommandGroup::kReplication;
    case CommandType::kDebugOn:
    case CommandType::kDebugOff:
    case CommandType::kAuth:
    case CommandType::kUnknown:
    case CommandType::kCount:
      return CommandGroup::kOther;
  }
  return CommandGroup::kOther;
}

/// Point-in-time calls and failures of one command group.
struct CommandGroupStat {
  CommandGroup group;
  uint64_t calls;
  uint64_t failed;
};

/**
 * @brief Thread-safe server statistics tracker
 *
 * Uses std::atomic for thread-safe counter updates without locks.
 */
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding) the padding keeps each hot counter on its own cache line
struct ServerStats {
  // Read-mostly (set once at startup). Monotonic, so a wall-clock step never moves uptime.
  std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();

  // Hot counters - separate cache lines for frequently updated counters
  alignas(64) std::atomic<uint64_t> total_connections{0};
  alignas(64) std::atomic<uint64_t> active_connections{0};
  /// HTTP connections, reported apart; they take slots from the same performance.max_connections budget.
  alignas(64) std::atomic<uint64_t> http_total_connections{0};
  alignas(64) std::atomic<uint64_t> http_active_connections{0};
  /// TCP, Unix-socket and HTTP connections refused at accept, by the first check that refused them.
  std::atomic<uint64_t> connections_refused_limit{0};
  std::atomic<uint64_t> connections_refused_acl{0};
  std::atomic<uint64_t> connections_refused_per_ip{0};
  /// TCP and Unix-socket connections closed because a reply did not fit the response buffer.
  std::atomic<uint64_t> connections_closed_response_buffer_limit{0};
  /// Requests refused by why, counted through CountRequestRefused; a refused command also counts in failed_commands.
  std::atomic<uint64_t> requests_refused_acl{0};
  std::atomic<uint64_t> requests_refused_rate_limit{0};
  std::atomic<uint64_t> requests_refused_buffer_limit{0};
  std::atomic<uint64_t> requests_refused_busy{0};
  std::atomic<uint64_t> requests_refused_auth{0};
  /// TCP and Unix-socket connections being served on, and with requests waiting for, a worker thread.
  alignas(64) std::atomic<uint64_t> busy_workers{0};
  std::atomic<uint64_t> queued_connections{0};
  /// HTTP worker threads serving a request.
  alignas(64) std::atomic<uint64_t> http_busy_workers{0};
  alignas(64) std::atomic<uint64_t> total_commands{0};
  std::atomic<uint64_t> failed_commands{0};

  /// Calls and failures per command group, indexed by GroupIndex() (less contended, grouped
  /// together). They sum to total_commands and failed_commands.
  alignas(64) std::array<std::atomic<uint64_t>, kCommandGroupCount> calls_by_group{};
  std::array<std::atomic<uint64_t>, kCommandGroupCount> failed_by_group{};

  /// WAL records that recovery classified as an intended gap and skipped.
  /// Reported by INFO so the size of a recovery gap is observable rather than
  /// only visible as individual log lines.
  std::atomic<uint64_t> wal_replay_records_skipped{0};

  /// Replicated records skipped because their apply failed as an intended replay gap.
  std::atomic<uint64_t> replication_records_skipped{0};

  /// Replication-listener connections refused at accept, by the check that refused them; that listener has no
  /// per-address limit.
  std::atomic<uint64_t> replication_connections_refused_limit{0};
  std::atomic<uint64_t> replication_connections_refused_acl{0};
  /// Replication handshakes answered with a refuse frame after the peer's hello was read.
  std::atomic<uint64_t> replication_handshakes_refused{0};

  /// Calls and failures of every group, in CommandGroup order.
  std::array<CommandGroupStat, kCommandGroupCount> CommandGroupStats() const {
    std::array<CommandGroupStat, kCommandGroupCount> stats{};
    for (size_t i = 0; i < kCommandGroupCount; ++i) {
      const auto group = static_cast<CommandGroup>(i);
      stats[i] = {group, calls_by_group[i].load(std::memory_order_relaxed),
                  failed_by_group[i].load(std::memory_order_relaxed)};
    }
    return stats;
  }

  /// Count one request refused for @p why; the caller's CommandStatsScope, if any, counts the command's failure.
  void CountRequestRefused(std::atomic<uint64_t> ServerStats::*why) {
    (this->*why).fetch_add(1, std::memory_order_relaxed);
  }

  /**
   * @brief Get uptime in seconds
   */
  uint64_t GetUptimeSeconds() const {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_at).count());
  }

  /**
   * @brief Get queries per second
   */
  double GetQueriesPerSecond() const {
    uint64_t uptime = GetUptimeSeconds();
    if (uptime == 0) {
      return 0.0;
    }
    return static_cast<double>(total_commands.load()) / static_cast<double>(uptime);
  }
};

/**
 * @brief RAII accounting for one dispatched command
 *
 * Construction counts the command in ServerStats::total_commands and in the
 * counter of its CommandGroup; destruction counts it in
 * ServerStats::failed_commands (and its group's failure counter) unless
 * MarkSucceeded() has been called. Handler bodies therefore never touch the counters, and adding an early return cannot
 * drop an increment or leave failed_commands above total_commands: every exit
 * path of a scope that owns a guard is accounted exactly once.
 *
 * The guard is created after a request has been recognised as a command, so
 * both surfaces count the same population: the TCP dispatcher creates one per
 * Dispatch() or RefuseRateLimited() call (a parse failure under the group its verb names),
 * the reactor counts a request it refuses for its size or a saturated pool the
 * same way, and the HTTP server creates one per request to a route that mirrors
 * a TCP command, including one refused by the ACL, rate limiter or body limit.
 */
class CommandStatsScope {
 public:
  CommandStatsScope(ServerStats& stats, CommandType type) : stats_(stats), group_(CommandGroupOf(type)) {
    stats_.total_commands.fetch_add(1, std::memory_order_relaxed);
    stats_.calls_by_group[GroupIndex(group_)].fetch_add(1, std::memory_order_relaxed);
  }

  CommandStatsScope(const CommandStatsScope&) = delete;
  CommandStatsScope& operator=(const CommandStatsScope&) = delete;
  CommandStatsScope(CommandStatsScope&&) = delete;
  CommandStatsScope& operator=(CommandStatsScope&&) = delete;

  ~CommandStatsScope() {
    if (!succeeded_) {
      stats_.failed_commands.fetch_add(1, std::memory_order_relaxed);
      stats_.failed_by_group[GroupIndex(group_)].fetch_add(1, std::memory_order_relaxed);
    }
  }

  /// Count one failed @p type that never reached a handler.
  static void CountFailure(ServerStats& stats, CommandType type) { CommandStatsScope counted(stats, type); }

  /// Count one @p type refused for @p why before a handler ran: its refusal row and its failure.
  static void CountRefusal(ServerStats& stats, std::atomic<uint64_t> ServerStats::*why, CommandType type) {
    stats.CountRequestRefused(why);
    CountFailure(stats, type);
  }

  /// Record that the client receives a success response for this command.
  void MarkSucceeded() { succeeded_ = true; }

 private:
  ServerStats& stats_;
  CommandGroup group_;
  bool succeeded_ = false;
};

/**
 * @brief Context passed to command handlers
 *
 * Contains all necessary dependencies and state for command execution.
 * Reference members are intentional: this struct does not own the data,
 * it provides access to objects managed by TCPServer.
 */
struct HandlerContext {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) - Intentional design: context references external
  // state

  // Core data stores
  events::EventStore* event_store = nullptr;
  events::CoOccurrenceIndex* co_index = nullptr;
  vectors::VectorStore* vector_store = nullptr;
  vectors::MetadataStore* metadata_store = nullptr;
  similarity::SimilarityEngine* similarity_engine = nullptr;
  std::atomic<cache::SimilarityCache*> cache{nullptr};

  // Runtime configuration
  config::RuntimeVariableManager* variable_manager = nullptr;

  ServerStats& stats;
  const config::Config* config = nullptr;
  std::atomic<bool>& loading;
  /// Set only while a lock-mode snapshot holds the write barrier.
  std::atomic<bool>& read_only;

  // Snapshot directory
  std::string dump_dir;

  // Security
  std::string requirepass;  ///< Required password (empty = no auth)

  /// Directory a client-supplied CONFIG VERIFY path must resolve inside.
  ///
  /// Holds the directory of the configuration file the server was started
  /// with. CONFIG VERIFY opens files on behalf of a network client, so the
  /// path is canonicalised and confined to this root exactly as the sibling
  /// DUMP commands are confined to dump_dir. When the server was started
  /// without a configuration file this is empty and dump_dir is used as the
  /// root, so the command is never unrooted.
  std::string config_dir;

  // Snapshot fork writer (non-owning, owned by NvecdServer)
  storage::ForkSnapshotWriter* fork_snapshot_writer = nullptr;

  /// Write-Ahead Log for durability (non-owning, owned by NvecdServer).
  ///
  /// When non-null, write handlers append a record to the WAL before applying
  /// the in-memory mutation, so a record can never be missing for a change that
  /// is already visible. The pointer stays null during startup WAL replay so
  /// re-applied records are not logged a second time; the server only publishes
  /// it once replay completes.
  storage::WriteAheadLog* wal = nullptr;

  /// Vector-store generation counter.
  ///
  /// Bumped on every VECSET so that SIM/SIMV cache keys derived from the vector
  /// store change whenever a vector is added or updated. This invalidates
  /// vector-derived cached results even for brand-new item IDs, which the
  /// per-item reverse index cannot catch (a new ID is referenced by no existing
  /// cache entry). Shared by the TCP dispatcher and the HTTP server so both
  /// surfaces observe the same key space.
  std::atomic<uint64_t> vector_generation{0};

  /// Metadata generation used by filtered SIM/SIMV cache identities.
  std::atomic<uint64_t> metadata_generation{0};

  /// Whole-dataset publication generation, advanced by transactional LOAD.
  std::atomic<uint64_t> dataset_generation{0};

  /// Serializes a core mutation with its WAL append. This preserves WAL order
  /// across VECSET/METASET from concurrent TCP and HTTP clients: a METASET
  /// that observed a vector cannot be replayed before that vector's record.
  std::mutex* write_serialization_gate = nullptr;

  /// Single source of truth for cache ownership, publication, and tuning.
  cache::SimilarityCacheController* cache_controller = nullptr;

  /// Fail-stop latch: set when a durability step fails after a write was
  /// admitted, and never cleared until restart. Kept apart from read_only so a
  /// snapshot releasing its own flag cannot reopen writes.
  std::atomic<bool> durability_failed{false};

  /// Latch the fail-stop state; writes stay refused until restart.
  void LatchDurabilityFailure() { durability_failed.store(true, std::memory_order_release); }

  /// Hold the write serialization gate, when one is wired.
  std::unique_lock<std::mutex> LockWriteGate() {
    return write_serialization_gate != nullptr ? std::unique_lock(*write_serialization_gate)
                                               : std::unique_lock<std::mutex>();
  }

  /// Admission and exclusion for every snapshot session; the only writer of
  /// loading and read_only.
  SnapshotCoordinator snapshot_coordinator{loading, read_only};

  /// Newest successful snapshot, as reported by INFO, /info and /metrics. Written by whichever
  /// path observes a completion (see handlers::RecordCompletedSnapshot), hence mutable.
  mutable std::atomic<uint64_t> snapshot_last_size_bytes{0};
  mutable std::atomic<uint64_t> snapshot_last_duration_ms{0};
  mutable std::atomic<uint64_t> snapshot_last_end_time{0};  ///< Unix seconds; orders concurrent observers

  /// This node follows a primary; client writes are refused. Written by the replication manager.
  std::atomic<bool> replica_role{false};
  /// A role change is running; client writes and dumps are refused. Written by the replication manager.
  std::atomic<bool> role_change{false};
  /// Resident memory is at the configured limit; growing writes are refused. Written by the memory guard.
  std::atomic<bool> memory_limited{false};
  /// Replication control (non-owning); null when no replication manager is wired.
  replication::Control* replication = nullptr;
  /// Logs authentication refusals (non-owning); null logs nothing.
  RefusalLog* refusal_log = nullptr;

  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

}  // namespace nvecd::server
