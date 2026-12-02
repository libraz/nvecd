/**
 * @file http_body_parser.cpp
 * @brief JSON request body readers for HTTP handlers
 */

#include "server/http_body_parser.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "server/argument_validation.h"
#include "server/filter_parser.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {

bool JsonNumberIsFinite(const json& value) {
  if (!value.is_number()) {
    return false;
  }
  return std::isfinite(value.get<double>());
}

/// Read a JSON integer as int64, saturating unsigned values above INT64_MAX so
/// range checks reject them instead of seeing a wrapped value.
std::optional<int64_t> JsonInteger(const json& value) {
  if (value.is_number_unsigned()) {
    return static_cast<int64_t>(
        std::min<uint64_t>(value.get<uint64_t>(), static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
  }
  if (value.is_number_integer()) {
    return value.get<int64_t>();
  }
  return std::nullopt;
}

utils::Error FieldError(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, message);
}

/// Error for a field whose JSON type is wrong; @p expected reads as "a string".
utils::Error FieldTypeError(const char* field, const char* expected) {
  return FieldError("Field '" + std::string(field) + "' must be " + expected);
}

/// Value of one hex digit, or -1 for any other character.
int HexDigit(char digit) {
  if (digit >= '0' && digit <= '9') {
    return digit - '0';
  }
  if (digit >= 'a' && digit <= 'f') {
    return digit - 'a' + 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
  }
  if (digit >= 'A' && digit <= 'F') {
    return digit - 'A' + 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
  }
  return -1;
}

/// Decode %XX escapes; '+' is kept as a literal character.
utils::Expected<std::string, utils::Error> PercentDecode(std::string_view text) {
  std::string decoded;
  decoded.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      decoded.push_back(text[i]);
      continue;
    }
    const int high = i + 1 < text.size() ? HexDigit(text[i + 1]) : -1;
    const int low = i + 2 < text.size() ? HexDigit(text[i + 2]) : -1;
    if (high < 0 || low < 0) {
      return utils::MakeUnexpected(FieldError("Invalid percent-encoding in query string"));
    }
    decoded.push_back(static_cast<char>((high << 4) | low));  // NOLINT(hicpp-signed-bitwise)
    i += 2;
  }
  return decoded;
}

}  // namespace

utils::Expected<json, utils::Error> ParseObjectBody(const std::string& body, bool allow_empty) {
  if (allow_empty && body.empty()) {
    return json::object();
  }
  auto parsed = json::parse(body, nullptr, false);
  if (parsed.is_discarded()) {
    return utils::MakeUnexpected(FieldError("Invalid JSON body"));
  }
  if (!parsed.is_object()) {
    return utils::MakeUnexpected(FieldError("Request body must be a JSON object"));
  }
  return parsed;
}

utils::Expected<void, utils::Error> CheckFields(const json& body, std::initializer_list<std::string_view> allowed,
                                                std::string_view search_command) {
  for (const auto& item : body.items()) {
    const std::string& key = item.key();
    if (std::find(allowed.begin(), allowed.end(), key) != allowed.end()) {
      continue;
    }
    if (!search_command.empty()) {
      return utils::MakeUnexpected(UnsupportedSearchOption(search_command, key, key));
    }
    return utils::MakeUnexpected(FieldError("Unknown field: " + key));
  }
  return {};
}

utils::Expected<std::optional<std::string>, utils::Error> OptionalString(const json& body, const char* field) {
  const auto it = body.find(field);
  if (it == body.end()) {
    return std::optional<std::string>();
  }
  if (!it->is_string()) {
    return utils::MakeUnexpected(FieldTypeError(field, "a string"));
  }
  return std::optional<std::string>(it->get<std::string>());
}

utils::Error MissingFieldError(std::string_view field) {
  return FieldError("Missing required field: " + std::string(field));
}

utils::Expected<const json*, utils::Error> RequiredField(const json& body, const char* field) {
  const auto it = body.find(field);
  if (it == body.end()) {
    return utils::MakeUnexpected(MissingFieldError(field));
  }
  return &*it;
}

utils::Expected<std::string, utils::Error> RequiredString(const json& body, const char* field) {
  auto value = OptionalString(body, field);
  if (!value) {
    return utils::MakeUnexpected(value.error());
  }
  if (!value->has_value()) {
    return utils::MakeUnexpected(MissingFieldError(field));
  }
  return std::move(**value);
}

utils::Expected<int, utils::Error> TopKField(const json& body, int default_top_k, uint32_t max_top_k) {
  const auto it = body.find("top_k");
  if (it == body.end()) {
    return ValidateTopK(default_top_k, max_top_k);
  }
  const auto value = JsonInteger(*it);
  if (!value) {
    return utils::MakeUnexpected(FieldError("Field 'top_k' must be an integer"));
  }
  return ValidateTopK(*value, max_top_k);
}

