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

// Pairwise transition matrix.
//
// Model (7 factors, 2-wise, generated by a covering-array tool, 37 rows):
//   verb           ADD 0, ADD 30, ADD 100, SET 0, SET 40, SET 100, DEL
//   prior state    none, score 0, score 40, score 100, legacy (decay position at or below the floor)
//   event time     older than, same as, newer than the prior state's timestamp
//   decay since    none, one (alpha 0.5), full clear (alpha 0) after the prior state was set
//   other states   none, one positive, two positive plus one with score 0
//   temporal       off, on
//   negative       off, on
// Constraint: prior = none implies event time = newer and decay = none.
//
// Each row builds the context through the public paths, applies the event the way the server
// does and checks the state, the verdict, the signal flag and every edge and popularity score
// against the defining formulas. A negative signal is an untracked reduction: the reference
// subtracts it from the edges of the changed item after the formulas have been evaluated.

enum class Verb { kAdd0, kAdd30, kAdd100, kSet0, kSet40, kSet100, kDel };
enum class Prior { kNone, kZero, k40, k100, kLegacy };
enum class Stamp { kOlder, kSame, kNewer };
enum class Decay { kNone, kHalf, kClear };
enum class Others { kNone, kOne, kThree };

struct TransitionRow {
  Verb verb;
  Prior prior;
  Stamp stamp;
  Decay decay;
  Others others;
  bool temporal;
  bool negative;
};

constexpr TransitionRow kTransitionRows[] = {
    {Verb::kDel, Prior::k40, Stamp::kNewer, Decay::kNone, Others::kNone, true, false},
    {Verb::kAdd30, Prior::kZero, Stamp::kSame, Decay::kNone, Others::kThree, false, true},
    {Verb::kSet100, Prior::kZero, Stamp::kOlder, Decay::kClear, Others::kOne, true, false},
    {Verb::kSet0, Prior::kLegacy, Stamp::kOlder, Decay::kHalf, Others::kNone, false, true},
    {Verb::kSet40, Prior::k100, Stamp::kSame, Decay::kClear, Others::kNone, true, true},
    {Verb::kAdd0, Prior::k40, Stamp::kOlder, Decay::kNone, Others::kOne, true, true},
    {Verb::kDel, Prior::k100, Stamp::kSame, Decay::kHalf, Others::kOne, false, false},
    {Verb::kAdd100, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kNone, false, false},
    {Verb::kSet100, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kThree, true, true},
    {Verb::kSet40, Prior::k40, Stamp::kNewer, Decay::kHalf, Others::kThree, false, false},
    {Verb::kSet40, Prior::kZero, Stamp::kOlder, Decay::kHalf, Others::kNone, true, false},
    {Verb::kAdd100, Prior::kLegacy, Stamp::kOlder, Decay::kNone, Others::kThree, true, true},
    {Verb::kAdd0, Prior::kLegacy, Stamp::kSame, Decay::kClear, Others::kNone, false, false},
    {Verb::kAdd30, Prior::kLegacy, Stamp::kNewer, Decay::kClear, Others::kOne, false, true},
    {Verb::kSet0, Prior::k100, Stamp::kOlder, Decay::kNone, Others::kThree, true, true},
    {Verb::kSet100, Prior::k100, Stamp::kSame, Decay::kHalf, Others::kNone, false, false},
    {Verb::kSet0, Prior::kZero, Stamp::kNewer, Decay::kClear, Others::kNone, true, false},
    {Verb::kSet40, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kOne, false, false},
    {Verb::kAdd30, Prior::k100, Stamp::kOlder, Decay::kHalf, Others::kNone, true, false},
    {Verb::kAdd100, Prior::k40, Stamp::kSame, Decay::kClear, Others::kThree, true, false},
    {Verb::kAdd0, Prior::k100, Stamp::kNewer, Decay::kClear, Others::kNone, false, true},
    {Verb::kAdd0, Prior::kZero, Stamp::kNewer, Decay::kHalf, Others::kNone, false, true},
    {Verb::kDel, Prior::k100, Stamp::kOlder, Decay::kClear, Others::kNone, true, true},
    {Verb::kAdd100, Prior::k100, Stamp::kNewer, Decay::kHalf, Others::kOne, false, true},
    {Verb::kSet0, Prior::k40, Stamp::kNewer, Decay::kNone, Others::kOne, true, true},
    {Verb::kSet0, Prior::k100, Stamp::kSame, Decay::kNone, Others::kOne, true, true},
    {Verb::kDel, Prior::kZero, Stamp::kOlder, Decay::kNone, Others::kThree, true, false},
    {Verb::kSet100, Prior::k40, Stamp::kSame, Decay::kNone, Others::kNone, false, false},
    {Verb::kAdd30, Prior::k40, Stamp::kSame, Decay::kNone, Others::kThree, false, true},
    {Verb::kSet0, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kNone, true, false},
    {Verb::kSet100, Prior::kLegacy, Stamp::kNewer, Decay::kHalf, Others::kOne, false, false},
    {Verb::kAdd0, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kThree, false, false},
    {Verb::kAdd100, Prior::kZero, Stamp::kSame, Decay::kHalf, Others::kOne, false, true},
    {Verb::kDel, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kNone, false, true},
    {Verb::kAdd30, Prior::kNone, Stamp::kNewer, Decay::kNone, Others::kOne, false, false},
    {Verb::kDel, Prior::kLegacy, Stamp::kSame, Decay::kHalf, Others::kNone, true, true},
    {Verb::kSet40, Prior::kLegacy, Stamp::kNewer, Decay::kNone, Others::kThree, true, true},
};

