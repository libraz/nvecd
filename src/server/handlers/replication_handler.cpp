/**
 * @file replication_handler.cpp
 * @brief REPLICATION commands shared by the TCP and HTTP surfaces
 */

#include "server/handlers/replication_handler.h"

#include <charconv>
#include <limits>
#include <optional>
#include <sstream>
#include <system_error>

#include "config/config.h"
#include "server/handlers/info_handler.h"
#include "server/http_body_parser.h"
#include "server/http_status.h"
#include "server/refusals.h"
#include "utils/response_words.h"

namespace nvecd::server::handlers {

namespace {

using json = nlohmann::json;
using replication::ControlError;
using replication::ControlResult;
using replication::Endpoint;

constexpr char kPrintableAsciiFirst = 0x21;
constexpr char kPrintableAsciiLast = 0x7E;

/// Decimal digits only, read as 64 bits; nullopt for a sign, any other character or overflow.
std::optional<uint64_t> ParseDecimal(const std::string& text) {
  uint64_t value = 0;
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (text.empty() || ec != std::errc() || ptr != end) {
    return std::nullopt;
  }
  return value;
}

/// A JSON non-negative integer; nullopt for any other type, a negative or a fraction.
std::optional<uint64_t> JsonUnsigned(const json& value) {
  if (!value.is_number_unsigned()) {
    return std::nullopt;
  }
  return value.get<uint64_t>();
}

/// @p value read from @p given, accepted in 1..65535.
utils::Expected<uint16_t, utils::Error> PortFrom(std::optional<uint64_t> value, const std::string& given) {
  constexpr uint16_t kMaxPort = std::numeric_limits<uint16_t>::max();
  if (!value.has_value() || *value < 1 || *value > kMaxPort) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                         config::InvalidRangeText("port", given, "1", std::to_string(kMaxPort))));
  }
  return static_cast<uint16_t>(*value);
}

/// @p value read from @p given, accepted in 1..kMaxHandoverTimeoutMs.
utils::Expected<uint32_t, utils::Error> TimeoutFrom(std::optional<uint64_t> value, const std::string& given) {
  if (!value.has_value() || *value < 1 || *value > kMaxHandoverTimeoutMs) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                         config::InvalidRangeText("timeout_ms", given, "1", std::to_string(kMaxHandoverTimeoutMs))));
  }
  return static_cast<uint32_t>(*value);
}

/// The missing-field error every HTTP route sends; @p field must be absent from @p body.
utils::Error MissingField(const json& body, const char* field) {
  return RequiredString(body, field).error();
}

ControlResult NotEnabled() {
  ControlResult result;
  result.error = ControlError::kNotEnabled;
  return result;
}

/// Error code of a failed control call: a bad target is ARG, a refusal is CONFLICT, an unreachable peer INTERNAL.
utils::ErrorCode ControlFailureCode(ControlError error) {
  switch (error) {
    case ControlError::kSelf:
      return utils::ErrorCode::kInvalidArgument;
    case ControlError::kNotEnabled:
    case ControlError::kBusy:
    case ControlError::kInvalidState:
    case ControlError::kRefused:
    case ControlError::kRejected:
      return utils::ErrorCode::kReplicationRoleConflict;
    case ControlError::kShuttingDown:
      return utils::ErrorCode::kServerShuttingDown;
    case ControlError::kCannotConnect:
    case ControlError::kTimeout:
    case ControlError::kUnresolved:
    case ControlError::kNone:
      break;
  }
  return utils::ErrorCode::kInternalError;
}

utils::Error ControlFailure(const ControlResult& result) {
  return utils::MakeError(ControlFailureCode(result.error), ControlErrorMessage(result));
}

ReplicationHttpReply HttpError(int status, utils::ErrorCode code, const std::string& message) {
  return {status, json{{"error", message}, {"code", utils::ErrorClassToken(utils::ClassifyErrorCode(code))}}};
}

ReplicationHttpReply HttpBadRequest(const utils::Error& error) {
  return HttpError(kHttpBadRequest, error.code(), error.message());
}

json OkResponse() {
  json response;
  response["status"] = "ok";
  return response;
}

/// A peer as an HTTP reply spells it.
json EndpointJson(const std::string& host, uint16_t port) {
  return json{{"host", host}, {"port", port}};
}

const char* BoolWord(bool value) {
  return value ? "true" : "false";
}

ReplicationHttpReply HttpControlError(const ControlResult& result) {
  return HttpError(ControlErrorHttpStatus(result.error), ControlFailureCode(result.error), ControlErrorMessage(result));
}

