/**
 * @file argument_validation.cpp
 * @brief Field validators shared by the TCP parser and the HTTP handlers
 */

#include "server/argument_validation.h"

#include <cctype>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config/config.h"
#include "events/id_validation.h"
#include "similarity/similarity_result.h"
#include "utils/quoted_value.h"

namespace nvecd::server {

namespace {

size_t ScanDigits(std::string_view text, size_t pos) {
  while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0) {
    ++pos;
  }
  return pos;
}

size_t ScanSign(std::string_view text, size_t pos) {
  return (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ? pos + 1 : pos;
}

/// Length of the longest prefix of @p text that is a decimal literal, 0 if none.
size_t ScanDecimalLiteral(std::string_view text) {
  size_t pos = ScanSign(text, 0);
  const size_t int_end = ScanDigits(text, pos);
  bool has_digits = int_end > pos;
  pos = int_end;
  if (pos < text.size() && text[pos] == '.') {
    const size_t frac_end = ScanDigits(text, pos + 1);
    if (frac_end > pos + 1 || has_digits) {
      has_digits = has_digits || frac_end > pos + 1;
      pos = frac_end;
    }
  }
  if (!has_digits) {
    return 0;
  }
  if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
    const size_t exp_start = ScanSign(text, pos + 1);
    const size_t exp_end = ScanDigits(text, exp_start);
    if (exp_end > exp_start) {
      pos = exp_end;
    }
  }
  return pos;
}

/// True for "+-5" and "++5": a leading '+' is followed by at most the digits.
bool HasSecondSign(std::string_view text) {
  return text.size() >= 2 && text[0] == '+' && (text[1] == '+' || text[1] == '-');
}

/// A scanned integer token; an out-of-range value is saturated.
struct ScannedInteger {
  bool valid = false;
  bool out_of_range = false;
  int64_t value = 0;
};

/// Scan an integer token: optional sign, digits only.
ScannedInteger ScanInteger(std::string_view text) {
  const size_t start = (!text.empty() && text[0] == '+') ? 1 : 0;
  const char* first = text.data() + start;
  const char* last = text.data() + text.size();
  ScannedInteger scanned;
  const auto [ptr, ec] = std::from_chars(first, last, scanned.value);
  if (ptr == first || ptr != last || HasSecondSign(text)) {
    scanned.value = 0;
    return scanned;
  }
  scanned.valid = true;
  if (ec == std::errc::result_out_of_range) {
    scanned.out_of_range = true;
    scanned.value = *first == '-' ? std::numeric_limits<int64_t>::min() : std::numeric_limits<int64_t>::max();
  }
  return scanned;
}

/// Largest top_k or diversify limit accepted; no configured maximum falls back to the int range.
int64_t EffectiveTopKLimit(uint32_t max_top_k) {
  return max_top_k > 0 ? static_cast<int64_t>(max_top_k) : std::numeric_limits<int>::max();
}

utils::Expected<int, utils::Error> CheckTopK(int64_t value, uint32_t max_top_k, std::string_view spelling) {
  if (value <= 0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandInvalidTopK,
                                                  "top_k must be positive, got " + std::string(spelling)));
  }
  const int64_t limit = EffectiveTopKLimit(max_top_k);
  if (value > limit) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidTopK,
                         "top_k " + std::string(spelling) + " exceeds maximum allowed: " + std::to_string(limit)));
  }
  return static_cast<int>(value);
}

bool IsValidDiversifyField(std::string_view field) {
  return !field.empty() && field.find_first_of(kFilterSyntaxCharacters) == std::string_view::npos;
}

utils::Error InvalidDiversify(std::string_view spelling) {
  return utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                          "Invalid diversify value: " + std::string(spelling) + " (expected <field>:<n>)");
}

