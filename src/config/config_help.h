/**
 * @file config_help.h
 * @brief Configuration help system for runtime configuration guidance
 *
 * Adapted for: nvecd configuration schema
 */

#pragma once

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "config/config.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::config {

/**
 * @brief Configuration help information
 */
struct ConfigHelpInfo {
  std::string path;                          // e.g., "vectors.dimension"
  std::string type;                          // e.g., "integer"
  std::string description;                   // From schema
  std::optional<std::string> default_value;  // If specified
  std::vector<std::string> allowed_values;   // For enums
  std::optional<int64_t> minimum;            // For numbers
  std::optional<int64_t> maximum;            // For numbers
  std::optional<double> minimum_number;      // For floating point numbers
  std::optional<double> maximum_number;      // For floating point numbers
  bool required = false;                     // If required in parent
};

/**
 * @brief Configuration schema explorer
 *
 * Provides runtime access to JSON Schema metadata for configuration help
 */
class ConfigSchemaExplorer {
 public:
  /**
   * @brief Create a ConfigSchemaExplorer from embedded schema
   *
   * @return ConfigSchemaExplorer on success, or Error if schema cannot be parsed
   */
  static utils::Expected<ConfigSchemaExplorer, utils::Error> Create();

  /**
   * @brief Get help for a configuration path
   *
   * @param path Dot-separated path (e.g., "vectors.dimension")
   * @return Help information, or nullopt if path not found
   */
  std::optional<ConfigHelpInfo> GetHelp(const std::string& path) const;

  /**
   * @brief List all available paths at a given level
   *
   * @param parent_path Parent path (empty for root)
   * @return Map of child names to descriptions
   */
  std::map<std::string, std::string> ListPaths(const std::string& parent_path = "") const;

  /**
   * @brief Format help as human-readable text
   *
   * @param info Help information
   * @return Formatted help text
   */
  static std::string FormatHelp(const ConfigHelpInfo& info);

  /**
   * @brief Format path listing as human-readable text
   *
   * @param paths Map of paths to descriptions
   * @param parent_path Parent path for context (optional)
   * @return Formatted path list
   */
  static std::string FormatPathList(const std::map<std::string, std::string>& paths,
                                    const std::string& parent_path = "");

 private:
  /// @brief Construct from pre-parsed schema (use Create() factory)
  explicit ConfigSchemaExplorer(nlohmann::json schema) : schema_(std::move(schema)) {}

  nlohmann::json schema_;  // Parsed schema

  /**
   * @brief Find schema node for a given path
   *
   * @param path Dot-separated path
   * @return Schema node, or nullopt if not found
   */
  std::optional<nlohmann::json> FindSchemaNode(const std::string& path) const;

  /**
   * @brief Extract help information from a schema node
   *
   * @param path Configuration path
   * @param node Schema node
   * @return Help information
   */
  static ConfigHelpInfo ExtractHelpInfo(const std::string& path, const nlohmann::json& node);
};

/**
 * @brief Check if a field path contains sensitive information
 *
 * @param path Configuration path (e.g., "api.secret_key")
 * @return True if the field is sensitive (should be masked)
 */
bool IsSensitiveField(const std::string& path);

/**
 * @brief The configuration as a JSON tree, secrets included
 *
 * Internal: never sent to a client without ConfigToDisplayJson's masking.
 *
 * @param config Configuration object
 * @return Nested JSON object mirroring the configuration layout
 */
nlohmann::json ConfigToJson(const Config& config);

/**
 * @brief The configuration as JSON with sensitive fields masked
 *
 * The single masked view shared by CONFIG SHOW, GET /config and `nvecd -t`.
 *
 * @param config Configuration object
 * @return JSON object with sensitive values replaced by "***"
 */
nlohmann::json ConfigToDisplayJson(const Config& config);

/**
 * @brief Format current config for display (mask sensitive fields)
 *
 * @param config Configuration object
 * @param path Optional path to show only specific section
 * @return Formatted YAML string with sensitive fields masked, or Error if path is invalid
 */
utils::Expected<std::string, utils::Error> FormatConfigForDisplay(const Config& config, const std::string& path = "");

}  // namespace nvecd::config
