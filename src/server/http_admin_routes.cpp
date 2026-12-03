/**
 * @file http_admin_routes.cpp
 * @brief HTTP routes that front the typed admin handlers: replication, info, config, dump and cache
 */

#include <algorithm>
#include <string_view>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/config_help.h"
#include "server/handlers/admin_handler.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_fields.h"
#include "server/handlers/replication_handler.h"
#include "server/http_body_parser.h"
#include "server/http_dump_reply.h"
#include "server/http_server.h"
#include "server/http_status.h"
#include "server/http_surface.h"
#include "utils/path_utils.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {

/// Read the `filepath` of a query string that carries nothing else; an empty one counts as missing, as on TCP.
utils::Expected<std::string, utils::Error> ReadFilepathQuery(const httplib::Request& req) {
  auto query = ReadQuery(req.target, {"filepath"});
  if (!query) {
    return utils::MakeUnexpected(query.error());
  }
  return RequiredQueryParameter(*query, "filepath");
}

/// Read the `filepath` of a body that carries nothing else; an empty one counts as missing, as on TCP.
utils::Expected<std::string, utils::Error> ReadFilepathBody(const httplib::Request& req) {
  auto body = ReadBody(req, {"filepath"});
  if (!body) {
    return utils::MakeUnexpected(body.error());
  }
  auto filepath = RequiredString(*body, "filepath");
  if (filepath && filepath->empty()) {
    return utils::MakeUnexpected(MissingFieldError("filepath"));
  }
  return filepath;
}

}  // namespace

void HttpServer::HandleReplicationStatus(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  const auto reply = handlers::HandleReplicationStatusHttp(*handler_context_);
  SendJson(res, reply.status, reply.body);
}

void HttpServer::HandleReplicationFollow(const httplib::Request& req, httplib::Response& res) {
  const auto reply = handlers::HandleReplicationFollowHttp(*handler_context_, req.body);
  SendJson(res, reply.status, reply.body);
}

void HttpServer::HandleReplicationPromote(const httplib::Request& req, httplib::Response& res) {
  const auto reply = handlers::HandleReplicationPromoteHttp(*handler_context_, req.body);
  SendJson(res, reply.status, reply.body);
}

void HttpServer::HandleReplicationHandover(const httplib::Request& req, httplib::Response& res) {
  const auto reply = handlers::HandleReplicationHandoverHttp(*handler_context_, req.body);
  SendJson(res, reply.status, reply.body);
}

//
// Info and Config handlers (MygramDB-compatible)
//

void HttpServer::HandleInfo(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }

  // The TCP server's stats when there is one, so both protocols report the same counters.
  const ServerStats& effective_stats = EffectiveStats();
  const auto inputs = handlers::GatherIntrospectionInputs(handler_context_, effective_stats);
  const auto section = [&](handlers::InfoSection which) {
    return handlers::InfoRowsJson(which, handlers::kOnInfo, inputs);
  };

  json response;
  response["server"] = section(handlers::InfoSection::kServer);
  response["stats"] = section(handlers::InfoSection::kStats);

  json commandstats = json::object();
  for (const auto& stat : effective_stats.CommandGroupStats()) {
    commandstats[std::string(CommandGroupName(stat.group))] = {{"calls", stat.calls}, {"failed", stat.failed}};
  }
  response["commandstats"] = commandstats;

  response["memory"] = section(handlers::InfoSection::kMemory);
  response["cache"] = section(handlers::InfoSection::kCache);
  response["data"] = section(handlers::InfoSection::kData);
  response["maintenance"] = section(handlers::InfoSection::kMaintenance);
  // Same rows and per-replica entries as GET /replication/status.
  response["replication"] = handlers::ReplicationStatusJson(inputs.replication);

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleConfig(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  const std::optional<config::Config> running_config =
      handler_context_ != nullptr ? handlers::RunningConfig(*handler_context_) : std::nullopt;
  if (!running_config) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Configuration not available");
    return;
  }

  // The same masked view as CONFIG SHOW; /config carries no envelope.
  const json response = config::ConfigToDisplayJson(*running_config);
  SendJson(res, kHttpOk, response);
}

