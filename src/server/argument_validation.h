/**
 * @file argument_validation.h
 * @brief Field validators shared by the TCP parser and the HTTP handlers
 *
 * Every numeric argument both surfaces accept goes through exactly one function
 * per field kind, so TCP and HTTP accept the same value set and reject the rest
 * with a client error before any narrowing conversion. The text parsers here
 * serve the TCP tokens and metadata values; the typed validators are what both
 * the text parsers and the JSON handlers end in.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "events/event_store.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/wire_limits.h"
#include "vectors/metadata_filter.h"

namespace nvecd::server {

/// Search modes accepted by SIM and REC (mode=) and the HTTP mode field.
inline constexpr std::string_view kSearchModeEvents = "events";
inline constexpr std::string_view kSearchModeVectors = "vectors";
inline constexpr std::string_view kSearchModeFusion = "fusion";

/// Mode TOP reports in DEBUG and the HTTP /top response; a label, not a SIM mode.
inline constexpr std::string_view kSearchModePopularity = "popularity";

/// Values accepted by events_norm= (TCP) and the HTTP events_norm field.
inline constexpr std::string_view kEventsNormNone = "none";
inline constexpr std::string_view kEventsNormPopularity = "popularity";

/// Values accepted by fusion_method= (TCP) and the HTTP fusion_method field.
inline constexpr std::string_view kFusionLinear = "linear";
inline constexpr std::string_view kFusionRrf = "rrf";

/// Characters that would be read as filter syntax, so no filter-addressable field or key may contain them.
inline constexpr std::string_view kFilterSyntaxCharacters = ",:=<>!";

/// Parse a search mode (events, vectors or fusion, exact lowercase); TCP mode= and the HTTP mode field share the text.
utils::Expected<std::string, utils::Error> ParseSearchMode(std::string_view text);

/**
 * @brief Check the item id of SIM, METASET or VECDEL
 *
 * The identifier rule VECSET and EVENT enforce in their stores, applied by the
 * surfaces to the commands that only look an id up, so an id no store could
 * hold is a client error rather than a lookup miss.
 *
 * @return Success or kCommandInvalidArgument
 */
utils::Expected<void, utils::Error> ValidateItemId(const std::string& id);

/**
 * @brief Error for a SIM/SIMV option or body field the command does not take
 *
 * candidate_limit and explain have their own messages; anything else is
 * "Invalid <command> option: <spelling>".
 *
 * @param command "SIM", "SIMV", "REC" or "TOP"
 * @param name Option name (the TCP token before '=', or the JSON field)
 * @param spelling What the client sent, echoed in the message
 */
utils::Error UnsupportedSearchOption(std::string_view command, std::string_view name, std::string_view spelling);

/**
 * @brief Check a context ID of REC
 *
 * The identifier rule EVENT enforces, reported as kCommandInvalidArgument.
 */
utils::Expected<void, utils::Error> ValidateContextId(const std::string& ctx);

/**
 * @brief Parse a boolean option value
 *
 * One of config::kBooleanWords, ASCII case-insensitive.
 *
 * @param name Option name used in the error message
 * @return The flag, or kCommandInvalidArgument with config::InvalidBooleanText
 */
utils::Expected<bool, utils::Error> ParseOnOff(std::string_view name, std::string_view text);

/**
 * @brief Check an exclude list and collapse duplicates
 *
 * The list may hold 0 to utils::kMaxExcludeIds entries (counted before collapsing),
 * none empty, each a valid item ID. An empty list excludes nothing.
 *
 * @return The IDs in first-occurrence order, kCommandSyntaxError for an empty ID,
 *         or kCommandInvalidArgument
 */
utils::Expected<std::vector<std::string>, utils::Error> ValidateExcludeIds(const std::vector<std::string>& ids);

/**
 * @brief Parse a '|'-separated exclude list (TCP) and validate it
 *
 * An element may be a quoted value (utils/quoted_value.h); an empty text excludes nothing.
 */
utils::Expected<std::vector<std::string>, utils::Error> ParseExcludeList(std::string_view text);

/**
 * @brief Check a diversify field and per-value limit
 *
 * @param max_top_k Configured top_k maximum bounding the limit (0 = no upper bound)
 * @return The cap, or kCommandInvalidArgument
 */
utils::Expected<vectors::FieldCap, utils::Error> ValidateDiversify(const std::string& field, int64_t limit,
                                                                   uint32_t max_top_k);

/**
 * @brief Parse a "<field>:<n>" diversify value, splitting at the last ':'
 */
utils::Expected<vectors::FieldCap, utils::Error> ParseDiversify(std::string_view text, uint32_t max_top_k);

/**
 * @brief Check a REC seeds value against [1, utils::kMaxRecSeeds]
 *
 * @return The value, or kCommandInvalidArgument
 */
utils::Expected<int, utils::Error> ValidateSeeds(int64_t value);

/// Error for a seeds value that is not an integer in [1, utils::kMaxRecSeeds]; @p spelling is echoed.
utils::Error InvalidSeeds(std::string_view spelling);

