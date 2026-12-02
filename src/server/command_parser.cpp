/**
 * @file command_parser.cpp
 * @brief Command parser implementation
 */

#include "server/command_parser.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <string_view>
#include <utility>

#include "server/argument_validation.h"
#include "server/filter_parser.h"
#include "utils/quoted_value.h"
#include "utils/structured_log.h"
#include "utils/wire_limits.h"

namespace nvecd::server {

namespace {

constexpr std::string_view kTimestampPrefix = "timestamp=";
constexpr std::string_view kFilterOptionPrefix = "filter=";
constexpr std::string_view kExcludeOptionPrefix = "exclude=";

/**
 * @brief Split string_view by delimiter, returning owned strings
 */
std::vector<std::string> Split(std::string_view str, char delimiter) {
  std::vector<std::string> tokens;
  size_t start = 0;
  while (start < str.size()) {
    size_t end = str.find(delimiter, start);
    if (end == std::string_view::npos) {
      end = str.size();
    }
    if (end > start) {
      tokens.emplace_back(str.substr(start, end - start));
    }
    start = end + 1;
  }
  return tokens;
}

/**
 * @brief Trim whitespace from both ends, returning owned string
 */
std::string Trim(std::string_view str) {
  size_t start = 0;
  while (start < str.size() && std::isspace(static_cast<unsigned char>(str[start]))) {
    ++start;
  }
  size_t end = str.size();
  while (end > start && std::isspace(static_cast<unsigned char>(str[end - 1]))) {
    --end;
  }
  return std::string(str.substr(start, end - start));
}

/**
 * @brief Convert string to uppercase
 */
std::string ToUpper(std::string_view str) {
  std::string result(str);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char chr) { return std::toupper(chr); });
  return result;
}

/**
 * @brief Convert string to lowercase
 */
std::string ToLower(std::string_view str) {
  std::string result(str);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char chr) { return std::tolower(chr); });
  return result;
}

/// Whether @p text starts with @p prefix, ASCII case-insensitive.
bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         std::equal(prefix.begin(), prefix.end(), text.begin(),
                    [](unsigned char lhs, unsigned char rhs) { return std::tolower(lhs) == std::tolower(rhs); });
}

/// Whether @p lhs and @p rhs are equal, ASCII case-insensitive.
bool EqualsIgnoreCase(std::string_view lhs, std::string_view rhs) {
  return lhs.size() == rhs.size() && StartsWithIgnoreCase(lhs, rhs);
}

/// A request line split at spaces, with its verb upper-cased.
struct RequestTokens {
  std::string verb;
  std::vector<std::string> tokens;
};

/// Index of the first token that may hold a quoting context, npos for a verb whose tokens never do.
size_t QuotingContextIndex(std::string_view verb) {
  struct VerbIndex {
    std::string_view verb;
    size_t index;
  };
  static constexpr std::array<VerbIndex, 5> kContextIndexes = {{
      {"METASET", 2},
      {"SIM", 3},
      {"REC", 3},
      {"SIMV", 2},
      {"TOP", 2},
  }};
  for (const auto& entry : kContextIndexes) {
    if (entry.verb == verb) {
      return entry.index;
    }
  }
  return std::string_view::npos;
}

/**
 * @brief Split a trimmed request line at spaces, keeping the spaces of a quoted value
 *
 * Empty tokens are skipped. A quoting context is the METASET pair token, or the
 * value of a filter= / exclude= token at or after the verb's context index;
 * inside one, a space within an open quote does not end the token. Quote bytes
 * and escapes stay in the token for the field parser. A token outside a
 * context is found with one find(), exactly as a plain split would.
 */
RequestTokens Tokenize(std::string_view line) {
  RequestTokens request;
  size_t context_index = std::string_view::npos;
  bool metaset = false;
  size_t start = 0;
  while (start < line.size()) {
    const size_t index = request.tokens.size();
    const std::string_view rest = line.substr(start);
    size_t length = std::string_view::npos;
    if (index >= context_index) {
      if (metaset) {
        if (index == context_index) {
          length = utils::FindUnquoted(rest, " ");
        }
      } else if (StartsWithIgnoreCase(rest, kFilterOptionPrefix)) {
        length = kFilterOptionPrefix.size() + utils::FindUnquoted(rest.substr(kFilterOptionPrefix.size()), " ");
      } else if (StartsWithIgnoreCase(rest, kExcludeOptionPrefix)) {
        length = kExcludeOptionPrefix.size() + utils::FindUnquoted(rest.substr(kExcludeOptionPrefix.size()), " ");
      }
    }
    if (length == std::string_view::npos) {
      length = std::min(rest.find(' '), rest.size());
    }
    if (length > 0) {
      request.tokens.emplace_back(rest.substr(0, length));
      if (index == 0) {
        request.verb = ToUpper(request.tokens.front());
        context_index = QuotingContextIndex(request.verb);
        metaset = request.verb == "METASET";
      }
    }
    start += length + 1;
  }
  return request;
}

