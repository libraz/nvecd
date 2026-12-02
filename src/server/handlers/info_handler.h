/**
 * @file info_handler.h
 * @brief INFO command handler
 *
 * Reference: ../mygram-db/src/server/handlers/info_handler.h
 * Reusability: 90% (same INFO format, different stats)
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "server/replication/control.h"
#include "server/server_types.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::storage {
struct SnapshotResult;
}  // namespace nvecd::storage

namespace nvecd::server::handlers {

/**
 * @brief Memory figures reported by INFO, HTTP /info and /metrics
 *
 * Computed in one place so the surfaces cannot disagree on what a name means.
 */
struct MemoryFigures {
  /// Vector matrix only: vector_count x dimension x sizeof(float). Reported as used_memory_bytes.
  uint64_t vector_matrix_bytes = 0;
  /// Allocated bytes of each store, including indexes and bookkeeping.
  size_t events_bytes = 0;
  size_t vectors_bytes = 0;
  size_t co_index_bytes = 0;
  size_t ann_index_bytes = 0;       ///< ANN index structure
  size_t ann_stash_bytes = 0;       ///< ANN rows kept for replaced vectors
  uint64_t memory_limit_bytes = 0;  ///< Runtime memory.limit_mb in bytes; 0 = no limit
  bool memory_limited = false;      ///< Growing writes are refused

  size_t StoresTotal() const { return events_bytes + vectors_bytes + co_index_bytes; }
};

/// Read the memory figures from the stores in @p ctx; absent stores count as zero.
MemoryFigures GatherMemoryFigures(const HandlerContext& ctx);

/**
 * @brief Background-maintenance figures reported by INFO, HTTP /info and /metrics
 *
 * Computed in one place so the surfaces cannot disagree on what a name means.
 */
struct MaintenanceFigures {
  uint64_t decay_runs = 0;                 ///< Decays applied with alpha < 1
  uint64_t decay_last_duration_us = 0;     ///< Time the newest such decay held the index's exclusive lock
  uint64_t decay_last_time = 0;            ///< Unix seconds of the newest decay; 0 when none
  uint64_t co_pairs = 0;                   ///< Stored directed edges, sub-threshold ones included
  uint64_t sweep_passes = 0;               ///< Full sweeper passes over the index
  uint64_t sweep_removed = 0;              ///< Directed edges the sweeper removed
  uint64_t contexts_evicted = 0;           ///< Contexts dropped by events.max_contexts
  uint64_t context_states_evicted = 0;     ///< States dropped by events.ctx_buffer_size
  uint64_t snapshot_last_size_bytes = 0;   ///< Size of the newest successful snapshot
  uint64_t snapshot_last_duration_ms = 0;  ///< Time that snapshot took
};

/// Read the maintenance figures from @p ctx; absent stores count as zero.
MaintenanceFigures GatherMaintenanceFigures(const HandlerContext& ctx);

/// decay_last_duration_us in milliseconds, as INFO and /info report it.
inline double DecayLastDurationMs(const MaintenanceFigures& figures) {
  return static_cast<double>(figures.decay_last_duration_us) / 1000.0;
}

/// decay_last_duration_us in seconds, as /metrics reports it.
inline double DecayLastDurationSeconds(const MaintenanceFigures& figures) {
  return static_cast<double>(figures.decay_last_duration_us) / 1e6;
}

/**
 * @brief Remember @p result as the newest successful snapshot
 *
 * Ignores results that are not completed, and results older than the one already
 * remembered, so every path that observes a completion may call it.
 */
void RecordCompletedSnapshot(const HandlerContext& ctx, const storage::SnapshotResult& result);

/// MemoryFigures::vector_matrix_bytes alone, without walking any store.
uint64_t VectorMatrixBytes(const HandlerContext& ctx);

/**
 * @brief Cache whose figures INFO, /info and /metrics report
 *
 * The controller's cache whether or not it is enabled, since disabling keeps
 * its entries; otherwise the published cache. Null when there is neither.
 */
const cache::SimilarityCache* ReportedCache(const HandlerContext& ctx);

/// The replication manager's status, or that of a node without replication (role primary).
replication::ReplicationStatus GatherReplicationStatus(const HandlerContext& ctx);

/**
 * @brief Handle INFO command
 *
 * Returns Redis-style server statistics:
 * - Server info (version, uptime)
 * - Stats (commands processed, connections) and per-group command stats
 * - Memory usage
 * - Data counts (events, vectors, contexts)
 *
 * @param ctx Handler context
 * @return INFO response string or error
 */
utils::Expected<std::string, utils::Error> HandleInfo(const HandlerContext& ctx);

}  // namespace nvecd::server::handlers
