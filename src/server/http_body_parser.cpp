/**
 * @file http_body_parser.cpp
 * @brief JSON request body readers for HTTP handlers
 */

#include "server/http_body_parser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <unordered_set>
#include <utility>

#include "config/config.h"
#include "server/argument_validation.h"
#include "server/filter_parser.h"
#include "similarity/similarity_result.h"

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

/// A body whose shape is wrong: not a JSON object, or a member missing, unknown or repeated.
utils::Error ShapeError(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kCommandSyntaxError, message);
}

/// A member whose value is wrong.
utils::Error FieldError(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, message);
}

/// Error for a field whose JSON type is wrong; @p expected reads as "a string".
utils::Error FieldTypeError(std::string_view field, std::string_view expected) {
  return FieldError("Field '" + std::string(field) + "' must be " + std::string(expected));
}

/// Type a JSON scalar as a metadata value; @p path names the member in the error.
utils::Expected<vectors::MetadataValue, utils::Error> ScalarField(const json& item, const std::string& path) {
  if (item.is_string()) {
    return vectors::MetadataValue(std::in_place_type<std::string>, item.get<std::string>());
  }
  if (item.is_boolean()) {
    return vectors::MetadataValue(std::in_place_type<bool>, item.get<bool>());
  }
  if (item.is_number_unsigned() && item.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    // Beyond int64: a double, the type TCP gives the same spelling.
    return vectors::MetadataValue(std::in_place_type<double>, static_cast<double>(item.get<uint64_t>()));
  }
  if (item.is_number_integer()) {
    return vectors::MetadataValue(std::in_place_type<int64_t>, item.get<int64_t>());
  }
  if (item.is_number_float()) {
    const double number = item.get<double>();
    if (!std::isfinite(number)) {
      return utils::MakeUnexpected(FieldTypeError(path, "a finite number"));
    }
    return vectors::MetadataValue(std::in_place_type<double>, number);
  }
  return utils::MakeUnexpected(FieldTypeError(path, "a string, number or boolean"));
}

/// Read an optional string field whose value must be one of @p allowed, spelled exactly.
utils::Expected<std::optional<std::string>, utils::Error> OptionalEnum(const json& body, const char* field,
                                                                       const std::vector<std::string_view>& allowed) {
  auto value = OptionalString(body, field);
  if (!value || !value->has_value()) {
    return value;
  }
  if (std::find(allowed.begin(), allowed.end(), **value) == allowed.end()) {
    return utils::MakeUnexpected(FieldError(config::InvalidEnumText(field, **value, allowed)));
  }
  return value;
}

/**
 * @brief Parser callback state that finds the first member repeating a key of its own object
 *
 * One key set per open object. A path is the dotted chain of member names from the innermost
 * enclosing array element (or the document root) down to the repeated member.
 */
class DuplicateMemberFinder {
 public:
  bool Visit(json::parse_event_t event, const json& parsed) {
    switch (event) {
      case json::parse_event_t::object_start:
        frames_.push_back(Frame{true, ChildPrefix(), {}, nullptr});
        break;
      case json::parse_event_t::array_start:
        frames_.push_back(Frame{false, {}, {}, nullptr});
        break;
      case json::parse_event_t::object_end:
      case json::parse_event_t::array_end:
        frames_.pop_back();
        break;
      case json::parse_event_t::key: {
        Frame& frame = frames_.back();
        const auto [it, inserted] = frame.keys.insert(parsed.get<std::string>());
        if (!inserted && !duplicate_.has_value()) {
          duplicate_ = frame.prefix + *it;
        }
        frame.last_key = &*it;
        break;
      }
      case json::parse_event_t::value:
        break;
    }
    return true;
  }

  /// Path of the first repeated member in document order, if any.
  const std::optional<std::string>& duplicate() const { return duplicate_; }

 private:
  struct Frame {
    bool is_object;
    std::string prefix;
    std::unordered_set<std::string> keys;
    const std::string* last_key;  // element of keys, read only before the next frame is pushed
  };

  std::string ChildPrefix() const {
    if (frames_.empty() || !frames_.back().is_object || frames_.back().last_key == nullptr) {
      return {};
    }
    return frames_.back().prefix + *frames_.back().last_key + ".";
  }

