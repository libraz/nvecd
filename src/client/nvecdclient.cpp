/**
 * @file nvecdclient.cpp
 * @brief Implementation of nvecd client library
 *
 * Local argument checks mirror the server's rules and reuse its TCP texts, so a
 * request refused here reads the same as the server's refusal would. Server
 * error lines are mapped to client::ErrorCode through their class token.
 */

#include "client/nvecdclient.h"

#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "client/metaset_wire.h"
#include "client/protocol_transport.h"
#include "events/id_validation.h"
#include "utils/error_class.h"
#include "utils/expected.h"
#include "utils/fd_guard.h"
#include "utils/quoted_value.h"
#include "utils/response_words.h"
#include "utils/wire_limits.h"

namespace nvecd::client {

namespace {

// A 9-digit decimal mantissa uniquely identifies any float, so vectors parse back to the same value.
constexpr int kFloatRoundTripPrecision = 9;

// Read-only retry backoff: doubles from the first value up to the cap.
constexpr std::chrono::milliseconds kReadOnlyRetryFirstBackoff{50};
constexpr std::chrono::milliseconds kReadOnlyRetryMaxBackoff{500};

// Characters the server reads as filter syntax; no metadata key or diversify field may hold one.
constexpr std::string_view kFilterSyntaxCharacters = ",:=<>!";

// Identifier labels the server's own messages use.
constexpr const char* kContextLabel = "Context";
constexpr const char* kItemLabel = "ID";

utils::Unexpected<Error> Fail(ErrorCode code, std::string message) {
  return utils::MakeUnexpected(Error(code, std::move(message)));
}

/// Failure result for a request the client refuses to send.
utils::Unexpected<Error> InvalidArgument(std::string message) {
  return Fail(ErrorCode::kInvalidClientArgument, std::move(message));
}

utils::Unexpected<Error> ProtocolError(std::string message) {
  return Fail(ErrorCode::kProtocolError, std::move(message));
}

/// The client code of a server error class.
ErrorCode CodeForClass(utils::ErrorClass error_class) {
  switch (error_class) {
    case utils::ErrorClass::kArg:
      return ErrorCode::kArg;
    case utils::ErrorClass::kSyntax:
      return ErrorCode::kSyntax;
    case utils::ErrorClass::kNotFound:
      return ErrorCode::kNotFound;
    case utils::ErrorClass::kGone:
      return ErrorCode::kGone;
    case utils::ErrorClass::kNoAuth:
      return ErrorCode::kNoAuth;
    case utils::ErrorClass::kWrongPass:
      return ErrorCode::kWrongPass;
    case utils::ErrorClass::kNoPerm:
      return ErrorCode::kNoPerm;
    case utils::ErrorClass::kConflict:
      return ErrorCode::kConflict;
    case utils::ErrorClass::kSnapshotBusy:
      return ErrorCode::kSnapshotBusy;
    case utils::ErrorClass::kCorrupt:
      return ErrorCode::kCorrupt;
    case utils::ErrorClass::kTooLarge:
      return ErrorCode::kTooLarge;
    case utils::ErrorClass::kRateLimit:
      return ErrorCode::kRateLimit;
    case utils::ErrorClass::kLoading:
      return ErrorCode::kLoading;
    case utils::ErrorClass::kReadOnly:
      return ErrorCode::kReadOnly;
    case utils::ErrorClass::kPersistence:
      return ErrorCode::kPersistence;
    case utils::ErrorClass::kNoMemory:
      return ErrorCode::kNoMemory;
    case utils::ErrorClass::kServerBusy:
      return ErrorCode::kServerBusy;
    case utils::ErrorClass::kShutdown:
      return ErrorCode::kShutdown;
    case utils::ErrorClass::kInternal:
      return ErrorCode::kInternal;
  }
  return ErrorCode::kInternal;
}

/// The class token of an error reply: the first word after "ERROR ".
std::string_view ErrorToken(std::string_view response) {
  const std::string_view body = transport::ErrorBody(response);
  return body.substr(0, body.find(' '));
}

/**
 * @brief The Error an error reply stands for
 *
 * A known class token gives its code and the text after the token; any other
 * first word gives kUnknownServerError with the whole body and the word as context.
 */
Error ServerError(std::string_view response) {
  const std::string_view body = transport::ErrorBody(response);
  const std::string_view token = ErrorToken(response);
  if (const auto error_class = utils::ErrorClassFromToken(token)) {
    const std::string_view text = token.size() < body.size() ? body.substr(token.size() + 1) : std::string_view();
    return Error(CodeForClass(*error_class), std::string(text));
  }
  return Error(ErrorCode::kUnknownServerError, std::string(body), std::string(token));
}

/// A READONLY refusal clears by waiting; LOADING, PERSISTENCE and every other class are not retried.
bool IsRetryableRefusal(const std::string& response) {
  return transport::IsErrorResponse(response) &&
         ErrorToken(response) == utils::ErrorClassToken(utils::ErrorClass::kReadOnly);
}

/// Success only for a reply whose status token is "OK".
utils::Expected<void, Error> CheckOkResponse(const std::string& response) {
  if (!transport::HasResponsePrefixToken(response, "OK")) {
    return ProtocolError("Unexpected response: " + response);
  }
  return {};
}

/// Success only when the reply is the one UpdateDebugMode latches on, so a reconnect restores the confirmed state.
utils::Expected<void, Error> CheckDebugToggleResponse(const std::string& response, std::string_view confirmed) {
  if (auto ok = CheckOkResponse(response); !ok) {
    return ok;
  }
  if (response != confirmed) {
    return ProtocolError("Unexpected response: " + response);
  }
  return {};
}

/// Create a command stream that emits ASCII numbers at round-trip float precision.
std::ostringstream MakeCommandStream() {
  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << std::setprecision(kFloatRoundTripPrecision);
  return oss;
}

/// The server's identifier rule and text for @p label ("Context" or "ID").
std::optional<std::string> ValidateId(const std::string& value, const char* label) {
  if (auto valid = events::ValidateIdentifier(label, value); !valid) {
    return valid.error().message();
  }
  return std::nullopt;
}

/// The server's filepath rule for DUMP commands.
std::optional<std::string> ValidateFilepath(const std::string& filepath) {
  if (!utils::IsSingleToken(filepath)) {
    return std::string("Invalid filepath: must not contain whitespace or control characters");
  }
  return std::nullopt;
}

const char* EventTypeWord(EventType type) {
  switch (type) {
    case EventType::kAdd:
      return "ADD";
    case EventType::kSet:
      return "SET";
    case EventType::kDel:
      return "DEL";
  }
  return "ADD";
}

/// The server's arity text for an EVENT of @p type given with the wrong number of arguments.
const char* EventArityText(EventType type) {
  switch (type) {
    case EventType::kAdd:
      return "EVENT ADD requires 4-5 arguments: <ctx> ADD <id> <score> [timestamp=<value>]";
    case EventType::kSet:
      return "EVENT SET requires 4-5 arguments: <ctx> SET <id> <score> [timestamp=<value>]";
    case EventType::kDel:
      return "EVENT DEL requires 3-4 arguments: <ctx> DEL <id> [timestamp=<value>]";
  }
  return "";
}

const char* ModeWord(SearchMode mode) {
  switch (mode) {
    case SearchMode::kEvents:
      return "events";
    case SearchMode::kVectors:
      return "vectors";
    case SearchMode::kFusion:
      return "fusion";
  }
  return "fusion";
}

const char* EventsNormWord(EventsNorm norm) {
  switch (norm) {
    case EventsNorm::kNone:
      return "none";
    case EventsNorm::kPopularity:
      return "popularity";
  }
  return "none";
}

const char* FusionMethodWord(FusionMethod method) {
  switch (method) {
    case FusionMethod::kLinear:
      return "linear";
    case FusionMethod::kRrf:
      return "rrf";
  }
  return "linear";
}

/// The server's no-effect rule: an option the effective mode ignores is refused.
std::optional<std::string> ValidateOptionEffect(SearchMode mode, const SimOptions& options) {
  if (options.adaptive.has_value() && mode != SearchMode::kFusion) {
    return std::string("adaptive= applies only to mode=fusion");
  }
  if (options.events_norm.has_value() && mode == SearchMode::kVectors) {
    return std::string("events_norm= applies only to mode=events or mode=fusion");
  }
  if (options.fusion_method.has_value() && mode != SearchMode::kFusion) {
    return std::string("fusion_method= applies only to mode=fusion");
  }
  return std::nullopt;
}

/// Exclude elements and the diversify field, held to the server's rules and texts.
std::optional<std::string> ValidateFilterOptions(const FilterOptions& options) {
  for (const auto& id : options.exclude) {
    if (id.empty()) {
      return std::string("exclude contains an empty ID");
    }
    if (auto error = ValidateId(id, kItemLabel)) {
      return error;
    }
  }
  if (options.diversify.has_value()) {
    const std::string& field = options.diversify->field;
    if (field.empty() || !utils::IsSingleToken(field) ||
        field.find_first_of(kFilterSyntaxCharacters) != std::string::npos) {
      return "Invalid diversify value: " + field + ":" + std::to_string(options.diversify->limit) +
             " (expected <field>:<n>)";
    }
  }
  return std::nullopt;
}

void AppendOnOff(std::ostringstream& cmd, std::string_view name, const std::optional<bool>& value) {
  if (value.has_value()) {
    cmd << ' ' << name << '=' << (*value ? "on" : "off");
  }
}

void AppendFilter(std::ostringstream& cmd, const FilterOptions& options) {
  if (!options.filter.empty()) {
    cmd << " filter=" << options.filter;
  }
}

void AppendMinScore(std::ostringstream& cmd, const SimvOptions& options) {
  if (options.min_score.has_value()) {
    cmd << " min_score=" << *options.min_score;
  }
}

/// exclude= and diversify=; an exclude element is quoted when the list syntax needs it.
void AppendExcludeAndDiversify(std::ostringstream& cmd, const FilterOptions& options) {
  if (!options.exclude.empty()) {
    cmd << " exclude=";
    for (size_t index = 0; index < options.exclude.size(); ++index) {
      const std::string& id = options.exclude[index];
      cmd << (index == 0 ? "" : "|") << (utils::NeedsQuoting(id) ? utils::QuoteValue(id) : id);
    }
  }
  if (options.diversify.has_value()) {
    cmd << " diversify=" << options.diversify->field << ':' << options.diversify->limit;
  }
}

/// explain=, events_norm= and fusion_method=.
void AppendRankingOptions(std::ostringstream& cmd, const SimOptions& options) {
  if (options.explain) {
    cmd << " explain=on";
  }
  if (options.events_norm.has_value()) {
    cmd << " events_norm=" << EventsNormWord(*options.events_norm);
  }
  if (options.fusion_method.has_value()) {
    cmd << " fusion_method=" << FusionMethodWord(*options.fusion_method);
  }
}

/**
 * @brief Replace zero-valued tuning fields with their defaults.
 *
 * A zero timeout would mean "block forever" and a zero buffer would make
 * recv() return 0 as if the peer had closed, so zero is read as "unset" on
 * every surface that builds a client, the C wrapper included.
 */
ClientConfig WithDefaults(ClientConfig config) {
  const ClientConfig defaults;
  config.timeout_ms = config.timeout_ms != 0 ? config.timeout_ms : defaults.timeout_ms;
  config.recv_buffer_bytes = config.recv_buffer_bytes != 0 ? config.recv_buffer_bytes : defaults.recv_buffer_bytes;
  return config;
}

/// Split "key: value" into its parts; false when the line has no colon.
bool SplitFieldLine(std::string_view line, std::string_view& key, std::string_view& value) {
  const size_t colon = line.find(':');
  if (colon == std::string_view::npos) {
    return false;
  }
  key = line.substr(0, colon);
  value = line.substr(colon + 1);
  while (!value.empty() && value.front() == ' ') {
    value.remove_prefix(1);
  }
  return true;
}

/**
 * @brief Visit each "key: value" line of an "OK <word>" ... "END" reply
 *
 * @return false when the header, a line or the END framing is malformed, or @p visit returns false
 */
template <typename Visit>
bool ForEachReplyField(std::string_view response, std::string_view word, Visit visit) {
  std::string_view line;
  size_t next = 0;
  if (!transport::ReadResponseLine(response, 0, line, next)) {
    return false;
  }
  std::string_view header = line;
  if (transport::NextToken(header) != "OK" || transport::NextToken(header) != word ||
      !transport::NextToken(header).empty()) {
    return false;
  }
  while (transport::ReadResponseLine(response, next, line, next)) {
    if (line == utils::kEndLine) {
      return next == response.size();
    }
    if (line.empty() || line.front() == '#') {
      continue;
    }
    std::string_view key;
    std::string_view value;
    if (!SplitFieldLine(line, key, value) || !visit(key, value)) {
      return false;
    }
  }
  return false;
}

bool ParseFlag(std::string_view text, bool& out) {
  if (text == "1" || text == "0") {
    out = text == "1";
    return true;
  }
  return false;
}

template <typename T>
bool ParseInto(std::string_view text, T& out) {
  const auto value = transport::ParseNumber<T>(text);
  if (value) {
    out = *value;
  }
  return value.has_value();
}

/// Read one "# EXPLAIN" row: "<id> <component>=<value> ... [seeds=<id>|...]".
std::optional<Explain> ParseExplainRow(std::string_view row) {
  Explain explain;
  std::string_view rest = row;
  const std::string_view id = transport::NextToken(rest);
  if (id.empty()) {
    return std::nullopt;
  }
  explain.id = std::string(id);
  auto seeds = transport::ExplainRowSeeds(row);
  if (!seeds) {
    return std::nullopt;
  }
  explain.seeds = std::move(*seeds);

  constexpr std::string_view kSeedsField = " seeds=";
  const size_t seeds_at = row.find(kSeedsField, id.size());
  std::string_view components =
      row.substr(id.size(), seeds_at == std::string_view::npos ? seeds_at : seeds_at - id.size());
  for (std::string_view token = transport::NextToken(components); !token.empty();
       token = transport::NextToken(components)) {
    const size_t equals = token.find('=');
    if (equals == std::string_view::npos) {
      return std::nullopt;
    }
    const std::string_view name = token.substr(0, equals);
    const auto value = transport::ParseNumber<float>(token.substr(equals + 1));
    if (!value) {
      return std::nullopt;
    }
    if (name == "event_score") {
      explain.event_score = *value;
    } else if (name == "event_score_normalized") {
      explain.event_score_normalized = *value;
    } else if (name == "vector_score") {
      explain.vector_score = *value;
    } else if (name == "vector_score_normalized") {
      explain.vector_score_normalized = *value;
    } else if (name == "event_weight") {
      explain.event_weight = *value;
    } else if (name == "vector_weight") {
      explain.vector_weight = *value;
    }
  }
  return explain;
}

/// Read a "# DEBUG <n>" block of "key: value" lines.
std::optional<DebugInfo> ParseDebugBlock(std::string_view block) {
  DebugInfo debug;
  std::string_view line;
  size_t next = 0;
  if (!transport::ReadResponseLine(block, 0, line, next)) {
    return std::nullopt;
  }
  while (transport::ReadResponseLine(block, next, line, next)) {
    std::string_view key;
    std::string_view value;
    if (!SplitFieldLine(line, key, value)) {
      return std::nullopt;
    }
    bool parsed = true;
    if (key == "mode") {
      debug.mode = std::string(value);
    } else if (key == "query_time_us") {
      parsed = ParseInto(value, debug.query_time_us);
    } else if (key == "candidates") {
      parsed = ParseInto(value, debug.candidates);
    } else if (key == "results") {
      parsed = ParseInto(value, debug.results);
    }
    if (!parsed) {
      return std::nullopt;
    }
  }
  return debug;
}

utils::Expected<SearchResponse, Error> ParseSearchReply(std::string_view response) {
  const auto malformed = []() { return ProtocolError("Unexpected search response format"); };
  auto parsed = transport::ParseSearchResponse(response);
  if (!parsed) {
    return malformed();
  }

  SearchResponse result;
  result.results.reserve(parsed->results.size());
  for (auto& item : parsed->results) {
    result.results.push_back({std::move(item.id), item.score});
  }
  result.explain.reserve(parsed->explain.size());
  for (const std::string_view row : parsed->explain) {
    auto explain = ParseExplainRow(row);
    if (!explain) {
      return malformed();
    }
    result.explain.push_back(std::move(*explain));
  }
  result.explored.reserve(parsed->explored.size());
  for (auto& item : parsed->explored) {
    result.explored.push_back({std::move(item.id), item.score});
  }
  if (!parsed->debug_block.empty()) {
    result.debug = ParseDebugBlock(parsed->debug_block);
    if (!result.debug) {
      return malformed();
    }
  }
  return result;
}

/// Parse an "OK CTXGET <n>" block: n "<id> <score> <timestamp>" rows, then "END".
utils::Expected<std::vector<ContextState>, Error> ParseContextStates(std::string_view response) {
  const auto malformed = []() { return ProtocolError("Unexpected CTXGET response format"); };
  std::string_view line;
  size_t next = 0;
  if (!transport::ReadResponseLine(response, 0, line, next)) {
    return malformed();
  }
  std::string_view header = line;
  const std::string_view status = transport::NextToken(header);
  const std::string_view verb = transport::NextToken(header);
  const auto count = transport::ParseNumber<int64_t>(transport::NextToken(header));
  if (status != "OK" || verb != utils::kReplyCtxget || !count || *count < 0 || !transport::NextToken(header).empty()) {
    return malformed();
  }

  std::vector<ContextState> states;
  states.reserve(std::min<size_t>(static_cast<size_t>(*count), transport::kMaxReservedRows));
  for (int64_t index = 0; index < *count; ++index) {
    if (!transport::ReadResponseLine(response, next, line, next)) {
      return malformed();
    }
    std::string_view row = line;
    const std::string_view id = transport::NextToken(row);
    const std::string_view score_token = transport::NextToken(row);
    const std::string_view timestamp_token = transport::NextToken(row);
    if (id.empty() || score_token.empty() || timestamp_token.empty() || !transport::NextToken(row).empty()) {
      return malformed();
    }
    const auto score = transport::ParseNumber<int>(score_token);
    const auto timestamp = transport::ParseNumber<uint64_t>(timestamp_token);
    if (!score || !timestamp) {
      return malformed();
    }
    ContextState state;
    state.id = std::string(id);
    state.score = *score;
    state.timestamp = *timestamp;
    states.push_back(std::move(state));
  }

  if (!transport::ReadResponseLine(response, next, line, next) || line != utils::kEndLine || next != response.size()) {
    return malformed();
  }
  return states;
}

/// Parse the INFO reply; unknown keys are skipped and a malformed number reads as 0.
ServerInfo ParseServerInfo(const std::string& response) {
  ServerInfo info;
  std::istringstream iss(response);
  std::string line;
  while (std::getline(iss, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::string_view key;
    std::string_view value;
    if (!SplitFieldLine(line, key, value)) {
      continue;
    }
    while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '\t')) {
      value.remove_suffix(1);
    }
    const uint64_t number = transport::ParseNumber<uint64_t>(value).value_or(0);
    if (key == "version") {
      info.version = std::string(value);
    } else if (key == "uptime_seconds") {
      info.uptime_seconds = number;
    } else if (key == "total_commands_processed") {
      info.total_commands_processed = number;
    } else if (key == "failed_commands") {
      info.failed_commands = number;
    } else if (key == "total_connections_received") {
      info.total_connections_received = number;
    } else if (key == "active_connections") {
      info.active_connections = number;
    } else if (key == "total_events") {
      info.total_events = number;
    } else if (key == "vectors") {
      info.vectors = number;
    } else if (key == "tracked_ids") {
      info.tracked_ids = number;
    } else if (key == "contexts") {
      info.contexts = number;
    } else if (key == "deleted_items") {
      info.deleted_items = number;
    } else if (key == "deleted_item_events_dropped") {
      info.deleted_item_events_dropped = number;
    }
  }
  return info;
}

/// Parse the DUMP STATUS reply; a key the client does not know is skipped.
utils::Expected<DumpStatus, Error> ParseDumpStatus(std::string_view response) {
  DumpStatus status;
  bool has_status = false;
  const bool parsed =
      ForEachReplyField(response, utils::kReplyDumpStatus, [&](std::string_view key, std::string_view value) {
        if (key == "status") {
          has_status = true;
          if (value == "idle") {
            status.status = DumpState::kIdle;
          } else if (value == "in_progress") {
            status.status = DumpState::kInProgress;
          } else if (value == "completed") {
            status.status = DumpState::kCompleted;
          } else if (value == "failed") {
            status.status = DumpState::kFailed;
          } else {
            return false;
          }
          return true;
        }
        if (key == "filepath") {
          status.filepath = std::string(value);
          return true;
        }
        if (key == "error") {
          status.error = std::string(value);
          return true;
        }
        if (key == "pid") {
          return ParseInto(value, status.pid);
        }
        if (key == "start_time") {
          return ParseInto(value, status.start_time);
        }
        if (key == "end_time") {
          return ParseInto(value, status.end_time);
        }
        if (key == "file_size") {
          return ParseInto(value, status.file_size);
        }
        return true;
      });
  if (!parsed || !has_status) {
    return ProtocolError("Unexpected DUMP STATUS response format");
  }
  return status;
}

/// Parse the CACHE STATS reply; a key the client does not know is skipped.
utils::Expected<CacheStatistics, Error> ParseCacheStatistics(std::string_view response) {
  struct CounterField {
    std::string_view key;
    uint64_t CacheStatistics::*member;
  };
  struct RealField {
    std::string_view key;
    double CacheStatistics::*member;
  };
  struct FlagField {
    std::string_view key;
    bool CacheStatistics::*member;
  };
  static constexpr CounterField kCounters[] = {
      {"cache_entries", &CacheStatistics::cache_entries},
      {"cache_memory_bytes", &CacheStatistics::cache_memory_bytes},
      {"ttl_sec", &CacheStatistics::ttl_sec},
      {"eviction_batch_size", &CacheStatistics::eviction_batch_size},
      {"max_memory_mb", &CacheStatistics::max_memory_mb},
      {"total_queries", &CacheStatistics::total_queries},
      {"cache_hits", &CacheStatistics::cache_hits},
      {"cache_misses", &CacheStatistics::cache_misses},
      {"cache_misses_invalidated", &CacheStatistics::cache_misses_invalidated},
      {"cache_misses_not_found", &CacheStatistics::cache_misses_not_found},
      {"evictions", &CacheStatistics::evictions},
      {"ttl_expirations", &CacheStatistics::ttl_expirations},
  };
  static constexpr RealField kReals[] = {
      {"cache_memory_mb", &CacheStatistics::cache_memory_mb},
      {"min_query_cost_ms", &CacheStatistics::min_query_cost_ms},
      {"cache_hit_rate", &CacheStatistics::cache_hit_rate},
      {"avg_hit_latency_ms", &CacheStatistics::avg_hit_latency_ms},
      {"avg_miss_latency_ms", &CacheStatistics::avg_miss_latency_ms},
      {"total_time_saved_ms", &CacheStatistics::total_time_saved_ms},
  };
  static constexpr FlagField kFlags[] = {
      {"cache_enabled", &CacheStatistics::cache_enabled},
      {"compression_enabled", &CacheStatistics::compression_enabled},
  };

  CacheStatistics stats;
  const bool parsed =
      ForEachReplyField(response, utils::kReplyCacheStats, [&](std::string_view key, std::string_view value) {
        for (const auto& field : kCounters) {
          if (field.key == key) {
            return ParseInto(value, stats.*field.member);
          }
        }
        for (const auto& field : kReals) {
          if (field.key == key) {
            return ParseInto(value, stats.*field.member);
          }
        }
        for (const auto& field : kFlags) {
          if (field.key == key) {
            return ParseFlag(value, stats.*field.member);
          }
        }
        return true;
      });
  if (!parsed) {
    return ProtocolError("Unexpected CACHE STATS response format");
  }
  return stats;
}

/// The METASET token of one metadata value: strings quoted, numbers and booleans bare.
utils::Expected<detail::MetadataToken, Error> ToMetadataToken(const std::string& key, const MetadataValue& value) {
  detail::MetadataToken token;
  token.key = key;
  const MetadataValue::Variant& held = value.value();
  if (const auto* text = std::get_if<std::string>(&held)) {
    token.value = *text;
    token.is_string = true;
  } else if (const auto* integer = std::get_if<int64_t>(&held)) {
    token.value = std::to_string(*integer);
  } else if (const auto* flag = std::get_if<bool>(&held)) {
    token.value = *flag ? "true" : "false";
  } else {
    const double real = std::get<double>(held);
    if (!std::isfinite(real)) {
      return InvalidArgument("Metadata value for " + key + " is not a finite number");
    }
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(std::numeric_limits<double>::max_digits10) << real;
    token.value = oss.str();
    // Without a point or exponent the server would type the value as an integer.
    if (token.value.find_first_of(".eE") == std::string::npos) {
      token.value += ".0";
    }
  }
  return token;
}

}  // namespace

