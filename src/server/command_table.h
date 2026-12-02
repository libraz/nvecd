/**
 * @file command_table.h
 * @brief Wire command forms and search options, shared by the parser and the CLI
 *
 * One row per command form the TCP parser accepts. The parser takes its search
 * option names, per-command option allow-sets and verb classification from
 * here; the CLI renders help and completion from the same rows. Header-only and
 * constexpr so the CLI includes it without linking the server.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "server/command_types.h"

namespace nvecd::server::command_table {

/// Search options a command may carry; a command's allow-set is a bitwise or of these.
enum SearchOptionBit : unsigned {
  kOptMode = 1U << 0,
  kOptAdaptive = 1U << 1,
  kOptFilter = 1U << 2,
  kOptMinScore = 1U << 3,
  kOptMaxSeeds = 1U << 4,
  kOptExcludeSeen = 1U << 5,
  kOptExclude = 1U << 6,
  kOptDiversify = 1U << 7,
  kOptExplain = 1U << 8,
  kOptEventsNorm = 1U << 9,
  kOptFusionMethod = 1U << 10,
  kOptExplore = 1U << 11,
};

inline constexpr unsigned kSimOptions = kOptMode | kOptAdaptive | kOptFilter | kOptMinScore | kOptExclude |
                                        kOptDiversify | kOptExplain | kOptEventsNorm | kOptFusionMethod;
inline constexpr unsigned kSimvOptions = kOptFilter | kOptMinScore | kOptExclude | kOptDiversify;
inline constexpr unsigned kRecOptions = kSimOptions | kOptMaxSeeds | kOptExcludeSeen | kOptExplore;
inline constexpr unsigned kTopOptions = kOptFilter | kOptExclude | kOptDiversify;

/// One "name=value" search option.
struct SearchOption {
  std::string_view name;        ///< Canonical lower-case spelling
  unsigned bit;                 ///< Its SearchOptionBit
  std::string_view value_hint;  ///< Accepted values: "a|b" alternatives or a "<placeholder>"
};

inline constexpr std::array<SearchOption, 12> kSearchOptions = {{
    {"mode", kOptMode, "events|vectors|fusion"},
    {"adaptive", kOptAdaptive, "on|off"},
    {"filter", kOptFilter, "<expr>"},
    {"min_score", kOptMinScore, "<float>"},
    {"max_seeds", kOptMaxSeeds, "<n>"},
    {"exclude_seen", kOptExcludeSeen, "on|off"},
    {"exclude", kOptExclude, "<id>|..."},
    {"diversify", kOptDiversify, "<field>:<n>"},
    {"explain", kOptExplain, "on|off"},
    {"events_norm", kOptEventsNorm, "none|popularity"},
    {"fusion_method", kOptFusionMethod, "linear|rrf"},
    {"explore", kOptExplore, "<ratio>:<max_popularity>"},
}};

/// Marks where a synopsis takes its options when they precede trailing positional arguments.
inline constexpr std::string_view kOptionsSlot = "[options]";

/// One wire command form.
struct CommandSpec {
  std::string_view verb;           ///< Upper-case command word
  std::string_view subcommand;     ///< Upper-case word after the verb, "" when none
  std::string_view synopsis;       ///< Positional arguments; options go at kOptionsSlot if present, else after
  unsigned search_options;         ///< Allow-set of SearchOptionBit, 0 when none
  std::string_view extra_options;  ///< Space-separated other option names, "" when none
  CommandType type;                ///< Type the parser yields for this form
};

/**
 * Every command form the parser accepts. The first row of a verb is the type
 * ClassifyRequest reports for it, so a family's status form leads.
 */
