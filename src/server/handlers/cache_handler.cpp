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
  return utils::OkLine(word);
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleCacheStats(const HandlerContext& ctx) {
  if (ctx.cache_controller == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Cache controller is not initialized"));
  }
  std::string out;
  out.append(utils::kOkPrefix).append(utils::kReplyCacheStats).append("\n");
  IntrospectionInputs inputs;
  GatherCacheInputs(ctx, &inputs);
  out.append(FormatInfoRows(InfoSection::kCache, kOnCacheStats, inputs));
  out.append(utils::kEndLineCrlf);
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
  return utils::OkLine(utils::kReplyCacheCleared);
}

utils::Expected<std::string, utils::Error> HandleCacheEnable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "true", utils::kReplyCacheEnabled);
}

utils::Expected<std::string, utils::Error> HandleCacheDisable(HandlerContext& ctx) {
  return SetCacheEnabled(ctx, "false", utils::kReplyCacheDisabled);
}

}  // namespace nvecd::server::handlers