namespace detail {

std::optional<size_t> CompleteResponseLength(const std::string& buffer) {
  return transport::CompleteResponseLength(buffer);
}

bool IsResponseComplete(const std::string& buffer) {
  return CompleteResponseLength(buffer).has_value();
}

Expected<std::string> FormatMetasetCommand(const std::string& id, const std::vector<MetadataToken>& pairs) {
  if (auto error = ValidateId(id, kItemLabel)) {
    return InvalidArgument(*error);
  }
  std::string command = "METASET " + id;
  std::set<std::string_view> seen;
  for (size_t index = 0; index < pairs.size(); ++index) {
    const MetadataToken& pair = pairs[index];
    if (pair.key.empty() || !utils::IsSingleToken(pair.key) ||
        pair.key.find_first_of(kFilterSyntaxCharacters) != std::string::npos) {
      return InvalidArgument(
          "Metadata keys must be non-empty with no whitespace, control character, ',' or filter operator (: = < > !)");
    }
    if (!seen.insert(pair.key).second) {
      return InvalidArgument("Duplicate metadata key: " + pair.key);
    }
    if (!pair.is_string && (pair.value.empty() || pair.value.find_first_of(" \"") != std::string::npos)) {
      return InvalidArgument("Bare metadata value for " + pair.key + " is empty or contains a space or a double quote");
    }
    command += index == 0 ? ' ' : ',';
    command += pair.key;
    command += ':';
    command += pair.is_string ? utils::QuoteValue(pair.value) : pair.value;
  }
  return command;
}

Expected<void> SendMetaset(const NvecdClient& client, const std::string& id, const std::vector<MetadataToken>& pairs) {
  auto command = FormatMetasetCommand(id, pairs);
  if (!command) {
    return utils::MakeUnexpected(command.error());
  }
  auto reply = client.SendCommand(*command);
  if (!reply) {
    return utils::MakeUnexpected(reply.error());
  }
  return CheckOkResponse(*reply);
}

}  // namespace detail

