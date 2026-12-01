/**
 * @file state_oracle.h
 * @brief Reference that recomputes the co-occurrence index from the state tables
 *
 * The reference evaluates the defining formulas over the states the event
 * store holds:
 * - edge (i, j): sum over contexts of s_i * s_j * T(|t_i - t_j|) * D(max(L_i, L_j))
 * - popularity i: sum over contexts of s_i * D(L_i)
 *
 * It matches the index only while nothing untracked happens: no neighbour cap,
 * no min_support, no negative signal, and no column or context cap eviction
 * unless the store retracts what it evicts.
 */

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/item_state.h"

namespace nvecd::test {

/// Directed edge: (from, to). A symmetric index holds both directions.
using EdgeKey = std::pair<std::string, std::string>;

/// Every edge and popularity score that counts as present, as effective values.
struct Reference {
  std::map<EdgeKey, double> edges;
  std::map<std::string, double> popularity;
};

enum class Tolerance {
  kAbsolute,  ///< 1e-9
  kRelative,  ///< 1e-9 of the expected value, never tighter than 1e-9
};

/// D(P): what is left of a contribution stamped at @p position.
inline double DecayFactor(double position, const events::CoOccurrenceIndex::DecayState& decay) {
  return position <= decay.floor_log ? 0.0 : std::exp(position - decay.decay_log);
}

/// T(|t_i - t_j|): the temporal weight of a pair, 1 when the weighting is off.
inline double TemporalWeight(uint64_t first, uint64_t second, const events::CoOccurrenceIndex::IngestOptions& options) {
  if (!options.temporal_enabled || !(options.half_life_sec > 0.0) || first == second) {
    return 1.0;
  }
  const auto gap = static_cast<double>(std::max(first, second) - std::min(first, second));
  return std::max(std::exp2(-gap / options.half_life_sec), 1e-6);
}

/// Recompute the index contents from the states of every context.
inline Reference RecomputeFromStates(const events::EventStore& store,
                                     const events::CoOccurrenceIndex::DecayState& decay,
                                     const events::CoOccurrenceIndex::IngestOptions& options) {
  Reference reference;
  for (const auto& ctx : store.GetContextsByWriteRecency()) {
    const auto states = store.GetStates(ctx);
    for (size_t i = 0; i < states.size(); ++i) {
      const events::ItemState& first = states[i];
      reference.popularity[first.item_id] += first.score * DecayFactor(first.decay_log, decay);
      for (size_t j = i + 1; j < states.size(); ++j) {
        const events::ItemState& second = states[j];
        const double value = static_cast<double>(first.score) * second.score *
                             TemporalWeight(first.timestamp, second.timestamp, options) *
                             DecayFactor(std::max(first.decay_log, second.decay_log), decay);
        reference.edges[{first.item_id, second.item_id}] += value;
        reference.edges[{second.item_id, first.item_id}] += value;
      }
    }
  }

  // Values below the thresholds count as absent.
  for (auto it = reference.edges.begin(); it != reference.edges.end();) {
    it = std::abs(it->second) < events::kMinEdgeMagnitude ? reference.edges.erase(it) : std::next(it);
  }
  for (auto it = reference.popularity.begin(); it != reference.popularity.end();) {
    it = it->second > events::kMinItemScore ? std::next(it) : reference.popularity.erase(it);
  }
  return reference;
}

/// Read every edge and popularity score back through the read APIs.
inline Reference ReadIndex(const events::CoOccurrenceIndex& index) {
  Reference actual;
  for (const auto& item : index.GetRowItems()) {
    // A lone seed of weight one yields the row's positive edges as doubles.
    const auto sums = index.GetWeightedNeighborSums({events::SeedWeight{item, 1.0}}, false).sums;
    for (const auto& [neighbor, value] : sums) {
      actual.edges[{item, neighbor}] = value;
    }
    for (const auto& [neighbor, value] : index.GetAllNeighbors(item)) {
      if (value < 0.0F) {
        actual.edges[{item, neighbor}] = static_cast<double>(value);
      }
    }
  }
  for (const auto& [item, score] : index.GetAllItemScores()) {
    actual.popularity[item] = score;
  }
  return actual;
}

inline std::string DescribeReferenceKey(const EdgeKey& key) {
  return key.first + " -> " + key.second;
}

inline std::string DescribeReferenceKey(const std::string& key) {
  return key;
}

template <typename Key>
void ExpectValuesMatch(const std::map<Key, double>& expected, const std::map<Key, double>& actual, Tolerance tolerance,
                       const char* what) {
  std::set<Key> keys;
  for (const auto& entry : expected) {
    keys.insert(entry.first);
  }
  for (const auto& entry : actual) {
    keys.insert(entry.first);
  }
  for (const auto& key : keys) {
    const auto expected_it = expected.find(key);
    const auto actual_it = actual.find(key);
    const double expected_value = expected_it != expected.end() ? expected_it->second : 0.0;
    const double actual_value = actual_it != actual.end() ? actual_it->second : 0.0;
    const double scale = tolerance == Tolerance::kRelative ? std::max(1.0, std::abs(expected_value)) : 1.0;
    EXPECT_NEAR(actual_value, expected_value, 1e-9 * scale) << what << " " << DescribeReferenceKey(key);
  }
}

inline void ExpectReferencesMatch(const Reference& expected, const Reference& actual, Tolerance tolerance) {
  ExpectValuesMatch(expected.edges, actual.edges, tolerance, "edge");
  ExpectValuesMatch(expected.popularity, actual.popularity, tolerance, "popularity");
}

}  // namespace nvecd::test