/// Read a required integer field of an HTTP body through @p check; an error echoes the member as JSON.
template <typename T>
utils::Expected<T, utils::Error> IntegerField(const json& body, const char* field,
                                              utils::Expected<T, utils::Error> (*check)(std::optional<uint64_t>,
                                                                                        const std::string&)) {
  const auto it = body.find(field);
  if (it == body.end()) {
    return utils::MakeUnexpected(MissingField(body, field));
  }
  return check(JsonUnsigned(*it), it->dump());
}

/// Host and port of an HTTP body, validated as on TCP.
struct HttpTarget {
  std::string host;
  uint16_t port = 0;
};

utils::Expected<HttpTarget, utils::Error> TargetFields(const json& body) {
  auto host = RequiredString(body, "host");
  if (!host) {
    return utils::MakeUnexpected(host.error());
  }
  if (auto valid = ValidateReplicationHost(*host); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  auto port = IntegerField<uint16_t>(body, "port", &PortFrom);
  if (!port) {
    return utils::MakeUnexpected(port.error());
  }
  return HttpTarget{std::move(*host), *port};
}

/// Host and port of a TCP command, validated in that order; returns the port.
utils::Expected<uint16_t, utils::Error> ParseTarget(const std::string& host, const std::string& port) {
  if (auto valid = ValidateReplicationHost(host); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  return ParseReplicationPort(port);
}

}  // namespace

utils::Expected<void, utils::Error> ValidateReplicationHost(const std::string& host) {
  bool valid = !host.empty() && host.size() <= kMaxReplicationHostBytes;
  for (const char byte : host) {
    valid = valid && byte >= kPrintableAsciiFirst && byte <= kPrintableAsciiLast;
  }
  if (!valid) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "Invalid host: " + host + " (must be 1 to " +
                                                                        std::to_string(kMaxReplicationHostBytes) +
                                                                        " printable ASCII bytes)"));
  }
  return {};
}

utils::Expected<uint16_t, utils::Error> ParseReplicationPort(const std::string& text) {
  return PortFrom(ParseDecimal(text), text);
}

utils::Expected<uint32_t, utils::Error> ParseReplicationTimeout(const std::string& text) {
  return TimeoutFrom(ParseDecimal(text), text);
}

std::string FormatReplicationSection(const replication::ReplicationStatus& status) {
  std::ostringstream oss;
  oss << "# Replication\n";
  oss << "role: " << status.role << "\n";
  oss << "replication_history_id: " << status.replication_history_id << "\n";
  oss << "wal_sequence: " << status.wal_sequence << "\n";
  oss << "wal_durable_sequence: " << status.wal_durable_sequence << "\n";
  oss << "replication_source: " << status.replication_source << "\n";
  oss << "replication_link_state: " << status.replication_link_state << "\n";
  oss << "replication_applied_sequence: " << status.replication_applied_sequence << "\n";
  oss << "replication_lag_records: " << status.replication_lag_records << "\n";
  oss << "replication_lag_ms: " << status.replication_lag_ms << "\n";
  oss << "replication_replicas: " << status.replication_replicas << "\n";
  oss << "replication_config_mismatch: " << status.replication_config_mismatch << "\n";
  oss << "replication_records_skipped: " << status.replication_records_skipped << "\n";
  oss << "replication_full_syncs: " << status.replication_full_syncs << "\n";
  oss << "replication_handover_state: " << status.replication_handover_state << "\n";
  oss << "replication_last_handover_result: " << status.replication_last_handover_result << "\n";
  for (size_t i = 0; i < status.replicas.size(); ++i) {
    const auto& replica = status.replicas[i];
    oss << "replica" << i << ": addr=" << replica.addr << ",state=" << replica.state
        << ",acked_sequence=" << replica.acked_sequence << ",lag_records=" << replica.lag_records
        << ",lag_ms=" << replica.lag_ms << "\n";
  }
  return oss.str();
}