/**
 * @brief PIMPL implementation class
 */
class NvecdClient::Impl {
 public:
  explicit Impl(ClientConfig config)
      : config_(WithDefaults(std::move(config))), receive_buffer_(config_.recv_buffer_bytes) {}

  ~Impl() { Disconnect(); }

  // Non-copyable/non-movable: the public object moves its owning unique_ptr,
  // while this implementation retains a stable round-trip mutex address.
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  Expected<void> Connect() {
    std::lock_guard lock(round_trip_mutex_);
    if (sock_ >= 0) {
      return Fail(ErrorCode::kAlreadyConnected, "Already connected");
    }
    auth_password_.clear();
    return ConnectUnlocked();
  }

  Expected<void> ConnectUnlocked() const {
    if (!config_.unix_socket_path.empty()) {
      sock_ = transport::ConnectUnixSocket(config_.unix_socket_path, config_.timeout_ms);
      if (sock_ < 0) {
        if (errno == ENAMETOOLONG) {
          return InvalidArgument("Unix socket path is too long");
        }
        return Fail(ErrorCode::kConnectionFailed, "Unix socket connection failed: " + std::string(strerror(errno)));
      }
      return {};
    }

    struct addrinfo* candidates = nullptr;
    if (auto resolve_error = transport::ResolveHostV4(config_.host, config_.port, &candidates)) {
      return Fail(ErrorCode::kConnectionFailed, *resolve_error);
    }
    const utils::ScopeGuard release_candidates([candidates]() { ::freeaddrinfo(candidates); });

    // Resolution can yield several addresses for one name; try them in order so
    // an unreachable first candidate does not fail an otherwise usable host.
    std::string error_msg;
    for (const struct addrinfo* candidate = candidates; candidate != nullptr; candidate = candidate->ai_next) {
      const int candidate_sock = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
      if (candidate_sock < 0) {
        error_msg = std::string("Failed to create socket: ") + strerror(errno);
        continue;
      }
      (void)transport::ConfigureNoSigpipe(candidate_sock);

      transport::ApplySocketTimeouts(candidate_sock, config_.timeout_ms);

      if (connect(candidate_sock, candidate->ai_addr, candidate->ai_addrlen) == 0) {
        sock_ = candidate_sock;
        return {};
      }

      // Read errno before close(), which may overwrite it.
      error_msg = std::string("Connection failed: ") + strerror(errno);
      close(candidate_sock);
    }

    return Fail(ErrorCode::kConnectionFailed, error_msg);
  }

