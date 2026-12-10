/**
 * @file info_handler.cpp
 * @brief INFO command handler implementation
 */

#include "server/handlers/info_handler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <optional>
#include <variant>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/info_fields.h"
#include "server/handlers/replication_handler.h"
#include "server/replication/replica_link.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_fork.h"
#include "storage/wal.h"
#include "utils/memory_utils.h"
#include "utils/number_format.h"
#include "utils/response_words.h"
#include "utils/string_utils.h"
#include "vectors/vector_store.h"
#include "version.h"

namespace nvecd::server::handlers {

namespace {
/// memory.limit_mb as SET last left it, in bytes.
uint64_t MemoryLimitBytes(const HandlerContext& ctx) {
  if (ctx.variable_manager != nullptr) {
    if (auto value = ctx.variable_manager->GetVariable("memory.limit_mb")) {
      return std::stoull(*value) * config::defaults::kBytesPerMB;
    }
  }
  return ctx.config != nullptr ? ctx.config->memory.limit_mb * config::defaults::kBytesPerMB : 0;
}

/// Maintenance figures given the event store's statistics, already read by the caller.
MaintenanceFigures GatherMaintenanceFigures(const HandlerContext& ctx,
                                            const events::EventStoreStatistics* event_stats) {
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
  if (event_stats != nullptr) {
    figures.contexts_evicted = event_stats->contexts_evicted;
    figures.context_states_evicted = event_stats->states_evicted;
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
  if (ctx.metadata_store != nullptr) {
    figures.metadata_bytes = ctx.metadata_store->MemoryUsage();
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
  if (ctx.event_store == nullptr) {
    return GatherMaintenanceFigures(ctx, nullptr);
  }
  const auto event_stats = ctx.event_store->GetStatistics();
  return GatherMaintenanceFigures(ctx, &event_stats);
}

replication::ReplicationStatus GatherReplicationStatus(const HandlerContext& ctx) {
  if (ctx.replication != nullptr) {
    return ctx.replication->GetStatus();
  }
  replication::ReplicationStatus status;
  status.role = std::string(replication::RoleWord(replication::Role::kPrimary));
  if (ctx.wal != nullptr) {
    status.wal_sequence = ctx.wal->CurrentSequence();
    status.wal_durable_sequence = ctx.wal->DurableSequence();
  }
  status.replication_link_state = replication::kLinkStateNone;
  status.replication_handover_state = replication::kHandoverNone;
  status.replication_records_skipped = ctx.stats.replication_records_skipped.load(std::memory_order_relaxed);
  status.replication_connections_refused_limit =
      ctx.stats.replication_connections_refused_limit.load(std::memory_order_relaxed);
  status.replication_connections_refused_acl =
      ctx.stats.replication_connections_refused_acl.load(std::memory_order_relaxed);
  status.replication_handshakes_refused = ctx.stats.replication_handshakes_refused.load(std::memory_order_relaxed);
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

IntrospectionInputs GatherIntrospectionInputs(const HandlerContext* ctx, const ServerStats& stats) {
  IntrospectionInputs inputs;
  inputs.version = nvecd::Version::String();
  inputs.uptime_seconds = stats.GetUptimeSeconds();
  inputs.total_commands = stats.total_commands.load(std::memory_order_relaxed);
  inputs.failed_commands = stats.failed_commands.load(std::memory_order_relaxed);
  inputs.total_connections = stats.total_connections.load(std::memory_order_relaxed);
  inputs.active_connections = stats.active_connections.load(std::memory_order_relaxed);
  inputs.http_total_connections = stats.http_total_connections.load(std::memory_order_relaxed);
  inputs.http_active_connections = stats.http_active_connections.load(std::memory_order_relaxed);
  inputs.connections_refused_limit = stats.connections_refused_limit.load(std::memory_order_relaxed);
  inputs.connections_refused_acl = stats.connections_refused_acl.load(std::memory_order_relaxed);
  inputs.connections_refused_per_ip = stats.connections_refused_per_ip.load(std::memory_order_relaxed);
  inputs.connections_closed_response_buffer_limit =
      stats.connections_closed_response_buffer_limit.load(std::memory_order_relaxed);
  inputs.requests_refused_acl = stats.requests_refused_acl.load(std::memory_order_relaxed);
  inputs.requests_refused_rate_limit = stats.requests_refused_rate_limit.load(std::memory_order_relaxed);
  inputs.requests_refused_buffer_limit = stats.requests_refused_buffer_limit.load(std::memory_order_relaxed);
  inputs.requests_refused_busy = stats.requests_refused_busy.load(std::memory_order_relaxed);
  inputs.requests_refused_auth = stats.requests_refused_auth.load(std::memory_order_relaxed);
  inputs.busy_workers = stats.busy_workers.load(std::memory_order_relaxed);
  inputs.queued_connections = stats.queued_connections.load(std::memory_order_relaxed);
  inputs.http_busy_workers = stats.http_busy_workers.load(std::memory_order_relaxed);
  inputs.event_calls = stats.calls_by_group[GroupIndex(CommandGroup::kEvent)].load(std::memory_order_relaxed);
  inputs.sim_calls = stats.calls_by_group[GroupIndex(CommandGroup::kSim)].load(std::memory_order_relaxed);
  inputs.vecset_calls = stats.calls_by_group[GroupIndex(CommandGroup::kVecset)].load(std::memory_order_relaxed);
  inputs.wal_replay_records_skipped = stats.wal_replay_records_skipped.load(std::memory_order_relaxed);

  inputs.process = utils::GetProcessMemoryInfo();
  inputs.system = utils::GetSystemMemoryInfo();
  inputs.memory_health = utils::MemoryHealthStatusToString(inputs.system ? utils::GetMemoryHealthStatus(*inputs.system)
                                                                         : utils::MemoryHealthStatus::UNKNOWN);
  if (ctx == nullptr) {
    return inputs;
  }

  std::optional<events::EventStoreStatistics> event_stats;
  if (ctx->event_store != nullptr) {
    event_stats = ctx->event_store->GetStatistics();
  }
  inputs.memory = GatherMemoryFigures(*ctx);
  inputs.maintenance = GatherMaintenanceFigures(*ctx, event_stats ? &*event_stats : nullptr);
  inputs.replication = GatherReplicationStatus(*ctx);
  GatherCacheInputs(*ctx, &inputs);

  if (ctx->co_index != nullptr) {
    inputs.tracked_ids = ctx->co_index->GetItemCount();
  }
  if (event_stats) {
    inputs.contexts = event_stats->active_contexts;
    inputs.total_events = event_stats->total_events;
    inputs.deleted_items = event_stats->deleted_items;
    inputs.deleted_item_events_dropped = event_stats->deleted_item_events_dropped;
  }
  if (ctx->vector_store != nullptr) {
    const auto vector_stats = ctx->vector_store->GetStatistics();
    inputs.vectors = vector_stats.vector_count;
    inputs.dimension = vector_stats.dimension;
  }
  if (ctx->metadata_store != nullptr) {
    inputs.metadata_items = ctx->metadata_store->Size();
  }
  return inputs;
}

void GatherCacheInputs(const HandlerContext& ctx, IntrospectionInputs* inputs) {
  if (const auto* cache = ReportedCache(ctx); cache != nullptr) {
    const auto cache_stats = cache->GetStatistics();
    inputs->cache_enabled = ctx.cache_controller != nullptr ? ctx.cache_controller->IsEnabled() : cache->IsEnabled();
    inputs->cache_total_queries = cache_stats.total_queries;
    inputs->cache_hits = cache_stats.cache_hits;
    inputs->cache_misses = cache_stats.cache_misses;
    inputs->cache_misses_invalidated = cache_stats.cache_misses_invalidated;
    inputs->cache_misses_not_found = cache_stats.cache_misses_not_found;
    inputs->cache_hit_rate = cache_stats.HitRate();
    inputs->cache_entries = cache_stats.current_entries;
    inputs->cache_memory_bytes = cache_stats.current_memory_bytes;
    inputs->cache_evictions = cache_stats.evictions;
    inputs->cache_ttl_expirations = cache_stats.ttl_expirations;
    inputs->cache_avg_hit_latency_ms = cache_stats.AverageCacheHitLatency();
    inputs->cache_avg_miss_latency_ms = cache_stats.AverageCacheMissLatency();
    inputs->cache_total_time_saved_ms = cache_stats.TotalTimeSaved();
    inputs->cache_min_query_cost_ms = cache->GetMinQueryCost();
    inputs->cache_ttl_sec = static_cast<uint64_t>(cache->GetTtl());
    inputs->cache_compression_enabled = cache->CompressionEnabled();
    inputs->cache_eviction_batch_size = cache->EvictionBatchSize();
    inputs->cache_max_memory_bytes = cache->MaxMemoryBytes();
  }
}

namespace info_value {
InfoReading HumanBytes(uint64_t bytes) {
  return AsText(utils::FormatBytes(static_cast<size_t>(bytes)));
}
}  // namespace info_value

namespace {

constexpr double kMillisPerSecond = 1000.0;
constexpr double kMicrosPerSecond = 1e6;
constexpr size_t kFixedBufferSize = 64;

std::string FormatFixed(double value, int digits) {
  std::array<char, kFixedBufferSize> buffer{};
  const int written =
      std::snprintf(buffer.data(), buffer.size(), "%.*f", digits, value);  // NOLINT(cppcoreguidelines-pro-type-vararg)
  return std::string(buffer.data(), written > 0 ? std::min(static_cast<size_t>(written), buffer.size() - 1) : 0);
}

/// A row's value as a TCP INFO-family block prints it; booleans are 0/1.
std::string FormatInfoValue(const InfoValue& value, TextFormat format) {
  if (const auto* number = std::get_if<uint64_t>(&value)) {
    return std::to_string(*number);
  }
  if (const auto* flag = std::get_if<bool>(&value)) {
    return *flag ? "1" : "0";
  }
  if (const auto* text = std::get_if<std::string>(&value)) {
    return *text;
  }
  const double real = std::get<double>(value);
  switch (format) {
    case TextFormat::kFixed2:
      return FormatFixed(real, 2);
    case TextFormat::kFixed3:
      return FormatFixed(real, 3);
    case TextFormat::kFixed4:
      return FormatFixed(real, 4);
    case TextFormat::kPlain:
    case TextFormat::kShortest:
      break;
  }
  return utils::FormatShortestDouble(real);
}

nlohmann::json InfoValueJson(const InfoValue& value) {
  return std::visit([](const auto& held) { return nlohmann::json(held); }, value);
}

double AsDouble(const InfoValue& value) {
  if (const auto* number = std::get_if<uint64_t>(&value)) {
    return static_cast<double>(*number);
  }
  if (const auto* flag = std::get_if<bool>(&value)) {
    return *flag ? 1.0 : 0.0;
  }
  return std::get<double>(value);
}

/// A row's metric sample text.
std::string MetricSample(const InfoField& field, const InfoValue& value) {
  const auto* text = std::get_if<std::string>(&value);
  switch (field.metric_value) {
    case MetricValue::kSame:
      if (const auto* number = std::get_if<uint64_t>(&value)) {
        return std::to_string(*number);
      }
      return utils::FormatShortestDouble(AsDouble(value));
    case MetricValue::kMsToSeconds:
      if (const auto* number = std::get_if<uint64_t>(&value)) {
        return utils::FormatShortestDouble(static_cast<double>(*number) / kMillisPerSecond);
      }
      // Whole microseconds first, so one division gives the nearest double to the decimal.
      return utils::FormatShortestDouble(std::round(AsDouble(value) * kMicrosPerMilli) / kMicrosPerSecond);
    case MetricValue::kStartTime: {
      const auto now = static_cast<uint64_t>(std::time(nullptr));
      const uint64_t uptime = std::get<uint64_t>(value);
      return std::to_string(now >= uptime ? now - uptime : 0);
    }
    case MetricValue::kIsPrimary:
      return *text == replication::kRoleReplica ? "0" : "1";
    case MetricValue::kIsStreaming:
      return *text == replication::kLinkStateStreaming ? "1" : "0";
    case MetricValue::kIsHandoverUnresolved:
      return *text == replication::kHandoverUnresolved ? "1" : "0";
  }
  return {};
}

/// Call @p visit(field, value) for each row of @p section on @p surface that has a value.
template <typename Visit>
void ForEachRow(InfoSection section, uint8_t surface, const IntrospectionInputs& inputs, Visit&& visit) {
  for (const auto& field : kInfoFields) {
    if (field.section != section || (field.surfaces & surface) == 0) {
      continue;
    }
    if (auto value = field.get(inputs)) {
      visit(field, *value);
    }
  }
}

}  // namespace

std::string_view InfoSectionName(InfoSection section) {
  switch (section) {
    case InfoSection::kServer:
      return "Server";
    case InfoSection::kStats:
      return "Stats";
    case InfoSection::kMemory:
      return "Memory";
    case InfoSection::kCache:
      return "Cache";
    case InfoSection::kData:
      return "Data";
    case InfoSection::kMaintenance:
      return "Maintenance";
    case InfoSection::kReplication:
      return "Replication";
  }
  return {};
}

const InfoField* FindInfoField(std::string_view key) {
  for (const auto& field : kInfoFields) {
    if (field.key == key) {
      return &field;
    }
  }
  return nullptr;
}

std::string FormatInfoRows(InfoSection section, uint8_t surface, const IntrospectionInputs& inputs) {
  std::string out;
  ForEachRow(section, surface, inputs, [&](const InfoField& field, const InfoValue& value) {
    out.append(field.key).append(": ").append(FormatInfoValue(value, field.text)).append("\n");
  });
  return out;
}

nlohmann::json InfoRowsJson(InfoSection section, uint8_t surface, const IntrospectionInputs& inputs) {
  nlohmann::json out = nlohmann::json::object();
  ForEachRow(section, surface, inputs, [&](const InfoField& field, const InfoValue& value) {
    out[std::string(field.key)] = InfoValueJson(value);
  });
  return out;
}

nlohmann::json InfoFieldJson(std::string_view key, const IntrospectionInputs& inputs) {
  const InfoField* field = FindInfoField(key);
  if (field == nullptr) {
    return nullptr;
  }
  auto value = field->get(inputs);
  return value ? InfoValueJson(*value) : nlohmann::json(nullptr);
}

std::string FormatInfoMetrics(const IntrospectionInputs& inputs) {
  std::string out;
  for (const auto& field : kInfoFields) {
    if (field.metric.empty()) {
      continue;
    }
    auto value = field.get(inputs);
    if (!value) {
      continue;
    }
    const std::string_view type = field.kind == InfoKind::kCounter ? "counter" : "gauge";
    out.append("# HELP ").append(field.metric).append(" ").append(field.help).append("\n");
    out.append("# TYPE ").append(field.metric).append(" ").append(type).append("\n");
    out.append(field.metric).append(" ").append(MetricSample(field, *value)).append("\n\n");
  }
  return out;
}

utils::Expected<std::string, utils::Error> HandleInfo(const HandlerContext& ctx) {
  const auto inputs = GatherIntrospectionInputs(&ctx, ctx.stats);
  std::string out;
  out.append(utils::kOkPrefix).append(utils::kReplyInfo).append("\n\n");

  const auto append_section = [&](InfoSection section) {
    out.append("# ").append(InfoSectionName(section)).append("\n");
    out.append(FormatInfoRows(section, kOnInfo, inputs));
    out.append("\n");
  };
  append_section(InfoSection::kServer);
  append_section(InfoSection::kStats);

  out.append("# Commandstats\n");
  for (const auto& stat : ctx.stats.CommandGroupStats()) {
    out.append("cmdstat_")
        .append(CommandGroupName(stat.group))
        .append(": calls=")
        .append(std::to_string(stat.calls))
        .append(",failed=")
        .append(std::to_string(stat.failed))
        .append("\n");
  }
  out.append("\n");

  append_section(InfoSection::kMemory);
  append_section(InfoSection::kCache);
  append_section(InfoSection::kData);
  append_section(InfoSection::kMaintenance);
  out.append(FormatReplicationSection(inputs.replication));
  out.append(utils::kEndLineCrlf);
  return out;
}

}  // namespace nvecd::server::handlers
