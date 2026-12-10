/**
 * @file info_fields.h
 * @brief The one table of introspection fields every surface renders
 *
 * INFO, GET /info, GET /health/detail, GET /metrics, CACHE STATS, GET /cache/stats,
 * REPLICATION STATUS and GET /replication/status all render rows of kInfoFields, so a
 * figure has one key, one value and one metric name everywhere. Rows are in TCP order.
 * Values are read once per request into IntrospectionInputs; the getters only pick from it.
 * Command stats and the per-replica lines vary in length and are rendered beside the table.
 * The docs contract test parses the row literals, so each row keeps the positional layout.
 */

#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "config/config.h"
#include "server/handlers/info_handler.h"
#include "server/replication/control.h"
#include "server/server_types.h"
#include "utils/memory_utils.h"

namespace nvecd::server::handlers {

/// INFO section a row belongs to; JSON names it in lower case.
enum class InfoSection : uint8_t { kServer, kStats, kMemory, kCache, kData, kMaintenance, kReplication };

/// Counter rows only increase; a metric for one ends in _total.
enum class InfoKind : uint8_t { kCounter, kGauge, kText };

/// How a TCP block prints a row's number; JSON always carries the raw value.
enum class TextFormat : uint8_t { kPlain, kFixed2, kFixed3, kFixed4, kShortest };

/// How a row's value becomes its metric sample.
enum class MetricValue : uint8_t {
  kSame,                  ///< Numbers as they are, booleans as 0/1
  kMsToSeconds,           ///< Milliseconds divided by 1000
  kStartTime,             ///< Uptime seconds turned into the Unix time of the start
  kIsPrimary,             ///< 1 unless the role is replica
  kIsStreaming,           ///< 1 while the replica link is streaming
  kIsHandoverUnresolved,  ///< 1 while a handover never got the target's answer
};

/// Surfaces a row is shown on, besides /metrics (which takes every row with a metric name).
inline constexpr uint8_t kOnInfo = 1U;        ///< INFO and GET /info (and REPLICATION STATUS)
inline constexpr uint8_t kOnCacheStats = 2U;  ///< CACHE STATS and GET /cache/stats

using InfoValue = std::variant<uint64_t, double, bool, std::string>;

/// A row's value, or nullopt when its source is unavailable (the row is then absent everywhere).
using InfoReading = std::optional<InfoValue>;

/// Everything the table reads, gathered once so one reply is self-consistent.
struct IntrospectionInputs {
  std::string version;
  uint64_t uptime_seconds = 0;
  uint64_t total_commands = 0;
  uint64_t failed_commands = 0;
  uint64_t total_connections = 0;
  uint64_t active_connections = 0;
  uint64_t http_total_connections = 0;
  uint64_t http_active_connections = 0;
  uint64_t connections_refused_limit = 0;
  uint64_t connections_refused_acl = 0;
  uint64_t connections_refused_per_ip = 0;
  uint64_t connections_closed_response_buffer_limit = 0;
  uint64_t requests_refused_acl = 0;
  uint64_t requests_refused_rate_limit = 0;
  uint64_t requests_refused_buffer_limit = 0;
  uint64_t requests_refused_busy = 0;
  uint64_t requests_refused_auth = 0;
  uint64_t busy_workers = 0;
  uint64_t queued_connections = 0;
  uint64_t http_busy_workers = 0;
  uint64_t event_calls = 0;
  uint64_t sim_calls = 0;
  uint64_t vecset_calls = 0;
  uint64_t wal_replay_records_skipped = 0;

  MemoryFigures memory;
  std::string memory_health;
  std::optional<utils::ProcessMemoryInfo> process;
  std::optional<utils::SystemMemoryInfo> system;

