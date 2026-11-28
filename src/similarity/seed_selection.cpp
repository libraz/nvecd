/**
 * @file seed_selection.cpp
 * @brief Seed selection for context-driven recommendation
 */

#include "similarity/seed_selection.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <unordered_map>

namespace nvecd::similarity {

namespace {

struct ItemState {
  double weight{0.0};
  size_t last_position{0};
  bool last_is_del{false};
};

}  // namespace

std::vector<events::SeedWeight> SelectSeeds(const std::vector<events::Event>& events, double half_life_sec,
                                            std::optional<int> max_seeds) {
  std::vector<events::SeedWeight> seeds;
  if (events.empty()) {
    return seeds;
  }

  uint64_t t_ref = 0;
  for (const auto& event : events) {
    t_ref = std::max(t_ref, event.timestamp);
  }

  constexpr double kMinDecay = 1e-6;
  const bool decay_enabled = half_life_sec > 0.0;
  const double inv_half_life = decay_enabled ? 1.0 / half_life_sec : 0.0;

  std::unordered_map<std::string, ItemState> states;
  for (size_t pos = 0; pos < events.size(); ++pos) {
    const auto& event = events[pos];
    ItemState& state = states[event.item_id];
    state.last_position = pos;
    state.last_is_del = event.type == events::EventType::DEL;
    if (state.last_is_del) {
      continue;
    }
    double decay = 1.0;
    if (decay_enabled && event.timestamp != t_ref) {
      const double age = static_cast<double>(t_ref - event.timestamp);
      decay = std::max(std::exp2(-age * inv_half_life), kMinDecay);
    }
    state.weight += static_cast<double>(event.score) * decay;
  }

  struct Candidate {
    size_t last_position;
    const std::string* item_id;
    double weight;
  };
  std::vector<Candidate> order;
  for (const auto& [item_id, state] : states) {
    if (!state.last_is_del && state.weight > 0.0) {
      order.push_back({state.last_position, &item_id, state.weight});
    }
  }
  std::sort(order.begin(), order.end(),
            [](const Candidate& a, const Candidate& b) { return a.last_position > b.last_position; });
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