constexpr uint64_t kPriorTimestamp = 1000;
constexpr double kNegativeWeight = 0.5;
constexpr char kCtx[] = "c";
constexpr char kSubject[] = "x";

struct VerbSpec {
  EventType type;
  int score;
};

VerbSpec SpecOf(Verb verb) {
  switch (verb) {
    case Verb::kAdd0:
      return {EventType::ADD, 0};
    case Verb::kAdd30:
      return {EventType::ADD, 30};
    case Verb::kAdd100:
      return {EventType::ADD, 100};
    case Verb::kSet0:
      return {EventType::SET, 0};
    case Verb::kSet40:
      return {EventType::SET, 40};
    case Verb::kSet100:
      return {EventType::SET, 100};
    case Verb::kDel:
      return {EventType::DEL, 0};
  }
  return {EventType::SET, 0};
}

int PriorScore(Prior prior) {
  switch (prior) {
    case Prior::kNone:
      return 0;
    case Prior::kZero:
      return 0;
    case Prior::k40:
      return 40;
    case Prior::k100:
      return 100;
    case Prior::kLegacy:
      return 40;
  }
  return 0;
}

uint64_t EventTimestamp(const TransitionRow& row) {
  if (row.prior == Prior::kNone) {
    return kPriorTimestamp + 100;
  }
  switch (row.stamp) {
    case Stamp::kOlder:
      return kPriorTimestamp - 100;
    case Stamp::kSame:
      return kPriorTimestamp;
    case Stamp::kNewer:
      return kPriorTimestamp + 100;
  }
  return kPriorTimestamp;
}

std::string Describe(const TransitionRow& row) {
  static const char* const kVerbs[] = {"ADD 0", "ADD 30", "ADD 100", "SET 0", "SET 40", "SET 100", "DEL"};
  static const char* const kPriors[] = {"no state", "score 0", "score 40", "score 100", "legacy score 40"};
  static const char* const kStamps[] = {"older", "same", "newer"};
  static const char* const kDecays[] = {"no decay", "decay 0.5", "full clear"};
  static const char* const kOthers[] = {"no others", "one other", "three others"};
  return std::string(kVerbs[static_cast<int>(row.verb)]) + " on " + kPriors[static_cast<int>(row.prior)] + ", " +
         kStamps[static_cast<int>(row.stamp)] + " timestamp, " + kDecays[static_cast<int>(row.decay)] + ", " +
         kOthers[static_cast<int>(row.others)] + (row.temporal ? ", temporal" : ", plain") +
         (row.negative ? ", negative signals" : ", no negative signals");
}

CoOccurrenceIndex::IngestOptions OptionsOf(const TransitionRow& row) {
  CoOccurrenceIndex::IngestOptions options;
  options.temporal_enabled = row.temporal;
  options.half_life_sec = 100.0;
  options.negative_signals = row.negative;
  options.negative_weight = kNegativeWeight;
  return options;
}

