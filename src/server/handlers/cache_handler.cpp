/**
 * @file cache_handler.cpp
 * @brief CACHE command handler implementations
 */

#include "server/handlers/cache_handler.h"

#include "cache/similarity_cache_controller.h"
#include "config/runtime_variable_manager.h"
#include "server/handlers/info_fields.h"
#include "utils/response_words.h"

namespace nvecd::server::handlers {

namespace {

utils::Expected<std::string, utils::Error> SetCacheEnabled(HandlerContext& ctx, const char* value,
                                                           std::string_view word) {
  if (ctx.variable_manager == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Runtime variable manager is not initialized"));
  }
  auto result = ctx.variable_manager->SetVariable("cache.enabled", value);
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }
  return std::string(utils::kOkPrefix) + std::string(word) + "\n";
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleCacheStats(const HandlerContext& ctx) {
  if (ctx.cache_controller == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Cache controller is not initialized"));
  }
  std::string out;
  out.append(utils::kOkPrefix).append(utils::kReplyCacheStats).append("\n");
  out.append(FormatInfoRows(InfoSection::kCache, kOnCacheStats, GatherIntrospectionInputs(&ctx, ctx.stats)));
  out.append(utils::kEndLine).append("\r\n");
  return out;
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
  return std::string(utils::kOkPrefix) + std::string(utils::kReplyCacheCleared) + "\n";
}

utils::Expected<std::string, utils::Error> HandleCacheEnable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "true", utils::kReplyCacheEnabled);
}

utils::Expected<std::string, utils::Error> HandleCacheDisable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "false", utils::kReplyCacheDisabled);
}

}  // namespace nvecd::server::handlers
