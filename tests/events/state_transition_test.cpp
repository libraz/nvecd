/**
 * @file state_transition_test.cpp
 * @brief Checks the co-occurrence index against a recomputation from the state tables
 *
 * The reference recomputes every edge and popularity score from the states the
 * event store holds, by the defining formulas alone:
 * - edge (i, j): sum over contexts of s_i * s_j * T(|t_i - t_j|) * D(max(L_i, L_j))
 * - popularity i: sum over contexts of s_i * D(L_i)
 *
 * It matches the index only while nothing untracked happens: no neighbour cap,
 * no min_support, no negative signal, and no column or context cap eviction
 * unless the store retracts what it evicts.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../utils/item_store_probes.h"
#include "../utils/state_oracle.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/item_state.h"

namespace nvecd::events {
namespace {

using test::EdgeKey;
using test::EventFeed;
using test::ExpectReferencesMatch;
using test::ReadIndex;
using test::RecomputeFromStates;
using test::Reference;
using test::Tolerance;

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

/// Caps tight enough for RunRandomWorkload to overflow both: 12 items into 3 states, 6 contexts into 5.
config::EventsConfig RetractingCapsConfig() {
  config::EventsConfig config = test::FeedEventsConfig();
  config.context_buffer_size = 3;
  config.max_contexts = 5;
  config.retract_on_evict = true;
  return config;
}

/// Fail unless both caps of @p feed dropped something, so a passing check is not vacuous.
void ExpectBothCapsFired(const EventFeed& feed) {
  const auto stats = feed.store.GetStatistics();
  EXPECT_GT(stats.states_evicted, 0U);
  EXPECT_GT(stats.contexts_evicted, 0U);
}

/// Entries of a ranked read keyed by item, so two reads compare regardless of the order of ties.
template <typename Score>
std::map<std::string, double> ScoresById(const std::vector<std::pair<std::string, Score>>& entries) {
  std::map<std::string, double> by_id;
  for (const auto& [item, score] : entries) {
    by_id[item] = static_cast<double>(score);
  }
  return by_id;
}

TEST(StateOracleTest, IndexEqualsRecomputationWhenEvictionsRetract) {
  for (const bool temporal : {false, true}) {
    for (const uint32_t seed : {20240917U, 7U, 123456789U}) {
      SCOPED_TRACE(std::string(temporal ? "temporal" : "plain") + ", seed " + std::to_string(seed));
      EventFeed feed({}, temporal ? TemporalOptions() : CoOccurrenceIndex::IngestOptions{}, RetractingCapsConfig());
      RunRandomWorkload(feed, seed, 600, true);
      ExpectBothCapsFired(feed);
      ExpectIndexMatchesStates(feed);
      test::ExpectTopItems(feed.index.GetTopItems(kItems), test::SortedItemScores(feed.index), kItems);
    }
  }
}

TEST(StateOracleTest, ReplayPastTheBufferIsIdempotentWhenEvictionsRetract) {
  constexpr int kStreamItems = 25;
  config::EventsConfig config = test::FeedEventsConfig();
  config.context_buffer_size = 10;
  config.retract_on_evict = true;

  // Item k is set to 10 * (k % 9 + 1) at time 1000 + k; the context keeps the last ten, i15..i24.
  const auto send_stream = [](EventFeed& feed) {
    for (int k = 0; k < kStreamItems; ++k) {
      const auto sent =
          feed.Apply("c", "i" + std::to_string(k), 10 * (k % 9 + 1), EventType::SET, 1000 + static_cast<uint64_t>(k));
      ASSERT_TRUE(sent.transition.has_value()) << k;
    }
  };

  EventFeed once({}, {}, config);
  EventFeed twice({}, {}, config);
  for (EventFeed* feed : {&once, &twice}) {
    // A second context shares one dropped and one kept item, and is never replayed.
    feed->Apply("d", "i3", 50, EventType::SET, 900);
    feed->Apply("d", "i20", 20, EventType::SET, 900);
    send_stream(*feed);
    if (::testing::Test::HasFatalFailure()) {
      return;
    }
  }
  send_stream(twice);
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  EXPECT_EQ(once.store.GetStatistics().states_evicted, 15U);
  EXPECT_EQ(twice.store.GetStatistics().states_evicted, 40U);

  for (int k = 0; k < kStreamItems; ++k) {
    const std::string item_id = "i" + std::to_string(k);
    test::ExpectValuesMatch(ScoresById(once.index.GetSimilar(item_id, 100)),
                            ScoresById(twice.index.GetSimilar(item_id, 100)), Tolerance::kRelative, item_id.c_str());
  }
  test::ExpectValuesMatch(ScoresById(once.index.GetTopItems(100)), ScoresById(twice.index.GetTopItems(100)),
                          Tolerance::kRelative, "top item");

  // What the kept states define: i20 = 30, i23 = 60, i24 = 70 in "c"; i3 = 50, i20 = 20 in "d".
  for (const EventFeed* feed : {&once, &twice}) {
    EXPECT_FLOAT_EQ(feed->index.GetScore("i23", "i24"), 4200.0F);
    EXPECT_FLOAT_EQ(feed->index.GetScore("i20", "i24"), 2100.0F);
    EXPECT_FLOAT_EQ(feed->index.GetScore("i3", "i20"), 1000.0F);
    EXPECT_EQ(feed->index.GetScore("i14", "i15"), 0.0F);
    EXPECT_EQ(feed->index.GetScore("i3", "i24"), 0.0F);
    const auto popularity = ScoresById(feed->index.GetAllItemScores());
    EXPECT_EQ(popularity.size(), 11U);
    EXPECT_EQ(popularity.count("i0"), 0U);
    EXPECT_DOUBLE_EQ(popularity.at("i3"), 50.0);
    EXPECT_DOUBLE_EQ(popularity.at("i20"), 50.0);
    EXPECT_DOUBLE_EQ(popularity.at("i24"), 70.0);
    ExpectIndexMatchesStates(*feed);
  }
}

/// (score, timestamp, decay position) of every state of @p ctx, keyed by item.
std::map<std::string, std::tuple<int, uint64_t, double>> StatesByItem(const EventStore& store, const std::string& ctx) {
  std::map<std::string, std::tuple<int, uint64_t, double>> by_item;
  for (const auto& state : store.GetStates(ctx)) {
    by_item[state.item_id] = std::make_tuple(state.score, state.timestamp, state.decay_log);
  }
  return by_item;
}

// A stream of distinct items sent twice leaves the states and the index of sending it once. The order inside
// the list may differ: a score-0 state the first pass kept can be dropped and written again by the second.
TEST(StateOracleTest, ReplayWithZeroStatesPastTheBufferIsIdempotentWhenEvictionsRetract) {
  constexpr int kStreamItems = 30;
  config::EventsConfig config = test::FeedEventsConfig();
  config.context_buffer_size = 4;
  config.retract_on_evict = true;
  ASSERT_FALSE(config.negative_signals);

  for (const uint32_t seed : {20261209U, 11U, 987654321U}) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> verb(0, 2);
    std::uniform_int_distribution<int> step(1, 9);
    struct Sent {
      std::string item;
      int score;
      EventType type;
      uint64_t timestamp;
    };
    std::vector<Sent> stream;
    int zero_states = 0;
    for (int k = 0; k < kStreamItems; ++k) {
      const auto timestamp = 1000 + static_cast<uint64_t>(k);
      const std::string item = "i" + std::to_string(k);
      switch (verb(rng)) {
        case 0:
          stream.push_back({item, step(rng) * 10, EventType::SET, timestamp});
          break;
        case 1:
          stream.push_back({item, 0, EventType::SET, timestamp});
          ++zero_states;
          break;
        default:
          stream.push_back({item, 0, EventType::DEL, timestamp});
          ++zero_states;
          break;
      }
    }
    ASSERT_GT(zero_states, 0);

    EventFeed once({}, {}, config);
    EventFeed twice({}, {}, config);
    for (EventFeed* feed : {&once, &twice}) {
      // A second context shares an early and a late item and is never replayed.
      feed->Apply("d", "i2", 50, EventType::SET, 900);
      feed->Apply("d", "i28", 20, EventType::SET, 900);
      for (const Sent& sent : stream) {
        feed->Apply("c", sent.item, sent.score, sent.type, sent.timestamp);
      }
    }
    for (const Sent& sent : stream) {
      twice.Apply("c", sent.item, sent.score, sent.type, sent.timestamp);
    }
    EXPECT_GT(once.store.GetStatistics().states_evicted, 0U);

    for (const char* ctx : {"c", "d"}) {
      EXPECT_EQ(StatesByItem(once.store, ctx), StatesByItem(twice.store, ctx)) << ctx;
    }
    ExpectReferencesMatch(ReadIndex(once.index), ReadIndex(twice.index), Tolerance::kRelative);
    ExpectIndexMatchesStates(once);
    ExpectIndexMatchesStates(twice);
  }
}

// Within the buffer, with no two SET or DEL of one item sharing a timestamp, every replayed event meets a state at
// least as new as itself: a replay stopped at any point changes nothing, whatever order the times arrived in.
TEST(StateOracleTest, PartialReplayWithinTheBufferChangesNothing) {
  constexpr int kTrials = 200;
  constexpr int kStreamContexts = 3;
  constexpr int kStreamItems = 8;
  config::EventsConfig config = test::FeedEventsConfig();
  config.context_buffer_size = 16;
  config.max_contexts = 0;
  CoOccurrenceIndex::IngestOptions options;
  options.negative_signals = true;
  options.temporal_enabled = true;
  options.half_life_sec = 100.0;

  std::mt19937 rng(20261209U);
  for (int trial = 0; trial < kTrials; ++trial) {
    SCOPED_TRACE("trial " + std::to_string(trial));
    struct Sent {
      std::string ctx;
      std::string item;
      int score;
      EventType type;
      uint64_t timestamp;
    };
    std::uniform_int_distribution<int> length(1, 60);
    std::uniform_int_distribution<int> any_context(0, kStreamContexts - 1);
    std::uniform_int_distribution<int> any_item(0, kStreamItems - 1);
    std::uniform_int_distribution<int> verb(0, 2);
    std::uniform_int_distribution<int> step(1, 10);
    std::uniform_int_distribution<uint64_t> any_time(1000, 1100);
    std::vector<Sent> stream;
    std::map<std::pair<std::string, std::string>, std::vector<uint64_t>> used;
    const int events = length(rng);
    for (int k = 0; k < events; ++k) {
      const std::string ctx = "c" + std::to_string(any_context(rng));
      const std::string item = "i" + std::to_string(any_item(rng));
      auto& times = used[{ctx, item}];
      uint64_t timestamp = any_time(rng);
      while (std::find(times.begin(), times.end(), timestamp) != times.end()) {
        timestamp = any_time(rng);
      }
      times.push_back(timestamp);
      switch (verb(rng)) {
        case 0:
          stream.push_back({ctx, item, step(rng) * 10, EventType::SET, timestamp});
          break;
        case 1:
          stream.push_back({ctx, item, 0, EventType::SET, timestamp});
          break;
        default:
          stream.push_back({ctx, item, 0, EventType::DEL, timestamp});
          break;
      }
    }
    std::uniform_int_distribution<size_t> cut(0, stream.size());
    const size_t replayed = cut(rng);

    EventFeed feed({}, options, config);
    for (const Sent& sent : stream) {
      feed.Apply(sent.ctx, sent.item, sent.score, sent.type, sent.timestamp);
    }
    std::map<std::string, std::map<std::string, std::tuple<int, uint64_t, double>>> states_before;
    for (int c = 0; c < kStreamContexts; ++c) {
      const std::string ctx = "c" + std::to_string(c);
      states_before[ctx] = StatesByItem(feed.store, ctx);
    }
    const Reference index_before = ReadIndex(feed.index);
    const uint64_t total_before = feed.store.GetStatistics().total_events;

    for (size_t k = 0; k < replayed; ++k) {
      const Sent& sent = stream[k];
      const auto result = feed.Apply(sent.ctx, sent.item, sent.score, sent.type, sent.timestamp);
      EXPECT_TRUE(result.deduped) << "event " << k;
    }

    for (const auto& [ctx, states] : states_before) {
      EXPECT_EQ(StatesByItem(feed.store, ctx), states) << ctx;
    }
    ExpectReferencesMatch(index_before, ReadIndex(feed.index), Tolerance::kAbsolute);
    EXPECT_EQ(feed.store.GetStatistics().total_events, total_before);
  }
}

TEST(StateOracleTest, FullPositiveContextIgnoresAZeroStateForANewItem) {
  CoOccurrenceIndex::IngestOptions negative;
  negative.negative_signals = true;
  negative.negative_weight = 0.5;
  for (const auto& options : {CoOccurrenceIndex::IngestOptions{}, negative}) {
    SCOPED_TRACE(options.negative_signals ? "negative signals" : "no negative signals");
    config::EventsConfig config = RetractingCapsConfig();
    config.max_contexts = 0;
    EventFeed feed({}, options, config);
    feed.Apply("c", "a", 10, EventType::SET, 1001);
    feed.Apply("c", "b", 20, EventType::SET, 1002);
    feed.Apply("c", "x", 30, EventType::SET, 1003);
    // "d" shares items with "c", so a change to either list would show on a shared edge or score.
    feed.Apply("d", "a", 40, EventType::SET, 1004);
    feed.Apply("d", "y", 50, EventType::SET, 1005);
    const Reference before = ReadIndex(feed.index);
    const uint64_t generation = feed.index.GetGeneration();
    const uint64_t popularity_generation = feed.index.GetPopularityGeneration();

    // "y" and "z" have no state in the full list "c", which holds only positive states.
    for (const auto& [item, type] : {std::make_pair("y", EventType::DEL), std::make_pair("z", EventType::SET),
                                     std::make_pair("y", EventType::ADD)}) {
      SCOPED_TRACE(item);
      const auto result = feed.Apply("c", item, 0, type, 2000);
      EXPECT_TRUE(result.deduped);
      EXPECT_FALSE(result.transition.has_value());
    }

    ExpectReferencesMatch(before, ReadIndex(feed.index), Tolerance::kAbsolute);
    EXPECT_EQ(feed.index.GetGeneration(), generation);
    EXPECT_EQ(feed.index.GetPopularityGeneration(), popularity_generation);
    EXPECT_EQ(feed.store.GetStatistics().states_evicted, 0U);
    ExpectIndexMatchesStates(feed);
  }
}

TEST(StateOracleTest, DeletingEveryContextEmptiesTheIndexAfterEvictions) {
  for (const bool temporal : {false, true}) {
    SCOPED_TRACE(temporal ? "temporal" : "plain");
    EventFeed feed({}, temporal ? TemporalOptions() : CoOccurrenceIndex::IngestOptions{}, RetractingCapsConfig());
    RunRandomWorkload(feed, 4242, 600, false);
    ExpectBothCapsFired(feed);
    // Some context must still contribute, or the removals below prove nothing.
    ASSERT_GT(feed.store.GetContextCount(), 0U);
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

  // Expected outcome by the verb definitions; a SET or DEL older than the prior state keeps it.
  const bool stale_overwrite = has_prior && verb.type != EventType::ADD && event_timestamp < old_timestamp;
  int new_score = 0;
  if (stale_overwrite) {
    new_score = old_score;
  } else if (verb.type == EventType::ADD) {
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
