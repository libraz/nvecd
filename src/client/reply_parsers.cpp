/**
 * @file reply_parsers.cpp
 * @brief Parsers for the client's multi-line replies (SEARCH, CTXGET, INFO, DUMP STATUS, CACHE STATS)
 */

#include "client/reply_parsers.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "client/cache_statistics_fields.h"
#include "client/closed_set_words.h"
#include "client/debug_info_fields.h"
#include "client/dump_status_fields.h"
#include "client/failure.h"
#include "client/protocol_transport.h"
#include "client/server_info_fields.h"
#include "utils/response_words.h"

namespace nvecd::client::detail {

namespace {

/// Split "key: value" into its parts, the value as sent; false when the line has no colon.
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
  // ReadResponseLine drops one CR; a doubled one is dropped here.
  while (!value.empty() && value.back() == '\r') {
    value.remove_suffix(1);
  }
  return true;
}

/// @p text without the trailing spaces and tabs that may pad a number, flag or word.
std::string_view TrimPadding(std::string_view text) {
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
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

template <typename Enum, size_t N>
bool ParseWord(std::string_view text, const WordValue<Enum> (&words)[N], Enum& out) {  // NOLINT(*-avoid-c-arrays)
  for (const auto& entry : words) {
    if (entry.word == text) {
      out = entry.value;
      return true;
    }
  }
  return false;
}

// One reply value into a member of a field table; false when the text does not read as the member's type.
// A number, flag or word may be padded; a text is kept as sent.
bool ReadFieldValue(std::string_view text, uint64_t& out) {
  return ParseInto(TrimPadding(text), out);
}
bool ReadFieldValue(std::string_view text, double& out) {
  return ParseInto(TrimPadding(text), out);
}
bool ReadFieldValue(std::string_view text, bool& out) {
  return ParseFlag(TrimPadding(text), out);
}
bool ReadFieldValue(std::string_view text, std::string& out) {
  out = std::string(text);
  return true;
}
bool ReadFieldValue(std::string_view text, DumpState& out) {
  return ParseWord(TrimPadding(text), kDumpStates, out);
}
bool ReadFieldValue(std::string_view text, ReplicationRole& out) {
  return ParseWord(TrimPadding(text), kReplicationRoles, out);
}
bool ReadFieldValue(std::string_view text, HandoverState& out) {
  return ParseWord(TrimPadding(text), kHandoverStates, out);
}
bool ReadFieldValue(std::string_view text, MemoryHealth& out) {
  return ParseWord(TrimPadding(text), kMemoryHealths, out);
}
template <typename T>
bool ReadFieldValue(std::string_view text, std::optional<T>& out) {
  T value{};
  if (!ReadFieldValue(text, value)) {
    return false;
  }
  out = std::move(value);
  return true;
}

/// Read @p value into the member of @p out that @p fields holds @p key in; true for a key no member holds.
template <typename Field, size_t N, typename Struct>
bool ReadTableField(const Field (&fields)[N], std::string_view key, std::string_view value,  // NOLINT(*-avoid-c-arrays)
                    Struct& out) {
  for (const auto& field : fields) {
    if (field.key == key) {
      return std::visit([&](auto member) { return ReadFieldValue(value, out.*member); }, field.member);
    }
  }
  return true;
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

  const size_t seeds_at = row.find(transport::kSeedsField, id.size());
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
    if (!SplitFieldLine(line, key, value) || !ReadTableField(kDebugInfoFields, key, value, debug)) {
      return std::nullopt;
    }
  }
  return debug;
}
}  // namespace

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

utils::Expected<ServerInfo, Error> ParseServerInfo(std::string_view response) {
  ServerInfo info;
  const bool parsed = ForEachReplyField(response, utils::kReplyInfo, [&](std::string_view key, std::string_view value) {
    return ReadTableField(kServerInfoFields, key, value, info);
  });
  if (!parsed) {
    return ProtocolError("Unexpected INFO response format");
  }
  return info;
}

utils::Expected<DumpStatus, Error> ParseDumpStatus(std::string_view response) {
  DumpStatus status;
  bool has_status = false;
  const bool parsed =
      ForEachReplyField(response, utils::kReplyDumpStatus, [&](std::string_view key, std::string_view value) {
        has_status = has_status || key == "status";
        return ReadTableField(kDumpStatusFields, key, value, status);
      });
  if (!parsed || !has_status) {
    return ProtocolError("Unexpected DUMP STATUS response format");
  }
  return status;
}

utils::Expected<CacheStatistics, Error> ParseCacheStatistics(std::string_view response) {
  CacheStatistics stats;
  const bool parsed =
      ForEachReplyField(response, utils::kReplyCacheStats, [&](std::string_view key, std::string_view value) {
        return ReadTableField(kCacheStatisticsFields, key, value, stats);
      });
  if (!parsed) {
    return ProtocolError("Unexpected CACHE STATS response format");
  }
  return stats;
}

}  // namespace nvecd::client::detail
