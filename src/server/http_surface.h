/**
 * @file http_surface.h
 * @brief Conventions every HTTP route body shares: error body, allowed-fields body, write admission
 */

#pragma once

#include <array>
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

namespace nvecd::server {

/// Words the /health routes return as `status`, `reason` or a component's `status`, besides kStatusOk;
/// the primary status is replication::kRolePrimary and the replica reason replication::kRoleReplica.
inline constexpr std::string_view kHealthAlive = "alive";
inline constexpr std::string_view kHealthReady = "ready";
inline constexpr std::string_view kHealthNotReady = "not_ready";
inline constexpr std::string_view kHealthNotPrimary = "not_primary";
inline constexpr std::string_view kHealthHealthy = "healthy";
inline constexpr std::string_view kHealthDegraded = "degraded";
inline constexpr std::string_view kHealthLoading = "loading";
inline constexpr std::string_view kHealthRoleChangeInProgress = "role_change_in_progress";
inline constexpr std::string_view kHealthDurabilityFailed = "durability_failed";
/// Component names under /health/detail "components".
inline constexpr std::string_view kHealthComponentServer = "server";
inline constexpr std::string_view kHealthComponentEventStore = "event_store";
inline constexpr std::string_view kHealthComponentVectorStore = "vector_store";
inline constexpr std::string_view kHealthComponentCooccurrenceIndex = "cooccurrence_index";
inline constexpr std::string_view kHealthComponentMetadataStore = "metadata_store";
/// Every /health word above, the closed set a probe reads.
inline constexpr std::array kHealthWords = {kHealthAlive,
                                            kHealthReady,
                                            kHealthNotReady,
                                            kHealthNotPrimary,
                                            kHealthHealthy,
                                            kHealthDegraded,
                                            kHealthLoading,
                                            kHealthRoleChangeInProgress,
                                            kHealthDurabilityFailed,
                                            kHealthComponentServer,
                                            kHealthComponentEventStore,
                                            kHealthComponentVectorStore,
                                            kHealthComponentCooccurrenceIndex,
                                            kHealthComponentMetadataStore};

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
