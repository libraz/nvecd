/**
 * @file state_transition_test.cpp
 * @brief Checks the co-occurrence index against a recomputation from the state tables
 *
 * The reference recomputes every edge and popularity score from the states the
 * event store holds, by the defining formulas alone:
 * - edge (i, j): sum over contexts of s_i * s_j * T(|t_i - t_j|) * D(max(L_i, L_j))
 * - popularity i: sum over contexts of s_i * D(L_i)
 *
 * It matches the index only while nothing untracked happens: no column or
 * context cap eviction, no neighbour cap, no min_support and no negative signal.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/item_state.h"

namespace nvecd::events {
namespace {

using test::EventFeed;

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
double DecayFactor(double position, const CoOccurrenceIndex::DecayState& decay) {
  return position <= decay.floor_log ? 0.0 : std::exp(position - decay.decay_log);
}

/// T(|t_i - t_j|): the temporal weight of a pair, 1 when the weighting is off.
double TemporalWeight(uint64_t first, uint64_t second, const CoOccurrenceIndex::IngestOptions& options) {
  if (!options.temporal_enabled || !(options.half_life_sec > 0.0) || first == second) {
    return 1.0;
  }
  const auto gap = static_cast<double>(std::max(first, second) - std::min(first, second));
  return std::max(std::exp2(-gap / options.half_life_sec), 1e-6);
}

/// Recompute the index contents from the states of every context.
Reference RecomputeFromStates(const EventStore& store, const CoOccurrenceIndex::DecayState& decay,
                              const CoOccurrenceIndex::IngestOptions& options) {
  Reference reference;
  for (const auto& ctx : store.GetContextsByWriteRecency()) {
    const auto states = store.GetStates(ctx);
    for (size_t i = 0; i < states.size(); ++i) {
      const ItemState& first = states[i];
      reference.popularity[first.item_id] += first.score * DecayFactor(first.decay_log, decay);
      for (size_t j = i + 1; j < states.size(); ++j) {
        const ItemState& second = states[j];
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
    it = std::abs(it->second) < kMinEdgeMagnitude ? reference.edges.erase(it) : std::next(it);
  }
  for (auto it = reference.popularity.begin(); it != reference.popularity.end();) {
    it = it->second > kMinItemScore ? std::next(it) : reference.popularity.erase(it);
  }
  return reference;
}

/// Read every edge and popularity score back through the read APIs.
Reference ReadIndex(const CoOccurrenceIndex& index) {
  Reference actual;
  for (const auto& item : index.GetRowItems()) {
    // A lone seed of weight one yields the row's positive edges as doubles.
    const auto sums = index.GetWeightedNeighborSums({SeedWeight{item, 1.0}}, false).sums;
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

std::string Describe(const EdgeKey& key) {
  return key.first + " -> " + key.second;
}

std::string Describe(const std::string& key) {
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
    EXPECT_NEAR(actual_value, expected_value, 1e-9 * scale) << what << " " << Describe(key);
  }
}

void ExpectReferencesMatch(const Reference& expected, const Reference& actual, Tolerance tolerance) {
  ExpectValuesMatch(expected.edges, actual.edges, tolerance, "edge");
  ExpectValuesMatch(expected.popularity, actual.popularity, tolerance, "popularity");
}

/// Expect the index of @p feed to hold exactly what its states define.
void ExpectIndexMatchesStates(const EventFeed& feed) {
  const Reference expected = RecomputeFromStates(feed.store, feed.index.GetDecayState(), feed.options);
  ExpectReferencesMatch(expected, ReadIndex(feed.index), Tolerance::kRelative);
}

constexpr int kContexts = 6;
constexpr int kItems = 12;

CoOccurrenceIndex::IngestOptions TemporalOptions() {
  CoOccurrenceIndex::IngestOptions options;
  options.temporal_enabled = true;
  options.half_life_sec = 100.0;
  return options;
}

/**
 * @brief Apply @p operations random events, decays, sweeps and context removals to @p feed
 *
 * Scores are multiples of 10, timestamps span four half-lives of
 * TemporalOptions() and the decays compound to no less than 1/20, so every
 * non-zero contribution stays far above the thresholds. One full clear happens
 * halfway through.
 */