utils::Expected<vectors::FieldCap, utils::Error> CheckDiversify(const std::string& field, int64_t value,
                                                                uint32_t max_top_k, std::string_view spelling) {
  const int64_t limit = EffectiveTopKLimit(max_top_k);
  if (value < 1 || value > limit) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kCommandInvalidArgument,
        "diversify limit " + std::string(spelling) + " is out of range (1 to " + std::to_string(limit) + ")"));
  }
  return vectors::FieldCap{field, static_cast<int>(value)};
}

utils::Expected<int, utils::Error> CheckSeeds(int64_t value, std::string_view spelling) {
  if (value < 1 || value > utils::kMaxRecSeeds) {
    return utils::MakeUnexpected(InvalidSeeds(spelling));
  }
  return static_cast<int>(value);
}

}  // namespace

utils::Error InvalidSeeds(std::string_view spelling) {
  return utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                          "Invalid max_seeds value: " + std::string(spelling) + " (must be between 1 and " +
                              std::to_string(utils::kMaxRecSeeds) + ")");
}

utils::Expected<void, utils::Error> ValidateContextId(const std::string& ctx) {
  if (auto id_check = events::ValidateIdentifier("Context", ctx); !id_check) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, id_check.error().message()));
  }
  return {};
}

utils::Expected<bool, utils::Error> ParseOnOff(std::string_view name, std::string_view text) {
  if (const auto flag = config::ParseBooleanWord(text)) {
    return *flag;
  }
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, config::InvalidBooleanText(name, text)));
}

utils::Expected<std::vector<std::string>, utils::Error> ValidateExcludeIds(const std::vector<std::string>& ids) {
  if (ids.size() > utils::kMaxExcludeIds) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                                                  "exclude accepts at most " + std::to_string(utils::kMaxExcludeIds) +
                                                      " IDs, got " + std::to_string(ids.size())));
  }
  std::vector<std::string> unique;
  unique.reserve(ids.size());
  std::unordered_set<std::string_view> seen;
  for (const auto& id : ids) {
    if (id.empty()) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "exclude contains an empty ID"));
    }
    if (auto id_check = ValidateItemId(id); !id_check) {
      return utils::MakeUnexpected(id_check.error());
    }
    if (seen.insert(id).second) {
      unique.push_back(id);
    }
  }
  return unique;
}

utils::Expected<std::vector<std::string>, utils::Error> ParseExcludeList(std::string_view text) {
  std::vector<std::string> ids;
  if (!text.empty()) {
    const auto elements = utils::SplitQuotedList(text, "|");
    ids.reserve(elements.size());
    for (const std::string_view element : elements) {
      auto id = utils::ReadElement(element);
      if (!id) {
        return utils::MakeUnexpected(id.error());
      }
      ids.push_back(std::move(id->text));
    }
  }
  return ValidateExcludeIds(ids);
}

utils::Expected<vectors::FieldCap, utils::Error> ValidateDiversify(const std::string& field, int64_t limit,
                                                                   uint32_t max_top_k) {
  if (!IsValidDiversifyField(field)) {
    return utils::MakeUnexpected(InvalidDiversify(field + ":" + std::to_string(limit)));
  }
  return CheckDiversify(field, limit, max_top_k, std::to_string(limit));
}

utils::Expected<vectors::FieldCap, utils::Error> ParseDiversify(std::string_view text, uint32_t max_top_k) {
  const size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) {
    return utils::MakeUnexpected(InvalidDiversify(text));
  }
  const std::string field(text.substr(0, colon));
  if (!IsValidDiversifyField(field)) {
    return utils::MakeUnexpected(InvalidDiversify(text));
  }
  const auto limit_text = text.substr(colon + 1);
  const auto limit = ParseIntegerToken(limit_text);
  if (!limit) {
    return utils::MakeUnexpected(InvalidDiversify(text));
  }
  return CheckDiversify(field, *limit, max_top_k, limit_text);
}

utils::Expected<int, utils::Error> ValidateSeeds(int64_t value) {
  return CheckSeeds(value, std::to_string(value));
}

utils::Expected<int, utils::Error> ParseSeeds(std::string_view text) {
  const auto value = ParseDecimalInteger(text);
  if (!value) {
    return utils::MakeUnexpected(InvalidSeeds(text));
  }
  return CheckSeeds(*value, text);
}

