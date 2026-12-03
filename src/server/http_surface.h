/**
 * @file http_surface.h
 * @brief Conventions every HTTP route body shares: error body, allowed-fields body, write admission
 */

#pragma once

#include <initializer_list>
#include <nlohmann/json.hpp>
#include <string_view>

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
inline utils::Expected<nlohmann::json, utils::Error> ReadBody(const httplib::Request& req,
                                                              std::initializer_list<std::string_view> allowed,
                                                              bool allow_empty = false) {
  auto body = ParseObjectBody(req.body, allow_empty);
  if (!body) {
    return body;
  }
  if (auto fields = CheckFields(*body, allowed); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  return body;
}

}  // namespace nvecd::server