  std::vector<Frame> frames_;
  std::optional<std::string> duplicate_;
};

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
      return utils::MakeUnexpected(ShapeError("Invalid percent-encoding in query string"));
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
  DuplicateMemberFinder finder;
  auto parsed = json::parse(
      body, [&finder](int /*depth*/, json::parse_event_t event, json& value) { return finder.Visit(event, value); },
      false);
  if (parsed.is_discarded()) {
    return utils::MakeUnexpected(ShapeError("Invalid JSON body"));
  }
  if (!parsed.is_object()) {
    return utils::MakeUnexpected(ShapeError("Request body must be a JSON object"));
  }
  if (finder.duplicate().has_value()) {
    return utils::MakeUnexpected(ShapeError("Field given more than once: " + *finder.duplicate()));
  }
  return parsed;
}

namespace {

template <typename Allowed>
utils::Expected<void, utils::Error> CheckFieldsIn(const json& body, const Allowed& allowed, std::string_view parent) {
  for (const auto& item : body.items()) {
    const std::string& key = item.key();
    if (std::find(allowed.begin(), allowed.end(), key) != allowed.end()) {
      continue;
    }
    return utils::MakeUnexpected(
        ShapeError("Unknown field: " + (parent.empty() ? key : std::string(parent) + "." + key)));
  }
  return {};
}

}  // namespace

utils::Expected<void, utils::Error> CheckFields(const json& body, std::initializer_list<std::string_view> allowed,
                                                std::string_view parent) {
  return CheckFieldsIn(body, allowed, parent);
}

