/**
 * @file cache_handler.cpp
 * @brief CACHE command handler implementations
 */

#include "server/handlers/cache_handler.h"

#include <iomanip>
#include <sstream>

#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "utils/response_words.h"

namespace nvecd::server::handlers {

namespace {

utils::Expected<std::string, utils::Error> SetCacheEnabled(HandlerContext& ctx, const char* value, const char* reply) {
  if (ctx.variable_manager == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Runtime variable manager is not initialized"));
  }
  auto result = ctx.variable_manager->SetVariable("cache.enabled", value);
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }
  return std::string(reply);
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleCacheStats(const HandlerContext& ctx) {
  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyCacheStats << "\n";

  if (ctx.cache_controller == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Cache controller is not initialized"));
  }

  const auto& cache = ctx.cache_controller->Cache();
  auto stats = cache.GetStatistics();
  const double current_memory_mb =
      static_cast<double>(stats.current_memory_bytes) / config::defaults::kBytesPerMBDouble;
  oss << "cache_enabled: " << (ctx.cache_controller->IsEnabled() ? "true" : "false") << "\n";
  oss << "cache_entries: " << stats.current_entries << "\n";
  oss << "cache_memory_bytes: " << stats.current_memory_bytes << "\n";
  oss << "current_memory_mb: " << std::fixed << std::setprecision(2) << current_memory_mb << "\n";
  oss << "min_query_cost_ms: " << cache.GetMinQueryCost() << "\n";
  oss << "ttl_seconds: " << cache.GetTtl() << "\n";
  oss << "compression_enabled: " << (cache.CompressionEnabled() ? "true" : "false") << "\n";
  oss << "eviction_batch_size: " << cache.EvictionBatchSize() << "\n";
  oss << "total_queries: " << stats.total_queries << "\n";
  oss << "cache_hits: " << stats.cache_hits << "\n";
  oss << "cache_misses: " << stats.cache_misses << "\n";
  oss << "cache_misses_invalidated: " << stats.cache_misses_invalidated << "\n";
  oss << "cache_misses_not_found: " << stats.cache_misses_not_found << "\n";
  oss << "cache_hit_rate: " << std::fixed << std::setprecision(4) << stats.HitRate() << "\n";
  oss << "evictions: " << stats.evictions << "\n";
  oss << "ttl_expirations: " << stats.ttl_expirations << "\n";
  oss << "avg_hit_latency_ms: " << std::fixed << std::setprecision(3) << stats.AverageCacheHitLatency() << "\n";
  oss << "avg_miss_latency_ms: " << std::fixed << std::setprecision(3) << stats.AverageCacheMissLatency() << "\n";
  oss << "total_time_saved_ms: " << std::fixed << std::setprecision(2) << stats.TotalTimeSaved() << "\n";
  oss << utils::kEndLine << "\r\n";

  return oss.str();
}

utils::Expected<std::string, utils::Error> HandleCacheClear(HandlerContext& ctx) {
  if (ctx.cache_controller == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Cache controller is not initialized"));
  }
  auto result = ctx.cache_controller->Clear();
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }
  return std::string("OK CACHE_CLEARED\n");
}

utils::Expected<std::string, utils::Error> HandleCacheEnable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "true", "OK CACHE_ENABLED\n");
}

utils::Expected<std::string, utils::Error> HandleCacheDisable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "false", "OK CACHE_DISABLED\n");
}

}  // namespace nvecd::server::handlers
