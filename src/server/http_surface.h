/**
 * @file http_surface.h
 * @brief Conventions every HTTP route body shares: error body, allowed-fields body, write admission
 */

#pragma once

#include <initializer_list>
#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

#include "server/command_table.h"
#include "server/http_body_parser.h"
#include "server/http_server.h"
#include "server/refusals.h"
#include "server/server_types.h"
#include "server/write_admission.h"
#include "utils/error_class.h"

namespace nvecd::server {

/// The {"error", "code"} body every failure carries.
inline nlohmann::json ErrorBodyJson(utils::ErrorClass error_class, std::string_view message) {
  return nlohmann::json{{"error", message}, {"code", utils::ErrorClassToken(error_class)}};
}

/**
 * @brief Admission for a write or dump on the HTTP surface
 *
 * Loading is checked here for store writes; everything else is the decision TCP uses.
 *
 * @return true when the command must be refused, with the refusal in @p refusal
 */
inline bool WriteRefused(const HandlerContext* handler_context, CommandClass command, WriteAdmission* refusal) {
  if (handler_context == nullptr) {
    return false;
  }
  if (ChangesStore(command) && handler_context->loading.load(std::memory_order_acquire)) {
    refusal->admitted = false;
    refusal->error = refusal::Loading();
    refusal->close_connection = false;
    return true;
  }
  *refusal = EvaluateWriteAdmission(command, WriteOrigin::kClient, ReadAdmissionState(*handler_context));
  return !refusal->admitted;
}

/// Parse the body as a JSON object that carries only the @p allowed fields.
template <typename Allowed>
inline utils::Expected<nlohmann::json, utils::Error> ReadBodyWith(const httplib::Request& req, const Allowed& allowed,
                                                                  bool allow_empty) {
  auto body = ParseObjectBody(req.body, allow_empty);
  if (!body) {
    return body;
  }
  if (auto fields = CheckFields(*body, allowed); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  return body;
}

inline utils::Expected<nlohmann::json, utils::Error> ReadBody(const httplib::Request& req,
                                                              std::initializer_list<std::string_view> allowed,
                                                              bool allow_empty = false) {
  return ReadBodyWith(req, allowed, allow_empty);
}

inline utils::Expected<nlohmann::json, utils::Error> ReadBody(const httplib::Request& req,
                                                              const std::vector<std::string_view>& allowed,
                                                              bool allow_empty = false) {
  return ReadBodyWith(req, allowed, allow_empty);
}

/// A search route's body keys: its @p positional keys plus the name of every option whose bit is in @p options.
inline std::vector<std::string_view> SearchBodyFields(std::initializer_list<std::string_view> positional,
                                                      unsigned options) {
  std::vector<std::string_view> fields(positional);
  for (const auto& option : command_table::kSearchOptions) {
    if ((options & option.bit) != 0) {
      fields.push_back(option.name);
    }
  }
  return fields;
}

}  // namespace nvecd::server