utils::Expected<void, utils::Error> ValidateItemId(const std::string& id) {
  if (auto id_check = events::ValidateIdentifier("ID", id); !id_check) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, id_check.error().message()));
  }
  return {};
}

utils::Error UnsupportedSearchOption(std::string_view command, std::string_view name, std::string_view spelling) {
  if (name == "candidate_limit") {
    return utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "candidate_limit option is not supported");
  }
  if (name == "explain") {
    return utils::MakeError(utils::ErrorCode::kCommandSyntaxError, "explain option is not supported");
  }
  return utils::MakeError(utils::ErrorCode::kCommandSyntaxError,
                          "Invalid " + std::string(command) + " option: " + std::string(spelling));
}

utils::Expected<std::string, utils::Error> ParseSearchMode(std::string_view text) {
  if (text == similarity::kSearchModeEvents || text == similarity::kSearchModeVectors ||
      text == similarity::kSearchModeFusion) {
    return std::string(text);
  }
  return utils::MakeUnexpected(utils::MakeError(
      utils::ErrorCode::kCommandInvalidArgument,
      config::InvalidEnumText(
          "mode", text,
          {similarity::kSearchModeEvents, similarity::kSearchModeVectors, similarity::kSearchModeFusion})));
}

std::optional<events::EventType> ParseEventType(std::string_view text) {
  std::string upper;
  upper.reserve(text.size());
  for (const char c : text) {
    upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  }
  if (upper == "ADD") {
    return events::EventType::ADD;
  }
  if (upper == "SET") {
    return events::EventType::SET;
  }
  if (upper == "DEL") {
    return events::EventType::DEL;
  }
  return std::nullopt;
}

utils::Expected<uint64_t, utils::Error> ParseTimestamp(std::string_view text) {
  uint64_t value = 0;
  const char* last = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), last, value);
  // from_chars accepts no sign or whitespace for an unsigned type, so a
  // negative spelling is rejected here instead of wrapping.
  if (text.empty() || ptr != last || ec != std::errc()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "Invalid timestamp value: " + std::string(text)));
  }
  return value;
}

utils::Expected<int, utils::Error> ValidateTopK(int64_t value, uint32_t max_top_k) {
  return CheckTopK(value, max_top_k, std::to_string(value));
}

utils::Expected<int, utils::Error> ParseTopK(std::string_view text, uint32_t max_top_k) {
  auto value = ParseIntegerToken(text);
  if (!value) {
    return utils::MakeUnexpected(value.error());
  }
  return CheckTopK(*value, max_top_k, text);
}

utils::Expected<int64_t, utils::Error> ParseIntegerToken(std::string_view text) {
  const ScannedInteger scanned = ScanInteger(text);
  if (!scanned.valid) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "Invalid integer: " + std::string(text)));
  }
  return scanned.value;
}

std::optional<int64_t> ParseDecimalInteger(std::string_view text) {
  const ScannedInteger scanned = ScanInteger(text);
  if (!scanned.valid || scanned.out_of_range) {
    return std::nullopt;
  }
  return scanned.value;
}

utils::Expected<void, utils::Error> CheckEventScore(int64_t value, std::string_view spelling) {
  if (value < utils::kMinEventScore || value > utils::kMaxEventScore) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventInvalidScore,
                                                  "Score must be in range [" + std::to_string(utils::kMinEventScore) +
                                                      ", " + std::to_string(utils::kMaxEventScore) + "], got " +
                                                      std::string(spelling)));
  }
  return {};
}

std::optional<double> ParseDecimalNumber(std::string_view text) {
  if (text.empty() || ScanDecimalLiteral(text) != text.size()) {
    return std::nullopt;
  }
  // The literal grammar is a subset of strtod's, so the whole text is consumed.
  // Underflow yields a denormal or zero and is accepted; overflow is not finite.
  const std::string literal(text);
  const double value = std::strtod(literal.c_str(), nullptr);
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  return value;
}

