/**
 * @file replication_handler.h
 * @brief REPLICATION STATUS|FOLLOW|PROMOTE|HANDOVER for the TCP and HTTP surfaces
 *
 * Both surfaces validate arguments, call replication::Control and turn its
 * result into a reply here, so the wording and the HTTP status of every
 * outcome cannot differ by surface. With a null HandlerContext::replication,
 * STATUS reports the node as a primary with no link, and FOLLOW, PROMOTE and
 * HANDOVER answer "replication is not enabled".
 */

#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#include "server/replication/control.h"
#include "server/server_types.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::handlers {

/// Largest REPLICATION HANDOVER timeout_ms.
inline constexpr uint64_t kMaxHandoverTimeoutMs = 600000;

/// Longest REPLICATION host, in bytes.
inline constexpr size_t kMaxReplicationHostBytes = replication::kMaxHostBytes;

/// Status and JSON body of an HTTP replication route.
struct ReplicationHttpReply {
  int status = 0;
  nlohmann::json body;
};

/// Accept a host of 1 to 255 printable ASCII bytes; otherwise `Invalid host: <host> (must be ...)`.
utils::Expected<void, utils::Error> ValidateReplicationHost(const std::string& host);

/// Parse a decimal port as 64 bits, then accept 1..65535; otherwise `Invalid port: <text> (must be 1 to 65535)`.
utils::Expected<uint16_t, utils::Error> ParseReplicationPort(const std::string& text);

/// Parse a decimal timeout as 64 bits, then accept 1..600000; otherwise `Invalid timeout_ms: <text> (must be 1 to
/// 600000)`.
utils::Expected<uint32_t, utils::Error> ParseReplicationTimeout(const std::string& text);

/// Name of each per-replica row of the `# Replication` section, followed by its index: `replica<N>: ...`.
inline constexpr std::string_view kReplicaRowPrefix = "replica";

/**
 * @brief The `# Replication` section as INFO and REPLICATION STATUS print it
 *
 * The header line, one `key: value` line per scalar field, then one
 * `replica<N>: addr=...,state=...,acked_sequence=...,lag_records=...,lag_ms=...`
 * line per replica, N from 0.
 */
std::string FormatReplicationSection(const replication::ReplicationStatus& status);

/// The `# Replication` keys as a JSON object; numbers stay numbers and `replicas` is always an array.
nlohmann::json ReplicationStatusJson(const replication::ReplicationStatus& status);

/// Text of a failed ControlResult, without the error-line prefix and class token.
std::string ControlErrorMessage(const replication::ControlResult& result);

/// HTTP status of a ControlError: 409, 502, 400 or 504.
int ControlErrorHttpStatus(replication::ControlError error);

/// REPLICATION STATUS over TCP: `OK REPLICATION_STATUS`, INFO's `# Replication` section, then END.
utils::Expected<std::string, utils::Error> HandleReplicationStatus(const HandlerContext& ctx);

/// REPLICATION FOLLOW <host> <port> [DISCARD] over TCP; `OK REPLICATION_FOLLOWING source=<host:port> sync=<kind>`.
utils::Expected<std::string, utils::Error> HandleReplicationFollow(HandlerContext& ctx, const std::string& host,
                                                                   const std::string& port, bool discard);

/// REPLICATION PROMOTE [FORCE] over TCP; `OK REPLICATION_PROMOTED replication_history_id=<hex> first_sequence=<n>`.
utils::Expected<std::string, utils::Error> HandleReplicationPromote(HandlerContext& ctx, bool force);

/// REPLICATION HANDOVER <host> <port> <timeout_ms> over TCP;
/// `OK REPLICATION_HANDED_OVER final_sequence=<n> primary=<host:port> follow_blocked=<true|false>`.
utils::Expected<std::string, utils::Error> HandleReplicationHandover(HandlerContext& ctx, const std::string& host,
                                                                     const std::string& port,
                                                                     const std::string& timeout_ms);

/// GET /replication/status; the same object as the `replication` member of GET /info.
ReplicationHttpReply HandleReplicationStatusHttp(const HandlerContext& ctx);

/// POST /replication/follow with body {"host", "port", "discard"?}; replies `source` as {"host", "port"} and `sync`.
ReplicationHttpReply HandleReplicationFollowHttp(HandlerContext& ctx, const std::string& body);

/// POST /replication/promote with an optional body {"force"?}; replies `replication_history_id`, `first_sequence`.
ReplicationHttpReply HandleReplicationPromoteHttp(HandlerContext& ctx, const std::string& body);

/// POST /replication/handover with body {"host", "port", "timeout_ms"}; replies `final_sequence`, `primary` as
/// {"host", "port"} and `follow_blocked`.
ReplicationHttpReply HandleReplicationHandoverHttp(HandlerContext& ctx, const std::string& body);

}  // namespace nvecd::server::handlers
