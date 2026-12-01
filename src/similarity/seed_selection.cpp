/**
 * @file seed_selection.cpp
 * @brief Seed selection for context-driven recommendation
 */

#include "similarity/seed_selection.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace nvecd::similarity {

std::vector<events::SeedWeight> SelectSeeds(const std::vector<events::ItemState>& states, double half_life_sec,
                                            std::optional<int> max_seeds) {
  std::vector<events::SeedWeight> seeds;
  if (states.empty()) {
    return seeds;
  }

  uint64_t t_ref = 0;
  for (const auto& state : states) {
    t_ref = std::max(t_ref, state.timestamp);
  }

  constexpr double kMinDecay = 1e-6;
  const bool decay_enabled = half_life_sec > 0.0;
  const double inv_half_life = decay_enabled ? 1.0 / half_life_sec : 0.0;

  struct Candidate {
    uint64_t timestamp;
    size_t position;
    const std::string* item_id;
    double weight;
  };
  std::vector<Candidate> order;
  for (size_t pos = 0; pos < states.size(); ++pos) {
    const auto& state = states[pos];
    if (state.score <= 0) {
      continue;
    }
    double decay = 1.0;
    if (decay_enabled && state.timestamp != t_ref) {
      const double age = static_cast<double>(t_ref - state.timestamp);
      decay = std::max(std::exp2(-age * inv_half_life), kMinDecay);
    }
    order.push_back({state.timestamp, pos, &state.item_id, static_cast<double>(state.score) * decay});
  }
  // Ranked by timestamp rather than list position, so a late import stamped in the past does not
  // push live activity out of the seeds.
  std::sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) {
    if (a.timestamp != b.timestamp) {
      return a.timestamp > b.timestamp;
    }
    return a.position > b.position;
  });
  if (max_seeds.has_value() && *max_seeds >= 0 && static_cast<size_t>(*max_seeds) < order.size()) {
    order.resize(static_cast<size_t>(*max_seeds));
  }
  if (order.empty()) {
    return seeds;
  }

  // A lone seed gets exactly 1.0: w / w is exact for any finite positive w.
  double total = 0.0;
  for (const auto& entry : order) {
    total += entry.weight;
  }
  seeds.reserve(order.size());
  for (const auto& entry : order) {
    seeds.push_back({*entry.item_id, entry.weight / total});
  }
  return seeds;
}

}  // namespace nvecd::similarity
