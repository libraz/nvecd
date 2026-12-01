/**
 * @file seed_selection.h
 * @brief Seed selection for context-driven recommendation
 */

#pragma once

#include <optional>
#include <vector>

#include "events/item_state.h"
#include "events/seed_weight.h"

namespace nvecd::similarity {

/**
 * @brief Pick and weight the seed items of a context's states
 *
 * @param states Context states ordered by last change, oldest first
 * @param half_life_sec Decay half-life in seconds; a value <= 0 disables decay
 * @param recency_floor Lower bound of the recency factor, in [1e-6, 1]
 * @param max_seeds Keep only this many seeds with the newest timestamps (all when unset)
 * @return Seeds ordered by timestamp, newest first (equal timestamps: later in @p states first),
 *         weights normalized to sum 1
 *
 * A state with a positive score is a seed weighing score * 2^(-(t_ref - t) / half_life_sec)
 * (the power is floored at @p recency_floor; exactly 1 when t == t_ref), where t_ref is the maximum timestamp over
 * every state, score 0 included. Empty when there is no seed.
 */
std::vector<events::SeedWeight> SelectSeeds(const std::vector<events::ItemState>& states, double half_life_sec,
                                            double recency_floor, std::optional<int> max_seeds);

}  // namespace nvecd::similarity
