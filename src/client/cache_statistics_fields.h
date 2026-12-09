/**
 * @file cache_statistics_fields.h
 * @brief CACHE STATS key of every CacheStatistics member, shared by the parser and its tests (not installed)
 */

#pragma once

#include <cstdint>
#include <string_view>
#include <variant>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One CacheStatistics member and the CACHE STATS key it holds.
struct CacheStatisticsField {
  using Member = std::variant<uint64_t CacheStatistics::*, double CacheStatistics::*, bool CacheStatistics::*>;
  std::string_view key;
  Member member;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
/// In member order, which is also the order of NvecdCacheStatistics_C.
inline constexpr CacheStatisticsField kCacheStatisticsFields[] = {
    {"cache_enabled", &CacheStatistics::cache_enabled},
    {"cache_entries", &CacheStatistics::cache_entries},
    {"cache_memory_bytes", &CacheStatistics::cache_memory_bytes},
    {"cache_memory_mb", &CacheStatistics::cache_memory_mb},
    {"min_query_cost_ms", &CacheStatistics::min_query_cost_ms},
    {"ttl_sec", &CacheStatistics::ttl_sec},
    {"compression_enabled", &CacheStatistics::compression_enabled},
    {"eviction_batch_size", &CacheStatistics::eviction_batch_size},
    {"max_memory_mb", &CacheStatistics::max_memory_mb},
    {"total_queries", &CacheStatistics::total_queries},
    {"cache_hits", &CacheStatistics::cache_hits},
    {"cache_misses", &CacheStatistics::cache_misses},
    {"cache_misses_invalidated", &CacheStatistics::cache_misses_invalidated},
    {"cache_misses_not_found", &CacheStatistics::cache_misses_not_found},
    {"cache_hit_rate", &CacheStatistics::cache_hit_rate},
    {"evictions", &CacheStatistics::evictions},
    {"ttl_expirations", &CacheStatistics::ttl_expirations},
    {"avg_hit_latency_ms", &CacheStatistics::avg_hit_latency_ms},
    {"avg_miss_latency_ms", &CacheStatistics::avg_miss_latency_ms},
    {"total_time_saved_ms", &CacheStatistics::total_time_saved_ms},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
