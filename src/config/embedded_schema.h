/**
 * @file embedded_schema.h
 * @brief Parsed copy of the JSON Schema embedded in the binary
 */

#pragma once

#include <nlohmann/json.hpp>
#include <utility>

#include "config/config_schema_embedded.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::config {

/**
 * @brief Parse the embedded configuration schema without throwing
 * @return The schema document, or kInternalError when the embedded text is not JSON
 */
inline utils::Expected<nlohmann::json, utils::Error> ParseEmbeddedSchema() {
  auto schema = nlohmann::json::parse(kConfigSchemaJson, nullptr, false);
  if (schema.is_discarded()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Failed to parse embedded JSON schema"));
  }
  return schema;
}

}  // namespace nvecd::config
