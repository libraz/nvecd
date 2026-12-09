/**
 * @file control.h
 * @brief Operator-facing control surface of replication
 *
 * The REPLICATION commands on TCP and HTTP reach the replication manager only
 * through this interface, so the command handlers can be tested against a fake
 * and do not depend on the manager's threads or sockets.
 */

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "config/config.h"
#include "server/replication/state_file.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::replication {

/// Role names as INFO, REPLICATION STATUS and /health report them.
constexpr const char* kRolePrimary = "primary";
constexpr const char* kRoleReplica = "replica";
/// The word of each Role, indexed by the enumerator: the closed set a client reads.
inline constexpr std::array<std::string_view, 2> kRoleWords = {kRolePrimary, kRoleReplica};
static_assert(kRoleWords.size() == static_cast<size_t>(Role::kReplica) + 1, "one role word per Role");
static_assert(std::string_view(kRolePrimary) == config::defaults::kReplicationRolePrimary &&
                  std::string_view(kRoleReplica) == config::defaults::kReplicationRoleReplica,
              "replication.initial_role takes the role words");

/// The INFO word of @p role.
inline std::string_view RoleWord(Role role) {
  return kRoleWords.at(static_cast<size_t>(role));
}

/// Handover states as the status surfaces report them.
constexpr const char* kHandoverNone = "none";
constexpr const char* kHandoverInProgress = "in_progress";
constexpr const char* kHandoverUnresolved = "unresolved";
/// Every kHandover... constant above, the closed set a client reads; a new state is added here too.
inline constexpr std::array<std::string_view, 3> kHandoverWords = {kHandoverNone, kHandoverInProgress,
                                                                   kHandoverUnresolved};
/// Keys of the HANDOVER reply and of an `ok` handover result: TCP `<key>=<value>`, HTTP `"<key>"`.
inline constexpr std::string_view kHandoverFinalSequenceKey = "final_sequence";
inline constexpr std::string_view kHandoverPrimaryKey = "primary";
inline constexpr std::string_view kHandoverFollowBlockedKey = "follow_blocked";
/// replication_last_handover_result words, with kHandoverUnresolved; `failed` and `rejected` are followed by
/// `: <message>` / `: <code>`.
inline constexpr std::string_view kHandoverResultOk = "ok";
inline constexpr std::string_view kHandoverResultRejected = "rejected";
inline constexpr std::string_view kHandoverResultFailed = "failed";
inline constexpr std::string_view kHandoverResultNotStreamingReplica = "not_streaming_replica";
/// The target did not reach the final sequence in time.
inline constexpr std::string_view kHandoverResultTimedOut = "timed_out";

/// A boolean as the HANDOVER reply and an `ok` handover result spell it.
constexpr const char* BoolWord(bool value) {
  return value ? "true" : "false";
}

/// "host:port" as status and log lines spell a peer.
inline std::string Endpoint(const std::string& host, uint16_t port) {
  return host + ":" + std::to_string(port);
}

/// Why a role-changing operation failed.
enum class ControlError : uint8_t {
  kNone,
  kNotEnabled,     ///< Replication is not configured on this node
  kBusy,           ///< Another role change is running
  kInvalidState,   ///< The node's state forbids the operation; detail is the whole message
  kCannotConnect,  ///< The peer did not answer within the replication timeout
  kRefused,        ///< The peer refused the handshake; detail is the refusal code
  kSelf,           ///< The peer is this node
  kTimeout,        ///< The handover position wait expired
  kRejected,       ///< The handover target rejected the promotion; detail is the reject code
  kUnresolved,     ///< The handover target never answered the promotion
  kShuttingDown,   ///< The server is shutting down
};

/// Outcome of a role-changing operation.
struct ControlResult {
  ControlError error = ControlError::kNone;
  std::string detail;     ///< Variable part of the error text; on success the sync kind or the history id in hex
  uint64_t sequence = 0;  ///< HANDOVER final_sequence, PROMOTE first_sequence
  bool follow_version_blocked = false;
};

/// One replica connected to a primary, as its ACKs report it.
struct ReplicaStatus {
  std::string addr;   ///< `<peer_ip>:<listen_port>`
  std::string state;  ///< `syncing` or `streaming`
  uint64_t acked_sequence = 0;
  uint64_t lag_records = 0;
  uint64_t lag_ms = 0;
};

/// The `# Replication` INFO section, one field per key.
struct ReplicationStatus {
  std::string role;
  std::string replication_history_id;  ///< Empty when replication is not configured
  uint64_t wal_sequence = 0;
  uint64_t wal_durable_sequence = 0;
  std::string replication_source;
  std::string replication_link_state;
  uint64_t replication_applied_sequence = 0;
  uint64_t replication_lag_records = 0;
  uint64_t replication_lag_ms = 0;
  uint64_t replication_replicas = 0;
  uint64_t replication_config_mismatch = 0;
  uint64_t replication_records_skipped = 0;
  uint64_t replication_full_syncs = 0;                 ///< Full syncs loaded (replica) and served (primary) since start
  uint64_t replication_connections_refused_limit = 0;  ///< Replication-listener refusals: all slots taken
  uint64_t replication_connections_refused_acl = 0;    ///< Replication-listener refusals: address not allowed
  uint64_t replication_handshakes_refused = 0;         ///< Handshakes answered with a refuse frame
  std::string replication_handover_state;
  std::string replication_last_handover_result;
  std::vector<ReplicaStatus> replicas;  ///< Primary side, in session order; empty on a replica
};

/**
 * @brief Role changes and status, implemented by the replication manager
 */
class Control {
 public:
  virtual ~Control() = default;
  virtual ReplicationStatus GetStatus() const = 0;
  virtual ControlResult Follow(const std::string& host, uint16_t port, bool discard) = 0;
  virtual ControlResult Promote(bool force) = 0;
  virtual ControlResult Handover(const std::string& host, uint16_t port, uint32_t timeout_ms) = 0;
  /// Called by DUMP LOAD before it publishes the loaded dataset.
  virtual utils::Expected<void, utils::Error> OnDatasetReplaced() = 0;
};

}  // namespace nvecd::server::replication