  bool cache_enabled = false;
  uint64_t cache_total_queries = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t cache_misses_invalidated = 0;
  uint64_t cache_misses_not_found = 0;
  double cache_hit_rate = 0.0;
  uint64_t cache_entries = 0;
  uint64_t cache_memory_bytes = 0;
  uint64_t cache_evictions = 0;
  uint64_t cache_ttl_expirations = 0;
  double cache_avg_hit_latency_ms = 0.0;
  double cache_avg_miss_latency_ms = 0.0;
  double cache_total_time_saved_ms = 0.0;
  double cache_min_query_cost_ms = 0.0;
  uint64_t cache_ttl_sec = 0;
  bool cache_compression_enabled = false;
  uint64_t cache_eviction_batch_size = 0;
  uint64_t cache_max_memory_bytes = 0;

  uint64_t tracked_ids = 0;
  uint64_t contexts = 0;
  uint64_t vectors = 0;
  uint64_t dimension = 0;
  uint64_t metadata_items = 0;
  uint64_t total_events = 0;
  uint64_t deleted_items = 0;
  uint64_t deleted_item_events_dropped = 0;

  MaintenanceFigures maintenance;
  replication::ReplicationStatus replication;
};

/// Read every figure the table renders; @p stats is the server whose counters are reported.
IntrospectionInputs GatherIntrospectionInputs(const HandlerContext* ctx, const ServerStats& stats);

/// Fill only the cache_* figures of @p inputs, the ones the cache rows read.
void GatherCacheInputs(const HandlerContext& ctx, IntrospectionInputs* inputs);

namespace info_value {
inline InfoReading AsUnsigned(uint64_t value) {
  return InfoValue{std::in_place_type<uint64_t>, value};
}
inline InfoReading AsReal(double value) {
  return InfoValue{std::in_place_type<double>, value};
}
inline InfoReading AsFlag(bool value) {
  return InfoValue{std::in_place_type<bool>, value};
}
inline InfoReading AsText(std::string value) {
  return InfoValue{std::in_place_type<std::string>, std::move(value)};
}
InfoReading HumanBytes(uint64_t bytes);
}  // namespace info_value

/// One introspection field. The first eight members are literals the docs contract test reads.
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding) kInfoFields rows initialise these positionally
struct InfoField {
  InfoSection section;
  std::string_view key;
  InfoKind kind;
  uint8_t surfaces;
  TextFormat text;
  std::string_view metric;  ///< Empty when the row has no metric
  MetricValue metric_value;
  std::string_view help;  ///< Metric HELP text
  InfoReading (*get)(const IntrospectionInputs&);
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,readability-identifier-length)
// clang-format off
inline constexpr InfoField kInfoFields[] = {
    {InfoSection::kServer, "version", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.version); }},
    {InfoSection::kServer, "uptime_seconds", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_start_time_seconds", MetricValue::kStartTime, "Unix time the server started",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.uptime_seconds); }},

    {InfoSection::kStats, "total_commands_processed", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.total_commands); }},
    {InfoSection::kStats, "failed_commands", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.failed_commands); }},
    {InfoSection::kStats, "total_connections_received", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_connections_received_total", MetricValue::kSame, "TCP and Unix-socket connections accepted since start",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.total_connections); }},
    {InfoSection::kStats, "active_connections", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_active_connections", MetricValue::kSame, "TCP and Unix-socket connections currently open",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.active_connections); }},
    {InfoSection::kStats, "http_connections_received", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_http_connections_received_total", MetricValue::kSame, "HTTP connections accepted since start",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.http_total_connections); }},
    {InfoSection::kStats, "http_active_connections", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_http_active_connections", MetricValue::kSame, "HTTP connections currently open",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.http_active_connections); }},
    {InfoSection::kStats, "connections_refused_limit", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_connections_refused_limit_total", MetricValue::kSame, "TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.connections_refused_limit); }},
    {InfoSection::kStats, "connections_refused_acl", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_connections_refused_acl_total", MetricValue::kSame, "TCP and HTTP connections refused at accept because neither network.allow_cidrs nor, on HTTP, network.monitoring_allow_cidrs admits the address",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.connections_refused_acl); }},
    {InfoSection::kStats, "connections_refused_per_ip", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_connections_refused_per_ip_total", MetricValue::kSame, "TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.connections_refused_per_ip); }},
    {InfoSection::kStats, "connections_closed_response_buffer_limit", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_connections_closed_response_buffer_limit_total", MetricValue::kSame, "TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or performance.reactor_max_total_buffered_bytes",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.connections_closed_response_buffer_limit); }},
    {InfoSection::kStats, "requests_refused_acl", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_requests_refused_acl_total", MetricValue::kSame, "HTTP requests refused because the allow-list of their route does not admit the address",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.requests_refused_acl); }},
    {InfoSection::kStats, "requests_refused_rate_limit", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_requests_refused_rate_limit_total", MetricValue::kSame, "TCP and HTTP requests that found their rate-limit bucket empty",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.requests_refused_rate_limit); }},
    {InfoSection::kStats, "requests_refused_buffer_limit", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_requests_refused_buffer_limit_total", MetricValue::kSame, "TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.requests_refused_buffer_limit); }},
    {InfoSection::kStats, "requests_refused_busy", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_requests_refused_busy_total", MetricValue::kSame, "TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.requests_refused_busy); }},
    {InfoSection::kStats, "requests_refused_auth", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_requests_refused_auth_total", MetricValue::kSame, "TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password or a wrong one",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.requests_refused_auth); }},
    {InfoSection::kStats, "busy_workers", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_busy_workers", MetricValue::kSame, "Worker threads serving a TCP or Unix-socket connection",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.busy_workers); }},
    {InfoSection::kStats, "queued_connections", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_queued_connections", MetricValue::kSame, "TCP and Unix-socket connections with requests waiting for a worker thread",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.queued_connections); }},
    {InfoSection::kStats, "http_busy_workers", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_http_busy_workers", MetricValue::kSame, "HTTP worker threads serving a request",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.http_busy_workers); }},
    {InfoSection::kStats, "event_commands", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.event_calls); }},
    {InfoSection::kStats, "sim_commands", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.sim_calls); }},
    {InfoSection::kStats, "vecset_commands", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.vecset_calls); }},
    {InfoSection::kStats, "wal_replay_records_skipped", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_wal_replay_records_skipped_total", MetricValue::kSame, "WAL records startup replay skipped as an intended gap",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.wal_replay_records_skipped); }},

    {InfoSection::kMemory, "used_memory_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_memory_bytes", MetricValue::kSame, "Memory held by the event, vector, co-occurrence and metadata stores in bytes",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.StoresTotal()); }},
    {InfoSection::kMemory, "used_memory_human", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::HumanBytes(in.memory.StoresTotal()); }},
    {InfoSection::kMemory, "vector_matrix_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.vector_matrix_bytes); }},
    {InfoSection::kMemory, "events_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.events_bytes); }},
    {InfoSection::kMemory, "vectors_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.vectors_bytes); }},
    {InfoSection::kMemory, "cooccurrence_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.co_index_bytes); }},
    {InfoSection::kMemory, "metadata_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.metadata_bytes); }},
    {InfoSection::kMemory, "ann_index_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_ann_index_bytes", MetricValue::kSame, "Memory held by the ANN index structure",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.ann_index_bytes); }},
    {InfoSection::kMemory, "ann_stash_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_ann_stash_bytes", MetricValue::kSame, "Memory held by ANN rows kept for replaced vectors",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.ann_stash_bytes); }},
    {InfoSection::kMemory, "memory_limit_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_memory_limit_bytes", MetricValue::kSame, "Runtime memory limit in bytes (0 = none)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.memory.memory_limit_bytes); }},
    {InfoSection::kMemory, "memory_limited", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_memory_limited", MetricValue::kSame, "Growing writes are refused at the memory limit (1 = yes)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsFlag(in.memory.memory_limited); }},
    {InfoSection::kMemory, "memory_health", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.memory_health); }},
    {InfoSection::kMemory, "process_rss_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.process ? info_value::AsUnsigned(in.process->rss_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "process_rss_human", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.process ? info_value::HumanBytes(in.process->rss_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "process_rss_peak_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.process ? info_value::AsUnsigned(in.process->peak_rss_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "process_rss_peak_human", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.process ? info_value::HumanBytes(in.process->peak_rss_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "total_system_memory_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.system ? info_value::AsUnsigned(in.system->total_physical_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "total_system_memory_human", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.system ? info_value::HumanBytes(in.system->total_physical_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "available_system_memory_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.system ? info_value::AsUnsigned(in.system->available_physical_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "available_system_memory_human", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return in.system ? info_value::HumanBytes(in.system->available_physical_bytes) : std::nullopt;
     }},
    {InfoSection::kMemory, "system_memory_usage_ratio", InfoKind::kGauge, kOnInfo, TextFormat::kFixed4, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       if (!in.system || in.system->total_physical_bytes == 0) {
         return std::nullopt;
       }
       return info_value::AsReal(1.0 - static_cast<double>(in.system->available_physical_bytes) /
                                           static_cast<double>(in.system->total_physical_bytes));
     }},

    {InfoSection::kCache, "cache_enabled", InfoKind::kGauge, kOnInfo | kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsFlag(in.cache_enabled); }},
    {InfoSection::kCache, "cache_entries", InfoKind::kGauge, kOnInfo | kOnCacheStats, TextFormat::kPlain, "nvecd_cache_entries", MetricValue::kSame, "Current cache entries",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_entries); }},
    {InfoSection::kCache, "cache_memory_bytes", InfoKind::kGauge, kOnInfo | kOnCacheStats, TextFormat::kPlain, "nvecd_cache_memory_bytes", MetricValue::kSame, "Current cache memory usage",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_memory_bytes); }},
    {InfoSection::kCache, "cache_memory_mb", InfoKind::kGauge, kOnCacheStats, TextFormat::kFixed2, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return info_value::AsReal(static_cast<double>(in.cache_memory_bytes) / config::defaults::kBytesPerMBDouble);
     }},
    {InfoSection::kCache, "min_query_cost_ms", InfoKind::kGauge, kOnCacheStats, TextFormat::kFixed2, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(in.cache_min_query_cost_ms); }},
    {InfoSection::kCache, "ttl_sec", InfoKind::kGauge, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_ttl_sec); }},
    {InfoSection::kCache, "compression_enabled", InfoKind::kGauge, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsFlag(in.cache_compression_enabled); }},
    {InfoSection::kCache, "eviction_batch_size", InfoKind::kGauge, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_eviction_batch_size); }},
    {InfoSection::kCache, "max_memory_mb", InfoKind::kGauge, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading {
       return info_value::AsUnsigned(in.cache_max_memory_bytes / config::defaults::kBytesPerMB);
     }},
    {InfoSection::kCache, "total_queries", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kPlain, "nvecd_cache_queries_total", MetricValue::kSame, "Total cache queries",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_total_queries); }},
    {InfoSection::kCache, "cache_hits", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kPlain, "nvecd_cache_hits_total", MetricValue::kSame, "Total cache hits",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_hits); }},
    {InfoSection::kCache, "cache_misses", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kPlain, "nvecd_cache_misses_total", MetricValue::kSame, "Total cache misses",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_misses); }},
    {InfoSection::kCache, "cache_misses_invalidated", InfoKind::kCounter, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_misses_invalidated); }},
    {InfoSection::kCache, "cache_misses_not_found", InfoKind::kCounter, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_misses_not_found); }},
    {InfoSection::kCache, "cache_hit_rate", InfoKind::kGauge, kOnInfo | kOnCacheStats, TextFormat::kFixed4, "nvecd_cache_hit_ratio", MetricValue::kSame, "Cache hit ratio (0 to 1)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(in.cache_hit_rate); }},
    {InfoSection::kCache, "evictions", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_evictions); }},
    {InfoSection::kCache, "ttl_expirations", InfoKind::kCounter, kOnCacheStats, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.cache_ttl_expirations); }},
    {InfoSection::kCache, "avg_hit_latency_ms", InfoKind::kGauge, kOnCacheStats, TextFormat::kFixed3, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(in.cache_avg_hit_latency_ms); }},
    {InfoSection::kCache, "avg_miss_latency_ms", InfoKind::kGauge, kOnCacheStats, TextFormat::kFixed3, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(in.cache_avg_miss_latency_ms); }},
    {InfoSection::kCache, "total_time_saved_ms", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kFixed2, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(in.cache_total_time_saved_ms); }},

    {InfoSection::kData, "tracked_ids", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.tracked_ids); }},
    {InfoSection::kData, "contexts", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_contexts", MetricValue::kSame, "Contexts stored",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.contexts); }},
    {InfoSection::kData, "vectors", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_vectors", MetricValue::kSame, "Vectors stored",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.vectors); }},
    {InfoSection::kData, "dimension", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.dimension); }},
    {InfoSection::kData, "metadata_items", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_metadata_items", MetricValue::kSame, "Items with a metadata map stored, an emptied one included",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.metadata_items); }},
    {InfoSection::kData, "total_events", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_events_total", MetricValue::kSame, "Events that changed a context's state since start (deduplicated and no-op events excluded)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.total_events); }},
    {InfoSection::kData, "deleted_items", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_deleted_items", MetricValue::kSame, "Number of permanently deleted item ids",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.deleted_items); }},
    {InfoSection::kData, "deleted_item_events_dropped", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_deleted_item_events_dropped_total", MetricValue::kSame, "Events dropped because their item was deleted",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.deleted_item_events_dropped); }},

    {InfoSection::kMaintenance, "decay_runs", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_decay_runs_total", MetricValue::kSame, "Decays applied with events.decay_factor below 1",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.decay_runs); }},
    {InfoSection::kMaintenance, "decay_last_duration_ms", InfoKind::kGauge, kOnInfo, TextFormat::kShortest, "nvecd_decay_last_duration_seconds", MetricValue::kMsToSeconds, "Time the newest decay held the co-occurrence index",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsReal(DecayLastDurationMs(in.maintenance)); }},
    {InfoSection::kMaintenance, "decay_last_timestamp", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_decay_last_timestamp_seconds", MetricValue::kSame, "Unix time of the newest decay (0 = none)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.decay_last_time); }},
    {InfoSection::kMaintenance, "cooccurrence_pairs", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_cooccurrence_pairs", MetricValue::kSame, "Stored directed co-occurrence edges",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.co_pairs); }},
    {InfoSection::kMaintenance, "cooccurrence_sweep_passes", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_cooccurrence_sweep_passes_total", MetricValue::kSame, "Full passes the background sweep completed",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.sweep_passes); }},
    {InfoSection::kMaintenance, "cooccurrence_sweep_removed", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_cooccurrence_sweep_removed_total", MetricValue::kSame, "Directed edges the background sweep removed",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.sweep_removed); }},
    {InfoSection::kMaintenance, "contexts_evicted", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_contexts_evicted_total", MetricValue::kSame, "Contexts evicted by events.max_contexts",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.contexts_evicted); }},
    {InfoSection::kMaintenance, "context_states_evicted", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_context_states_evicted_total", MetricValue::kSame, "Item states dropped by events.context_buffer_size",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.context_states_evicted); }},
    {InfoSection::kMaintenance, "snapshot_last_size_bytes", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_snapshot_last_size_bytes", MetricValue::kSame, "Size of the newest successful snapshot",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.snapshot_last_size_bytes); }},
    {InfoSection::kMaintenance, "snapshot_last_duration_ms", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_snapshot_last_duration_seconds", MetricValue::kMsToSeconds, "Time the newest successful snapshot took",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.maintenance.snapshot_last_duration_ms); }},

    {InfoSection::kReplication, "role", InfoKind::kText, kOnInfo, TextFormat::kPlain, "nvecd_replication_role", MetricValue::kIsPrimary, "Replication role (1 = primary, 0 = replica)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.role); }},
    {InfoSection::kReplication, "replication_history_id", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.replication_history_id); }},
    {InfoSection::kReplication, "wal_sequence", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_wal_sequence", MetricValue::kSame, "Last sequence written to the WAL",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.wal_sequence); }},
    {InfoSection::kReplication, "wal_durable_sequence", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_wal_durable_sequence", MetricValue::kSame, "Last WAL sequence known to be on disk",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.wal_durable_sequence); }},
    {InfoSection::kReplication, "replication_source", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.replication_source); }},
    {InfoSection::kReplication, "replication_link_state", InfoKind::kText, kOnInfo, TextFormat::kPlain, "nvecd_replication_link_up", MetricValue::kIsStreaming, "Link to the primary is streaming (1 = yes)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.replication_link_state); }},
    {InfoSection::kReplication, "replication_applied_sequence", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_replication_applied_sequence", MetricValue::kSame, "Last primary sequence this replica applied",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_applied_sequence); }},
    {InfoSection::kReplication, "replication_lag_records", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_replication_lag_records", MetricValue::kSame, "Records this replica is behind the primary",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_lag_records); }},
    {InfoSection::kReplication, "replication_lag_ms", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_replication_lag_seconds", MetricValue::kMsToSeconds, "Seconds since this replica was last caught up",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_lag_ms); }},
    {InfoSection::kReplication, "replication_replicas", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_replication_replicas", MetricValue::kSame, "Replicas connected to this primary",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_replicas); }},
    {InfoSection::kReplication, "replication_config_mismatch", InfoKind::kGauge, kOnInfo, TextFormat::kPlain, "nvecd_replication_config_mismatch", MetricValue::kSame, "A replica reports a different events configuration",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsFlag(in.replication.replication_config_mismatch != 0); }},
    {InfoSection::kReplication, "replication_records_skipped", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_replication_records_skipped_total", MetricValue::kSame, "Replicated records skipped for the same reasons startup replay skips them",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_records_skipped); }},
    {InfoSection::kReplication, "replication_full_syncs", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_replication_full_syncs_total", MetricValue::kSame, "Full syncs loaded or served since start",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_full_syncs); }},
    {InfoSection::kReplication, "replication_connections_refused_limit", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_replication_connections_refused_limit_total", MetricValue::kSame, "Replication-listener connections refused at accept because its 16 connection slots were taken",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_connections_refused_limit); }},
    {InfoSection::kReplication, "replication_connections_refused_acl", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_replication_connections_refused_acl_total", MetricValue::kSame, "Replication-listener connections refused at accept because network.allow_cidrs does not admit the address",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_connections_refused_acl); }},
    {InfoSection::kReplication, "replication_handshakes_refused", InfoKind::kCounter, kOnInfo, TextFormat::kPlain, "nvecd_replication_handshakes_refused_total", MetricValue::kSame, "Replication handshakes this node's replication listener answered with a refuse frame",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsUnsigned(in.replication.replication_handshakes_refused); }},
    {InfoSection::kReplication, "replication_handover_state", InfoKind::kText, kOnInfo, TextFormat::kPlain, "nvecd_replication_handover_unresolved", MetricValue::kIsHandoverUnresolved, "A handover never got the target's answer (1 = yes)",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.replication_handover_state); }},
    {InfoSection::kReplication, "replication_last_handover_result", InfoKind::kText, kOnInfo, TextFormat::kPlain, "", MetricValue::kSame, "",
     [](const IntrospectionInputs& in) -> InfoReading { return info_value::AsText(in.replication.replication_last_handover_result); }},
};
// clang-format on
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,readability-identifier-length)

/// "Server", "Stats", ...: the INFO heading; JSON uses the same word in lower case.
std::string_view InfoSectionName(InfoSection section);

/// The row with @p key, or nullptr.
const InfoField* FindInfoField(std::string_view key);

/// "key: value\n" for each row of @p section shown on @p surface, in table order.
std::string FormatInfoRows(InfoSection section, uint8_t surface, const IntrospectionInputs& inputs);

/// The rows of @p section shown on @p surface as a JSON object, numbers and booleans typed.
nlohmann::json InfoRowsJson(InfoSection section, uint8_t surface, const IntrospectionInputs& inputs);

/// The JSON value of the row with @p key; null when the row is absent.
nlohmann::json InfoFieldJson(std::string_view key, const IntrospectionInputs& inputs);

/// HELP, TYPE and sample lines for every row that has a metric, in table order.
std::string FormatInfoMetrics(const IntrospectionInputs& inputs);

}  // namespace nvecd::server::handlers
