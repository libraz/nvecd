/**
 * @file seed_selection.h
 * @brief Seed selection for context-driven recommendation
 */

#pragma once

#include <optional>
#include <vector>

#include "events/event_store.h"
#include "events/seed_weight.h"

namespace nvecd::similarity {

/**
 * @brief Pick and weight the seed items of a context's event buffer
 *
 * @param events Context buffer in arrival order; the index is the arrival position
 * @param half_life_sec Decay half-life in seconds; a value <= 0 disables decay
 * @param max_seeds Keep only this many latest-arrived seeds (all when unset)
 * @return Seeds ordered by last arrival, latest first, weights normalized to sum 1
 *
 * Each non-DEL event of an item contributes score * 2^(-(t_ref - t) / half_life_sec)
 * (floored at 1e-6; exactly 1 when t == t_ref), where t_ref is the buffer's maximum
 * timestamp. An item is a seed iff its last-arrived event is not DEL and its summed
 * weight is positive. Empty when there is no seed.
 */
std::vector<events::SeedWeight> SelectSeeds(const std::vector<events::Event>& events, double half_life_sec,
                                            std::optional<int> max_seeds);

}  // namespace nvecd::similarity
