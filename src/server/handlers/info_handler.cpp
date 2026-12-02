/**
 * @file info_handler.cpp
 * @brief INFO command handler implementation
 */

#include "server/handlers/info_handler.h"

#include <chrono>
#include <iomanip>
#include <sstream>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/replication_handler.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_fork.h"
#include "storage/wal.h"
#include "utils/memory_utils.h"
#include "utils/number_format.h"
#include "vectors/vector_store.h"
#include "version.h"

namespace nvecd::server::handlers {

namespace {
constexpr uint64_t kBytesPerMegabyte = 1024ULL * 1024ULL;

/// memory.limit_mb as SET last left it, in bytes.
uint64_t MemoryLimitBytes(const HandlerContext& ctx) {
  if (ctx.variable_manager != nullptr) {
    if (auto value = ctx.variable_manager->GetVariable("memory.limit_mb")) {
      return std::stoull(*value) * kBytesPerMegabyte;
    }
  }
  return ctx.config != nullptr ? ctx.config->memory.limit_mb * kBytesPerMegabyte : 0;
}
}  // namespace

uint64_t VectorMatrixBytes(const HandlerContext& ctx) {
  if (ctx.vector_store == nullptr) {
    return 0;
  }
  return static_cast<uint64_t>(ctx.vector_store->GetVectorCount()) *
         static_cast<uint64_t>(ctx.vector_store->GetDimension()) * sizeof(float);
}

const cache::SimilarityCache* ReportedCache(const HandlerContext& ctx) {
  if (ctx.cache_controller != nullptr) {
    return &ctx.cache_controller->Cache();
  }
  return ctx.cache.load(std::memory_order_acquire);
}

MemoryFigures GatherMemoryFigures(const HandlerContext& ctx) {
  MemoryFigures figures;
  figures.vector_matrix_bytes = VectorMatrixBytes(ctx);
  if (ctx.vector_store != nullptr) {
    figures.vectors_bytes = ctx.vector_store->MemoryUsage();
  }
  if (ctx.event_store != nullptr) {
    figures.events_bytes = ctx.event_store->MemoryUsage();
  }
  if (ctx.co_index != nullptr) {
    figures.co_index_bytes = ctx.co_index->MemoryUsage();
  }
  if (ctx.similarity_engine != nullptr) {
    figures.ann_index_bytes = ctx.similarity_engine->AnnMemoryBytes();
    figures.ann_stash_bytes = ctx.similarity_engine->AnnStashBytes();
  }
  figures.memory_limit_bytes = MemoryLimitBytes(ctx);
  figures.memory_limited = ctx.memory_limited.load(std::memory_order_acquire);
  return figures;
}

MaintenanceFigures GatherMaintenanceFigures(const HandlerContext& ctx) {
  MaintenanceFigures figures;
  if (ctx.co_index != nullptr) {
    const auto stats = ctx.co_index->GetStatistics();
    figures.decay_runs = stats.decay_runs;
    figures.decay_last_duration_us = stats.last_decay_duration_us;
    figures.decay_last_time = ctx.co_index->GetLastDecayTime();
    figures.co_pairs = stats.directed_pairs;
    figures.sweep_passes = stats.sweep_passes;
    figures.sweep_removed = stats.sweep_removed;
  }
  if (ctx.event_store != nullptr) {
    const auto stats = ctx.event_store->GetStatistics();
    figures.contexts_evicted = stats.contexts_evicted;
    figures.context_states_evicted = stats.states_evicted;
  }
  // A completion nobody has published yet is picked up here, so the figures do not depend on
  // which path reaps the fork child.
  if (ctx.fork_snapshot_writer != nullptr) {
    RecordCompletedSnapshot(ctx, ctx.fork_snapshot_writer->GetStatus());
  }
  figures.snapshot_last_size_bytes = ctx.snapshot_last_size_bytes.load(std::memory_order_relaxed);
  figures.snapshot_last_duration_ms = ctx.snapshot_last_duration_ms.load(std::memory_order_relaxed);
  return figures;
}

replication::ReplicationStatus GatherReplicationStatus(const HandlerContext& ctx) {
  if (ctx.replication != nullptr) {
    return ctx.replication->GetStatus();
  }
  replication::ReplicationStatus status;
  status.role = "primary";
  if (ctx.wal != nullptr) {
    status.wal_sequence = ctx.wal->CurrentSequence();
    status.wal_durable_sequence = ctx.wal->DurableSequence();
  }
  status.replication_link_state = "none";
  status.replication_handover_state = "none";
  status.replication_records_skipped = ctx.stats.replication_records_skipped.load(std::memory_order_relaxed);
  return status;
}

void RecordCompletedSnapshot(const HandlerContext& ctx, const storage::SnapshotResult& result) {
  if (result.status != storage::SnapshotStatus::kCompleted) {
    return;
  }
  uint64_t seen = ctx.snapshot_last_end_time.load(std::memory_order_relaxed);
  do {
    if (result.end_time < seen) {
      return;
    }
  } while (!ctx.snapshot_last_end_time.compare_exchange_weak(seen, result.end_time, std::memory_order_relaxed));
  ctx.snapshot_last_size_bytes.store(result.file_size, std::memory_order_relaxed);
  ctx.snapshot_last_duration_ms.store(result.duration_ms, std::memory_order_relaxed);
}

utils::Expected<std::string, utils::Error> HandleInfo(const HandlerContext& ctx) {
  std::ostringstream oss;

  oss << "OK INFO\n\n";

  // Server section
  oss << "# Server\n";
  oss << "version: " << nvecd::Version::String() << "\n";
  oss << "uptime_seconds: " << ctx.stats.GetUptimeSeconds() << "\n";
  oss << "\n";

  // Stats section
  oss << "# Stats\n";
  oss << "total_commands_processed: " << ctx.stats.total_commands.load() << "\n";
  oss << "failed_commands: " << ctx.stats.failed_commands.load() << "\n";
  oss << "total_connections_received: " << ctx.stats.total_connections.load() << "\n";
  oss << "active_connections: " << ctx.stats.active_connections.load() << "\n";
  for (const auto group : {CommandGroup::kEvent, CommandGroup::kSim, CommandGroup::kVecset}) {
    oss << CommandGroupName(group)
        << "_commands: " << ctx.stats.calls_by_group[GroupIndex(group)].load(std::memory_order_relaxed) << "\n";
  }
  oss << "wal_replay_records_skipped: " << ctx.stats.wal_replay_records_skipped.load() << "\n";
  oss << "\n";

  // Commandstats section
  oss << "# Commandstats\n";
  for (const auto& stat : ctx.stats.CommandGroupStats()) {
    oss << "cmdstat_" << CommandGroupName(stat.group) << ": calls=" << stat.calls << ",failed=" << stat.failed << "\n";
  }
  oss << "\n";

  // Memory section
  const uint64_t used_memory_bytes = VectorMatrixBytes(ctx);
  double used_memory_mb = static_cast<double>(used_memory_bytes) / (1024.0 * 1024.0);
  oss << "# Memory\n";
  oss << "used_memory_bytes: " << used_memory_bytes << "\n";
  oss << "used_memory_human: " << std::fixed << std::setprecision(2) << used_memory_mb << " MB\n";
  oss << "memory_health: " << utils::MemoryHealthStatusToString(utils::GetMemoryHealthStatus()) << "\n";
  const auto memory = GatherMemoryFigures(ctx);
  oss << "ann_index_bytes: " << memory.ann_index_bytes << "\n";
  oss << "ann_stash_bytes: " << memory.ann_stash_bytes << "\n";
  oss << "memory_limit_bytes: " << memory.memory_limit_bytes << "\n";
  oss << "memory_limited: " << (memory.memory_limited ? 1 : 0) << "\n";

  // Cache section
  oss << "\n";
  oss << "# Cache\n";
  const auto* info_cache_ptr = ReportedCache(ctx);
  if (info_cache_ptr != nullptr) {
    auto cache_stats = info_cache_ptr->GetStatistics();
    oss << "cache_entries: " << cache_stats.current_entries << "\n";
    oss << "cache_hits: " << cache_stats.cache_hits << "\n";
    oss << "cache_misses: " << cache_stats.cache_misses << "\n";
    oss << "cache_hit_rate: " << std::fixed << std::setprecision(4) << cache_stats.HitRate() << "\n";
  } else {
    oss << "cache_entries: 0\n";
    oss << "cache_hits: 0\n";
    oss << "cache_misses: 0\n";
    oss << "cache_hit_rate: 0.0000\n";
  }
  oss << "\n";

  // Data section
  oss << "# Data\n";
  uint64_t id_count = ctx.co_index != nullptr ? ctx.co_index->GetItemCount() : 0;
  uint64_t ctx_count = ctx.event_store != nullptr ? ctx.event_store->GetContextCount() : 0;
  uint64_t vector_count = ctx.vector_store != nullptr ? ctx.vector_store->GetVectorCount() : 0;
  uint64_t event_count = ctx.event_store != nullptr ? ctx.event_store->GetTotalEventCount() : 0;
  oss << "id_count: " << id_count << "\n";
  oss << "ctx_count: " << ctx_count << "\n";
  oss << "vector_count: " << vector_count << "\n";
  oss << "event_count: " << event_count << "\n";
  const auto event_stats =
      ctx.event_store != nullptr ? ctx.event_store->GetStatistics() : events::EventStoreStatistics{};
  oss << "deleted_items: " << event_stats.deleted_items << "\n";
  oss << "deleted_item_events_dropped: " << event_stats.deleted_item_events_dropped << "\n";
  oss << "\n";

  // Maintenance section
  const auto maintenance = GatherMaintenanceFigures(ctx);
  oss << "# Maintenance\n";
  oss << "decay_runs: " << maintenance.decay_runs << "\n";
  oss << "decay_last_duration_ms: " << utils::FormatShortestDouble(DecayLastDurationMs(maintenance)) << "\n";
  oss << "decay_last_time: " << maintenance.decay_last_time << "\n";
  oss << "co_pairs: " << maintenance.co_pairs << "\n";
  oss << "sweep_passes: " << maintenance.sweep_passes << "\n";
  oss << "sweep_removed: " << maintenance.sweep_removed << "\n";
  oss << "contexts_evicted: " << maintenance.contexts_evicted << "\n";
  oss << "context_states_evicted: " << maintenance.context_states_evicted << "\n";
  oss << "snapshot_last_size_bytes: " << maintenance.snapshot_last_size_bytes << "\n";
  oss << "snapshot_last_duration_ms: " << maintenance.snapshot_last_duration_ms << "\n";
  oss << "\n";
  oss << FormatReplicationSection(GatherReplicationStatus(ctx));
  oss << "END\r\n";

  return oss.str();
}

}  // namespace nvecd::server::handlers
