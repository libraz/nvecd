/**
 * @file http_error_body.h
 * @brief The JSON body of every HTTP error reply
 */

#pragma once

#include <nlohmann/json.hpp>
#include <string_view>

#include "utils/error_class.h"

namespace nvecd::server {

/// The {"code", "error"} body every failure carries.
inline nlohmann::json ErrorBodyJson(utils::ErrorClass error_class, std::string_view message) {
  return nlohmann::json{{"code", utils::ErrorClassToken(error_class)}, {"error", message}};
}

}  // namespace nvecd::server