/**
 * @brief Parse a decimal integer token as a seeds value
 */
utils::Expected<int, utils::Error> ParseSeeds(std::string_view text);

/**
 * @brief Parse an EVENT type word (ADD, SET or DEL), case-insensitive
 *
 * @return The type, or nullopt for any other spelling
 */
std::optional<events::EventType> ParseEventType(std::string_view text);

/**
 * @brief Parse an EVENT timestamp: unsigned decimal digits fitting uint64
 *
 * A sign, whitespace or any other non-digit byte is rejected, so no value can
 * wrap. This is the same set a JSON unsigned integer admits on HTTP.
 */
utils::Expected<uint64_t, utils::Error> ParseTimestamp(std::string_view text);

/**
 * @brief Check a top_k value against [1, max_top_k]
 *
 * @param value Requested top_k, before any narrowing
 * @param max_top_k Configured maximum (0 = no upper bound)
 * @return The value as int, or kCommandInvalidTopK
 */
utils::Expected<int, utils::Error> ValidateTopK(int64_t value, uint32_t max_top_k);

/**
 * @brief Parse a decimal integer token as top_k
 *
 * An integer too large for int64 is saturated so it is reported as a top_k
 * range error rather than as an unparseable token.
 */
utils::Expected<int, utils::Error> ParseTopK(std::string_view text, uint32_t max_top_k);

/**
 * @brief Parse an integer token, saturating values beyond the int64 range
 *
 * "Invalid integer: <token>" for anything that is not one. Callers echo the
 * token, not the saturated value, in their own range errors.
 */
utils::Expected<int64_t, utils::Error> ParseIntegerToken(std::string_view text);

/**
 * @brief Check an event score against [kMinEventScore, kMaxEventScore]
 *
 * @param value Parsed score
 * @param spelling The score as the client wrote it, echoed in the error
 * @return Success or kEventInvalidScore
 */
utils::Expected<void, utils::Error> CheckEventScore(int64_t value, std::string_view spelling);

/**
 * @brief Parse a decimal integer (optional sign, digits only)
 *
 * @return The value, or nullopt for a non-integer spelling or int64 overflow
 */
std::optional<int64_t> ParseDecimalInteger(std::string_view text);

/**
 * @brief Parse a plain decimal literal to a finite double
 *
 * Accepts an optional sign, digits with an optional fraction, and an optional
 * exponent. nan, inf and hex-float spellings are not decimal literals. A value
 * that underflows parses to its denormal or zero; one that overflows is
 * rejected.
 */
std::optional<double> ParseDecimalNumber(std::string_view text);

/**
 * @brief Narrow a double to a finite float
 *
 * Underflow narrows to a denormal or zero; a magnitude beyond the float range
 * is rejected with kCommandInvalidArgument.
 *
 * @param value Finite double to narrow
 * @param field Field name used in the error message
 */
utils::Expected<float, utils::Error> NarrowToFiniteFloat(double value, std::string_view field);

/**
 * @brief Parse a float token (vector component or min_score)
 */
utils::Expected<float, utils::Error> ParseFloatToken(std::string_view text);

/// Validated explore option: the slot ratio and the popularity ceiling of an explored item.
struct ExploreOption {
  double ratio = 0.0;
  float max_popularity = 0.0F;
};

/// Surface whose spelling a no-effect option error uses.
enum class OptionSurface { kTcp, kHttp };

/// A fusion-only or events-only option given to a search whose effective mode ignores it is a syntax error.
utils::Expected<void, utils::Error> ValidateOptionEffect(std::string_view effective_mode, bool adaptive_given,
                                                         bool events_norm_given, bool fusion_method_given,
                                                         OptionSurface surface);

/**
 * @brief Parse an events_norm value (none or popularity, exact lowercase)
 *
 * @return The value, or kCommandSyntaxError
 */
utils::Expected<std::string, utils::Error> ParseEventsNorm(std::string_view text);

/**
 * @brief Parse a fusion value (linear or rrf, exact lowercase)
 *
 * @return The value, or kCommandSyntaxError
 */
utils::Expected<std::string, utils::Error> ParseFusionMethod(std::string_view text);

/**
 * @brief Parse an explore value "<ratio>:<max_popularity>" (TCP)
 *
 * Both numbers are decimal literals read as doubles and validated by
 * ValidateExplore.
 *
 * @return The option, or kCommandInvalidArgument
 */
utils::Expected<ExploreOption, utils::Error> ParseExplore(std::string_view text);

/**
 * @brief Check an explore ratio in [0, 1] and max_popularity >= 0
 *
 * Both are checked as doubles; max_popularity is narrowed to float last.
 *
 * @param ratio_spelling What the client sent for the ratio, echoed in the message
 * @param max_spelling What the client sent for max_popularity, echoed in the message
 * @return The option, or kCommandInvalidArgument
 */
utils::Expected<ExploreOption, utils::Error> ValidateExplore(double ratio, double max_popularity,
                                                             std::string_view ratio_spelling,
                                                             std::string_view max_spelling);

}  // namespace nvecd::server
