/**
 * @file command_parser.h
 * @brief Command parser for nvecd protocol
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "events/event_store.h"
// nameser.h (included via httplib.h on Linux) may define ADD as a macro
// after event_store.h was already processed via #pragma once.
#ifdef ADD
#undef ADD
#endif
#include "server/argument_validation.h"
#include "server/command_types.h"
#include "similarity/similarity_result.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata.h"
#include "vectors/metadata_filter.h"

namespace nvecd::server {

/**
 * @brief Parsed command structure
 *
 * Contains all possible fields for different command types.
 * Only relevant fields are populated based on command type.
 */
struct Command {
  CommandType type = CommandType::kUnknown;

  // Scalar fields, declared together so they pack without padding
  events::EventType event_type = events::EventType::ADD;  // EVENT: ADD/SET/DEL
  bool explain = false;                                   // explain=on (SIM, REC)
  bool exclude_seen = true;                               // exclude_seen=on|off (REC)
  bool replication_discard = false;                       // FOLLOW ... DISCARD
  bool replication_force = false;                         // PROMOTE FORCE
  std::optional<bool> adaptive;                           // adaptive=on|off (SIM)
  int score = 0;                                          // Event score (EVENT)
  int top_k = 100;  // NOLINT(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) Number of results
  std::optional<float> min_score;  // min_score=: rows below it are dropped; no cut when absent
  std::optional<int> max_seeds;    // max_seeds=<n> (REC)

  // EVENT fields
  std::string ctx;  // Context ID (EVENT, REC, CTXDEL, CTXGET)
  std::string id;   // Item ID (EVENT, SIM, VECSET, VECDEL, ITEMDEL)

  // SIM/SIMV fields
  std::string mode{similarity::kSearchModeFusion};  // Similarity mode: events, vectors, fusion
  std::optional<uint64_t> timestamp;                // Optional timestamp for EVENT (epoch seconds)
  std::string filter_expr;                          // SIM/SIMV filter text as sent; part of the cache key
  vectors::MetadataFilter filter;                   // filter_expr parsed by the surface that received it
  // METASET pairs (and HTTP VECSET metadata), already typed by the surface
  // that received them. A legacy METASET WAL record decodes to filter_expr
  // instead and is converted during replay.
  std::optional<vectors::Metadata> metadata;

  // SIM/SIMV/REC/TOP search options
  std::vector<std::string> exclude_ids;        // exclude= IDs, deduplicated in first-occurrence order
  std::optional<vectors::FieldCap> diversify;  // diversify=<field>:<n>
  std::string events_norm{kEventsNormNone};    // events_norm=none|popularity (SIM, REC)
  std::string fusion_method{kFusionLinear};    // fusion_method=linear|rrf (SIM, REC)
  std::optional<ExploreOption> explore;        // explore=<ratio>:<max_popularity> (REC)

  // VECSET/SIMV fields
  std::vector<float> vector;  // Vector data

  // CONFIG/DUMP fields
  std::string path;  // Config path or dump filepath

  // SET/GET/SHOW VARIABLES fields
  std::string variable_name;   // Variable name (e.g., "logging.level")
  std::string variable_value;  // Variable value for SET
  std::string pattern;         // Pattern for SHOW VARIABLES LIKE

  // REPLICATION fields, kept as sent; the replication handler validates them for both surfaces
  std::string replication_host;        // FOLLOW, HANDOVER
  std::string replication_port;        // FOLLOW, HANDOVER
  std::string replication_timeout_ms;  // HANDOVER
};

/**
 * @brief Parse a command from request string
 *
 * Parses text-based protocol commands:
 * - EVENT <ctx> ADD <id> <score> [timestamp=<epoch_sec>]
 * - EVENT <ctx> SET <id> <score> [timestamp=<epoch_sec>]
 * - EVENT <ctx> DEL <id> [timestamp=<epoch_sec>]
 * - VECSET <id> <f1> <f2> ... <fN>
 * - VECDEL <id>
 * - METASET <id> [<key:value[,key:value...]>] (no pair list clears the item's metadata)
 * - ITEMDEL <id>
 * - CTXDEL <ctx>
 * - CTXGET <ctx>
 * - SIM <id> <top_k> [mode=<mode>] [adaptive=on|off] [filter=<expr>] [min_score=<float>]
 *   [exclude=<id>|...] [diversify=<field>:<n>] [explain=on|off] [events_norm=none|popularity]
 *   [fusion_method=linear|rrf]
 * - SIMV <top_k> [filter=<expr>] [min_score=<float>] [exclude=<id>|...] [diversify=<field>:<n>]
 *   <f1> <f2> ... <fN>
 * - REC <ctx> <top_k> [mode=<mode>] [adaptive=on|off] [filter=<expr>] [min_score=<float>] [max_seeds=<n>]
 *   [exclude_seen=on|off] [exclude=<id>|...] [diversify=<field>:<n>] [explain=on|off]
 *   [events_norm=none|popularity] [fusion_method=linear|rrf] [explore=<ratio>:<max_popularity>]
 * - TOP <top_k> [filter=<expr>] [exclude=<id>|...] [diversify=<field>:<n>]
 * - INFO
 * - CONFIG HELP|SHOW|VERIFY [path]
 * - DUMP SAVE|LOAD|VERIFY|INFO [filepath]
 * - DEBUG ON|OFF
 * - REPLICATION STATUS
 * - REPLICATION FOLLOW <host> <port> [DISCARD]
 * - REPLICATION PROMOTE [FORCE]
 * - REPLICATION HANDOVER <host> <port> <timeout_ms>
 *
 * Option names, boolean words and the mode / fusion_method / events_norm
 * values are ASCII case-insensitive. The METASET pair list and the values of
 * filter= and exclude= may hold quoted values (utils/quoted_value.h), whose
 * spaces do not split tokens.
 *
 * @param request Raw single-line request string (an optional final CRLF is accepted)
 * @param max_top_k Maximum allowed top_k for SIM/SIMV/REC/TOP (0 = no upper-bound check)
 * @return Expected<Command, Error> Parsed command or error
 */
utils::Expected<Command, utils::Error> ParseCommand(const std::string& request, uint32_t max_top_k = 0);

/**
 * @brief Command type a request line names, for accounting a request that is refused or fails to parse
 *
 * Only the verb is read: a subcommand verb (CONFIG, DUMP, CACHE, DEBUG, SHOW)
 * yields one member of its family, so CommandGroupOf() of the result is the
 * group the request belongs to.
 *
 * @param request Raw request line
 * @return The verb's command type, or kUnknown when the verb is not a command
 */
CommandType ClassifyRequest(const std::string& request);

}  // namespace nvecd::server