void RunRandomWorkload(EventFeed& feed, uint32_t seed, int operations, bool check_along_the_way) {
  std::mt19937 rng(seed);
  std::uniform_int_distribution<int> percent(0, 99);
  std::uniform_int_distribution<int> any_context(0, kContexts - 1);
  std::uniform_int_distribution<int> any_item(0, kItems - 1);
  std::uniform_int_distribution<int> any_step(0, 10);
  std::uniform_int_distribution<uint64_t> any_offset(0, 400);

  for (int op = 1; op <= operations; ++op) {
    const std::string ctx = "c" + std::to_string(any_context(rng));
    const std::string item = "i" + std::to_string(any_item(rng));
    const int score = any_step(rng) * 10;
    const uint64_t timestamp = 1000 + any_offset(rng);
    const int verb = percent(rng);
    if (verb < 3) {
      feed.RemoveContext(ctx);
    } else if (verb < 40) {
      feed.Apply(ctx, item, score, EventType::SET, timestamp);
    } else if (verb < 80) {
      feed.Apply(ctx, item, score, EventType::ADD, timestamp);
    } else {
      feed.Apply(ctx, item, 0, EventType::DEL, timestamp);
    }

    const auto decay_time = static_cast<uint64_t>(op);
    if (op == operations / 2) {
      feed.index.ApplyDecay(0.0, decay_time);
    } else if (op % 97 == 0) {
      feed.index.ApplyDecay(0.5, decay_time);
    } else if (op % 61 == 0) {
      feed.index.ApplyDecay(0.9, decay_time);
    }
    if (op % 7 == 0) {
      feed.index.SweepSlice(std::chrono::microseconds(0));
    }
    if (check_along_the_way && op % 40 == 0) {
      SCOPED_TRACE("after operation " + std::to_string(op));
      ExpectIndexMatchesStates(feed);
    }
  }
}

TEST(StateOracleTest, ToggleLoopDoesNotInflate) {
  EventFeed once;
  EventFeed many;
  for (EventFeed* feed : {&once, &many}) {
    feed->Apply("c", "j", 30);
    feed->Apply("c", "k", 70);
    feed->Apply("d", "i", 20);
    feed->Apply("d", "j", 50);
  }

  once.Apply("c", "i", 100, EventType::SET);
  once.Apply("c", "i", 0, EventType::DEL);
  for (int round = 0; round < 50; ++round) {
    const auto set = many.Apply("c", "i", 100, EventType::SET);
    const auto deleted = many.Apply("c", "i", 0, EventType::DEL);
    ASSERT_TRUE(set.transition.has_value()) << round;
    ASSERT_TRUE(deleted.transition.has_value()) << round;
  }

  ExpectReferencesMatch(ReadIndex(once.index), ReadIndex(many.index), Tolerance::kAbsolute);
  // What is left is what the other states define: context "d" alone links i and j.
  EXPECT_FLOAT_EQ(many.index.GetScore("i", "j"), 1000.0F);
  EXPECT_EQ(many.index.GetScore("i", "k"), 0.0F);
  EXPECT_FLOAT_EQ(many.index.GetScore("j", "k"), 2100.0F);
  ExpectIndexMatchesStates(many);

  // Left set, the item contributes once however often it was toggled.
  many.Apply("c", "i", 100, EventType::SET);
  EXPECT_FLOAT_EQ(many.index.GetScore("i", "j"), 4000.0F);
  EXPECT_FLOAT_EQ(many.index.GetScore("i", "k"), 7000.0F);
  ExpectIndexMatchesStates(many);
}

TEST(StateOracleTest, ToggleLoopAcrossDecayDoesNotInflate) {
  EventFeed feed;
  feed.Apply("c", "j", 30);
  feed.Apply("c", "i", 100);
  for (int round = 0; round < 50; ++round) {
    feed.Apply("c", "i", 0, EventType::DEL);
    feed.index.ApplyDecay(0.9, static_cast<uint64_t>(round) + 1);
    feed.Apply("c", "i", 100, EventType::SET);
  }

  // The pair exists since the newest SET, which no decay has touched yet.
  EXPECT_FLOAT_EQ(feed.index.GetScore("i", "j"), 3000.0F);
  ExpectIndexMatchesStates(feed);
}

TEST(StateOracleTest, SaturatedAddLoopDoesNotInflate) {
  EventFeed feed;
  feed.Apply("c", "j", 40);
  for (uint64_t repeat = 0; repeat < 1000; ++repeat) {
    feed.Apply("c", "i", 10, EventType::ADD, 1000 + repeat);
  }

  EXPECT_FLOAT_EQ(feed.index.GetScore("i", "j"), 4000.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (test::ItemScores{{"i", 100.0}, {"j", 40.0}}));
  ExpectIndexMatchesStates(feed);
}