  void Disconnect() const {
    std::lock_guard lock(round_trip_mutex_);
    auth_password_.clear();
    DisconnectUnlocked();
  }

  void DisconnectUnlocked() const {
    if (sock_ >= 0) {
      close(sock_);
      sock_ = -1;
    }
    response_buffer_.clear();
    debug_mode_ = false;
  }

  [[nodiscard]] bool IsConnected() const {
    std::lock_guard lock(round_trip_mutex_);
    return sock_ >= 0;
  }

  // One command round trip; an error reply becomes the Error it stands for.
  Expected<std::string> SendCommand(const std::string& command) const {
    // One call is exactly one command line: an embedded CR/LF would put a second
    // command on the wire and desynchronize every reply after it.
    if (auto err = transport::ValidateNoFramingBytes(command, "command")) {
      return InvalidArgument(*err);
    }

    std::lock_guard lock(round_trip_mutex_);
    if (sock_ < 0) {
      return Fail(ErrorCode::kNotConnected, "Not connected");
    }

    auto response = RoundTripUnlocked(command);
    if (response && config_.readonly_retry_ms != 0 && IsRetryableRefusal(*response)) {
      response = RetryRefusedUnlocked(command, ServerError(*response).message());
    }
    if (response && transport::IsErrorResponse(*response)) {
      return utils::MakeUnexpected(ServerError(*response));
    }
    return response;
  }

