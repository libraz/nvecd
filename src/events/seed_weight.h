/**
 * @file seed_weight.h
 * @brief Weighted seed item that a context-driven recommendation starts from
 *
 * Shared by seed selection, which produces the list from a context's event
 * buffer, and the co-occurrence index, which sums neighbour scores over it.
 */

#pragma once

#include <string>

namespace nvecd::events {

/**
 * @brief One seed item and its normalized weight
 *
 * Across one selection the weights are non-negative and sum to 1.
 */
struct SeedWeight {
  std::string item_id;  ///< Seed item ID
  double weight{0.0};   ///< Normalized weight
};

}  // namespace nvecd::events
