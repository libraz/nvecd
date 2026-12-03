/**
 * @file filter_parser.cpp
 * @brief Simple filter expression parser implementation
 */

#include "server/filter_parser.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include "server/argument_validation.h"
#include "server/command_parser.h"
#include "utils/wire_limits.h"

namespace nvecd::server {

namespace {

constexpr std::string_view kInPrefix = "in(";
constexpr std::string_view kNinPrefix = "nin(";

/// Type a value by its spelling: true/false, then a decimal integer, then a
/// finite decimal literal; anything else (nan, inf, hex) stays a string.
vectors::MetadataValue ParseValue(const std::string& val) {
  if (val == "true") {
    return true;
  }
  if (val == "false") {
    return false;
  }
  if (auto integer = ParseDecimalInteger(val)) {
    return *integer;
  }
  if (auto number = ParseDecimalNumber(val)) {
    return *number;
  }
  return val;
}

struct Operator {
  std::string_view text;
  vectors::FilterOp op;
};

/// The operator starting at pair[pos], the longest when several do; nullptr when none.
const Operator* OperatorAt(std::string_view pair, size_t pos) {
  static constexpr Operator kOperators[] = {{"!=", vectors::FilterOp::kNe}, {">=", vectors::FilterOp::kGe},
                                            {"<=", vectors::FilterOp::kLe}, {"=", vectors::FilterOp::kEq},
                                            {">", vectors::FilterOp::kGt},  {"<", vectors::FilterOp::kLt},
                                            {":", vectors::FilterOp::kEq}};
  for (const auto& candidate : kOperators) {
    if (pair.compare(pos, candidate.text.size(), candidate.text) == 0) {
      return &candidate;
    }
  }
  return nullptr;
}

/// A value as typed for storage or comparison: a quoted value is always a string.
vectors::MetadataValue TypedValue(utils::FieldText&& field) {
  if (field.quoted) {
    return std::move(field.text);
  }
  return ParseValue(field.text);
}

utils::Unexpected<utils::Error> InvalidCondition(std::string_view pair) {
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "Invalid filter condition: " + std::string(pair)));
}

/// Parse the members of an in()/nin() list; @p list is the text between the parentheses of @p pair.
utils::Expected<void, utils::Error> ParseListMembers(std::string_view pair, std::string_view list,
                                                     utils::QuoteRule rule, vectors::FilterCondition& condition) {
  if (rule == utils::QuoteRule::kLiteral) {
    size_t start = 0;
    while (true) {
      const size_t separator = list.find('|', start);
      const std::string item(list.substr(start, separator == std::string_view::npos ? separator : separator - start));
      if (item.empty()) {
        return InvalidCondition(pair);
      }
      condition.values.push_back(ParseValue(item));
      if (separator == std::string_view::npos) {
        return {};
      }
      start = separator + 1;
    }
  }
  for (const std::string_view element : utils::SplitQuotedList(list, "|")) {
    if (element.empty()) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "in() contains an empty value"));
    }
    auto member = utils::ReadElement(element);
    if (!member) {
      return utils::MakeUnexpected(member.error());
    }
    condition.values.push_back(TypedValue(std::move(*member)));
  }
  return {};
}

/**
 * @brief Parse one condition: `<key><op><value>`, the operator being the first one in the text
 *
 * Under kLiteral every byte is itself and an in()/nin() list needs at least one
 * member character. Under kQuoted a value (or list member) may be quoted, and a
 * quote opening before the operator sits at the key position.
 */
utils::Expected<vectors::FilterCondition, utils::Error> ParseCondition(std::string_view pair, utils::QuoteRule rule) {
  const bool quoting = rule == utils::QuoteRule::kQuoted;
  size_t operator_pos = 0;
  const Operator* selected = nullptr;
  for (; operator_pos < pair.size(); ++operator_pos) {
    if (quoting && utils::OpensQuoteAt(pair, operator_pos)) {
      return utils::MakeUnexpected(utils::QuotedValueNotAllowed());
    }
    selected = OperatorAt(pair, operator_pos);
    if (selected != nullptr) {
      break;
    }
  }
  if (selected == nullptr || operator_pos == 0) {
    return InvalidCondition(pair);
  }

  vectors::FilterCondition condition;
  condition.field = std::string(pair.substr(0, operator_pos));
  condition.op = selected->op;
  const std::string_view value = pair.substr(operator_pos + selected->text.size());
  if (value.empty()) {
    return InvalidCondition(pair);
  }

  // A list is `in(...)` / `nin(...)` after an equality operator; kLiteral also needs one member byte.
  const size_t min_list_size = quoting ? 1 : 2;
  const bool is_in = value.size() >= kInPrefix.size() + min_list_size && value.rfind(kInPrefix, 0) == 0;
  const bool is_nin = value.size() >= kNinPrefix.size() + min_list_size && value.rfind(kNinPrefix, 0) == 0;
  if (selected->op == vectors::FilterOp::kEq && (is_in || is_nin) && value.back() == ')') {
    const size_t prefix = is_nin ? kNinPrefix.size() : kInPrefix.size();
    condition.op = is_nin ? vectors::FilterOp::kNotIn : vectors::FilterOp::kIn;
    auto members = ParseListMembers(pair, value.substr(prefix, value.size() - prefix - 1), rule, condition);
    if (!members) {
      return utils::MakeUnexpected(members.error());
    }
    return condition;
  }

  if (!quoting) {
    condition.value = ParseValue(std::string(value));
    return condition;
  }
  auto field = utils::ReadElement(value, utils::OpensQuoteAfter(selected->text.back()));
  if (!field) {
    return utils::MakeUnexpected(field.error());
  }
  condition.value = TypedValue(std::move(*field));
  return condition;
}