/**
 * @brief Parse an event score and validate its documented [0, 100] range
 *
 * Scores are integers in the inclusive range [0, 100]. Negative or otherwise
 * out-of-range values are rejected with kEventInvalidScore so the same contract
 * is enforced at parse time on every protocol surface.
 *
 * @param str Token to parse as an event score
 * @return Expected<int, Error> Validated score or error
 */
utils::Expected<int, utils::Error> ParseEventScore(const std::string& str) {
  auto value = ParseIntegerToken(str);
  if (!value) {
    return utils::MakeUnexpected(value.error());
  }
  if (*value < utils::kMinEventScore || *value > utils::kMaxEventScore) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kEventInvalidScore, "Score must be in range [0, 100], got " + str));
  }
  return static_cast<int>(*value);
}

/**
 * @brief Parse the optional "timestamp=<value>" EVENT token
 */
utils::Expected<uint64_t, utils::Error> ParseTimestampOption(const std::string& str) {
  if (!StartsWithIgnoreCase(str, kTimestampPrefix)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Invalid EVENT option: " + str));
  }
  return ParseTimestamp(std::string_view(str).substr(kTimestampPrefix.size()));
}

/// Parses the optional timestamp token at @p index into the command; absent when the line ends before it.
utils::Expected<void, utils::Error> ParseOptionalTimestamp(const std::vector<std::string>& tokens, size_t index,
                                                           Command& cmd) {
  if (tokens.size() <= index) {
    return {};
  }
  auto ts_result = ParseTimestampOption(tokens[index]);
  if (!ts_result) {
    return utils::MakeUnexpected(ts_result.error());
  }
  cmd.timestamp = *ts_result;
  return {};
}

/// Parses the vector components in tokens[first..).
utils::Expected<std::vector<float>, utils::Error> ParseVectorTokens(const std::vector<std::string>& tokens,
                                                                    size_t first) {
  std::vector<float> vec;
  vec.reserve(tokens.size() - first);
  for (size_t i = first; i < tokens.size(); ++i) {
    auto val_result = ParseFloatToken(tokens[i]);
    if (!val_result) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandInvalidVector, val_result.error().message()));
    }
    vec.push_back(*val_result);
  }
  return vec;
}

/// Name of a "name=value" option token; the whole token when it has no '='.
std::string_view OptionName(std::string_view token) {
  return token.substr(0, token.find('='));
}

/**
 * @brief Parse a filter expression option value into the command
 */
utils::Expected<void, utils::Error> ParseFilterOption(std::string_view value, Command& cmd) {
  cmd.filter_expr = value;
  auto filter = ParseSimpleFilter(cmd.filter_expr);
  if (!filter) {
    return utils::MakeUnexpected(filter.error());
  }
  cmd.filter = std::move(*filter);
  return {};
}

/// Search options a command may carry; a command's allow-set is a bitwise or of these.
enum SearchOptionBit : unsigned {
  kOptMode = 1U << 0,
  kOptAdaptive = 1U << 1,
  kOptFilter = 1U << 2,
  kOptMinScore = 1U << 3,
  kOptMaxSeeds = 1U << 4,
  kOptExcludeSeen = 1U << 5,
  kOptExclude = 1U << 6,
  kOptDiversify = 1U << 7,
  kOptExplain = 1U << 8,
  kOptEventsNorm = 1U << 9,
  kOptFusionMethod = 1U << 10,
  kOptExplore = 1U << 11,
};

constexpr unsigned kSimOptions = kOptMode | kOptAdaptive | kOptFilter | kOptMinScore | kOptExclude | kOptDiversify |
                                 kOptExplain | kOptEventsNorm | kOptFusionMethod;
constexpr unsigned kSimvOptions = kOptFilter | kOptMinScore | kOptExclude | kOptDiversify;
constexpr unsigned kRecOptions = kSimOptions | kOptMaxSeeds | kOptExcludeSeen | kOptExplore;
constexpr unsigned kTopOptions = kOptFilter | kOptExclude | kOptDiversify;

