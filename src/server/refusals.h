/**
 * @file refusals.h
 * @brief The refusal of each server state, one code and one text on every surface
 *
 * TCP, HTTP and the connection acceptor build a refusal only through these
 * functions, so a state cannot read differently by surface or path. The HTTP
 * status and Retry-After follow from the code's class (http_status.h).
 */

#pragma once

#include "utils/error.h"

namespace nvecd::server::refusal {

/// Text of every refusal while a FOLLOW, PROMOTE or HANDOVER is running, whatever its class.
inline constexpr const char* kRoleChangeText = "Role change in progress";

inline utils::Error RoleChange() {
  return utils::MakeError(utils::ErrorCode::kWriteRefusedReadOnly, kRoleChangeText);
}

inline utils::Error ReplicaWrite() {
  return utils::MakeError(utils::ErrorCode::kWriteRefusedReadOnly, "Replica; writes go to the primary");
}

inline utils::Error LockSnapshot() {
  return utils::MakeError(utils::ErrorCode::kWriteRefusedReadOnly, "Snapshot in progress");
}

inline utils::Error PersistenceFailed() {
  return utils::MakeError(utils::ErrorCode::kPersistenceFailed, "Writes are refused until restart");
}

inline utils::Error MemoryLimit() {
  return utils::MakeError(utils::ErrorCode::kMemoryLimitReached,
                          "Memory limit reached; delete data or raise memory.limit_mb");
}

inline utils::Error Loading() {
  return utils::MakeError(utils::ErrorCode::kServerLoading, "Snapshot load in progress");
}

inline utils::Error ShuttingDown() {
  return utils::MakeError(utils::ErrorCode::kServerShuttingDown, "Server is shutting down");
}

inline utils::Error DumpLoadOnReplica() {
  return utils::MakeError(utils::ErrorCode::kReplicationRoleConflict, "DUMP LOAD is not allowed on a replica");
}

inline utils::Error AuthRequired() {
  return utils::MakeError(utils::ErrorCode::kAuthRequired, "Authentication required");
}

inline utils::Error WrongPassword() {
  return utils::MakeError(utils::ErrorCode::kAuthWrongPassword, "Invalid password");
}

inline utils::Error AccessDenied() {
  return utils::MakeError(utils::ErrorCode::kNetworkIPNotAllowed, "Access denied by network.allow_cidrs");
}

inline utils::Error TooManyConnections() {
  return utils::MakeError(utils::ErrorCode::kServerBusy, "Too many connections (performance.max_connections)");
}

inline utils::Error TooManyConnectionsFromAddress() {
  return utils::MakeError(utils::ErrorCode::kServerBusy,
                          "Too many connections from this address (performance.max_connections_per_ip)");
}

inline utils::Error RequestTooLarge() {
  return utils::MakeError(utils::ErrorCode::kCommandTooLong, "Request too large");
}

/// A TCP or Unix-socket line that grew past the limit before its newline arrived.
inline utils::Error UnterminatedRequestTooLarge() {
  return utils::MakeError(utils::ErrorCode::kCommandTooLong, "Request too large (no newline detected)");
}

inline utils::Error WorkerPoolBusy() {
  return utils::MakeError(utils::ErrorCode::kServerBusy, "Worker pool is saturated");
}

inline utils::Error RateLimited() {
  return utils::MakeError(utils::ErrorCode::kNetworkRateLimited, "Rate limit exceeded");
}

inline utils::Error Internal() {
  return utils::MakeError(utils::ErrorCode::kInternalError, "Internal server error");
}

inline utils::Error ConfigUnavailable() {
  return utils::MakeError(utils::ErrorCode::kInternalError, "Server configuration is not available");
}

inline utils::Error CacheUnavailable() {
  return utils::MakeError(utils::ErrorCode::kInternalError, "Cache controller is not initialized");
}

/// The storage layer cannot include this header and sends the code's default text, which is this one.
inline utils::Error SnapshotBusy() {
  return utils::MakeError(utils::ErrorCode::kSnapshotAlreadyInProgress, "Another snapshot is already in progress");
}

}  // namespace nvecd::server::refusal
