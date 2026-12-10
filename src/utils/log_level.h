/**
 * @file log_level.h
 * @brief Mapping of configuration log-level names to spdlog levels
 */

#pragma once

#include <spdlog/spdlog.h>

#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace nvecd::utils {

/// The logging.level words, which are also the `level` of every log line, and their spdlog levels.
inline constexpr std::array<std::pair<std::string_view, spdlog::level::level_enum>, 5> kLogLevelWords{{
    {"trace", spdlog::level::trace},
    {"debug", spdlog::level::debug},
    {"info", spdlog::level::info},
    {"warn", spdlog::level::warn},
    {"error", spdlog::level::err},
}};

/// The logging.level words in order, as an error that lists them takes them.
inline std::vector<std::string_view> LogLevelNames() {
  std::vector<std::string_view> names;
  names.reserve(kLogLevelWords.size());
  for (const auto& entry : kLogLevelWords) {
    names.push_back(entry.first);
  }
  return names;
}

/**
 * @brief Parse a logging.level name.
 *
 * The accepted set is exactly the kLogLevelWords (lowercase), the values the configuration schema allows.
 *
 * @param name Level name from configuration or a runtime variable.
 * @return The spdlog level, or std::nullopt for any other text.
 */
inline std::optional<spdlog::level::level_enum> ParseLogLevel(std::string_view name) {
  for (const auto& [word, level] : kLogLevelWords) {
    if (word == name) {
      return level;
    }
  }
  return std::nullopt;
}

/**
 * @brief The logging.level word of @p level, the inverse of ParseLogLevel.
 *
 * A level outside that set (critical, off) keeps spdlog's own name.
 */
inline std::string_view LogLevelName(spdlog::level::level_enum level) {
  for (const auto& [word, value] : kLogLevelWords) {
    if (value == level) {
      return word;
    }
  }
  const auto name = spdlog::level::to_string_view(level);
  return {name.data(), name.size()};
}

}  // namespace nvecd::utils