/// Search option names in their canonical lower-case spelling, with their bits.
constexpr std::array<std::pair<std::string_view, unsigned>, 12> kSearchOptions = {{
    {"mode", kOptMode},
    {"adaptive", kOptAdaptive},
    {"filter", kOptFilter},
    {"min_score", kOptMinScore},
    {"max_seeds", kOptMaxSeeds},
    {"exclude_seen", kOptExcludeSeen},
    {"exclude", kOptExclude},
    {"diversify", kOptDiversify},
    {"explain", kOptExplain},
    {"events_norm", kOptEventsNorm},
    {"fusion_method", kOptFusionMethod},
    {"explore", kOptExplore},
}};

/// Option bit for a name in any letter case, 0 when the name is not a search option.
unsigned SearchOptionOf(std::string_view name) {
  for (const auto& [option_name, bit] : kSearchOptions) {
    if (EqualsIgnoreCase(option_name, name)) {
      return bit;
    }
  }
  return 0;
}

/// Canonical name of a search option bit.
std::string_view SearchOptionName(unsigned bit) {
  for (const auto& [option_name, option_bit] : kSearchOptions) {
    if (option_bit == bit) {
      return option_name;
    }
  }
  return {};
}

/**
 * @brief Parse an enum option value in any letter case
 *
 * The parser sees the lower-cased spelling; a rejection is re-reported for the
 * spelling as given, so the error echoes what the client sent.
 */
template <typename Parser>
utils::Expected<std::string, utils::Error> ParseEnumIgnoringCase(std::string_view value, Parser parse) {
  auto parsed = parse(ToLower(value));
  if (!parsed) {
    return utils::MakeUnexpected(parse(value).error());
  }
  return parsed;
}

/**
 * @brief Parse the "name=value" search options of SIM, SIMV, REC and TOP
 *
 * Option names and enum and boolean values are ASCII case-insensitive. A
 * repeated option, a name outside @p allowed, a token without '=', or an
 * option the effective mode ignores is a syntax error. With
 * @p stop_at_non_option the scan ends at the first token without '=' (where
 * SIMV's vector starts).
 *
 * @param first Index of the first option token
 * @return Index of the first token not consumed
 */
utils::Expected<size_t, utils::Error> ParseSearchOptions(const std::vector<std::string>& tokens, size_t first,
                                                         std::string_view command, unsigned allowed,
                                                         bool stop_at_non_option, uint32_t max_top_k, Command& cmd) {
  size_t i = first;
  unsigned given = 0;
  for (; i < tokens.size(); ++i) {
    const std::string& token = tokens[i];
    if (stop_at_non_option && token.find('=') == std::string::npos) {
      break;
    }
    const std::string_view name = OptionName(token);
    const unsigned bit = SearchOptionOf(name);
    if (bit == 0 || (allowed & bit) == 0 || name.size() == token.size()) {
      return utils::MakeUnexpected(UnsupportedSearchOption(command, ToLower(name), token));
    }
    const std::string_view canonical_name = SearchOptionName(bit);
    if ((given & bit) != 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                           "Duplicate " + std::string(command) + " option: " + std::string(canonical_name)));
    }
    given |= bit;
    const std::string_view value = std::string_view(token).substr(name.size() + 1);

    switch (bit) {
      case kOptMode: {
        auto mode = ParseEnumIgnoringCase(value, ParseSearchMode);
        if (!mode) {
          return utils::MakeUnexpected(mode.error());
        }
        cmd.mode = std::move(*mode);
        break;
      }
      case kOptAdaptive:
      case kOptExcludeSeen:
      case kOptExplain: {
        auto flag = ParseOnOff(canonical_name, value);
        if (!flag) {
          return utils::MakeUnexpected(flag.error());
        }
        switch (bit) {
          case kOptAdaptive:
            cmd.adaptive = *flag;
            break;
          case kOptExcludeSeen:
            cmd.exclude_seen = *flag;
            break;
          case kOptExplain:
            cmd.explain = *flag;
            break;
        }
        break;
      }
      case kOptFilter:
        if (auto filter = ParseFilterOption(value, cmd); !filter) {
          return utils::MakeUnexpected(filter.error());
        }
        break;
      case kOptMinScore: {
        auto score = ParseFloatToken(value);
        if (!score) {
          return utils::MakeUnexpected(score.error());
        }
        cmd.min_score = *score;
        break;
      }
      case kOptMaxSeeds: {
        auto seeds = ParseSeeds(value);
        if (!seeds) {
          return utils::MakeUnexpected(seeds.error());
        }
        cmd.seeds = *seeds;
        break;
      }
      case kOptExclude: {
        auto ids = ParseExcludeList(value);
        if (!ids) {
          return utils::MakeUnexpected(ids.error());
        }
        cmd.exclude_ids = std::move(*ids);
        break;
      }
      case kOptDiversify: {
        auto cap = ParseDiversify(value, max_top_k);
        if (!cap) {
          return utils::MakeUnexpected(cap.error());
        }
        cmd.diversify = std::move(*cap);
        break;
      }
      case kOptEventsNorm: {
        auto norm = ParseEnumIgnoringCase(value, ParseEventsNorm);
        if (!norm) {
          return utils::MakeUnexpected(norm.error());
        }
        cmd.events_norm = std::move(*norm);
        break;
      }
      case kOptFusionMethod: {
        auto fusion = ParseEnumIgnoringCase(value, ParseFusionMethod);
        if (!fusion) {
          return utils::MakeUnexpected(fusion.error());
        }
        cmd.fusion = std::move(*fusion);
        break;
      }
      case kOptExplore: {
        auto explore = ParseExplore(value);
        if (!explore) {
          return utils::MakeUnexpected(explore.error());
        }
        cmd.explore = *explore;
        break;
      }
      default:
        assert(false && "unhandled search option bit");
        break;
    }
  }
  if (auto effect = ValidateOptionEffect(cmd.mode, (given & kOptAdaptive) != 0, (given & kOptEventsNorm) != 0,
                                         (given & kOptFusionMethod) != 0, OptionSurface::kTcp);
      !effect) {
    return utils::MakeUnexpected(effect.error());
  }
  return i;
}

