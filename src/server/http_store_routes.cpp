/**
 * @file http_store_routes.cpp
 * @brief HTTP routes that write to or search the stores
 */

#include <algorithm>
#include <string_view>

#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/http_body_parser.h"
#include "server/http_error_body.h"
#include "server/http_server.h"
#include "server/http_status.h"
#include "server/http_surface.h"
#include "server/refusals.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/write_admission.h"
#include "similarity/similarity_result.h"
#include "utils/structured_log.h"
#include "utils/wire_limits.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {

/// One failed item of a POST /events batch.
struct ItemFailure {
  utils::ErrorClass error_class = utils::ErrorClass::kInternal;
  std::string message;
};

ItemFailure ErrorFailure(const utils::Error& error) {
  return {utils::ClassifyErrorCode(error.code()), error.message()};
}

/**
 * @brief Admit a store write, refusing it before it waits on the snapshot gate
 *
 * The refusal is re-checked once admitted, as on TCP.
 *
 * @return true when admitted with @p access held; false with the refusal in @p refusal
 */
bool AdmitWrite(const HandlerContext* handler_context, CommandClass command, SnapshotCoordinator::AccessGuard* access,
                WriteAdmission* refusal) {
  if (WriteRefused(handler_context, command, refusal)) {
    return false;
  }
  if (handler_context == nullptr) {
    return true;
  }
  *access = handler_context->snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
  return !WriteRefused(handler_context, command, refusal);
}

}  // namespace

//
// nvecd-specific operation handlers
// These reuse the same stores, cache key components, and typed handlers as the
// TCP path so behavior stays consistent across surfaces.
//

void HttpServer::ApplyStoreWrite(httplib::Response& res, const Command& command, bool report_dimension) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  WriteAdmission refusal;
  if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
    SendRefusal(res, refusal);
    return;
  }

  auto outcome = ApplyWrite(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response;
  response["status"] = kStatusOk;
  if (report_dimension) {
    response["dimension"] = outcome->dimension;
  }
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleEvent(const httplib::Request& req, httplib::Response& res) {
  // The event type is not known before parsing: refuse what refuses every event, then judge the parsed one.
  if (RefuseWrite(res, CommandClass::kDeleteWrite)) {
    return;
  }

  auto body = ParseObjectBody(req.body);
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto parsed_command = ParseEventObject(*body);
  if (!parsed_command) {
    SendFailure(res, parsed_command.error());
    return;
  }
  Command command = std::move(*parsed_command);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
}

void HttpServer::HandleEvents(const httplib::Request& req, httplib::Response& res) {
  const auto refuse_whole = [&](utils::ErrorClass error_class, const std::string& message) {
    CountWholeRequestFailure(CommandType::kEvent);
    SendError(res, kHttpBadRequest, error_class, message);
  };

  // The event types are not known before parsing: refuse what refuses every event.
  if (RefuseWrite(res, CommandClass::kDeleteWrite)) {
    CountWholeRequestFailure(CommandType::kEvent);
    return;
  }

  auto body = ParseObjectBody(req.body);
  if (!body) {
    refuse_whole(utils::ClassifyErrorCode(body.error().code()), body.error().message());
    return;
  }
  if (auto fields = CheckFields(*body, {"events"}); !fields) {
    refuse_whole(utils::ClassifyErrorCode(fields.error().code()), fields.error().message());
    return;
  }
  const auto events_required = RequiredField(*body, "events");
  if (!events_required) {
    refuse_whole(utils::ClassifyErrorCode(events_required.error().code()), events_required.error().message());
    return;
  }
  const json* const events_field = *events_required;
  if (!events_field->is_array()) {
    refuse_whole(utils::ErrorClass::kArg, "Field 'events' must be an array");
    return;
  }
  if (events_field->size() > utils::kMaxEventBatch) {
    refuse_whole(utils::ErrorClass::kArg, "events accepts at most " + std::to_string(utils::kMaxEventBatch) +
                                              " items, got " + std::to_string(events_field->size()));
    return;
  }

  // One item is exactly one POST /event: its own state check, snapshot access and WAL record.
  const auto apply_item = [&](const json& item) -> std::optional<ItemFailure> {
    try {
      WriteAdmission item_refusal;
      if (WriteRefused(handler_context_, CommandClass::kDeleteWrite, &item_refusal)) {
        return ErrorFailure(item_refusal.error);
      }
      auto command = ParseEventObject(item);
      if (!command) {
        return ErrorFailure(command.error());
      }
      SnapshotCoordinator::AccessGuard snapshot_access;
      if (!AdmitWrite(handler_context_, CommandClassOf(*command), &snapshot_access, &item_refusal)) {
        return ErrorFailure(item_refusal.error);
      }
      auto outcome = ApplyWrite(*handler_context_, *command);
      if (!outcome) {
        return ErrorFailure(outcome.error());
      }
      return std::nullopt;
    } catch (const std::exception& e) {
      utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Type(utils::kLogException)
          .Field(utils::kLogFieldMethod, req.method)
          .Field(utils::kLogFieldRoute, req.path)
          .ClientIp(req.remote_addr)
          .Field(utils::kLogFieldError, e.what())
          .Error();
      return ErrorFailure(refusal::Internal());
    }
  };

  json results = json::array();
  size_t accepted = 0;
  for (const auto& item : *events_field) {
    CommandStatsScope item_scope(EffectiveStats(), CommandType::kEvent);
    const auto failure = apply_item(item);
    if (failure) {
      json failed = ErrorBodyJson(failure->error_class, failure->message);
      failed["status"] = kStatusError;
      results.push_back(std::move(failed));
      continue;
    }
    item_scope.MarkSucceeded();
    ++accepted;
    results.push_back(json::object({{"status", kStatusOk}}));
  }

  json response;
  response["status"] = kStatusOk;
  response["accepted"] = accepted;
  response["rejected"] = events_field->size() - accepted;
  response["results"] = std::move(results);
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleVecset(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kGrowthWrite)) {
    return;
  }

  auto body = ReadBody(req, {"id", "vector", "metadata"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  const auto vector_field = RequiredField(*body, "vector");
  if (!vector_field) {
    SendFailure(res, vector_field.error());
    return;
  }
  auto vector_result = ParseFiniteFloatVector(**vector_field);
  if (!vector_result) {
    SendFailure(res, vector_result.error());
    return;
  }
  Command command;
  command.type = CommandType::kVecset;
  command.id = std::move(*id);
  command.vector = std::move(vector_result.value());

  if (const auto metadata_field = body->find("metadata"); metadata_field != body->end()) {
    auto metadata_result = ParseMetadataJson(*metadata_field);
    if (!metadata_result) {
      SendFailure(res, metadata_result.error());
      return;
    }
    command.metadata = std::move(*metadata_result);
  }

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command, /*report_dimension=*/true);
}

void HttpServer::HandleIdOnlyWrite(const httplib::Request& req, httplib::Response& res, CommandType type,
                                   const char* field, IdentifierCheck validate, std::string Command::*target) {
  if (RefuseWrite(res, CommandClassOf(type, events::EventType::ADD))) {
    return;
  }

  auto body = ReadBody(req, {field});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto from_body = RequiredString(*body, field);
  if (!from_body) {
    SendFailure(res, from_body.error());
    return;
  }
  std::string identifier = std::move(*from_body);

  if (auto identifier_check = validate(identifier); !identifier_check) {
    SendFailure(res, identifier_check.error());
    return;
  }

  Command command;
  command.type = type;
  command.*target = std::move(identifier);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
}

void HttpServer::HandleVecdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kVecdel, "id", &ValidateItemId, &Command::id);
}