utils::Expected<std::optional<float>, utils::Error> MinScoreField(const json& body) {
  const auto it = body.find("min_score");
  if (it == body.end()) {
    return std::optional<float>();
  }
  if (!JsonNumberIsFinite(*it)) {
    return utils::MakeUnexpected(FieldError("Field 'min_score' must be a finite number"));
  }
  auto narrowed = NarrowToFiniteFloat(it->get<double>(), "Field 'min_score'");
  if (!narrowed) {
    return utils::MakeUnexpected(narrowed.error());
  }
  return std::optional<float>(*narrowed);
}

utils::Expected<void, utils::Error> FilterField(const json& body, Command& command) {
  auto filter_expr = OptionalString(body, "filter");
  if (!filter_expr) {
    return utils::MakeUnexpected(filter_expr.error());
  }
  if (!filter_expr->has_value()) {
    return {};
  }
  command.filter_expr = std::move(**filter_expr);
  auto filter = ParseSimpleFilter(command.filter_expr);
  if (!filter) {
    return utils::MakeUnexpected(filter.error());
  }
  command.filter = std::move(*filter);
  return {};
}

utils::Expected<std::optional<bool>, utils::Error> OptionalBool(const json& body, const char* field) {
  const auto it = body.find(field);
  if (it == body.end()) {
    return std::optional<bool>();
  }
  if (!it->is_boolean()) {
    return utils::MakeUnexpected(FieldTypeError(field, "a boolean"));
  }
  return std::optional<bool>(it->get<bool>());
}

utils::Expected<void, utils::Error> ModeField(const json& body, Command& command) {
  auto mode = OptionalString(body, "mode");
  if (!mode) {
    return utils::MakeUnexpected(mode.error());
  }
  if (!mode->has_value()) {
    command.mode = std::string(kSearchModeFusion);
    return {};
  }
  auto parsed = ParseSearchMode(**mode);
  if (!parsed) {
    return utils::MakeUnexpected(parsed.error());
  }
  command.mode = std::move(*parsed);
  return {};
}