/**
 * @brief Recognise AUTH and extract its password
 *
 * The command word ends at the first space or tab after any leading blanks; the
 * password is every byte after that single separator, untrimmed, so a password
 * containing spaces authenticates as configured.
 *
 * @return The password, nullopt when the line is not AUTH, or a syntax error
 */
utils::Expected<std::optional<std::string>, utils::Error> ParseAuth(const std::string& line) {
  const size_t word_start = line.find_first_not_of(" \t");
  if (word_start == std::string::npos) {
    return std::optional<std::string>();
  }
  const size_t word_end = line.find_first_of(" \t", word_start);
  const std::string word =
      line.substr(word_start, word_end == std::string::npos ? std::string::npos : word_end - word_start);
  if (ToUpper(word) != "AUTH") {
    return std::optional<std::string>();
  }
  if (word_end == std::string::npos || word_end + 1 >= line.size()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "AUTH requires 1 argument: <password>"));
  }
  return std::optional<std::string>(line.substr(word_end + 1));
}

utils::Unexpected<utils::Error> ReplicationSyntaxError(const std::string& text) {
  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, text));
}

/**
 * @brief Parse REPLICATION STATUS|FOLLOW|PROMOTE|HANDOVER
 *
 * Only arity and keywords are checked here; host, port and timeout_ms are kept
 * as text for the replication handler, which validates them for TCP and HTTP alike.
 */
utils::Expected<void, utils::Error> ParseReplication(const std::vector<std::string>& tokens, Command& cmd) {
  if (tokens.size() < 2) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                  "REPLICATION requires subcommand: STATUS|FOLLOW|PROMOTE|HANDOVER"));
  }
  const std::string subcmd = ToUpper(tokens[1]);
  if (subcmd == "STATUS") {
    cmd.type = CommandType::kReplicationStatus;
    if (tokens.size() > 2) {
      return ReplicationSyntaxError("REPLICATION STATUS takes no arguments");
    }
  } else if (subcmd == "FOLLOW") {
    cmd.type = CommandType::kReplicationFollow;
    if (tokens.size() < 4) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kCommandSyntaxError, "REPLICATION FOLLOW requires 2-3 arguments: <host> <port> [DISCARD]"));
    }
    if (tokens.size() > 5) {
      return ReplicationSyntaxError("REPLICATION FOLLOW takes at most 3 arguments: <host> <port> [DISCARD]");
    }
    if (tokens.size() == 5 && ToUpper(tokens[4]) != "DISCARD") {
      return ReplicationSyntaxError("Invalid REPLICATION FOLLOW option: " + tokens[4]);
    }
    cmd.replication_host = tokens[2];
    cmd.replication_port = tokens[3];
    cmd.replication_discard = tokens.size() == 5;
  } else if (subcmd == "PROMOTE") {
    cmd.type = CommandType::kReplicationPromote;
    if (tokens.size() > 3) {
      return ReplicationSyntaxError("REPLICATION PROMOTE takes at most 1 argument: [FORCE]");
    }
    if (tokens.size() == 3 && ToUpper(tokens[2]) != "FORCE") {
      return ReplicationSyntaxError("Invalid REPLICATION PROMOTE option: " + tokens[2]);
    }
    cmd.replication_force = tokens.size() == 3;
  } else if (subcmd == "HANDOVER") {
    cmd.type = CommandType::kReplicationHandover;
    if (tokens.size() < 5) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                           "REPLICATION HANDOVER requires 3 arguments: <host> <port> <timeout_ms>"));
    }
    if (tokens.size() > 5) {
      return ReplicationSyntaxError("REPLICATION HANDOVER takes at most 3 arguments: <host> <port> <timeout_ms>");
    }
    cmd.replication_host = tokens[2];
    cmd.replication_port = tokens[3];
    cmd.replication_timeout_ms = tokens[4];
  } else {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Unknown REPLICATION subcommand: " + subcmd));
  }
  return {};
}

}  // namespace

