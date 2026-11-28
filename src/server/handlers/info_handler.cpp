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
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "utils/memory_utils.h"
#include "vectors/vector_store.h"
#include "version.h"

namespace nvecd::server::handlers {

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
  return figures;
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
  oss << "END\r\n";

  return oss.str();
}

}  // namespace nvecd::server::handlers