void ApplyDecayStep(EventFeed& feed, Decay decay, uint64_t decay_time) {
  if (decay == Decay::kHalf) {
    feed.index.ApplyDecay(0.5, decay_time);
  } else if (decay == Decay::kClear) {
    feed.index.ApplyDecay(0.0, decay_time);
  }
}

/// Build the context: the prior state of the subject, the first other state, the decay, then the rest.
void BuildPriorSituation(EventFeed& feed, const TransitionRow& row) {
  if (row.prior == Prior::kLegacy) {
    // The restore path of the older snapshot versions: decay position 1, floor 0, states stamped 0.
    ASSERT_TRUE(feed.index.RestoreDecayState({1.0, 0.0, 0, 1.0}).has_value());
    ASSERT_TRUE(
        feed.store.RestoreLegacyEvent(kCtx, Event(kSubject, PriorScore(row.prior), kPriorTimestamp, EventType::SET))
            .has_value());
  } else if (row.prior != Prior::kNone) {
    feed.Apply(kCtx, kSubject, PriorScore(row.prior), EventType::SET, kPriorTimestamp);
  }
  if (row.others != Others::kNone) {
    feed.Apply(kCtx, "o1", 30, EventType::SET, kPriorTimestamp);
  }
  ApplyDecayStep(feed, row.decay, 5000);
  if (row.others == Others::kThree) {
    feed.Apply(kCtx, "o2", 70, EventType::SET, kPriorTimestamp + 40);
    feed.Apply(kCtx, "o3", 0, EventType::SET, kPriorTimestamp);
  }
}

class StateTransitionMatrixTest : public ::testing::TestWithParam<TransitionRow> {};