  // Reconnect, restore the session (AUTH, DEBUG ON) and resend until the command is not refused or the deadline passes.
  Expected<std::string> RetryRefusedUnlocked(const std::string& command, std::string refusal_text) const {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const auto deadline = started + std::chrono::milliseconds(config_.readonly_retry_ms);
    const bool restore_debug = debug_mode_;
    std::chrono::milliseconds backoff = kReadOnlyRetryFirstBackoff;
    while (true) {
      DisconnectUnlocked();
      const auto now = Clock::now();
      if (now >= deadline) {
        const auto retried = std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count();
        return Fail(ErrorCode::kReadOnly, refusal_text + " (retried for " + std::to_string(retried) + " ms)");
      }
      std::this_thread::sleep_for(std::min<Clock::duration>(backoff, deadline - now));
      backoff = std::min(backoff * 2, kReadOnlyRetryMaxBackoff);

      if (auto connected = ConnectUnlocked(); !connected) {
        continue;
      }
      if (!auth_password_.empty()) {
        auto reply = RoundTripUnlocked("AUTH " + auth_password_);
        if (!reply) {
          continue;
        }
        // A password the new server rejects will not start working by retrying.
        if (transport::IsErrorResponse(*reply)) {
          DisconnectUnlocked();
          return utils::MakeUnexpected(ServerError(*reply));
        }
        if (auto ok = CheckOkResponse(*reply); !ok) {
          DisconnectUnlocked();
          return utils::MakeUnexpected(ok.error());
        }
      }
      if (restore_debug) {
        auto reply = RoundTripUnlocked("DEBUG ON");
        if (!reply || !CheckDebugToggleResponse(*reply, "OK DEBUG_ON")) {
          continue;
        }
      }

      auto response = RoundTripUnlocked(command);
      if (!response || !IsRetryableRefusal(*response)) {
        return response;
      }
      refusal_text = ServerError(*response).message();
    }
  }

