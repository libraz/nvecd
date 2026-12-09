/**
 * @file item_state.h
 * @brief Per-context item state and the transition one event causes
 *
 * A context holds one state per item. The event store produces a transition
 * for every event that changes a state, and the co-occurrence index applies
 * it, so both layers share these types without depending on each other.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "events/id_validation.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/wire_limits.h"

namespace nvecd::events {

/// @brief Lowest score a state can hold (inclusive); "seen, no signal".
inline constexpr int kMinStateScore = utils::kMinEventScore;
/// @brief Highest score a state can hold (inclusive); ADD saturates here.
inline constexpr int kMaxStateScore = utils::kMaxEventScore;

/**
 * @brief One item's current state within a context
 */
struct ItemState {
  std::string item_id;    ///< Item ID
  int score{0};           ///< 0..100; 0 is "seen, no signal"
  uint64_t timestamp{0};  ///< Unix seconds of the newest event applied
  double decay_log{0.0};  ///< CoOccurrenceIndex decay position when the score last changed
};

/**
 * @brief The change one event made to a context
 */
struct StateTransition {
  std::optional<ItemState> before;   ///< State replaced; nullopt when the item was new to the context
  ItemState after;                   ///< State now stored
  std::vector<ItemState> others;     ///< Every other state in the context after the change
  bool negative_signal{false};       ///< DEL that changed a positive or absent state
  std::optional<ItemState> evicted;  ///< State dropped to make room; set only when its contribution is retracted
};

/**
 * @brief States a store dropped to respect its limits, ordered for retraction
 */
struct EvictedStates {
  std::vector<ItemState> states;  ///< Dropped states in drop order, then the states their context keeps in list order
  size_t dropped{0};              ///< Leading states that were dropped
};

/**
 * @brief Check the invariants every stored state satisfies
 *
 * @param state State to check
 * @return Expected<void, Error> Success, or the rule the state breaks: the id
 *         rules, a score outside [0, 100] or a non-finite decay position
 */
inline utils::Expected<void, utils::Error> ValidateItemState(const ItemState& state) {
  auto id_valid = ValidateIdentifier("ID", state.item_id);
  if (!id_valid) {
    return utils::MakeUnexpected(id_valid.error());
  }
  if (state.score < kMinStateScore || state.score > kMaxStateScore) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kEventInvalidScore, "Score must be in range [0, 100], got " + std::to_string(state.score)));
  }
  if (!std::isfinite(state.decay_log)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kEventStoreError, "State decay position must be finite"));
  }
  return {};
}

}  // namespace nvecd::events