utils::Expected<float, utils::Error> NarrowToFiniteFloat(double value, std::string_view field) {
  if (!std::isfinite(value) || std::fabs(value) > static_cast<double>(FLT_MAX)) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                                                  std::string(field) + " exceeds the finite float range"));
  }
  return static_cast<float>(value);
}

utils::Expected<float, utils::Error> ParseFloatToken(std::string_view text) {
  const auto invalid = [text]() {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument, "Invalid float: " + std::string(text)));
  };
  const auto value = ParseDecimalNumber(text);
  if (!value) {
    return invalid();
  }
  auto narrowed = NarrowToFiniteFloat(*value, "Float");
  if (!narrowed) {
    return invalid();
  }
  return *narrowed;
}

utils::Expected<void, utils::Error> ValidateOptionEffect(std::string_view effective_mode, bool adaptive_given,
                                                         bool events_norm_given, bool fusion_method_given,
                                                         OptionSurface surface) {
  const bool tcp = surface == OptionSurface::kTcp;
  const auto no_effect = [](const char* text) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandSyntaxError, text));
  };
  if (adaptive_given && effective_mode != similarity::kSearchModeFusion) {
    return no_effect(tcp ? "adaptive= applies only to mode=fusion" : "adaptive applies only to mode fusion");
  }
  if (events_norm_given && effective_mode == similarity::kSearchModeVectors) {
    return no_effect(tcp ? "events_norm= applies only to mode=events or mode=fusion"
                         : "events_norm applies only to mode events or mode fusion");
  }
  if (fusion_method_given && effective_mode != similarity::kSearchModeFusion) {
    return no_effect(tcp ? "fusion_method= applies only to mode=fusion" : "fusion_method applies only to mode fusion");
  }
  return {};
}

utils::Expected<std::string, utils::Error> ParseEventsNorm(std::string_view text) {
  if (text == kEventsNormNone || text == kEventsNormPopularity) {
    return std::string(text);
  }
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                       config::InvalidEnumText("events_norm", text, {kEventsNormNone, kEventsNormPopularity})));
}

utils::Expected<std::string, utils::Error> ParseFusionMethod(std::string_view text) {
  if (text == kFusionLinear || text == kFusionRrf) {
    return std::string(text);
  }
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                       config::InvalidEnumText("fusion_method", text, {kFusionLinear, kFusionRrf})));
}

utils::Expected<ExploreOption, utils::Error> ParseExplore(std::string_view text) {
  const auto invalid = [&text] {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                         "Invalid explore value: " + std::string(text) + " (expected <ratio>:<max_popularity>)"));
  };
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos || text.find(':', colon + 1) != std::string_view::npos) {
    return invalid();
  }
  const auto ratio_text = text.substr(0, colon);
  const auto max_text = text.substr(colon + 1);
  const auto ratio = ParseDecimalNumber(ratio_text);
  const auto max_popularity = ParseDecimalNumber(max_text);
  if (!ratio || !max_popularity) {
    return invalid();
  }
  return ValidateExplore(*ratio, *max_popularity, ratio_text, max_text);
}

utils::Expected<ExploreOption, utils::Error> ValidateExplore(double ratio, double max_popularity,
                                                             std::string_view ratio_spelling,
                                                             std::string_view max_spelling) {
  if (!(ratio >= 0.0 && ratio <= 1.0)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                         "explore ratio " + std::string(ratio_spelling) + " is out of range (0 to 1)"));
  }
  if (!(max_popularity >= 0.0)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kCommandInvalidArgument,
                         "explore max_popularity " + std::string(max_spelling) + " is out of range (0 or greater)"));
  }
  const auto narrowed = NarrowToFiniteFloat(max_popularity, "explore max_popularity");
  if (!narrowed) {
    return utils::MakeUnexpected(narrowed.error());
  }
  return ExploreOption{ratio, *narrowed};
}

}  // namespace nvecd::server