utils::Expected<void, utils::Error> CheckFields(const json& body, const std::vector<std::string_view>& allowed,
                                                std::string_view parent) {
  return CheckFieldsIn(body, allowed, parent);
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
  return ShapeError("Missing field: " + std::string(field));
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

namespace {

/// Operator of a typed filter object member; nullopt for any other name.
std::optional<vectors::FilterOp> FilterOperator(std::string_view name) {
  struct Operator {
    std::string_view name;
    vectors::FilterOp op;
  };
  constexpr Operator kOperators[] = {{"ne", vectors::FilterOp::kNe},    {"gt", vectors::FilterOp::kGt},
                                     {"ge", vectors::FilterOp::kGe},    {"lt", vectors::FilterOp::kLt},
                                     {"le", vectors::FilterOp::kLe},    {"in", vectors::FilterOp::kIn},
                                     {"nin", vectors::FilterOp::kNotIn}};
  for (const auto& candidate : kOperators) {
    if (candidate.name == name) {
      return candidate.op;
    }
  }
  return std::nullopt;
}

/// Build the conditions of a non-empty typed filter object; JSON types are kept, so "007" stays a string.
utils::Expected<vectors::MetadataFilter, utils::Error> ParseFilterObject(const json& object) {
  vectors::MetadataFilter filter;
  for (const auto& [key, spec] : object.items()) {
    // A filter key is one a metadata pair could have stored.
    if (auto valid = ValidateMetadata(vectors::Metadata{{key, vectors::MetadataValue{}}}); !valid) {
      return utils::MakeUnexpected(valid.error());
    }
    const std::string path = "filter." + key;
    if (!spec.is_object()) {
      auto value = ScalarField(spec, path);
      if (!value) {
        return utils::MakeUnexpected(value.error());
      }
      filter.conditions.push_back(vectors::FilterCondition{key, vectors::FilterOp::kEq, std::move(*value), {}});
      continue;
    }
    if (spec.empty()) {
      return utils::MakeUnexpected(FieldError("Field '" + path + "' has no operators"));
    }
    for (const auto& [op_name, operand] : spec.items()) {
      const auto op = FilterOperator(op_name);
      if (!op) {
        return utils::MakeUnexpected(FieldError("Field '" + path + "' has an unknown operator: " + op_name));
      }
      const std::string op_path = path + "." + op_name;
      vectors::FilterCondition condition{key, *op, {}, {}};
      if (*op == vectors::FilterOp::kIn || *op == vectors::FilterOp::kNotIn) {
        if (!operand.is_array() || operand.empty()) {
          return utils::MakeUnexpected(FieldTypeError(op_path, "a non-empty array"));
        }
        condition.values.reserve(operand.size());
        for (const auto& element : operand) {
          auto value = ScalarField(element, op_path);
          if (!value) {
            return utils::MakeUnexpected(value.error());
          }
          condition.values.push_back(std::move(*value));
        }
      } else {
        auto value = ScalarField(operand, op_path);
        if (!value) {
          return utils::MakeUnexpected(value.error());
        }
        condition.value = std::move(*value);
      }
      filter.conditions.push_back(std::move(condition));
    }
  }
  return filter;
}

}  // namespace

utils::Expected<void, utils::Error> FilterField(const json& body, Command& command) {
  const auto it = body.find("filter");
  if (it == body.end()) {
    return {};
  }
  if (it->is_string()) {
    return ApplyFilterExpression(it->get<std::string>(), command);
  }
  if (!it->is_object()) {
    return utils::MakeUnexpected(FieldTypeError("filter", "a string or an object"));
  }
  if (it->empty()) {
    return {};
  }
  auto filter = ParseFilterObject(*it);
  if (!filter) {
    return utils::MakeUnexpected(filter.error());
  }
  // A leading comma is an empty condition, so no string filter that parses shares this cache key.
  command.filter_expr = "," + it->dump();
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
  auto mode = OptionalEnum(
      body, "mode", {similarity::kSearchModeEvents, similarity::kSearchModeVectors, similarity::kSearchModeFusion});
  if (!mode) {
    return utils::MakeUnexpected(mode.error());
  }
  command.mode = mode->has_value() ? std::move(**mode) : std::string(similarity::kSearchModeFusion);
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
  if (auto fields = CheckFields(*it, {"field", "limit"}, "diversify"); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  const auto field = it->find("field");
  if (field == it->end()) {
    return utils::MakeUnexpected(MissingFieldError("diversify.field"));
  }
  if (!field->is_string()) {
    return utils::MakeUnexpected(FieldTypeError("diversify.field", "a string"));
  }
  const auto limit_field = it->find("limit");
  if (limit_field == it->end()) {
    return utils::MakeUnexpected(MissingFieldError("diversify.limit"));
  }
  const auto limit = JsonInteger(*limit_field);
  if (!limit) {
    return utils::MakeUnexpected(FieldError("Field 'diversify.limit' must be an integer"));
  }
  auto cap = ValidateDiversify(field->get<std::string>(), *limit, max_top_k);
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
  command.max_seeds = *seeds;
  return {};
}

utils::Expected<void, utils::Error> RankingFields(const json& body, Command& command) {
  auto events_norm = OptionalEnum(body, "events_norm", {kEventsNormNone, kEventsNormPopularity});
  if (!events_norm) {
    return utils::MakeUnexpected(events_norm.error());
  }
  if (events_norm->has_value()) {
    command.events_norm = std::move(**events_norm);
  }
  auto fusion = OptionalEnum(body, "fusion_method", {kFusionLinear, kFusionRrf});
  if (!fusion) {
    return utils::MakeUnexpected(fusion.error());
  }
  if (fusion->has_value()) {
    command.fusion_method = std::move(**fusion);
  }
  return {};
}

utils::Expected<void, utils::Error> OptionEffectFields(const json& body, const Command& command) {
  return ValidateOptionEffect(command.mode, body.contains("adaptive"), body.contains("events_norm"),
                              body.contains("fusion_method"), OptionSurface::kHttp);
}

utils::Expected<void, utils::Error> ExploreField(const json& body, Command& command) {
  const auto it = body.find("explore");
  if (it == body.end()) {
    return {};
  }
  if (!it->is_object()) {
    return utils::MakeUnexpected(FieldTypeError("explore", "an object"));
  }
  if (auto fields = CheckFields(*it, {"ratio", "max_popularity"}, "explore"); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  const auto ratio = it->find("ratio");
  if (ratio == it->end()) {
    return utils::MakeUnexpected(MissingFieldError("explore.ratio"));
  }
  if (!JsonNumberIsFinite(*ratio)) {
    return utils::MakeUnexpected(FieldTypeError("explore.ratio", "a finite number"));
  }
  const auto max_popularity = it->find("max_popularity");
  if (max_popularity == it->end()) {
    return utils::MakeUnexpected(MissingFieldError("explore.max_popularity"));
  }
  if (!JsonNumberIsFinite(*max_popularity)) {
    return utils::MakeUnexpected(FieldTypeError("explore.max_popularity", "a finite number"));
  }
  // The JSON spelling of each number is what the error message echoes, as TCP echoes its token.
  auto explore =
      ValidateExplore(ratio->get<double>(), max_popularity->get<double>(), ratio->dump(), max_popularity->dump());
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
  if (value.empty()) {
    return metadata;
  }
  for (const auto& [key, item] : value.items()) {
    auto typed = ScalarField(item, "metadata." + key);
    if (!typed) {
      return utils::MakeUnexpected(typed.error());
    }
    metadata.emplace(key, std::move(*typed));
  }
  if (auto valid = ValidateMetadata(metadata); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  return metadata;
}

utils::Expected<Command, utils::Error> ParseEventObject(const json& body) {
  if (!body.is_object()) {
    return utils::MakeUnexpected(ShapeError("Request body must be a JSON object"));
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
    return utils::MakeUnexpected(FieldError(config::InvalidEnumText("type", *type_str, {"ADD", "SET", "DEL"})));
  }
  const events::EventType event_type = *parsed_type;

  int score = 0;
  if (event_type != events::EventType::DEL) {
    const auto score_field = body.find("score");
    if (score_field == body.end()) {
      return utils::MakeUnexpected(MissingFieldError("score"));
    }
    // Scores are integers. Reject non-integer (float) values instead of
    // silently truncating, to match the TCP integer contract.
    const auto raw_score = JsonInteger(*score_field);
    if (!raw_score) {
      return utils::MakeUnexpected(FieldError("Field 'score' must be an integer"));
    }
    if (auto checked = CheckEventScore(*raw_score, score_field->dump()); !checked) {
      return utils::MakeUnexpected(checked.error());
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

utils::Expected<QueryArguments, utils::Error> ReadQuery(std::string_view target,
                                                        std::initializer_list<std::string_view> allowed) {
  const size_t question = target.find('?');
  const std::string_view query = question == std::string_view::npos ? std::string_view{} : target.substr(question + 1);

  QueryArguments arguments;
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
    auto key = PercentDecode(segment.substr(0, equals));
    if (!key) {
      return utils::MakeUnexpected(key.error());
    }
    if (std::find(allowed.begin(), allowed.end(), *key) == allowed.end()) {
      return utils::MakeUnexpected(ShapeError("Unknown field: " + *key));
    }
    auto value = PercentDecode(equals == std::string_view::npos ? std::string_view{} : segment.substr(equals + 1));
    if (!value) {
      return utils::MakeUnexpected(value.error());
    }
    if (const auto inserted = arguments.emplace(*key, std::move(*value)); !inserted.second) {
      return utils::MakeUnexpected(ShapeError("Field given more than once: " + *key));
    }
  }
  return arguments;
}

utils::Expected<std::string, utils::Error> RequiredQueryParameter(const QueryArguments& arguments,
                                                                  std::string_view name) {
  const auto found = arguments.find(std::string(name));
  if (found == arguments.end() || found->second.empty()) {
    return utils::MakeUnexpected(ShapeError("Missing query parameter: " + std::string(name)));
  }
  return found->second;
}

bool IsJsonMediaType(std::string_view content_type) {
  static constexpr std::string_view kJson = "application/json";
  std::string_view media_type = content_type.substr(0, content_type.find(';'));
  const size_t first = media_type.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return false;
  }
  media_type = media_type.substr(first, media_type.find_last_not_of(" \t") - first + 1);
  return media_type.size() == kJson.size() &&
         std::equal(media_type.begin(), media_type.end(), kJson.begin(),
                    [](char lhs, char rhs) { return std::tolower(static_cast<unsigned char>(lhs)) == rhs; });
}

}  // namespace nvecd::server