/**
 * @brief Parse a ','-separated condition list
 *
 * kLiteral skips empty conditions; kQuoted rejects one with @p empty_text.
 */
utils::Expected<std::vector<vectors::FilterCondition>, utils::Error> ParseConditions(std::string_view expr,
                                                                                     utils::QuoteRule rule,
                                                                                     const char* empty_text) {
  std::vector<vectors::FilterCondition> conditions;
  if (expr.empty()) {
    return conditions;
  }
  if (rule == utils::QuoteRule::kLiteral) {
    size_t pos = 0;
    while (pos < expr.size()) {
      const size_t comma = std::min(expr.find(',', pos), expr.size());
      const std::string_view pair = expr.substr(pos, comma - pos);
      pos = comma + 1;
      if (pair.empty()) {
        continue;
      }
      auto condition = ParseCondition(pair, rule);
      if (!condition) {
        return utils::MakeUnexpected(condition.error());
      }
      conditions.push_back(std::move(*condition));
    }
    return conditions;
  }
  for (const std::string_view pair : utils::SplitQuotedList(expr, ",")) {
    if (pair.empty()) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, empty_text));
    }
    auto condition = ParseCondition(pair, rule);
    if (!condition) {
      return utils::MakeUnexpected(condition.error());
    }
    conditions.push_back(std::move(*condition));
  }
  return conditions;
}

}  // namespace

utils::Expected<vectors::MetadataFilter, utils::Error> ParseSimpleFilter(const std::string& expr,
                                                                         utils::QuoteRule rule) {
  auto conditions = ParseConditions(expr, rule, "filter contains an empty condition");
  if (!conditions) {
    return utils::MakeUnexpected(conditions.error());
  }
  vectors::MetadataFilter filter;
  filter.conditions = std::move(*conditions);
  return filter;
}

utils::Expected<void, utils::Error> ApplyFilterExpression(std::string_view expr, Command& cmd) {
  cmd.filter_expr = expr;
  auto filter = ParseSimpleFilter(cmd.filter_expr);
  if (!filter) {
    return utils::MakeUnexpected(filter.error());
  }
  cmd.filter = std::move(*filter);
  return {};
}

utils::Expected<void, utils::Error> ValidateMetadata(const vectors::Metadata& metadata) {
  for (const auto& entry : metadata) {
    const std::string& key = entry.first;
    const bool addressable =
        !key.empty() && utils::IsSingleToken(key) && key.find_first_of(kFilterSyntaxCharacters) == std::string::npos;
    if (!addressable) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kCommandInvalidArgument,
          "Metadata keys must be non-empty with no whitespace, control character, ',' or filter operator (: = < > !)"));
    }
  }
  return {};
}

utils::Expected<vectors::Metadata, utils::Error> ParseMetadataPairs(const std::string& expr, utils::QuoteRule rule) {
  auto conditions = ParseConditions(expr, rule, "metadata contains an empty pair");
  if (!conditions) {
    return utils::MakeUnexpected(conditions.error());
  }
  vectors::Metadata metadata;
  for (auto& condition : *conditions) {
    // A stored value is a single value: comparisons and in(...) / nin(...) lists have no
    // metadata meaning, so they are rejected rather than reduced to one.
    if (condition.op != vectors::FilterOp::kEq) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kCommandInvalidArgument,
          "METASET accepts only key:value pairs, got " + condition.field + " with a comparison or in(...) value"));
    }
    if (rule == utils::QuoteRule::kQuoted && metadata.count(condition.field) != 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "Duplicate metadata key: " + condition.field));
    }
    metadata[condition.field] = std::move(condition.value);
  }
  // A legacy record never carried an empty pair list; one that does is rejected as it always was.
  if (rule == utils::QuoteRule::kLiteral && metadata.empty()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "METASET record carries no key:value pair"));
  }
  if (auto valid = ValidateMetadata(metadata); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  return metadata;
}

}  // namespace nvecd::server