inline constexpr std::array<CommandSpec, 34> kCommands = {{
    {"EVENT", "", "<ctx> ADD|SET|DEL <id> [<score>]", 0, "timestamp", CommandType::kEvent},
    {"VECSET", "", "<id> <f1> ... <fN>", 0, "", CommandType::kVecset},
    {"VECDEL", "", "<id>", 0, "", CommandType::kVecdel},
    {"METASET", "", "<id> [<key:value[,key:value...]>]", 0, "", CommandType::kMetaset},
    {"ITEMDEL", "", "<id>", 0, "", CommandType::kItemdel},
    {"CTXDEL", "", "<ctx>", 0, "", CommandType::kCtxdel},
    {"CTXGET", "", "<ctx>", 0, "", CommandType::kCtxget},
    {"SIM", "", "<id> <top_k>", kSimOptions, "", CommandType::kSim},
    {"SIMV", "", "<top_k> [options] <f1> ... <fN>", kSimvOptions, "", CommandType::kSimv},
    {"REC", "", "<ctx> <top_k>", kRecOptions, "", CommandType::kRec},
    {"TOP", "", "<top_k>", kTopOptions, "", CommandType::kTop},
    {"INFO", "", "", 0, "", CommandType::kInfo},
    {"CONFIG", "SHOW", "[path]", 0, "", CommandType::kConfigShow},
    {"CONFIG", "HELP", "[path]", 0, "", CommandType::kConfigHelp},
    {"CONFIG", "VERIFY", "<filepath>", 0, "", CommandType::kConfigVerify},
    {"DUMP", "STATUS", "", 0, "", CommandType::kDumpStatus},
    {"DUMP", "SAVE", "[filepath]", 0, "", CommandType::kDumpSave},
    {"DUMP", "LOAD", "<filepath>", 0, "", CommandType::kDumpLoad},
    {"DUMP", "VERIFY", "<filepath>", 0, "", CommandType::kDumpVerify},
    {"DUMP", "INFO", "<filepath>", 0, "", CommandType::kDumpInfo},
    {"CACHE", "STATS", "", 0, "", CommandType::kCacheStats},
    {"CACHE", "CLEAR", "", 0, "", CommandType::kCacheClear},
    {"CACHE", "ENABLE", "", 0, "", CommandType::kCacheEnable},
    {"CACHE", "DISABLE", "", 0, "", CommandType::kCacheDisable},
    {"DEBUG", "ON", "", 0, "", CommandType::kDebugOn},
    {"DEBUG", "OFF", "", 0, "", CommandType::kDebugOff},
    {"REPLICATION", "STATUS", "", 0, "", CommandType::kReplicationStatus},
    {"REPLICATION", "FOLLOW", "<host> <port> [DISCARD]", 0, "", CommandType::kReplicationFollow},
    {"REPLICATION", "PROMOTE", "[FORCE]", 0, "", CommandType::kReplicationPromote},
    {"REPLICATION", "HANDOVER", "<host> <port> <timeout_ms>", 0, "", CommandType::kReplicationHandover},
    {"SET", "", "<variable_name> <value>", 0, "", CommandType::kSet},
    {"GET", "", "<variable_name>", 0, "", CommandType::kGet},
    {"SHOW", "VARIABLES", "[LIKE <pattern>]", 0, "", CommandType::kShowVariables},
    {"AUTH", "", "<password>", 0, "", CommandType::kAuth},
}};

/// A verb and the type ClassifyRequest reports for it.
struct VerbType {
  std::string_view verb;
  CommandType type;
};

namespace detail {

/// Whether kCommands[index] is the first row of its verb.
constexpr bool LeadsVerb(size_t index) {
  for (size_t earlier = 0; earlier < index; ++earlier) {
    if (kCommands[earlier].verb == kCommands[index].verb) {
      return false;
    }
  }
  return true;
}

constexpr size_t CountVerbs() {
  size_t count = 0;
  for (size_t i = 0; i < kCommands.size(); ++i) {
    count += LeadsVerb(i) ? 1 : 0;
  }
  return count;
}

template <size_t N>
constexpr std::array<VerbType, N> MakeVerbs() {
  std::array<VerbType, N> verbs{};
  size_t next = 0;
  for (size_t i = 0; i < kCommands.size(); ++i) {
    if (LeadsVerb(i)) {
      verbs[next++] = VerbType{kCommands[i].verb, kCommands[i].type};
    }
  }
  return verbs;
}

}  // namespace detail

/// One entry per distinct verb of kCommands, in table order.
inline constexpr auto kVerbs = detail::MakeVerbs<detail::CountVerbs()>();

}  // namespace nvecd::server::command_table
