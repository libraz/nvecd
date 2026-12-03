/**
 * @file query_execution.h
 * @brief Search execution entry points shared by the TCP and HTTP surfaces
 */

#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "events/item_state.h"
#include "server/command_parser.h"
#include "server/command_types.h"
#include "server/server_types.h"
#include "similarity/similarity_result.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

inline bool IsSearchCommand(CommandType type) {
  return type == CommandType::kSim || type == CommandType::kSimv || type == CommandType::kRec ||
         type == CommandType::kTop;
}

/**
 * @brief Result of a SIM, SIMV, REC or TOP search, before surface formatting
 */
struct SearchOutcome {
  /// Results that passed min_score, in rank order.
  std::vector<std::pair<std::string, float>> results;

  /// Results before min_score was applied (the candidate count DEBUG reports).
  size_t candidate_count = 0;

  /// Engine search plus post-filter time; 0 when served from the cache.
  double elapsed_ms = 0.0;

  /// Per-row score breakdown aligned 1:1 with results; empty unless explain was requested.
  std::vector<similarity::ScoreBreakdown> explain;

  /// REC exploration rows, never cut by min_score and not counted by DEBUG.
  std::vector<std::pair<std::string, float>> explored;
};

/**
 * @brief Run a SIM, SIMV, REC or TOP command through the cache and the engine
 *
 * The single search path for both surfaces, so the cache key, the cache
 * admission check and the stored query cost cannot differ by surface. REC and
 * TOP never use the cache; SIM and SIMV skip it when the query excludes ids or
 * asks for an explanation. The caller has already parsed the filter into
 * Command::filter and keeps the snapshot admission, exactly as for ApplyWrite.
 *
 * @param ctx Handler context owning the engine and cache
 * @param cmd Parsed SIM, SIMV, REC or TOP command
 * @return The search outcome, or the error the client must be told about
 */
utils::Expected<SearchOutcome, utils::Error> ExecuteSearch(HandlerContext& ctx, const Command& cmd);

/// The mode a search reply reports on both surfaces: SIMV answers "vectors" and TOP "popularity", the rest
/// their own mode.
std::string_view ReportedSearchMode(const Command& cmd);

/**
 * @brief Item states a context holds, oldest change first (CTXGET on both surfaces)
 *
 * A copy taken under the store's shared lock: context recency is not touched,
 * the cache is not consulted and nothing reaches the WAL. Score-0 states are
 * included; an unknown context yields an empty list. The caller has already
 * validated the context id and holds the snapshot admission, as for
 * ExecuteSearch.
 *
 * @param ctx Handler context owning the event store
 * @param context_id Context to read
 * @return The states, or the error the client must be told about
 */
utils::Expected<std::vector<events::ItemState>, utils::Error> ReadContextStates(HandlerContext& ctx,
                                                                                const std::string& context_id);

}  // namespace nvecd::server