  // One request/response on the open connection; the caller holds round_trip_mutex_ and has checked sock_.
  Expected<std::string> RoundTripUnlocked(const std::string& command) const {
    std::string msg = command + "\r\n";
    int io_error = 0;
    if (!transport::SendAll(sock_, msg, &io_error)) {
      DisconnectUnlocked();
      return Fail(ErrorCode::kSendFailed, std::string("Failed to send command: ") + strerror(io_error));
    }

    // A single recv() may deliver only part of a multi-line response (or
    // coalesce several), so loop until framing reports a complete response.
    std::string response;
    const bool long_running = transport::IsLongRunningCommand(command);
    transport::ResponseScanner scanner;
    // Snapshot save/load/verify can legitimately outlast the configured deadline;
    // wait at least an hour, longer when timeout_ms asks for more.
    if (long_running) {
      transport::SetReceiveTimeout(sock_, transport::AdminReceiveTimeoutMs(config_.timeout_ms));
    }
    const utils::ScopeGuard restore_timeout([this, long_running]() {
      if (long_running && sock_ >= 0) {
        transport::SetReceiveTimeout(sock_, config_.timeout_ms);
      }
    });
    while (true) {
      if (const auto response_length = transport::ScanResponseLength(response_buffer_, scanner)) {
        response.assign(response_buffer_.data(), *response_length);
        response_buffer_.erase(0, *response_length);
        break;
      }
      const ssize_t received =
          transport::ReceiveRetryingEintr(sock_, receive_buffer_.data(), receive_buffer_.size(), &io_error);
      if (received <= 0) {
        const bool has_incomplete_response = !response_buffer_.empty();
        DisconnectUnlocked();
        if (received == 0) {
          if (has_incomplete_response) {
            return ProtocolError("Server closed during an incomplete response");
          }
          return Fail(ErrorCode::kConnectionClosed, "Connection closed by server");
        }
        // A caller that retries on a timeout but not on a receive failure needs them apart.
        if (transport::IsReceiveTimeout(io_error)) {
          return Fail(ErrorCode::kTimeout, std::string("Timed out waiting for response: ") + strerror(io_error));
        }
        return Fail(ErrorCode::kReceiveFailed, std::string("Failed to receive response: ") + strerror(io_error));
      }

      response_buffer_.append(receive_buffer_.data(), static_cast<size_t>(received));
      if (response_buffer_.size() > transport::kMaxBufferedResponseBytes) {
        DisconnectUnlocked();
        return ProtocolError("Response exceeds 64 MiB limit");
      }
    }

    while (!response.empty() && (response.back() == '\n' || response.back() == '\r')) {
      response.pop_back();
    }

    transport::UpdateDebugMode(response, debug_mode_);

    return response;
  }

