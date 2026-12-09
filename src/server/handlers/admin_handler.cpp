/**
 * @file admin_handler.cpp
 * @brief Handler for administrative commands
 */

#include "server/handlers/admin_handler.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "config/config.h"
#include "config/config_help.h"
#include "config/runtime_variable_manager.h"
#include "server/refusals.h"
#include "utils/path_utils.h"
#include "utils/response_words.h"
#include "utils/structured_log.h"

namespace nvecd::server::handlers {

namespace {

/// Frame @p body as a multi-line OK reply.
std::string OkBlock(const std::string& body) {
  return std::string(utils::kMultiLineOkLine) + "\n" + body + std::string(utils::kEndLineCrlf);
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleConfigHelp(const std::string& path) {
  auto explorer_result = config::ConfigSchemaExplorer::Create();
  if (!explorer_result) {
    return utils::MakeUnexpected(explorer_result.error());
  }
  auto& explorer = *explorer_result;

  if (path.empty()) {
    // Show top-level sections
    auto paths = explorer.ListPaths("");
    std::string result = config::ConfigSchemaExplorer::FormatPathList(paths, "");
    return OkBlock(result);
  }

  // Show help for specific path
  auto help_info = explorer.GetHelp(path);
  if (!help_info.has_value()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kNotFound, "Configuration path not found: " + path));
  }

  std::string result = config::ConfigSchemaExplorer::FormatHelp(help_info.value());
  return OkBlock(result);
}

utils::Expected<std::string, utils::Error> HandleConfigShow(const config::Config* config, const std::string& path) {
  if (config == nullptr) {
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Operation(utils::kLogOpConfigShow)
        .Reason(utils::kLogReasonConfigNotAvailable)
        .Warn();
    return utils::MakeUnexpected(refusal::ConfigUnavailable());
  }

  auto result = config::FormatConfigForDisplay(*config, path);
  if (!result) {
    utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpConfigShow)
        .Field(utils::kLogFieldError, result.error().message())
        .Error();
    return utils::MakeUnexpected(result.error());
  }
  return OkBlock(*result);
}

std::optional<config::Config> RunningConfig(const HandlerContext& ctx) {
  if (ctx.variable_manager != nullptr) {
    return ctx.variable_manager->EffectiveConfig();
  }
  if (ctx.config != nullptr) {
    return *ctx.config;
  }
  return std::nullopt;
}

namespace {

/// Reported for every path that does not resolve inside the allowed root,
/// whatever the reason. Collapsing "outside the root", "does not exist" and
/// "cannot be opened" into one message keeps the command from answering
/// questions about the filesystem outside the directory an operator opted in.
constexpr const char* kConfigPathNotAllowed = "Configuration file is not accessible";

/**
 * @brief Resolve a client-supplied config path inside the allowed root
 *
 * @param filepath Raw path from the client (absolute, or relative to the root)
 * @param allowed_root Directory the resolved path must reside in
 * @return Canonical path of a readable regular file inside @p allowed_root, or a non-identifying error
 */
utils::Expected<std::string, utils::Error> ResolveConfigPath(const std::string& filepath,
                                                             const std::string& allowed_root) {
  const auto denied = [] {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kPermissionDenied, kConfigPathNotAllowed));
  };

  if (allowed_root.empty()) {
    return denied();
  }
  // Defense-in-depth: reject traversal components before canonicalization.
  if (utils::HasParentComponent(filepath)) {
    return denied();
  }

  std::string resolved = filepath;
  if (resolved[0] != '/') {
    resolved = allowed_root + "/" + resolved;
  }

  std::error_code ec;
  const std::filesystem::path root_canonical = std::filesystem::canonical(allowed_root, ec);
  if (ec) {
    return denied();
  }
  const std::filesystem::path resolved_canonical = std::filesystem::canonical(resolved, ec);
  if (ec) {
    return denied();
  }
  if (!utils::IsStrictlyInside(resolved_canonical, root_canonical) ||
      !std::filesystem::is_regular_file(resolved_canonical, ec) || !std::ifstream(resolved_canonical).is_open()) {
    return denied();
  }
  return resolved_canonical.string();
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleConfigVerify(const HandlerContext& ctx, const std::string& filepath) {
  assert(!filepath.empty() && "the parser requires the filepath argument");

  // A server started without a configuration file has no config directory; the
  // snapshot directory is then the operator-configured root, so the command is
  // never unrooted.
  auto resolved = ResolveConfigPath(filepath, ctx.config_dir.empty() ? ctx.dump_dir : ctx.config_dir);
  if (!resolved) {
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Operation(utils::kLogOpConfigVerify)
        .Reason(utils::kLogReasonPathNotAllowed)
        .Warn();
    return utils::MakeUnexpected(resolved.error());
  }

  // Try to load and validate the configuration file
  auto config_result = config::LoadConfig(*resolved);
  if (!config_result) {
    utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpConfigVerify)
        .Field(utils::kLogFieldPath, *resolved)
        .Field(utils::kLogFieldError, config_result.error().to_string())
        .Error();
    // A schema violation already carries the prefix.
    if (config_result.error().code() == utils::ErrorCode::kConfigValidationError) {
      return utils::MakeUnexpected(config_result.error());
    }
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigValidationError,
                         "Configuration validation failed: " + config_result.error().message()));
  }

  const auto& test_config = *config_result;

  // Build summary information
  std::ostringstream summary;
  summary << "Configuration is valid\n";
  summary << "  Vectors:\n";
  summary << "    dimension: " << test_config.vectors.index_presize_dimension << "\n";
  summary << "    distance_metric: " << test_config.vectors.distance_metric << "\n";
  summary << "  Events:\n";
  summary << "    context_buffer_size: " << test_config.events.context_buffer_size << "\n";
  summary << "    decay_interval_sec: " << test_config.events.decay_interval_sec << "\n";
  summary << "  API:\n";
  summary << "    tcp: " << test_config.api.tcp.bind << ":" << test_config.api.tcp.port << "\n";
  if (test_config.api.http.enabled) {
    summary << "    http: " << test_config.api.http.bind << ":" << test_config.api.http.port << "\n";
  }

  return OkBlock(summary.str());
}

}  // namespace nvecd::server::handlers