json ReplicationStatusJson(const replication::ReplicationStatus& status) {
  json body;
  body["role"] = status.role;
  body["replication_history_id"] = status.replication_history_id;
  body["wal_sequence"] = status.wal_sequence;
  body["wal_durable_sequence"] = status.wal_durable_sequence;
  body["replication_source"] = status.replication_source;
  body["replication_link_state"] = status.replication_link_state;
  body["replication_applied_sequence"] = status.replication_applied_sequence;
  body["replication_lag_records"] = status.replication_lag_records;
  body["replication_lag_ms"] = status.replication_lag_ms;
  body["replication_replicas"] = status.replication_replicas;
  body["replication_config_mismatch"] = status.replication_config_mismatch;
  body["replication_records_skipped"] = status.replication_records_skipped;
  body["replication_full_syncs"] = status.replication_full_syncs;
  body["replication_handover_state"] = status.replication_handover_state;
  body["replication_last_handover_result"] = status.replication_last_handover_result;
  body["replicas"] = json::array();
  for (const auto& replica : status.replicas) {
    body["replicas"].push_back({{"addr", replica.addr},
                                {"state", replica.state},
                                {"acked_sequence", replica.acked_sequence},
                                {"lag_records", replica.lag_records},
                                {"lag_ms", replica.lag_ms}});
  }
  return body;
}

std::string ControlErrorMessage(const ControlResult& result) {
  std::string error_msg;
  switch (result.error) {
    case ControlError::kNotEnabled:
      error_msg = "replication is not enabled";
      break;
    case ControlError::kBusy:
      error_msg = "role change in progress";
      break;
    // The state table has one wording per refused state; the manager, which knows the state, words it.
    case ControlError::kInvalidState:
      error_msg = result.detail;
      break;
    case ControlError::kCannotConnect:
      error_msg = "cannot connect: " + result.detail;
      break;
    case ControlError::kRefused:
      error_msg = "follow refused: " + result.detail;
      break;
    case ControlError::kSelf:
      error_msg = "cannot follow self";
      break;
    case ControlError::kTimeout:
      error_msg = "handover timed out; still primary";
      break;
    case ControlError::kRejected:
      error_msg = "handover rejected: " + result.detail + "; still primary";
      break;
    case ControlError::kUnresolved:
      error_msg = "handover unresolved; this node is now a replica";
      break;
    case ControlError::kShuttingDown:
      error_msg = refusal::ShuttingDown().message();
      break;
    case ControlError::kNone:
      break;
  }
  return error_msg;
}

int ControlErrorHttpStatus(ControlError error) {
  switch (error) {
    case ControlError::kNotEnabled:
    case ControlError::kBusy:
    case ControlError::kInvalidState:
    case ControlError::kRefused:
    case ControlError::kRejected:
      return kHttpConflict;
    case ControlError::kCannotConnect:
      return kHttpBadGateway;
    case ControlError::kSelf:
      return kHttpBadRequest;
    case ControlError::kTimeout:
    case ControlError::kUnresolved:
      return kHttpGatewayTimeout;
    case ControlError::kShuttingDown:
      return kHttpServiceUnavailable;
    case ControlError::kNone:
      break;
  }
  return kHttpOk;
}

utils::Expected<std::string, utils::Error> HandleReplicationStatus(const HandlerContext& ctx) {
  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyReplicationStatus << "\n\n"
      << FormatReplicationSection(GatherReplicationStatus(ctx)) << utils::kEndLine << "\r\n";
  return oss.str();
}

utils::Expected<std::string, utils::Error> HandleReplicationFollow(HandlerContext& ctx, const std::string& host,
                                                                   const std::string& port, bool discard) {
  auto parsed_port = ParseTarget(host, port);
  if (!parsed_port) {
    return utils::MakeUnexpected(parsed_port.error());
  }
  if (ctx.replication == nullptr) {
    return utils::MakeUnexpected(ControlFailure(NotEnabled()));
  }
  const ControlResult result = ctx.replication->Follow(host, *parsed_port, discard);
  if (result.error != ControlError::kNone) {
    return utils::MakeUnexpected(ControlFailure(result));
  }
  return "OK REPLICATION_FOLLOWING source=" + Endpoint(host, *parsed_port) + " sync=" + result.detail + "\r\n";
}

utils::Expected<std::string, utils::Error> HandleReplicationPromote(HandlerContext& ctx, bool force) {
  if (ctx.replication == nullptr) {
    return utils::MakeUnexpected(ControlFailure(NotEnabled()));
  }
  const ControlResult result = ctx.replication->Promote(force);
  if (result.error != ControlError::kNone) {
    return utils::MakeUnexpected(ControlFailure(result));
  }
  return "OK REPLICATION_PROMOTED replication_history_id=" + result.detail +
         " first_sequence=" + std::to_string(result.sequence) + "\r\n";
}