  //
  // nvecd-specific commands
  //

  Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, std::optional<int> score,
                       const EventOptions& options) const {
    if ((type != EventType::kDel) != score.has_value()) {
      return InvalidArgument(EventArityText(type));
    }
    if (auto err = ValidateId(ctx, kContextLabel)) {
      return InvalidArgument(*err);
    }
    if (auto err = ValidateId(id, kItemLabel)) {
      return InvalidArgument(*err);
    }
    if (score.has_value() && (*score < utils::kMinEventScore || *score > utils::kMaxEventScore)) {
      return InvalidArgument("Score must be in range [0, 100], got " + std::to_string(*score));
    }

    std::ostringstream cmd = MakeCommandStream();
    cmd << "EVENT " << ctx << ' ' << EventTypeWord(type) << ' ' << id;
    if (score.has_value()) {
      cmd << ' ' << *score;
    }
    if (options.timestamp.has_value()) {
      cmd << " timestamp=" << *options.timestamp;
    }
    return SendExpectingOk(cmd.str());
  }

  Expected<void> Vecset(const std::string& id, const std::vector<float>& vector) const {
    if (auto err = ValidateId(id, kItemLabel)) {
      return InvalidArgument(*err);
    }
    if (vector.empty()) {
      return InvalidArgument("VECSET requires at least 2 arguments: <id> <floats>");
    }

    std::ostringstream cmd = MakeCommandStream();
    cmd << "VECSET " << id;
    for (float val : vector) {
      cmd << ' ' << val;
    }
    return SendExpectingOk(cmd.str());
  }

  Expected<void> SendIdCommand(std::string_view verb, const std::string& id, const char* label) const {
    if (auto err = ValidateId(id, label)) {
      return InvalidArgument(*err);
    }
    return SendExpectingOk(std::string(verb) + " " + id);
  }

  Expected<std::vector<ContextState>> Ctxget(const std::string& ctx) const {
    if (auto err = ValidateId(ctx, kContextLabel)) {
      return InvalidArgument(*err);
    }
    auto result = SendCommand("CTXGET " + ctx);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return ParseContextStates(*result);
  }

  Expected<SearchResponse> Sim(const std::string& id, uint32_t top_k, SearchMode mode,
                               const SimOptions& options) const {
    if (auto err = ValidateId(id, kItemLabel)) {
      return InvalidArgument(*err);
    }
    if (auto err = ValidateOptionEffect(mode, options)) {
      return InvalidArgument(*err);
    }
    if (auto err = ValidateFilterOptions(options)) {
      return InvalidArgument(*err);
    }

    std::ostringstream cmd = MakeCommandStream();
    cmd << "SIM " << id << ' ' << top_k << " mode=" << ModeWord(mode);
    AppendFilter(cmd, options);
    AppendMinScore(cmd, options);
    AppendOnOff(cmd, "adaptive", options.adaptive);
    AppendExcludeAndDiversify(cmd, options);
    AppendRankingOptions(cmd, options);
    return SendSearchCommand(cmd.str());
  }

  Expected<SearchResponse> Simv(const std::vector<float>& vector, uint32_t top_k, const SimvOptions& options) const {
    if (vector.empty()) {
      return InvalidArgument("SIMV requires at least 2 arguments: <top_k> <floats>");
    }
    if (auto err = ValidateFilterOptions(options)) {
      return InvalidArgument(*err);
    }

    // SIMV wire syntax places every option token before the vector components.
    std::ostringstream cmd = MakeCommandStream();
    cmd << "SIMV " << top_k;
    AppendFilter(cmd, options);
    AppendMinScore(cmd, options);
    AppendExcludeAndDiversify(cmd, options);
    for (float val : vector) {
      cmd << ' ' << val;
    }
    return SendSearchCommand(cmd.str());
  }

  Expected<SearchResponse> Rec(const std::string& ctx, uint32_t top_k, SearchMode mode,
                               const RecOptions& options) const {
    if (auto err = ValidateId(ctx, kContextLabel)) {
      return InvalidArgument(*err);
    }
    if (auto err = ValidateOptionEffect(mode, options)) {
      return InvalidArgument(*err);
    }
    if (auto err = ValidateFilterOptions(options)) {
      return InvalidArgument(*err);
    }

    std::ostringstream cmd = MakeCommandStream();
    cmd << "REC " << ctx << ' ' << top_k << " mode=" << ModeWord(mode);
    AppendOnOff(cmd, "adaptive", options.adaptive);
    AppendFilter(cmd, options);
    AppendMinScore(cmd, options);
    if (options.max_seeds.has_value()) {
      cmd << " max_seeds=" << *options.max_seeds;
    }
    AppendOnOff(cmd, "exclude_seen", options.exclude_seen);
    if (options.explore.has_value()) {
      cmd << " explore=" << options.explore->ratio << ':' << options.explore->max_popularity;
    }
    AppendExcludeAndDiversify(cmd, options);
    AppendRankingOptions(cmd, options);
    return SendSearchCommand(cmd.str());
  }

  Expected<SearchResponse> Top(uint32_t top_k, const FilterOptions& options) const {
    if (auto err = ValidateFilterOptions(options)) {
      return InvalidArgument(*err);
    }

    std::ostringstream cmd = MakeCommandStream();
    cmd << "TOP " << top_k;
    AppendFilter(cmd, options);
    AppendExcludeAndDiversify(cmd, options);
    return SendSearchCommand(cmd.str());
  }

  //
  // MygramDB-compatible commands
  //

  Expected<ServerInfo> Info() const {
    auto result = SendCommand("INFO");
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return ParseServerInfo(*result);
  }

  Expected<SaveResult> Save(const std::string& filepath) const {
    std::string command = "DUMP SAVE";
    if (!filepath.empty()) {
      if (auto err = ValidateFilepath(filepath)) {
        return InvalidArgument(*err);
      }
      command += " " + filepath;
    }

    auto result = SendCommand(command);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }

    // DUMP_SAVED means the file is complete; DUMP_SAVE_STARTED means a writer
    // child was forked and the file is not readable yet.
    const std::string saved = std::string(utils::kOkPrefix) + std::string(utils::kReplyDumpSaved) + " ";
    const std::string started = std::string(utils::kOkPrefix) + std::string(utils::kReplyDumpSaveStarted) + " ";
    if (result->rfind(saved, 0) == 0) {
      return SaveResult{result->substr(saved.size()), true};
    }
    if (result->rfind(started, 0) == 0) {
      return SaveResult{result->substr(started.size()), false};
    }
    return ProtocolError("Unexpected DUMP SAVE response: " + *result);
  }

  Expected<std::string> Load(const std::string& filepath) const {
    auto command = SnapshotPathCommand("LOAD", filepath);
    if (!command) {
      return utils::MakeUnexpected(command.error());
    }
    auto result = SendCommand(*command);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    constexpr std::string_view kLoadedPrefix = "OK DUMP_LOADED ";
    if (result->rfind(kLoadedPrefix, 0) == 0) {
      return result->substr(kLoadedPrefix.size());
    }
    return ProtocolError("Unexpected DUMP LOAD response: " + *result);
  }

  Expected<void> DumpVerify(const std::string& filepath) const {
    auto command = SnapshotPathCommand("VERIFY", filepath);
    if (!command) {
      return utils::MakeUnexpected(command.error());
    }
    return SendExpectingOk(*command);
  }

  Expected<std::string> DumpInfo(const std::string& filepath) const {
    auto command = SnapshotPathCommand("INFO", filepath);
    if (!command) {
      return utils::MakeUnexpected(command.error());
    }
    return SendCommand(*command);
  }

  Expected<nvecd::client::DumpStatus> GetDumpStatus() const {
    auto result = SendCommand("DUMP STATUS");
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return ParseDumpStatus(*result);
  }

  Expected<CacheStatistics> GetCacheStatistics() const {
    auto result = SendCommand("CACHE STATS");
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return ParseCacheStatistics(*result);
  }

  Expected<void> ToggleDebug(const char* command, std::string_view confirmed) const {
    auto result = SendCommand(command);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return CheckDebugToggleResponse(*result, confirmed);
  }

  Expected<void> Auth(const std::string& password) const {
    if (password.empty()) {
      return InvalidArgument("Password cannot be empty");
    }
    if (password.size() > transport::kMaxPasswordBytes) {
      return InvalidArgument("Password exceeds " + std::to_string(transport::kMaxPasswordBytes) + " bytes");
    }
    if (auto err = transport::ValidateNoFramingBytes(password, "password")) {
      return InvalidArgument(*err);
    }

    // The password is an opaque suffix: the server keeps every byte after the
    // delimiter, so quoting here would make the quotes part of the password.
    if (auto ok = SendExpectingOk("AUTH " + password); !ok) {
      return ok;
    }

    std::lock_guard lock(round_trip_mutex_);
    auth_password_ = password;
    return {};
  }

  // Send a command whose success reply is a plain "OK ..." line.
  Expected<void> SendExpectingOk(const std::string& command) const {
    auto result = SendCommand(command);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return CheckOkResponse(*result);
  }

 private:
  // Build "DUMP <verb> <filepath>" for a snapshot command that requires a path.
  static Expected<std::string> SnapshotPathCommand(std::string_view verb, const std::string& filepath) {
    const std::string command = "DUMP " + std::string(verb);
    if (filepath.empty()) {
      return InvalidArgument(command + " requires 1 argument: <filepath>");
    }
    if (auto err = ValidateFilepath(filepath)) {
      return InvalidArgument(*err);
    }
    return command + " " + filepath;
  }

  Expected<SearchResponse> SendSearchCommand(const std::string& command) const {
    auto result = SendCommand(command);
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
    return ParseSearchReply(*result);
  }

  ClientConfig config_;
  mutable std::mutex round_trip_mutex_;
  mutable int sock_ = -1;
  mutable std::vector<char> receive_buffer_;
  mutable std::string response_buffer_;
  mutable bool debug_mode_ = false;    ///< Repeated as DEBUG ON after a reconnect; framing ignores it
  mutable std::string auth_password_;  ///< Last successful Auth(); guarded by round_trip_mutex_
};

