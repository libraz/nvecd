/**
 * @file variable_handler.cpp
 * @brief Handler for SET/GET/SHOW VARIABLES commands implementation
 */

#include "server/handlers/variable_handler.h"

#include <cstddef>
#include <sstream>
#include <string_view>

#include "utils/response_words.h"

namespace nvecd::server::handlers {

namespace {
constexpr std::string_view kMutableSuffix = " (mutable)";
constexpr std::string_view kImmutableSuffix = " (immutable)";

char AsciiToLower(char character) {
  return (character >= 'A' && character <= 'Z') ? static_cast<char>(character - 'A' + 'a') : character;
}

/// SQL LIKE over the whole of @p value: '%' matches any run, '_' one character, ASCII case-insensitive, no escape.
bool MatchLikePattern(std::string_view value, std::string_view pattern) {
  size_t value_pos = 0;
  size_t pattern_pos = 0;
  size_t star = std::string_view::npos;
  size_t star_match = 0;
  while (value_pos < value.size()) {
    if (pattern_pos < pattern.size() &&
        (pattern[pattern_pos] == '_' || AsciiToLower(pattern[pattern_pos]) == AsciiToLower(value[value_pos]))) {
      ++value_pos;
      ++pattern_pos;
    } else if (pattern_pos < pattern.size() && pattern[pattern_pos] == '%') {
      star = pattern_pos;
      ++pattern_pos;
      star_match = value_pos;
    } else if (star != std::string_view::npos) {
      pattern_pos = star + 1;
      ++star_match;
      value_pos = star_match;
    } else {
      return false;
    }
  }
  while (pattern_pos < pattern.size() && pattern[pattern_pos] == '%') {
    ++pattern_pos;
  }
  return pattern_pos == pattern.size();
}

/// One "<name>: <value> (mutable|immutable)" line of a VARIABLES reply.
void AppendVariableLine(std::ostringstream& oss, const std::string& name, const std::string& value, bool is_mutable) {
  oss << name << ": " << value << (is_mutable ? kMutableSuffix : kImmutableSuffix) << "\r\n";
}

}  // namespace

utils::Expected<std::string, utils::Error> HandleSet(config::RuntimeVariableManager* manager,
                                                     const std::string& variable_name, const std::string& value) {
  if (manager == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "RuntimeVariableManager not initialized"));
  }

  auto result = manager->SetVariable(variable_name, value);
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }

  return std::string("OK SET\r\n");
}

utils::Expected<std::string, utils::Error> HandleShowVariables(config::RuntimeVariableManager* manager,
                                                               const std::string& pattern) {
  if (manager == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "RuntimeVariableManager not initialized"));
  }

  // The pattern takes the same "perf." input alias as a variable name.
  const std::string canonical_pattern = config::RuntimeVariableManager::CanonicalName(pattern);
  const auto variables = manager->GetAllVariables();
  std::ostringstream lines;
  size_t count = 0;
  for (const auto& [name, info] : variables) {
    if (pattern.empty() || MatchLikePattern(name, canonical_pattern)) {
      AppendVariableLine(lines, name, info.value, info.mutable_);
      ++count;
    }
  }

  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyVariables << " " << count << "\r\n"
      << lines.str() << utils::kEndLine << "\r\n";
  return oss.str();
}

utils::Expected<std::string, utils::Error> HandleGet(config::RuntimeVariableManager* manager,
                                                     const std::string& variable_name) {
  if (manager == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "RuntimeVariableManager not initialized"));
  }

  auto result = manager->GetVariable(variable_name);
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }

  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyVariables << " 1\r\n";
  AppendVariableLine(oss, config::RuntimeVariableManager::CanonicalName(variable_name), *result,
                     config::RuntimeVariableManager::IsMutable(variable_name));
  oss << utils::kEndLine << "\r\n";
  return oss.str();
}

}  // namespace nvecd::server::handlers
