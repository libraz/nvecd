/**
 * @file write_execution.h
 * @brief Write execution entry points shared by every surface, WAL replay and replication
 */

#pragma once

#include "server/command_parser.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "server/write_admission.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

/**
 * @brief Result of a successfully applied write command
 */
struct WriteOutcome {
  CommandType type = CommandType::kUnknown;

  /// VECSET only: dimension of the stored vector.
  size_t dimension = 0;
};

/**
 * @brief Apply a write command to the live stores
 *
 * The single entry point for every mutation, whatever surface it arrived on.
 * Input validation, the WAL append, the store mutation, the ANN notification,
 * the cache-generation bump and cache invalidation happen here and nowhere
 * else, so the side-effect set of a write cannot depend on whether it came in
 * over TCP or HTTP. Callers do parsing and serialisation only.
 *
 * The command-type switch has no default label: adding a write command that is
 * not classified here is reported by the compiler instead of silently
 * returning "unknown command" at run time.
 *
 * WAL ordering: the mutation and its WAL append are serialised against other
 * writers through HandlerContext::write_serialization_gate, which is acquired
 * here before ApplyWriteLocked runs with WriteOrigin::kClient. Admission
 * (EvaluateWriteAdmission, the loading flag and store access through
 * HandlerContext::snapshot_coordinator) stays with the caller, because a
 * rejected write must be reported in that surface's own wire form.
 *
 * @param ctx Handler context owning the stores, WAL and cache
 * @param cmd Parsed command; must be a write command
 * @return Outcome of the write, or the error the client must be told about
 */
utils::Expected<WriteOutcome, utils::Error> ApplyWrite(HandlerContext& ctx, const Command& cmd);

/**
 * @brief Apply a write command with the write serialization gate already held
 *
 * Only WriteOrigin::kClient appends to the WAL. kReplicated and kStartupReplay
 * apply a record that is already in this node's WAL and behave identically; an
 * EVENT from either seeds its time window rather than judging it, because the
 * live run already made the dedup decision when it logged the record.
 *
 * @param ctx Handler context owning the stores, WAL and cache
 * @param cmd Parsed command; must be a write command
 * @param origin Where the write comes from
 * @return Outcome of the write, or the error the caller must be told about
 */
utils::Expected<WriteOutcome, utils::Error> ApplyWriteLocked(HandlerContext& ctx, const Command& cmd,
                                                             WriteOrigin origin);

/**
 * @brief Apply a co-occurrence maintenance record with the write serialization gate already held
 *
 * Applies the decay, then the prune the record asks for. Only
 * WriteOrigin::kClient appends the record to the WAL first; a client-origin
 * record never asks for a prune, which the live record format cannot carry.
 *
 * @param ctx Handler context owning the index and WAL
 * @param maintenance Decay and prune to apply
 * @param origin Where the maintenance comes from
 */
utils::Expected<void, utils::Error> ApplyMaintenanceLocked(HandlerContext& ctx, const MaintenanceRecord& maintenance,
                                                           WriteOrigin origin);

}  // namespace nvecd::server