//
// NvecdClient public interface implementation
//

namespace {

/**
 * @brief Forward a call to the implementation, tolerating a moved-from client.
 *
 * A moved-from client holds no implementation; every command then fails with
 * kNotConnected instead of each method remembering its own null check.
 */
template <typename Impl, typename Callable>
auto WithImpl(const std::unique_ptr<Impl>& impl, Callable&& call) -> decltype(call(*impl)) {
  if (impl == nullptr) {
    return Fail(ErrorCode::kNotConnected, "Client has been moved from");
  }
  return call(*impl);
}

}  // namespace

NvecdClient::NvecdClient(ClientConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

NvecdClient::~NvecdClient() = default;

NvecdClient::NvecdClient(NvecdClient&&) noexcept = default;

NvecdClient& NvecdClient::operator=(NvecdClient&&) noexcept = default;

Expected<void> NvecdClient::Connect() {
  return WithImpl(impl_, [](Impl& impl) { return impl.Connect(); });
}

void NvecdClient::Disconnect() {
  if (impl_ != nullptr) {
    impl_->Disconnect();
  }
}

bool NvecdClient::IsConnected() const {
  return impl_ != nullptr && impl_->IsConnected();
}

Expected<void> NvecdClient::Event(const std::string& ctx, EventType type, const std::string& id, int score,
                                  const EventOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Event(ctx, type, id, score, options); });
}

Expected<void> NvecdClient::Event(const std::string& ctx, EventType type, const std::string& id,
                                  const EventOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Event(ctx, type, id, std::nullopt, options); });
}

Expected<void> NvecdClient::Vecset(const std::string& id, const std::vector<float>& vector) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Vecset(id, vector); });
}

Expected<void> NvecdClient::Vecdel(const std::string& id) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.SendIdCommand("VECDEL", id, kItemLabel); });
}

Expected<void> NvecdClient::Itemdel(const std::string& id) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.SendIdCommand("ITEMDEL", id, kItemLabel); });
}

Expected<void> NvecdClient::Ctxdel(const std::string& ctx) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.SendIdCommand("CTXDEL", ctx, kContextLabel); });
}

Expected<std::vector<ContextState>> NvecdClient::Ctxget(const std::string& ctx) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Ctxget(ctx); });
}

Expected<void> NvecdClient::Metaset(const std::string& id, const Metadata& metadata) const {
  std::vector<detail::MetadataToken> pairs;
  pairs.reserve(metadata.size());
  for (const auto& [key, value] : metadata) {
    auto token = ToMetadataToken(key, value);
    if (!token) {
      return utils::MakeUnexpected(token.error());
    }
    pairs.push_back(std::move(*token));
  }
  return detail::SendMetaset(*this, id, pairs);
}

Expected<SearchResponse> NvecdClient::Sim(const std::string& id, uint32_t top_k, SearchMode mode,
                                          const SimOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Sim(id, top_k, mode, options); });
}

Expected<SearchResponse> NvecdClient::Simv(const std::vector<float>& vector, uint32_t top_k,
                                           const SimvOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Simv(vector, top_k, options); });
}

Expected<SearchResponse> NvecdClient::Rec(const std::string& ctx, uint32_t top_k, SearchMode mode,
                                          const RecOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Rec(ctx, top_k, mode, options); });
}

Expected<SearchResponse> NvecdClient::Top(uint32_t top_k, const FilterOptions& options) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Top(top_k, options); });
}

Expected<void> NvecdClient::Auth(const std::string& password) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Auth(password); });
}

Expected<ServerInfo> NvecdClient::Info() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.Info(); });
}

Expected<std::string> NvecdClient::GetConfig() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendCommand("CONFIG SHOW"); });
}

Expected<SaveResult> NvecdClient::Save(const std::string& filepath) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Save(filepath); });
}

Expected<std::string> NvecdClient::Load(const std::string& filepath) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.Load(filepath); });
}

Expected<void> NvecdClient::DumpVerify(const std::string& filepath) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.DumpVerify(filepath); });
}

Expected<std::string> NvecdClient::DumpInfo(const std::string& filepath) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.DumpInfo(filepath); });
}

Expected<std::string> NvecdClient::DumpStatus() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendCommand("DUMP STATUS"); });
}

Expected<nvecd::client::DumpStatus> NvecdClient::GetDumpStatus() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.GetDumpStatus(); });
}

Expected<std::string> NvecdClient::CacheStats() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendCommand("CACHE STATS"); });
}

Expected<CacheStatistics> NvecdClient::GetCacheStatistics() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.GetCacheStatistics(); });
}

Expected<void> NvecdClient::CacheClear() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendExpectingOk("CACHE CLEAR"); });
}

Expected<void> NvecdClient::CacheEnable() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendExpectingOk("CACHE ENABLE"); });
}

Expected<void> NvecdClient::CacheDisable() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.SendExpectingOk("CACHE DISABLE"); });
}

Expected<void> NvecdClient::EnableDebug() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.ToggleDebug("DEBUG ON", "OK DEBUG_ON"); });
}

Expected<void> NvecdClient::DisableDebug() const {
  return WithImpl(impl_, [](Impl& impl) { return impl.ToggleDebug("DEBUG OFF", "OK DEBUG_OFF"); });
}

Expected<std::string> NvecdClient::SendCommand(const std::string& command) const {
  return WithImpl(impl_, [&](Impl& impl) { return impl.SendCommand(command); });
}

}  // namespace nvecd::client
