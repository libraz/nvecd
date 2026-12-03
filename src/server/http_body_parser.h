/**
 * @file http_body_parser.h
 * @brief JSON request body readers for HTTP handlers
 */

#pragma once

#include <cstdint>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "server/command_parser.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata.h"

namespace nvecd::server {

/**
 * @brief Parse a request body that must be a JSON object
 *
 * A member repeated in one object, at any depth, is a syntax error naming its dotted path
 * (relative to the innermost array element), not a silent last-wins.
 *
 * @param body Raw request body
 * @param allow_empty Treat an empty body as an empty object
 */
utils::Expected<nlohmann::json, utils::Error> ParseObjectBody(const std::string& body, bool allow_empty = false);

/// Reject a body field the route does not take as "Unknown field: <name>"; inside a nested object
/// @p parent names it, so the text reads "<parent>.<name>".
utils::Expected<void, utils::Error> CheckFields(const nlohmann::json& body,
                                                std::initializer_list<std::string_view> allowed,
                                                std::string_view parent = {});
utils::Expected<void, utils::Error> CheckFields(const nlohmann::json& body,
                                                const std::vector<std::string_view>& allowed,
                                                std::string_view parent = {});

/// Read an optional string field; absent yields nullopt, any other type is an error.
utils::Expected<std::optional<std::string>, utils::Error> OptionalString(const nlohmann::json& body, const char* field);

/// The error every surface reports for an absent required field.
utils::Error MissingFieldError(std::string_view field);

/// Locate a required field of any type; the pointer stays valid as long as @p body does.
utils::Expected<const nlohmann::json*, utils::Error> RequiredField(const nlohmann::json& body, const char* field);

/// Read a required string field.
utils::Expected<std::string, utils::Error> RequiredString(const nlohmann::json& body, const char* field);

/// Read an optional top_k, validated by the same check TCP SIM/SIMV use.
utils::Expected<int, utils::Error> TopKField(const nlohmann::json& body, int default_top_k, uint32_t max_top_k);

/// Read an optional min_score, narrowed by the same check TCP float tokens use; absent means no cut.
utils::Expected<std::optional<float>, utils::Error> MinScoreField(const nlohmann::json& body);

/**
 * @brief Read an optional filter into the command
 *
 * A string takes the TCP filter grammar. An object maps each key to a value (equality) or to an
 * object of operators (ne, gt, ge, lt, le, in, nin), keeping JSON types. "" and {} mean no filter.
 */
utils::Expected<void, utils::Error> FilterField(const nlohmann::json& body, Command& command);

/// Read an optional boolean field; absent yields nullopt, any other type is an error.
utils::Expected<std::optional<bool>, utils::Error> OptionalBool(const nlohmann::json& body, const char* field);

/// Read an optional mode into the command, defaulting to fusion; the value is matched exactly.
utils::Expected<void, utils::Error> ModeField(const nlohmann::json& body, Command& command);

/// Read an optional max_seeds count; a number that is not an integer is reported as TCP reports the spelling.
utils::Expected<void, utils::Error> SeedsField(const nlohmann::json& body, Command& command);

/// Read the optional events_norm and fusion_method strings (SIM, REC); the values are matched exactly.
utils::Expected<void, utils::Error> RankingFields(const nlohmann::json& body, Command& command);

/// Refuse adaptive, events_norm or fusion_method given to a SIM or REC body whose effective mode ignores it.
utils::Expected<void, utils::Error> OptionEffectFields(const nlohmann::json& body, const Command& command);

/// Read the optional explore object ({"ratio", "max_popularity"}) of REC, validated by the check TCP explore= uses.
utils::Expected<void, utils::Error> ExploreField(const nlohmann::json& body, Command& command);

/// Read the options every search route shares: exclude, diversify and, where the route admits it, explain.
utils::Expected<void, utils::Error> SharedSearchFields(const nlohmann::json& body, Command& command,
                                                       uint32_t max_top_k);

utils::Expected<std::vector<float>, utils::Error> ParseFiniteFloatVector(const nlohmann::json& value);

/// Type a metadata object; an empty object yields empty metadata, which clears the item's metadata.
utils::Expected<vectors::Metadata, utils::Error> ParseMetadataJson(const nlohmann::json& value);

/// Build an EVENT command from an object shaped like the POST /event body.
utils::Expected<Command, utils::Error> ParseEventObject(const nlohmann::json& body);

/// Arguments of a query string, by decoded key.
using QueryArguments = std::unordered_map<std::string, std::string>;

/**
 * @brief Read the query string of a request target
 *
 * Keys are checked in request order: the first key outside @p allowed is "Unknown field: <key>" and the
 * first repeated one "Field given more than once: <key>". An empty @p allowed refuses any argument.
 */
utils::Expected<QueryArguments, utils::Error> ReadQuery(std::string_view target,
                                                        std::initializer_list<std::string_view> allowed);

/// Read a required query parameter; absent or empty is "Missing query parameter: <name>".
utils::Expected<std::string, utils::Error> RequiredQueryParameter(const QueryArguments& arguments,
                                                                  std::string_view name);

/// True when a Content-Type header names application/json, matched case-insensitively with any parameters.
bool IsJsonMediaType(std::string_view content_type);

}  // namespace nvecd::server