utils::Expected<Command, utils::Error> ParseCommand(const std::string& request, uint32_t max_top_k) {
  if (request.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Empty command"));
  }
  if (request.find('\0') != std::string::npos) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Command must not contain embedded NUL bytes"));
  }

  // The transport is line-delimited, so a command itself cannot span lines.
  // Rejecting an embedded newline prevents direct callers from silently having
  // the parser ignore a trailing payload. Accept one terminal CR/LF pair for
  // convenience in unit tests and non-network callers.
  std::string raw_first_line = request;
  while (!raw_first_line.empty() && (raw_first_line.back() == '\r' || raw_first_line.back() == '\n')) {
    raw_first_line.pop_back();
  }
  if (raw_first_line.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Empty command"));
  }
  if (raw_first_line.find_first_of("\r\n") != std::string::npos) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Command must be a single line"));
  }

  // AUTH takes the raw line: passwords are opaque bytes after the command
  // separator, so collapsing or trimming whitespace would make valid
  // configured secrets impossible to authenticate with over TCP.
  auto auth = ParseAuth(raw_first_line);
  if (!auth) {
    return utils::MakeUnexpected(auth.error());
  }
  Command cmd;
  if (auth->has_value()) {
    cmd.type = CommandType::kAuth;
    cmd.variable_value = std::move(**auth);
    return cmd;
  }

  std::string first_line = Trim(raw_first_line);
  auto request_tokens = Tokenize(first_line);
  const auto& tokens = request_tokens.tokens;
  if (tokens.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Empty command"));
  }

  const std::string& cmd_name = request_tokens.verb;

  // Parse command type and arguments
  if (cmd_name == "EVENT") {
    // EVENT <ctx> ADD <id> <score>
    // EVENT <ctx> SET <id> <score>
    // EVENT <ctx> DEL <id>
    if (tokens.size() < 4) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kCommandSyntaxError, "EVENT requires at least 3 arguments: <ctx> <type> <id> [<score>]"));
    }

    cmd.type = CommandType::kEvent;
    cmd.ctx = tokens[1];

    // Parse event type
    const auto event_type = ParseEventType(tokens[2]);
    if (event_type == events::EventType::ADD || event_type == events::EventType::SET) {
      cmd.event_type = *event_type;
      if (tokens.size() < 5 || tokens.size() > 6) {
        return utils::MakeUnexpected(
            utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                             event_type == events::EventType::ADD
                                 ? "EVENT ADD requires 4-5 arguments: <ctx> ADD <id> <score> [timestamp=<value>]"
                                 : "EVENT SET requires 4-5 arguments: <ctx> SET <id> <score> [timestamp=<value>]"));
      }
      cmd.id = tokens[3];
      auto score_result = ParseEventScore(tokens[4]);
      if (!score_result) {
        return utils::MakeUnexpected(score_result.error());
      }
      cmd.score = *score_result;
      if (auto timestamp = ParseOptionalTimestamp(tokens, 5, cmd); !timestamp) {
        return utils::MakeUnexpected(timestamp.error());
      }

    } else if (event_type == events::EventType::DEL) {
      cmd.event_type = events::EventType::DEL;
      if (tokens.size() < 4 || tokens.size() > 5) {
        return utils::MakeUnexpected(
            utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                             "EVENT DEL requires 3-4 arguments: <ctx> DEL <id> [timestamp=<value>]"));
      }
      cmd.id = tokens[3];
      cmd.score = 0;  // DEL doesn't use score
      if (auto timestamp = ParseOptionalTimestamp(tokens, 4, cmd); !timestamp) {
        return utils::MakeUnexpected(timestamp.error());
      }

    } else {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "Invalid type value: " + tokens[2] + " (must be ADD, SET or DEL)"));
    }

  } else if (cmd_name == "VECSET") {
    // VECSET <id> <f1> <f2> ... <fN>
    if (tokens.size() < 3) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "VECSET requires at least 2 arguments: <id> <floats>"));
    }
    cmd.type = CommandType::kVecset;
    cmd.id = tokens[1];

    // Parse vector from remaining tokens
    auto vec = ParseVectorTokens(tokens, 2);
    if (!vec) {
      return utils::MakeUnexpected(vec.error());
    }

    cmd.dimension = static_cast<int>(vec->size());
    cmd.vector = std::move(*vec);

  } else if (cmd_name == "VECDEL") {
    // VECDEL <id>
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "VECDEL requires 1 argument: <id>"));
    }
    cmd.type = CommandType::kVecdel;
    cmd.id = tokens[1];
    if (auto id_check = ValidateItemId(cmd.id); !id_check) {
      return utils::MakeUnexpected(id_check.error());
    }

  } else if (cmd_name == "ITEMDEL") {
    // ITEMDEL <id>
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "ITEMDEL requires 1 argument: <id>"));
    }
    cmd.type = CommandType::kItemdel;
    cmd.id = tokens[1];
    if (auto id_check = ValidateItemId(cmd.id); !id_check) {
      return utils::MakeUnexpected(id_check.error());
    }

  } else if (cmd_name == "CTXDEL") {
    // CTXDEL <ctx>
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "CTXDEL requires 1 argument: <ctx>"));
    }
    cmd.type = CommandType::kCtxdel;
    cmd.ctx = tokens[1];
    if (auto ctx_check = ValidateContextId(cmd.ctx); !ctx_check) {
      return utils::MakeUnexpected(ctx_check.error());
    }

  } else if (cmd_name == "CTXGET") {
    // CTXGET <ctx>
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "CTXGET requires 1 argument: <ctx>"));
    }
    cmd.type = CommandType::kCtxget;
    cmd.ctx = tokens[1];
    if (auto ctx_check = ValidateContextId(cmd.ctx); !ctx_check) {
      return utils::MakeUnexpected(ctx_check.error());
    }

  } else if (cmd_name == "METASET") {
    // METASET <id> [<key:value[,key:value...]>]; no pair list clears the item's metadata
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                           "METASET requires at least 1 argument: <id> [<key:value[,key:value...]>]"));
    }
    if (tokens.size() > 3) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                           "METASET takes at most 2 arguments: <id> [<key:value[,key:value...]>]"));
    }
    cmd.type = CommandType::kMetaset;
    cmd.id = tokens[1];
    if (auto id_check = ValidateItemId(cmd.id); !id_check) {
      return utils::MakeUnexpected(id_check.error());
    }
    if (tokens.size() == 2) {
      cmd.metadata = vectors::Metadata{};
    } else {
      auto metadata = ParseMetadataPairs(tokens[2]);
      if (!metadata) {
        return utils::MakeUnexpected(metadata.error());
      }
      cmd.metadata = std::move(*metadata);
    }

  } else if (cmd_name == "SIM") {
    // SIM <id> <top_k> [mode=<mode>]
    if (tokens.size() < 3) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "SIM requires at least 2 arguments: <id> <top_k>"));
    }
    cmd.type = CommandType::kSim;
    cmd.id = tokens[1];
    if (auto id_check = ValidateItemId(cmd.id); !id_check) {
      return utils::MakeUnexpected(id_check.error());
    }

    auto top_k_result = ParseTopK(tokens[2], max_top_k);
    if (!top_k_result) {
      return utils::MakeUnexpected(top_k_result.error());
    }
    cmd.top_k = *top_k_result;

    auto next = ParseSearchOptions(tokens, 3, "SIM", kSimOptions, /*stop_at_non_option=*/false, max_top_k, cmd);
    if (!next) {
      return utils::MakeUnexpected(next.error());
    }

  } else if (cmd_name == "SIMV") {
    // SIMV <top_k> [filter=...] [min_score=...] <f1> <f2> ... <fN>
    if (tokens.size() < 3) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "SIMV requires at least 2 arguments: <top_k> <floats>"));
    }
    cmd.type = CommandType::kSimv;

    auto top_k_result = ParseTopK(tokens[1], max_top_k);
    if (!top_k_result) {
      return utils::MakeUnexpected(top_k_result.error());
    }
    cmd.top_k = *top_k_result;

    // Options are the leading tokens containing '='; the vector starts at the first other token.
    auto vec_start_result =
        ParseSearchOptions(tokens, 2, "SIMV", kSimvOptions, /*stop_at_non_option=*/true, max_top_k, cmd);
    if (!vec_start_result) {
      return utils::MakeUnexpected(vec_start_result.error());
    }
    const size_t vec_start = *vec_start_result;

    // Parse vector from remaining tokens
    auto vec = ParseVectorTokens(tokens, vec_start);
    if (!vec) {
      return utils::MakeUnexpected(vec.error());
    }
    if (vec->empty()) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "SIMV requires at least 2 arguments: <top_k> <floats>"));
    }

    cmd.dimension = static_cast<int>(vec->size());
    cmd.vector = std::move(*vec);

  } else if (cmd_name == "REC") {
    // REC <ctx> <top_k> [options]
    if (tokens.size() < 3) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "REC requires at least 2 arguments: <ctx> <top_k>"));
    }
    cmd.type = CommandType::kRec;
    cmd.ctx = tokens[1];
    if (auto ctx_check = ValidateContextId(cmd.ctx); !ctx_check) {
      return utils::MakeUnexpected(ctx_check.error());
    }

    auto top_k_result = ParseTopK(tokens[2], max_top_k);
    if (!top_k_result) {
      return utils::MakeUnexpected(top_k_result.error());
    }
    cmd.top_k = *top_k_result;

    auto next = ParseSearchOptions(tokens, 3, "REC", kRecOptions, /*stop_at_non_option=*/false, max_top_k, cmd);
    if (!next) {
      return utils::MakeUnexpected(next.error());
    }

  } else if (cmd_name == "TOP") {
    // TOP <top_k> [options]
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "TOP requires at least 1 argument: <top_k>"));
    }
    cmd.type = CommandType::kTop;

    auto top_k_result = ParseTopK(tokens[1], max_top_k);
    if (!top_k_result) {
      return utils::MakeUnexpected(top_k_result.error());
    }
    cmd.top_k = *top_k_result;

    auto next = ParseSearchOptions(tokens, 2, "TOP", kTopOptions, /*stop_at_non_option=*/false, max_top_k, cmd);
    if (!next) {
      return utils::MakeUnexpected(next.error());
    }

  } else if (cmd_name == "INFO") {
    if (tokens.size() != 1) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "INFO takes no arguments"));
    }
    cmd.type = CommandType::kInfo;

  } else if (cmd_name == "CONFIG") {
    // CONFIG HELP|SHOW|VERIFY [path]
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "CONFIG requires subcommand: HELP|SHOW|VERIFY"));
    }
    std::string subcmd = ToUpper(tokens[1]);
    if (subcmd == "HELP") {
      cmd.type = CommandType::kConfigHelp;
    } else if (subcmd == "SHOW") {
      cmd.type = CommandType::kConfigShow;
    } else if (subcmd == "VERIFY") {
      cmd.type = CommandType::kConfigVerify;
    } else {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Unknown CONFIG subcommand: " + subcmd));
    }
    if (tokens.size() > 3) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "CONFIG " + subcmd + " takes at most 1 argument: [path]"));
    }
    if (cmd.type == CommandType::kConfigVerify && tokens.size() == 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "CONFIG VERIFY requires 1 argument: <filepath>"));
    }
    if (tokens.size() == 3) {
      cmd.path = tokens[2];
    }

  } else if (cmd_name == "DUMP") {
    // DUMP SAVE|LOAD|VERIFY|INFO [filepath]
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "DUMP requires subcommand: SAVE|LOAD|VERIFY|INFO|STATUS"));
    }
    std::string subcmd = ToUpper(tokens[1]);
    if (subcmd == "SAVE") {
      cmd.type = CommandType::kDumpSave;
    } else if (subcmd == "LOAD") {
      cmd.type = CommandType::kDumpLoad;
    } else if (subcmd == "VERIFY") {
      cmd.type = CommandType::kDumpVerify;
    } else if (subcmd == "INFO") {
      cmd.type = CommandType::kDumpInfo;
    } else if (subcmd == "STATUS") {
      cmd.type = CommandType::kDumpStatus;
    } else {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Unknown DUMP subcommand: " + subcmd));
    }
    if (cmd.type == CommandType::kDumpStatus && tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "DUMP STATUS takes no arguments"));
    }
    if (tokens.size() > 3) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "DUMP " + subcmd + " takes at most 1 argument: <filepath>"));
    }
    const bool needs_path = cmd.type == CommandType::kDumpLoad || cmd.type == CommandType::kDumpVerify ||
                            cmd.type == CommandType::kDumpInfo;
    if (needs_path && tokens.size() == 2) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "DUMP " + subcmd + " requires 1 argument: <filepath>"));
    }
    if (tokens.size() == 3) {
      cmd.path = tokens[2];
    }

  } else if (cmd_name == "DEBUG") {
    // DEBUG ON|OFF
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "DEBUG requires 1 argument: ON|OFF"));
    }
    std::string arg = ToUpper(tokens[1]);
    if (arg == "ON") {
      cmd.type = CommandType::kDebugOn;
    } else if (arg == "OFF") {
      cmd.type = CommandType::kDebugOff;
    } else {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "Invalid DEBUG value: " + tokens[1] + " (must be ON or OFF)"));
    }

  } else if (cmd_name == "CACHE") {
    // CACHE STATS|CLEAR|ENABLE|DISABLE
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                    "CACHE requires subcommand: STATS|CLEAR|ENABLE|DISABLE"));
    }
    std::string subcommand = ToUpper(tokens[1]);
    if (subcommand == "STATS") {
      cmd.type = CommandType::kCacheStats;
    } else if (subcommand == "CLEAR") {
      cmd.type = CommandType::kCacheClear;
    } else if (subcommand == "ENABLE") {
      cmd.type = CommandType::kCacheEnable;
    } else if (subcommand == "DISABLE") {
      cmd.type = CommandType::kCacheDisable;
    } else {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Unknown CACHE subcommand: " + subcommand));
    }
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "CACHE " + subcommand + " takes no arguments"));
    }

  } else if (cmd_name == "REPLICATION") {
    auto parsed = ParseReplication(tokens, cmd);
    if (!parsed) {
      return utils::MakeUnexpected(parsed.error());
    }

  } else if (cmd_name == "SET") {
    // SET <variable_name> <value>
    if (tokens.size() < 3) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "SET requires 2 arguments: <variable_name> <value>"));
    }
    cmd.type = CommandType::kSet;
    cmd.variable_name = tokens[1];
    // Join remaining tokens as value (in case value contains spaces)
    std::string value;
    for (size_t i = 2; i < tokens.size(); ++i) {
      if (i > 2) {
        value += " ";
      }
      value += tokens[i];
    }
    cmd.variable_value = value;

  } else if (cmd_name == "GET") {
    // GET <variable_name>
    if (tokens.size() != 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "GET requires 1 argument: <variable_name>"));
    }
    cmd.type = CommandType::kGet;
    cmd.variable_name = tokens[1];

  } else if (cmd_name == "SHOW") {
    // SHOW VARIABLES [LIKE <pattern>]
    if (tokens.size() < 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "SHOW requires subcommand: VARIABLES"));
    }
    std::string subcmd = ToUpper(tokens[1]);
    if (subcmd == "VARIABLES") {
      cmd.type = CommandType::kShowVariables;
      // Parse optional LIKE pattern
      if (tokens.size() == 4 && ToUpper(tokens[2]) == "LIKE") {
        cmd.pattern = tokens[3];
      } else if (tokens.size() != 2) {
        return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                                                      "SHOW VARIABLES takes at most 2 arguments: [LIKE <pattern>]"));
      }
    } else {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Unknown SHOW subcommand: " + subcmd));
    }

  } else {
    cmd.type = CommandType::kUnknown;
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandUnknown, "Unknown command: " + cmd_name));
  }

  return cmd;
}