void HttpServer::HandleItemdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kItemdel, "id", &ValidateItemId, &Command::id);
}

void HttpServer::HandleCtxdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kCtxdel, "ctx", &ValidateContextId, &Command::ctx);
}

void HttpServer::HandleCtxget(const httplib::Request& req, httplib::Response& res) {
  // The states are a user's history; no intermediary may keep any answer of this route.
  res.set_header("Cache-Control", "no-store");

  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto query = ReadQuery(req.target, {"ctx"});
  if (!query) {
    SendFailure(res, query.error());
    return;
  }
  auto ctx = RequiredQueryParameter(*query, "ctx");
  if (!ctx) {
    SendFailure(res, ctx.error());
    return;
  }
  const std::string& context_id = *ctx;
  if (auto ctx_check = ValidateContextId(context_id); !ctx_check) {
    SendFailure(res, ctx_check.error());
    return;
  }

  auto states = ReadContextStates(*handler_context_, context_id);
  if (!states) {
    SendFailure(res, states.error());
    return;
  }

  json rows = json::array();
  for (const auto& state : *states) {
    json row;
    row["id"] = state.item_id;
    row["score"] = state.score;
    row["timestamp"] = state.timestamp;
    rows.push_back(std::move(row));
  }
  json response;
  response["status"] = kStatusOk;
  response["ctx"] = context_id;
  response["count"] = states->size();
  response["states"] = std::move(rows);
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleMetaset(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kGrowthWrite)) {
    return;
  }

  auto body = ReadBody(req, {"id", "metadata"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  if (auto id_check = ValidateItemId(*id); !id_check) {
    SendFailure(res, id_check.error());
    return;
  }
  const auto metadata_field = RequiredField(*body, "metadata");
  if (!metadata_field) {
    SendFailure(res, metadata_field.error());
    return;
  }
  auto metadata_result = ParseMetadataJson(**metadata_field);
  if (!metadata_result) {
    SendFailure(res, metadata_result.error());
    return;
  }

  Command command;
  command.type = CommandType::kMetaset;
  command.id = std::move(*id);
  command.metadata = std::move(*metadata_result);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
}

namespace {
/// Render one score breakdown with the shared score precision; a component the engine did not produce is omitted.
json ExplainJson(const similarity::ScoreBreakdown& breakdown) {
  json explain = json::object();
  ForEachExplainComponent(breakdown, [&explain](const char* name, float score) { explain[name] = RoundScore(score); });
  if (!breakdown.seeds.empty()) {
    explain["seeds"] = breakdown.seeds;
  }
  return explain;
}

/// Render search results with the shared score precision, so JSON scores match
/// the TCP surface. @p explain is empty or aligned with @p results; rows carry it when non-empty.
json SearchResultsJson(const std::vector<std::pair<std::string, float>>& results,
                       const std::vector<similarity::ScoreBreakdown>& explain) {
  assert(explain.empty() || explain.size() == results.size());
  json results_array = json::array();
  for (size_t i = 0; i < results.size(); ++i) {
    json item;
    item["id"] = results[i].first;
    item["score"] = RoundScore(results[i].second);
    if (!explain.empty()) {
      item["explain"] = ExplainJson(explain[i]);
    }
    results_array.push_back(item);
  }
  return results_array;
}

/// Response body of SIM, REC and TOP: status, count, mode and results.
json ModeSearchResponse(const SearchOutcome& outcome, std::string_view mode) {
  json response;
  response["status"] = kStatusOk;
  response["count"] = outcome.results.size();
  response["mode"] = mode;
  response["results"] = SearchResultsJson(outcome.results, outcome.explain);
  return response;
}
}  // namespace

void HttpServer::HandleSim(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, SearchBodyFields({"id", "top_k"}, command_table::kSimOptions));
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kSim;
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  if (auto id_check = ValidateItemId(*id); !id_check) {
    SendFailure(res, id_check.error());
    return;
  }
  command.id = std::move(*id);

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto mode = ModeField(*body, command); !mode) {
    SendFailure(res, mode.error());
    return;
  }

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  auto filter = FilterField(*body, command);
  if (!filter) {
    SendFailure(res, filter.error());
    return;
  }

  auto adaptive = OptionalBool(*body, "adaptive");
  if (!adaptive) {
    SendFailure(res, adaptive.error());
    return;
  }
  command.adaptive = *adaptive;

  if (auto ranking = RankingFields(*body, command); !ranking) {
    SendFailure(res, ranking.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  if (auto effect = OptionEffectFields(*body, command); !effect) {
    SendFailure(res, effect.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, ReportedSearchMode(command));
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleSimv(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, SearchBodyFields({"vector", "top_k"}, command_table::kSimvOptions));
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kSimv;
  const auto vector_field = RequiredField(*body, "vector");
  if (!vector_field) {
    SendFailure(res, vector_field.error());
    return;
  }

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  auto vector_result = ParseFiniteFloatVector(**vector_field);
  if (!vector_result) {
    SendFailure(res, vector_result.error());
    return;
  }
  command.vector = std::move(vector_result.value());

  auto filter = FilterField(*body, command);
  if (!filter) {
    SendFailure(res, filter.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, ReportedSearchMode(command));
  response["dimension"] = command.vector.size();
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleRec(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, SearchBodyFields({"ctx", "top_k"}, command_table::kRecOptions));
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kRec;
  auto ctx = RequiredString(*body, "ctx");
  if (!ctx) {
    SendFailure(res, ctx.error());
    return;
  }
  if (auto ctx_check = ValidateContextId(*ctx); !ctx_check) {
    SendFailure(res, ctx_check.error());
    return;
  }
  command.ctx = std::move(*ctx);

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto mode = ModeField(*body, command); !mode) {
    SendFailure(res, mode.error());
    return;
  }

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  if (auto filter = FilterField(*body, command); !filter) {
    SendFailure(res, filter.error());
    return;
  }

  auto adaptive = OptionalBool(*body, "adaptive");
  if (!adaptive) {
    SendFailure(res, adaptive.error());
    return;
  }
  command.adaptive = *adaptive;

  if (auto seeds = SeedsField(*body, command); !seeds) {
    SendFailure(res, seeds.error());
    return;
  }

  auto exclude_seen = OptionalBool(*body, "exclude_seen");
  if (!exclude_seen) {
    SendFailure(res, exclude_seen.error());
    return;
  }
  command.exclude_seen = exclude_seen->value_or(true);

  if (auto ranking = RankingFields(*body, command); !ranking) {
    SendFailure(res, ranking.error());
    return;
  }

  if (auto explore = ExploreField(*body, command); !explore) {
    SendFailure(res, explore.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  if (auto effect = OptionEffectFields(*body, command); !effect) {
    SendFailure(res, effect.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, ReportedSearchMode(command));
  // The key follows the request, not the rows: an explore with no explored row still answers [].
  if (command.explore.has_value()) {
    response["explored"] = SearchResultsJson(outcome->explored, {});
  }
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleTop(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, SearchBodyFields({"top_k"}, command_table::kTopOptions));
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kTop;
  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto filter = FilterField(*body, command); !filter) {
    SendFailure(res, filter.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, ReportedSearchMode(command));
  SendJson(res, kHttpOk, response);
}

}  // namespace nvecd::server