//
// Snapshot management handlers
// Delegate to the same typed handlers used by the TCP path. Responses are
// built from the structured Expected<> result so that the HTTP status reflects
// the real outcome (no string-sniffing, no hardcoded success flags).
//

void HttpServer::HandleDumpSave(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kDumpSave)) {
    return;
  }

  // The body and its filepath are optional.
  auto body = ReadBody(req, {"filepath"}, /*allow_empty=*/true);
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto filepath = OptionalString(*body, "filepath");
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }
  const std::string requested = filepath->value_or("");

  auto result = handlers::HandleDumpSave(*handler_context_, requested);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  auto reply = ReadDumpReply(*result, requested);
  if (!reply) {
    SendFailure(res, reply.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = reply->path;
  response["completed"] = reply->completed;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpLoad(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kDumpLoad)) {
    return;
  }

  auto filepath = ReadFilepathBody(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }

  auto result = handlers::HandleDumpLoad(*handler_context_, *filepath);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *filepath);
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpVerify(const httplib::Request& req, httplib::Response& res) {
  auto filepath = ReadFilepathQuery(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }
  // Resolved here as well so a corrupt snapshot is reported under the path that was checked.
  auto resolved = utils::ValidateDumpPath(*filepath, handler_context_->dump_dir);
  if (!resolved) {
    SendFailure(res, resolved.error());
    return;
  }

  auto result = handlers::HandleDumpVerify(handler_context_->dump_dir, *filepath);
  if (!result) {
    const utils::ErrorClass error_class = utils::ClassifyErrorCode(result.error().code());
    if (error_class != utils::ErrorClass::kCorrupt) {
      SendFailure(res, result.error());
      return;
    }
    json response = ErrorBodyJson(error_class, result.error().message());
    response["filepath"] = *resolved;
    response["valid"] = false;
    SendJson(res, ErrorClassHttpStatus(error_class), response);
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *resolved);
  response["valid"] = true;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpInfo(const httplib::Request& req, httplib::Response& res) {
  auto filepath = ReadFilepathQuery(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }

  auto result = handlers::HandleDumpInfo(handler_context_->dump_dir, *filepath);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  // The structured handler returns a "key: value" block; surface the parsed
  // fields as JSON so callers get a typed shape rather than a raw text blob.
  const json info = DumpBlockToJson(*result);

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *filepath);
  response["info"] = info;
  SendJson(res, kHttpOk, response);
}

//
// Cache management handlers
//

void HttpServer::HandleCacheStats(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  if (handler_context_ == nullptr || handler_context_->cache_controller == nullptr) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Cache controller not initialized");
    return;
  }

  handlers::IntrospectionInputs inputs;
  handlers::GatherCacheInputs(*handler_context_, &inputs);
  json response = handlers::InfoRowsJson(handlers::InfoSection::kCache, handlers::kOnCacheStats, inputs);
  response["status"] = "ok";
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleCacheClear(const httplib::Request& req, httplib::Response& res) {
  auto* controller = (handler_context_ != nullptr) ? handler_context_->cache_controller : nullptr;
  if (controller == nullptr) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Cache controller not initialized");
    return;
  }

  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  // Get stats before clearing
  auto stats_before = controller->Cache().GetStatistics();
  uint64_t entries_before = stats_before.current_entries;
  auto clear_result = handlers::HandleCacheClear(*handler_context_);
  if (!clear_result) {
    SendFailure(res, clear_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["entries_removed"] = entries_before;

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleCacheEnable(const httplib::Request& req, httplib::Response& res) {
  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  auto enable_result = handlers::HandleCacheEnable(*handler_context_);
  if (!enable_result) {
    SendFailure(res, enable_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["enabled"] = true;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleCacheDisable(const httplib::Request& req, httplib::Response& res) {
  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  auto disable_result = handlers::HandleCacheDisable(*handler_context_);
  if (!disable_result) {
    SendFailure(res, disable_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["enabled"] = false;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpStatus(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  auto result = handlers::HandleDumpStatus(*handler_context_);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  // Same fields as the TCP DUMP STATUS block, typed by DumpBlockToJson.
  json response;
  response["status"] = "ok";
  response["snapshot"] = DumpBlockToJson(*result);
  SendJson(res, kHttpOk, response);
}

}  // namespace nvecd::server