CommandType ClassifyRequest(const std::string& request) {
  const auto tokens = Split(Trim(request), ' ');
  if (tokens.empty()) {
    return CommandType::kUnknown;
  }
  const std::string verb = ToUpper(tokens[0]);
  struct VerbType {
    std::string_view verb;
    CommandType type;
  };
  // Subcommand verbs map to one member of their family; only the group is used.
  static constexpr std::array<VerbType, 21> kVerbs = {{
      {"EVENT", CommandType::kEvent},
      {"VECSET", CommandType::kVecset},
      {"VECDEL", CommandType::kVecdel},
      {"METASET", CommandType::kMetaset},
      {"ITEMDEL", CommandType::kItemdel},
      {"CTXDEL", CommandType::kCtxdel},
      {"CTXGET", CommandType::kCtxget},
      {"SIM", CommandType::kSim},
      {"SIMV", CommandType::kSimv},
      {"REC", CommandType::kRec},
      {"TOP", CommandType::kTop},
      {"INFO", CommandType::kInfo},
      {"CONFIG", CommandType::kConfigShow},
      {"DUMP", CommandType::kDumpStatus},
      {"CACHE", CommandType::kCacheStats},
      {"DEBUG", CommandType::kDebugOn},
      {"REPLICATION", CommandType::kReplicationStatus},
      {"SET", CommandType::kSet},
      {"GET", CommandType::kGet},
      {"SHOW", CommandType::kShowVariables},
      {"AUTH", CommandType::kAuth},
  }};
  for (const auto& entry : kVerbs) {
    if (entry.verb == verb) {
      return entry.type;
    }
  }
  return CommandType::kUnknown;
}

}  // namespace nvecd::server