utils::Expected<std::string, utils::Error> HandleReplicationHandover(HandlerContext& ctx, const std::string& host,
                                                                     const std::string& port,
                                                                     const std::string& timeout_ms) {
  auto parsed_port = ParseTarget(host, port);
  if (!parsed_port) {
    return utils::MakeUnexpected(parsed_port.error());
  }
  auto parsed_timeout = ParseReplicationTimeout(timeout_ms);
  if (!parsed_timeout) {
    return utils::MakeUnexpected(parsed_timeout.error());
  }
  if (ctx.replication == nullptr) {
    return utils::MakeUnexpected(ControlFailure(NotEnabled()));
  }
  const ControlResult result = ctx.replication->Handover(host, *parsed_port, *parsed_timeout);
  if (result.error != ControlError::kNone) {
    return utils::MakeUnexpected(ControlFailure(result));
  }
  return "OK REPLICATION_HANDED_OVER final_sequence=" + std::to_string(result.sequence) +
         " primary=" + Endpoint(host, *parsed_port) + " follow_blocked=" + BoolWord(result.follow_version_blocked) +
         "\r\n";
}

ReplicationHttpReply HandleReplicationStatusHttp(const HandlerContext& ctx) {
  json response = OkResponse();
  response.update(ReplicationStatusJson(GatherReplicationStatus(ctx)));
  return {kHttpOk, response};
}

ReplicationHttpReply HandleReplicationFollowHttp(HandlerContext& ctx, const std::string& body) {
  auto parsed = ParseObjectBody(body);
  if (!parsed) {
    return HttpBadRequest(parsed.error());
  }
  if (auto fields = CheckFields(*parsed, {"host", "port", "discard"}); !fields) {
    return HttpBadRequest(fields.error());
  }
  auto target = TargetFields(*parsed);
  if (!target) {
    return HttpBadRequest(target.error());
  }
  auto discard = OptionalBool(*parsed, "discard");
  if (!discard) {
    return HttpBadRequest(discard.error());
  }
  if (ctx.replication == nullptr) {
    return HttpControlError(NotEnabled());
  }
  const ControlResult result = ctx.replication->Follow(target->host, target->port, discard->value_or(false));
  if (result.error != ControlError::kNone) {
    return HttpControlError(result);
  }
  json response = OkResponse();
  response["source"] = EndpointJson(target->host, target->port);
  response["sync"] = result.detail;
  return {kHttpOk, std::move(response)};
}

ReplicationHttpReply HandleReplicationPromoteHttp(HandlerContext& ctx, const std::string& body) {
  auto parsed = ParseObjectBody(body, /*allow_empty=*/true);
  if (!parsed) {
    return HttpBadRequest(parsed.error());
  }
  if (auto fields = CheckFields(*parsed, {"force"}); !fields) {
    return HttpBadRequest(fields.error());
  }
  auto force = OptionalBool(*parsed, "force");
  if (!force) {
    return HttpBadRequest(force.error());
  }
  if (ctx.replication == nullptr) {
    return HttpControlError(NotEnabled());
  }
  const ControlResult result = ctx.replication->Promote(force->value_or(false));
  if (result.error != ControlError::kNone) {
    return HttpControlError(result);
  }
  json response = OkResponse();
  response["replication_history_id"] = result.detail;
  response["first_sequence"] = result.sequence;
  return {kHttpOk, std::move(response)};
}

ReplicationHttpReply HandleReplicationHandoverHttp(HandlerContext& ctx, const std::string& body) {
  auto parsed = ParseObjectBody(body);
  if (!parsed) {
    return HttpBadRequest(parsed.error());
  }
  if (auto fields = CheckFields(*parsed, {"host", "port", "timeout_ms"}); !fields) {
    return HttpBadRequest(fields.error());
  }
  auto target = TargetFields(*parsed);
  if (!target) {
    return HttpBadRequest(target.error());
  }
  auto timeout = IntegerField<uint32_t>(*parsed, "timeout_ms", &TimeoutFrom);
  if (!timeout) {
    return HttpBadRequest(timeout.error());
  }
  if (ctx.replication == nullptr) {
    return HttpControlError(NotEnabled());
  }
  const ControlResult result = ctx.replication->Handover(target->host, target->port, *timeout);
  if (result.error != ControlError::kNone) {
    return HttpControlError(result);
  }
  json response = OkResponse();
  response["final_sequence"] = result.sequence;
  response["primary"] = EndpointJson(target->host, target->port);
  response["follow_blocked"] = result.follow_version_blocked;
  return {kHttpOk, std::move(response)};
}

}  // namespace nvecd::server::handlers