TEST(StateOracleTest, ReplayedSeedingIsIdempotent) {
  struct Seed {
    std::string ctx;
    std::string item;
    int score;
    uint64_t timestamp;
  };
  std::vector<Seed> seeding;
  for (int ctx = 0; ctx < 4; ++ctx) {
    for (int item = 0; item < 8; ++item) {
      // Not every context holds every item, and score 0 is seeded too.
      if ((ctx + item) % 3 == 0) {
        continue;
      }
      seeding.push_back({"c" + std::to_string(ctx), "i" + std::to_string(item), ((ctx * 3 + item * 7) % 11) * 10,
                         static_cast<uint64_t>(5000 + ctx * 100 + item)});
    }
  }

  EventFeed once;
  EventFeed twice;
  for (const auto& seed : seeding) {
    once.Apply(seed.ctx, seed.item, seed.score, EventType::SET, seed.timestamp);
    twice.Apply(seed.ctx, seed.item, seed.score, EventType::SET, seed.timestamp);
  }
  const uint64_t generation = twice.index.GetGeneration();

  for (const auto& seed : seeding) {
    const auto repeated = twice.Apply(seed.ctx, seed.item, seed.score, EventType::SET, seed.timestamp);
    EXPECT_TRUE(repeated.deduped) << seed.ctx << " " << seed.item;
    EXPECT_FALSE(repeated.transition.has_value()) << seed.ctx << " " << seed.item;
  }

  const auto expect_same_reads = [&once, &twice] {
    for (int item = 0; item < 8; ++item) {
      const std::string item_id = "i" + std::to_string(item);
      EXPECT_EQ(twice.index.GetSimilar(item_id, 100), once.index.GetSimilar(item_id, 100)) << item_id;
    }
    EXPECT_EQ(twice.index.GetTopItems(100), once.index.GetTopItems(100));
  };
  expect_same_reads();
  EXPECT_EQ(twice.index.GetGeneration(), generation);
  ExpectIndexMatchesStates(twice);

  // The same scores with newer timestamps move the states' timestamps and nothing else.
  for (const auto& seed : seeding) {
    const auto resent = twice.Apply(seed.ctx, seed.item, seed.score, EventType::SET, seed.timestamp + 50);
    EXPECT_FALSE(resent.deduped) << seed.ctx << " " << seed.item;
    ASSERT_TRUE(resent.transition.has_value()) << seed.ctx << " " << seed.item;
    EXPECT_EQ(resent.transition->after.timestamp, seed.timestamp + 50);
  }
  expect_same_reads();
  EXPECT_EQ(twice.index.GetGeneration(), generation);
}

TEST(StateOracleTest, IndexEqualsRecomputationFromStates) {
  for (const uint32_t seed : {20240917U, 7U, 123456789U}) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    EventFeed feed;
    RunRandomWorkload(feed, seed, 600, true);
    ExpectIndexMatchesStates(feed);
    test::ExpectTopItems(feed.index.GetTopItems(kItems), test::SortedItemScores(feed.index), kItems);
  }
}

TEST(StateOracleTest, IndexEqualsRecomputationFromStatesWithTemporalWeighting) {
  for (const uint32_t seed : {31337U, 99U}) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    EventFeed feed({}, TemporalOptions());
    RunRandomWorkload(feed, seed, 600, true);
    ExpectIndexMatchesStates(feed);
  }
}

TEST(StateOracleTest, DeletingEveryContextEmptiesTheIndex) {
  for (const bool temporal : {false, true}) {
    SCOPED_TRACE(temporal ? "temporal" : "plain");
    EventFeed feed({}, temporal ? TemporalOptions() : CoOccurrenceIndex::IngestOptions{});
    RunRandomWorkload(feed, 4242, 600, false);
    // Some context must still contribute, or the removals below prove nothing.
    ASSERT_GT(feed.index.GetItemCount(), 0U);
    ASSERT_FALSE(feed.index.GetAllItemScores().empty());

    for (const auto& ctx : feed.store.GetContextsByWriteRecency()) {
      ASSERT_TRUE(feed.RemoveContext(ctx)) << ctx;
    }

    EXPECT_EQ(feed.store.GetContextCount(), 0U);
    EXPECT_TRUE(feed.index.GetRowItems().empty());
    EXPECT_EQ(feed.index.GetStatistics().directed_pairs, 0U);
    EXPECT_TRUE(feed.index.GetAllItemScores().empty());
    EXPECT_TRUE(feed.index.GetTopItems(kItems).empty());
    EXPECT_EQ(feed.index.GetItemScoreCount(), 0U);
  }
}

}  // namespace
}  // namespace nvecd::events