namespace {

/// Read an optional exclude list, validated by the check TCP exclude= uses.
utils::Expected<void, utils::Error> ExcludeField(const json& body, Command& command) {
  const auto it = body.find("exclude");
  if (it == body.end()) {
    return {};
  }
  const auto type_error = FieldError("Field 'exclude' must be an array of strings");
  if (!it->is_array()) {
    return utils::MakeUnexpected(type_error);
  }
  std::vector<std::string> ids;
  ids.reserve(it->size());
  for (const auto& element : *it) {
    if (!element.is_string()) {
      return utils::MakeUnexpected(type_error);
    }
    ids.push_back(element.get<std::string>());
  }
  auto unique = ValidateExcludeIds(ids);
  if (!unique) {
    return utils::MakeUnexpected(unique.error());
  }
  command.exclude_ids = std::move(*unique);
  return {};
}

/// Read an optional diversify object ({"field", "limit"}), validated by the check TCP diversify= uses.
utils::Expected<void, utils::Error> DiversifyField(const json& body, Command& command, uint32_t max_top_k) {
  const auto it = body.find("diversify");
  if (it == body.end()) {
    return {};
  }
  if (!it->is_object()) {
    return utils::MakeUnexpected(FieldError("Field 'diversify' must be an object"));
  }
  if (auto fields = CheckFields(*it, {"field", "limit"}); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  auto field = RequiredString(*it, "field");
  if (!field) {
    return utils::MakeUnexpected(field.error());
  }
  const auto limit_field = RequiredField(*it, "limit");
  if (!limit_field) {
    return utils::MakeUnexpected(limit_field.error());
  }
  const auto limit = JsonInteger(**limit_field);
  if (!limit) {
    return utils::MakeUnexpected(FieldError("Field 'limit' must be an integer"));
  }
  auto cap = ValidateDiversify(*field, *limit, max_top_k);
  if (!cap) {
    return utils::MakeUnexpected(cap.error());
  }
  command.diversify = std::move(*cap);
  return {};
}

}  // namespace

utils::Expected<void, utils::Error> SeedsField(const json& body, Command& command) {
  const auto it = body.find("max_seeds");
  if (it == body.end()) {
    return {};
  }
  if (!it->is_number()) {
    return utils::MakeUnexpected(FieldError("Field 'max_seeds' must be an integer"));
  }
  const auto value = JsonInteger(*it);
  if (!value) {
    return utils::MakeUnexpected(InvalidSeeds(it->dump()));
  }
  auto seeds = ValidateSeeds(*value);
  if (!seeds) {
    return utils::MakeUnexpected(seeds.error());
  }
  command.seeds = *seeds;
  return {};
}

utils::Expected<void, utils::Error> RankingFields(const json& body, Command& command) {
  auto events_norm = OptionalString(body, "events_norm");
  if (!events_norm) {
    return utils::MakeUnexpected(events_norm.error());
  }
  if (events_norm->has_value()) {
    auto parsed = ParseEventsNorm(**events_norm);
    if (!parsed) {
      return utils::MakeUnexpected(parsed.error());
    }
    command.events_norm = std::move(*parsed);
  }
  auto fusion = OptionalString(body, "fusion_method");
  if (!fusion) {
    return utils::MakeUnexpected(fusion.error());
  }
  if (fusion->has_value()) {
    auto parsed = ParseFusionMethod(**fusion);
    if (!parsed) {
      return utils::MakeUnexpected(parsed.error());
    }
    command.fusion = std::move(*parsed);
  }
  return {};
}

utils::Expected<void, utils::Error> ExploreField(const json& body, Command& command) {
  const auto it = body.find("explore");
  if (it == body.end()) {
    return {};
  }
  if (!it->is_object()) {
    return utils::MakeUnexpected(FieldTypeError("explore", "an object"));
  }
  if (auto fields = CheckFields(*it, {"ratio", "max_popularity"}); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  const auto ratio = RequiredField(*it, "ratio");
  if (!ratio) {
    return utils::MakeUnexpected(ratio.error());
  }
  if (!JsonNumberIsFinite(**ratio)) {
    return utils::MakeUnexpected(FieldTypeError("ratio", "a finite number"));
  }
  const auto max_popularity = RequiredField(*it, "max_popularity");
  if (!max_popularity) {
    return utils::MakeUnexpected(max_popularity.error());
  }
  if (!JsonNumberIsFinite(**max_popularity)) {
    return utils::MakeUnexpected(FieldTypeError("max_popularity", "a finite number"));
  }
  // The JSON spelling of each number is what the error message echoes, as TCP echoes its token.
  auto explore = ValidateExplore((*ratio)->get<double>(), (*max_popularity)->get<double>(), (*ratio)->dump(),
                                 (*max_popularity)->dump());
  if (!explore) {
    return utils::MakeUnexpected(explore.error());
  }
  command.explore = *explore;
  return {};
}

utils::Expected<void, utils::Error> SharedSearchFields(const json& body, Command& command, uint32_t max_top_k) {
  if (auto exclude = ExcludeField(body, command); !exclude) {
    return exclude;
  }
  if (auto diversify = DiversifyField(body, command, max_top_k); !diversify) {
    return diversify;
  }
  auto explain = OptionalBool(body, "explain");
  if (!explain) {
    return utils::MakeUnexpected(explain.error());
  }
  command.explain = explain->value_or(false);
  return {};
}

utils::Expected<std::vector<float>, utils::Error> ParseFiniteFloatVector(const json& value) {
  const auto vector_error = [](const std::string& message) {
    return utils::MakeError(utils::ErrorCode::kCommandInvalidVector, message);
  };
  if (!value.is_array()) {
    return utils::MakeUnexpected(vector_error("Field 'vector' must be an array of numbers"));
  }
  std::vector<float> result;
  result.reserve(value.size());
  for (const auto& element : value) {
    if (!JsonNumberIsFinite(element)) {
      return utils::MakeUnexpected(vector_error("Field 'vector' must contain only finite numbers"));
    }
    auto component = NarrowToFiniteFloat(element.get<double>(), "Field 'vector' component");
    if (!component) {
      return utils::MakeUnexpected(vector_error(component.error().message()));
    }
    result.push_back(*component);
  }
  return result;
}

utils::Expected<vectors::Metadata, utils::Error> ParseMetadataJson(const json& value) {
  if (!value.is_object()) {
    return utils::MakeUnexpected(FieldError("Field 'metadata' must be an object"));
  }

  vectors::Metadata metadata;
  for (const auto& [key, item] : value.items()) {
    if (item.is_string()) {
      metadata[key] = item.get<std::string>();
    } else if (item.is_boolean()) {
      metadata[key] = item.get<bool>();
    } else if (item.is_number_unsigned() &&
               item.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      // Beyond int64: stored as a double, the type TCP gives the same spelling.
      metadata[key] = static_cast<double>(item.get<uint64_t>());
    } else if (item.is_number_integer()) {
      metadata[key] = item.get<int64_t>();
    } else if (item.is_number_float()) {
      double number = item.get<double>();
      if (!std::isfinite(number)) {
        return utils::MakeUnexpected(FieldError("Metadata numeric values must be finite"));
      }
      metadata[key] = number;
    } else {
      return utils::MakeUnexpected(FieldError("Metadata values must be string, integer, float, or bool"));
    }
  }
  if (auto valid = ValidateMetadata(metadata); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  return metadata;
}

utils::Expected<Command, utils::Error> ParseEventObject(const json& body) {
  if (!body.is_object()) {
    return utils::MakeUnexpected(FieldError("Request body must be a JSON object"));
  }
  if (auto fields = CheckFields(body, {"ctx", "id", "type", "score", "timestamp"}); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  auto ctx = RequiredString(body, "ctx");
  auto id = RequiredString(body, "id");
  auto type_str = RequiredString(body, "type");
  for (const auto* field : {&ctx, &id, &type_str}) {
    if (!*field) {
      return utils::MakeUnexpected(field->error());
    }
  }

  const auto parsed_type = ParseEventType(*type_str);
  if (!parsed_type) {
    return utils::MakeUnexpected(FieldError("Invalid type: " + *type_str + " (must be ADD, SET, or DEL)"));
  }
  const events::EventType event_type = *parsed_type;

  int score = 0;
  if (event_type != events::EventType::DEL) {
    const auto score_field = body.find("score");
    if (score_field == body.end()) {
      return utils::MakeUnexpected(FieldError(*type_str + " type requires 'score' field"));
    }
    // Scores are integers. Reject non-integer (float) values instead of
    // silently truncating, to match the TCP integer contract; the value range
    // itself is enforced by the shared write path.
    const auto raw_score = JsonInteger(*score_field);
    if (!raw_score) {
      return utils::MakeUnexpected(FieldError("Field 'score' must be an integer"));
    }
    if (*raw_score < std::numeric_limits<int>::min() || *raw_score > std::numeric_limits<int>::max()) {
      return utils::MakeUnexpected(FieldError("Field 'score' is out of range, got " + score_field->dump()));
    }
    score = static_cast<int>(*raw_score);
  }

  uint64_t timestamp = 0;
  if (const auto timestamp_field = body.find("timestamp"); timestamp_field != body.end()) {
    // A JSON unsigned integer admits exactly the uint64 set ParseTimestamp
    // admits on TCP.
    if (!timestamp_field->is_number_unsigned()) {
      return utils::MakeUnexpected(FieldError("Field 'timestamp' must be an unsigned integer"));
    }
    timestamp = timestamp_field->get<uint64_t>();
  }

  Command command;
  command.type = CommandType::kEvent;
  command.ctx = std::move(*ctx);
  command.id = std::move(*id);
  command.score = score;
  command.event_type = event_type;
  command.timestamp = timestamp;
  return command;
}

utils::Expected<std::optional<std::string>, utils::Error> QueryIdentifier(std::string_view target,
                                                                          std::string_view field, bool field_required) {
  const size_t question = target.find('?');
  const std::string_view query = question == std::string_view::npos ? std::string_view{} : target.substr(question + 1);

  std::vector<std::pair<std::string_view, std::string_view>> raw_pairs;
  size_t start = 0;
  while (start < query.size()) {
    size_t end = query.find('&', start);
    if (end == std::string_view::npos) {
      end = query.size();
    }
    const std::string_view segment = query.substr(start, end - start);
    start = end + 1;
    if (segment.empty()) {
      continue;
    }
    const size_t equals = segment.find('=');
    raw_pairs.emplace_back(segment.substr(0, equals),
                           equals == std::string_view::npos ? std::string_view{} : segment.substr(equals + 1));
  }

  // A query that does not name the field leaves the request on the body path, malformed escapes included.
  const bool names_field = std::any_of(raw_pairs.begin(), raw_pairs.end(), [field](const auto& raw) {
    const auto key = PercentDecode(raw.first);
    return key && *key == field;
  });
  if (!names_field && !field_required) {
    return std::optional<std::string>();
  }

  std::vector<std::pair<std::string, std::string>> pairs;
  pairs.reserve(raw_pairs.size());
  for (const auto& [raw_key, raw_value] : raw_pairs) {
    auto key = PercentDecode(raw_key);
    if (!key) {
      return utils::MakeUnexpected(key.error());
    }
    auto value = PercentDecode(raw_value);
    if (!value) {
      return utils::MakeUnexpected(value.error());
    }
    pairs.emplace_back(std::move(*key), std::move(*value));
  }

  const auto named =
      std::count_if(pairs.begin(), pairs.end(), [field](const auto& pair) { return pair.first == field; });
  for (const auto& pair : pairs) {
    if (pair.first != field) {
      return utils::MakeUnexpected(FieldError("Unknown field: " + pair.first));
    }
  }
  if (named > 1) {
    return utils::MakeUnexpected(FieldError("Field given more than once: " + std::string(field)));
  }
  if (named == 0) {
    return utils::MakeUnexpected(MissingFieldError(field));
  }
  return std::optional<std::string>(std::move(pairs.front().second));
}

}  // namespace nvecd::server