TEST_P(StateTransitionMatrixTest, StateVerdictEdgesAndPopularityFollowTheDefinition) {
  const TransitionRow& row = GetParam();
  SCOPED_TRACE(Describe(row));

  EventFeed feed({}, OptionsOf(row));
  BuildPriorSituation(feed, row);
  if (::testing::Test::HasFatalFailure()) {
    return;
  }

  // Inputs the expectations derive from: the prior state is stamped 0 in every row and the
  // event does not move the index's own position.
  const double now_log = feed.index.GetDecayState().decay_log;
  const bool has_prior = row.prior != Prior::kNone;
  const int old_score = PriorScore(row.prior);
  const uint64_t old_timestamp = has_prior ? kPriorTimestamp : 0;
  const VerbSpec verb = SpecOf(row.verb);
  const uint64_t event_timestamp = EventTimestamp(row);
  if (row.prior == Prior::kLegacy) {
    const auto decay = feed.index.GetDecayState();
    ASSERT_LE(0.0, decay.floor_log);
    ASSERT_GT(decay.decay_log, decay.floor_log);
  }
  const auto states_before = feed.store.GetStates(kCtx);
  const uint64_t generation_before = feed.index.GetGeneration();
  const Reference index_before = ReadIndex(feed.index);

  // Expected outcome by the verb definitions.
  int new_score = 0;
  if (verb.type == EventType::ADD) {
    new_score = std::min(100, old_score + verb.score);
  } else if (verb.type == EventType::SET) {
    new_score = verb.score;
  }
  const uint64_t new_timestamp = std::max(old_timestamp, event_timestamp);
  const bool expect_noop = has_prior && new_score == old_score && new_timestamp == old_timestamp;
  const bool expect_negative = verb.type == EventType::DEL && !expect_noop && (!has_prior || old_score > 0);
  const bool score_changed = !has_prior || new_score != old_score;
  const double expected_log = score_changed ? now_log : 0.0;

  const auto result = feed.Apply(kCtx, kSubject, verb.score, verb.type, event_timestamp);

  EXPECT_EQ(result.deduped, expect_noop);
  EXPECT_FALSE(result.deleted_item);
  ASSERT_EQ(result.transition.has_value(), !expect_noop);

  const auto states_after = feed.store.GetStates(kCtx);
  if (expect_noop) {
    // Nothing stored, nothing recomputed, the recency order stays.
    ASSERT_EQ(states_after.size(), states_before.size());
    for (size_t i = 0; i < states_before.size(); ++i) {
      EXPECT_EQ(states_after[i].item_id, states_before[i].item_id);
      EXPECT_EQ(states_after[i].score, states_before[i].score);
      EXPECT_EQ(states_after[i].timestamp, states_before[i].timestamp);
      EXPECT_EQ(states_after[i].decay_log, states_before[i].decay_log);
    }
    EXPECT_EQ(feed.index.GetGeneration(), generation_before);
    ExpectReferencesMatch(index_before, ReadIndex(feed.index), Tolerance::kAbsolute);
  } else {
    const StateTransition& transition = *result.transition;
    EXPECT_EQ(transition.negative_signal, expect_negative);
    EXPECT_EQ(transition.before.has_value(), has_prior);
    if (transition.before.has_value()) {
      EXPECT_EQ(transition.before->score, old_score);
      EXPECT_EQ(transition.before->timestamp, old_timestamp);
      EXPECT_EQ(transition.before->decay_log, 0.0);
    }
    EXPECT_EQ(transition.after.item_id, kSubject);
    EXPECT_EQ(transition.after.score, new_score);
    EXPECT_EQ(transition.after.timestamp, new_timestamp);
    EXPECT_DOUBLE_EQ(transition.after.decay_log, expected_log);

    // The changed state is the newest one; the others are untouched.
    ASSERT_EQ(states_after.size(), states_before.size() + (has_prior ? 0U : 1U));
    EXPECT_EQ(states_after.back().item_id, kSubject);
    EXPECT_EQ(states_after.back().score, new_score);
    EXPECT_EQ(states_after.back().timestamp, new_timestamp);
    EXPECT_DOUBLE_EQ(states_after.back().decay_log, expected_log);
    EXPECT_EQ(transition.others.size(), states_after.size() - 1);
    size_t kept = 0;
    for (const auto& before : states_before) {
      if (before.item_id == kSubject) {
        continue;
      }
      const auto found = std::find_if(states_after.begin(), states_after.end(),
                                      [&before](const ItemState& state) { return state.item_id == before.item_id; });
      ASSERT_NE(found, states_after.end()) << before.item_id;
      EXPECT_EQ(found->score, before.score);
      EXPECT_EQ(found->timestamp, before.timestamp);
      EXPECT_EQ(found->decay_log, before.decay_log);
      ++kept;
    }
    EXPECT_EQ(kept, states_after.size() - 1);
  }

  // Edges and popularity: the formulas over the stored states, then the untracked reduction.
  Reference expected = RecomputeFromStates(feed.store, feed.index.GetDecayState(), feed.options);
  if (expect_negative && row.negative) {
    for (const auto& state : states_after) {
      if (state.item_id == kSubject || state.score <= 0) {
        continue;
      }
      const double reduction = static_cast<double>(state.score) * kNegativeWeight;
      for (const EdgeKey& key : {EdgeKey{kSubject, state.item_id}, EdgeKey{state.item_id, kSubject}}) {
        const auto it = expected.edges.find(key);
        const double value = (it != expected.edges.end() ? it->second : 0.0) - reduction;
        if (std::abs(value) < kMinEdgeMagnitude) {
          expected.edges.erase(key);
        } else {
          expected.edges[key] = value;
        }
      }
    }
  }
  const Reference actual = ReadIndex(feed.index);
  ExpectReferencesMatch(expected, actual, Tolerance::kRelative);

  // A negative edge exists only where a negative signal reduced it.
  const bool reduction_applied = expect_negative && row.negative;
  for (const auto& [key, value] : actual.edges) {
    if (value < 0.0) {
      EXPECT_TRUE(reduction_applied) << "negative edge " << key.first << " -> " << key.second << " = " << value;
      EXPECT_TRUE(key.first == kSubject || key.second == kSubject) << key.first << " -> " << key.second;
    }
  }
}

std::string TransitionRowName(const ::testing::TestParamInfo<TransitionRow>& info) {
  return "Row" + std::to_string(info.index);
}

INSTANTIATE_TEST_SUITE_P(Pairwise, StateTransitionMatrixTest, ::testing::ValuesIn(kTransitionRows), TransitionRowName);

}  // namespace
}  // namespace nvecd::events
