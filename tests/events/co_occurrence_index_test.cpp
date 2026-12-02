/**
 * @file co_occurrence_index_test.cpp
 * @brief Unit tests for CoOccurrenceIndex
 */

#include "events/co_occurrence_index.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/event_store.h"
#include "events/item_state.h"

namespace nvecd::events {
namespace {

using test::EventFeed;
using test::ItemScores;

/// A feed whose index has no retention bound and whose contexts hold up to @p ctx_buffer_size items.
EventFeed RoomyFeed(uint32_t ctx_buffer_size) {
  auto events_config = test::FeedEventsConfig();
  events_config.context_buffer_size = ctx_buffer_size;
  return EventFeed({}, {}, events_config);
}

/// The transition of a context that held @p other and now also holds @p item, both scored @p score.
StateTransition PairTransition(const std::string& item, const std::string& other, int score = 10) {
  StateTransition transition;
  transition.after = ItemState{item, score, 1000, 0.0};
  transition.others.push_back(ItemState{other, score, 1000, 0.0});
  return transition;
}

void ExpectRelativelyNear(double actual, double expected, const std::string& what) {
  EXPECT_NEAR(actual, expected, 1e-9 * std::abs(expected)) << what;
}

/// Same ids in the same order, values equal up to the rounding of one decay factor.
void ExpectItemScoresNear(const ItemScores& actual, const ItemScores& expected) {
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(actual[i].first, expected[i].first);
    EXPECT_DOUBLE_EQ(actual[i].second, expected[i].second) << actual[i].first;
  }
}

// ============================================================================
// Basic Operations
// ============================================================================

TEST(CoOccurrenceIndexTest, ConstructEmpty) {
  CoOccurrenceIndex index;
  EXPECT_EQ(index.GetItemCount(), 0U);
  EXPECT_TRUE(index.GetRowItems().empty());
  EXPECT_EQ(index.GetDecayLog(), 0.0);
  EXPECT_EQ(index.GetLastDecayTime(), 0U);
}

TEST(CoOccurrenceIndexTest, SingleStateHasNoEdge) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"item1", 10.0}}));
}

TEST(CoOccurrenceIndexTest, TwoStatesContributeTheProductOfTheirScores) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  EXPECT_EQ(feed.index.GetItemCount(), 2U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item2", "item1"), 200.0F);
}

TEST(CoOccurrenceIndexTest, EveryPairOfAContextContributes) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  feed.Apply("ctx1", "item3", 15);

  EXPECT_EQ(feed.index.GetItemCount(), 3U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item3"), 150.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item2", "item3"), 300.0F);
}

TEST(CoOccurrenceIndexTest, ContextsAccumulate) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);

  feed.Apply("ctx2", "item1", 5);
  feed.Apply("ctx2", "item2", 10);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 250.0F);
}

TEST(CoOccurrenceIndexTest, ChangedStateReplacesItsContribution) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  feed.Apply("ctx1", "item1", 30);

  // 30 * 20, not 10 * 20 + 30 * 20.
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 600.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"item1", 30.0}, {"item2", 20.0}}));
}

// ============================================================================
// GetSimilar
// ============================================================================

TEST(CoOccurrenceIndexTest, GetSimilarNoCoOccurrences) {
  CoOccurrenceIndex index;
  EXPECT_TRUE(index.GetSimilar("item1", 10).empty());
}

TEST(CoOccurrenceIndexTest, GetSimilarSinglePair) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  const auto similar = feed.index.GetSimilar("item1", 10);
  ASSERT_EQ(similar.size(), 1U);
  EXPECT_EQ(similar[0].first, "item2");
  EXPECT_FLOAT_EQ(similar[0].second, 200.0F);
}

TEST(CoOccurrenceIndexTest, GetSimilarMultiplePairsSorted) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 5);
  feed.Apply("ctx1", "item3", 20);
  feed.Apply("ctx1", "item4", 15);

  const auto similar = feed.index.GetSimilar("item1", 10);
  ASSERT_EQ(similar.size(), 3U);
  EXPECT_EQ(similar[0].first, "item3");
  EXPECT_FLOAT_EQ(similar[0].second, 200.0F);
  EXPECT_EQ(similar[1].first, "item4");
  EXPECT_FLOAT_EQ(similar[1].second, 150.0F);
  EXPECT_EQ(similar[2].first, "item2");
  EXPECT_FLOAT_EQ(similar[2].second, 50.0F);
}

TEST(CoOccurrenceIndexTest, GetSimilarTopK) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 5);
  feed.Apply("ctx1", "item3", 20);
  feed.Apply("ctx1", "item4", 15);
  feed.Apply("ctx1", "item5", 25);

  const auto similar = feed.index.GetSimilar("item1", 2);
  ASSERT_EQ(similar.size(), 2U);
  EXPECT_EQ(similar[0].first, "item5");
  EXPECT_FLOAT_EQ(similar[0].second, 250.0F);
  EXPECT_EQ(similar[1].first, "item3");
  EXPECT_FLOAT_EQ(similar[1].second, 200.0F);
}

TEST(CoOccurrenceIndexTest, GetSimilarNonPositiveTopK) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  EXPECT_TRUE(feed.index.GetSimilar("item1", 0).empty());
  EXPECT_TRUE(feed.index.GetSimilar("item1", -1).empty());
}

// Items tied at the top-k boundary are chosen by ascending id, not by whatever
// order the hash map yields them in.
TEST(CoOccurrenceIndexTest, TiedScoresSelectLowestIdsAtTopKBoundary) {
  EventFeed feed;
  feed.Apply("ctx", "a", 10);
  for (const char* id : {"x7", "x3", "x5", "x1", "x8", "x2", "x6", "x4"}) {
    feed.Apply("ctx", id, 10);
  }

  const auto similar = feed.index.GetSimilar("a", 3);
  ASSERT_EQ(similar.size(), 3U);
  EXPECT_EQ(similar[0].first, "x1");
  EXPECT_EQ(similar[1].first, "x2");
  EXPECT_EQ(similar[2].first, "x3");
}

// ============================================================================
// GetScore
// ============================================================================

TEST(CoOccurrenceIndexTest, GetScoreNonexistent) {
  CoOccurrenceIndex index;
  EXPECT_EQ(index.GetScore("item1", "item2"), 0.0F);
}

TEST(CoOccurrenceIndexTest, RepeatedItemNeverPairsWithItself) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10, EventType::ADD, 1000);
  feed.Apply("ctx1", "item1", 20, EventType::ADD, 1001);

  EXPECT_EQ(feed.index.GetScore("item1", "item1"), 0.0F);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
}

// ============================================================================
// Decay
// ============================================================================

TEST(CoOccurrenceIndexTest, ApplyDecay) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  ASSERT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);

  feed.index.ApplyDecay(0.5, 1);

  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 100.0F);
}

TEST(CoOccurrenceIndexTest, ApplyDecayMultipleTimes) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  feed.index.ApplyDecay(0.9, 1);
  feed.index.ApplyDecay(0.9, 2);

  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 162.0F);
}

TEST(CoOccurrenceIndexTest, ApplyDecayZeroClearsAndInvalidAlphaIsIgnored) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  for (const double invalid : {-0.5, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
    feed.index.ApplyDecay(invalid, 900);
    EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);
    EXPECT_EQ(feed.index.GetDecayLog(), 0.0);
    // An ignored decay does not record its time either.
    EXPECT_EQ(feed.index.GetLastDecayTime(), 0U);
  }

  feed.index.ApplyDecay(0.0, 901);
  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_TRUE(feed.index.GetAllItemScores().empty());
}

// Decay visits no entry: what fell below the threshold reads as absent at once
// and is reclaimed by the sweeper.
TEST(CoOccurrenceIndexTest, DecayedAwayEntriesReadAsAbsentAndAreSwept) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 1);
  feed.Apply("ctx1", "item2", 1);
  ASSERT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 1.0F);

  for (uint64_t i = 0; i < 100; ++i) {
    feed.index.ApplyDecay(0.5, i + 1);
  }

  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
  EXPECT_EQ(feed.index.GetNeighborCount("item1"), 0U);
  EXPECT_TRUE(feed.index.GetSimilar("item1", 10).empty());
  EXPECT_TRUE(feed.index.GetAllItemScores().empty());
  EXPECT_EQ(feed.index.GetItemCount(), 2U);
  EXPECT_EQ(feed.index.GetItemScoreCount(), 2U);

  feed.index.SweepSlice(std::chrono::seconds(1));

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetItemScoreCount(), 0U);
}

TEST(CoOccurrenceIndexTest, EffectiveEdgesAreFullPrecisionAndNameSorted) {
  CoOccurrenceIndex::Config config;
  config.min_support = 0.25F;
  CoOccurrenceIndex index(config);
  EXPECT_EQ(index.EdgeThreshold(), 0.25);
  EXPECT_EQ(CoOccurrenceIndex().EdgeThreshold(), kMinEdgeMagnitude);

  ASSERT_TRUE(index.SetScore("a", "c", 3.0000001).has_value());
  ASSERT_TRUE(index.SetScore("a", "b", -2.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "d", 0.4).has_value());
  index.ApplyDecay(0.5, 1);

  // "d" decays to 0.2, below the threshold, so both reads drop it.
  const auto edges = index.GetEffectiveEdges("a");
  ASSERT_EQ(edges.size(), 2U);
  EXPECT_EQ(edges[0].first, "b");
  ExpectRelativelyNear(edges[0].second, -1.0, "a-b");
  EXPECT_EQ(edges[1].first, "c");
  ExpectRelativelyNear(edges[1].second, 1.50000005, "a-c");

  auto neighbors = index.GetAllNeighbors("a");
  std::sort(neighbors.begin(), neighbors.end());
  ASSERT_EQ(neighbors.size(), edges.size());
  for (size_t i = 0; i < edges.size(); ++i) {
    EXPECT_EQ(neighbors[i].first, edges[i].first);
    EXPECT_EQ(neighbors[i].second, static_cast<float>(edges[i].second));
  }

  EXPECT_TRUE(index.GetEffectiveEdges("missing").empty());
}

// ============================================================================
// Clear
// ============================================================================

TEST(CoOccurrenceIndexTest, ClearEmpty) {
  CoOccurrenceIndex index;
  index.Clear();
  EXPECT_EQ(index.GetItemCount(), 0U);
}

TEST(CoOccurrenceIndexTest, ClearDropsDataAndResetsTheDecayState) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  feed.index.ApplyDecay(0.5, 77);
  ASSERT_EQ(feed.index.GetItemCount(), 2U);

  feed.index.Clear();

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
  EXPECT_TRUE(feed.index.GetRowItems().empty());
  EXPECT_TRUE(feed.index.GetAllItemScores().empty());
  const auto decay = feed.index.GetDecayState();
  EXPECT_EQ(decay.decay_log, 0.0);
  EXPECT_EQ(decay.floor_log, std::numeric_limits<double>::lowest());
  EXPECT_EQ(decay.popularity_base_log, 0.0);
  EXPECT_EQ(decay.last_decay_time, 0U);
}

TEST(CoOccurrenceIndexTest, ReuseAfterClear) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  feed.index.Clear();

  feed.Apply("ctx2", "item3", 5);
  feed.Apply("ctx2", "item4", 15);
  EXPECT_EQ(feed.index.GetItemCount(), 2U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item3", "item4"), 75.0F);
  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
}

// ============================================================================
// Rows
// ============================================================================

TEST(CoOccurrenceIndexTest, GetRowItems) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  feed.Apply("ctx1", "item3", 15);
  feed.Apply("ctx2", "lonely", 50);

  auto items = feed.index.GetRowItems();
  std::sort(items.begin(), items.end());
  // An item without an edge has no row.
  EXPECT_EQ(items, (std::vector<std::string>{"item1", "item2", "item3"}));
}

TEST(CoOccurrenceIndexTest, ZeroScoreStateLeavesNoEntries) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 0);
  feed.Apply("ctx1", "item2", 20);

  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
  EXPECT_TRUE(feed.index.GetSimilar("item1", 10).empty());
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetNeighborCount("item1"), 0U);
  EXPECT_EQ(feed.index.GetStatistics().co_pairs, 0U);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"item2", 20.0}}));
  EXPECT_EQ(feed.index.GetItemScoreCount(), 1U);
}

TEST(CoOccurrenceIndexTest, ManyStatesInOneContext) {
  EventFeed feed = RoomyFeed(128);
  for (int i = 0; i < 100; ++i) {
    feed.Apply("ctx1", "item" + std::to_string(i), 10);
  }

  EXPECT_EQ(feed.index.GetItemCount(), 100U);
  EXPECT_EQ(feed.index.GetStatistics().co_pairs, 100U * 99U / 2U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item0", "item1"), 100.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item98", "item99"), 100.0F);
}

// Each directed edge costs at least its id key and value; each item at least its interned name, its
// row's decay position and the row's two array pointers, and its popularity entry's key and value.
TEST(CoOccurrenceIndexTest, MemoryUsageIncludesNodeAndBucketBookkeeping) {
  EventFeed feed;
  const size_t empty = feed.index.MemoryUsage();

  for (int i = 0; i < 10; ++i) {
    feed.Apply("ctx1", "item" + std::to_string(i), 10);
  }

  constexpr size_t kItems = 10;
  constexpr size_t kDirectedEdges = kItems * (kItems - 1);
  constexpr size_t kPerEdge = sizeof(uint32_t) + sizeof(double);
  constexpr size_t kPerRow = sizeof(double) + 2 * sizeof(void*);
  constexpr size_t kPerItem = sizeof(std::string) + kPerRow + sizeof(uint32_t) + sizeof(double);
  EXPECT_GE(feed.index.MemoryUsage() - empty, kDirectedEdges * kPerEdge + kItems * kPerItem);
  EXPECT_EQ(feed.index.GetStatistics().memory_bytes, feed.index.MemoryUsage());
}

// ============================================================================
// Generation
// ============================================================================

TEST(CoOccurrenceIndexTest, TransitionsThatChangeNoEdgeDoNotAdvanceGeneration) {
  EventFeed feed;
  const uint64_t initial_generation = feed.index.GetGeneration();

  feed.Apply("ctx", "self", 3, EventType::ADD, 1000);
  feed.Apply("ctx", "self", 4, EventType::ADD, 1001);
  feed.Apply("ctx", "zero", 0, EventType::SET, 1002);
  EXPECT_EQ(feed.index.GetGeneration(), initial_generation);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);

  // An addition the stored value absorbs without changing is no change either.
  ASSERT_TRUE(feed.index.SetScore("large", "small", 1e20).has_value());
  const uint64_t before_rounded_noop = feed.index.GetGeneration();
  feed.Apply("other", "small", 1);
  feed.Apply("other", "large", 1);
  EXPECT_EQ(feed.index.GetScore("large", "small"), 1e20F);
  EXPECT_EQ(feed.index.GetGeneration(), before_rounded_noop);
}

TEST(CoOccurrenceIndexTest, NoOpStateMutatorsDoNotAdvanceGeneration) {
  CoOccurrenceIndex index;
  const uint64_t empty_generation = index.GetGeneration();
  index.Clear();
  index.Prune();
  index.ApplyDecay(0.5, 1);
  index.SweepSlice(std::chrono::seconds(1));
  EXPECT_EQ(index.GetGeneration(), empty_generation);

  ASSERT_TRUE(index.SetScore("a", "b", 10.0).has_value());
  const uint64_t populated_generation = index.GetGeneration();
  ASSERT_TRUE(index.SetScore("a", "b", 10.0).has_value());
  index.ApplyDecay(1.0, 2);
  index.Prune();
  index.SweepSlice(std::chrono::seconds(1));
  EXPECT_EQ(index.GetGeneration(), populated_generation);

  index.Clear();
  const uint64_t cleared_generation = index.GetGeneration();
  EXPECT_GT(cleared_generation, populated_generation);
  index.Clear();
  EXPECT_EQ(index.GetGeneration(), cleared_generation);
}

TEST(CoOccurrenceIndexTest, DecayAdvancesGenerationWhenEdgesExist) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 10.0).has_value());
  const uint64_t generation = index.GetGeneration();

  index.ApplyDecay(0.5, 1);
  EXPECT_GT(index.GetGeneration(), generation);
}

// ============================================================================
// SetScore
// ============================================================================

// One candidate edge in the exact form it would be stored. Direct writes and
// ingestion have to agree on which shapes may exist in the matrix: a score of
// exactly 0.0 is a legitimate negative-signal baseline, whereas a self-edge or
// a non-finite score is a shape ingestion can never build.
struct EdgeCase {
  const char* name;
  std::string item1;
  std::string item2;
  double score;
  bool storable;
};

std::vector<EdgeCase> EdgeCases() {
  return {
      {"distinct items", "a", "b", 12.0, true},
      {"zero baseline", "a", "c", 0.0, true},
      {"negative baseline", "a", "d", -4.0, true},
      {"self edge", "a", "a", 7.0, false},
      {"quiet nan", "a", "e", std::numeric_limits<double>::quiet_NaN(), false},
      {"positive infinity", "a", "f", std::numeric_limits<double>::infinity(), false},
      {"negative infinity", "a", "g", -std::numeric_limits<double>::infinity(), false},
      {"empty id", "", "h", 1.0, false},
      {"id with newline", "a", "i\nj", 1.0, false},
      {"id with space", "a", "k l", 1.0, false},
  };
}

TEST(CoOccurrenceIndexTest, DirectWritesRejectEdgesIngestionCannotProduce) {
  for (const auto& test_case : EdgeCases()) {
    CoOccurrenceIndex index;

    const auto result = index.SetScore(test_case.item1, test_case.item2, test_case.score);
    EXPECT_EQ(result.has_value(), test_case.storable) << test_case.name;
    if (!result) {
      // A rejected edge must leave no trace at all, not a half-written pair.
      EXPECT_EQ(index.GetItemCount(), 0U) << test_case.name;
      EXPECT_EQ(index.GetScore(test_case.item1, test_case.item2), 0.0F) << test_case.name;
      EXPECT_EQ(index.GetGeneration(), 0U) << test_case.name;
    }
  }
}

TEST(CoOccurrenceIndexTest, TransitionsNeverProduceEdgesDirectWritesReject) {
  for (const auto& test_case : EdgeCases()) {
    CoOccurrenceIndex index;
    index.ApplyTransition(PairTransition(test_case.item1, test_case.item2), {});

    // The ids alone decide: a transition carries bounded scores, never a non-finite one.
    const bool ids_storable = CoOccurrenceEdgeValidator::Validate(test_case.item1, test_case.item2, 100.0).has_value();
    EXPECT_EQ(index.GetItemCount(), ids_storable ? 2U : 0U) << test_case.name;
    for (const auto& item : index.GetRowItems()) {
      for (const auto& [neighbor, score] : index.GetAllNeighbors(item)) {
        EXPECT_NE(neighbor, item) << test_case.name;
        EXPECT_TRUE(std::isfinite(score)) << test_case.name;
        EXPECT_TRUE(index.SetScore(item, neighbor, score).has_value())
            << test_case.name << ": a transition produced an edge the restore path would reject";
      }
    }
  }
}

TEST(CoOccurrenceIndexTest, SetScoreBasic) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("item1", "item2", 150.0).has_value());

  EXPECT_FLOAT_EQ(index.GetScore("item1", "item2"), 150.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item2", "item1"), 150.0F);
  EXPECT_EQ(index.GetItemCount(), 2U);
}

TEST(CoOccurrenceIndexTest, SetScoreOverwritesExisting) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);
  ASSERT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 200.0F);

  ASSERT_TRUE(feed.index.SetScore("item1", "item2", 150.0).has_value());
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 150.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item2", "item1"), 150.0F);
}

TEST(CoOccurrenceIndexTest, SetScoreKeepsFractionsAndNegativeValues) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("item1", "item2", 37.5).has_value());
  ASSERT_TRUE(index.SetScore("item2", "item3", 999.99).has_value());
  ASSERT_TRUE(index.SetScore("item1", "item3", -200.0).has_value());

  EXPECT_FLOAT_EQ(index.GetScore("item1", "item2"), 37.5F);
  EXPECT_FLOAT_EQ(index.GetScore("item2", "item3"), 999.99F);
  EXPECT_FLOAT_EQ(index.GetScore("item1", "item3"), -200.0F);

  // A negative edge is a neighbour, but never a similar item.
  const auto similar = index.GetSimilar("item1", 10);
  ASSERT_EQ(similar.size(), 1U);
  EXPECT_EQ(similar[0].first, "item2");
  EXPECT_EQ(index.GetNeighborCount("item1"), 2U);
}

TEST(CoOccurrenceIndexTest, SetScoreStoresAnEffectiveValueAtTheCurrentPosition) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 100.0).has_value());
  index.ApplyDecay(0.5, 1);

  ASSERT_TRUE(index.SetScore("a", "c", 30.0).has_value());

  // The new edge is not decayed by what happened before it was written.
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 50.0F);
  EXPECT_FLOAT_EQ(index.GetScore("a", "c"), 30.0F);
  EXPECT_FLOAT_EQ(index.GetScore("c", "a"), 30.0F);

  index.ApplyDecay(0.5, 2);
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 25.0F);
  EXPECT_FLOAT_EQ(index.GetScore("a", "c"), 15.0F);
}

// ============================================================================
// Raw rows and decay state
// ============================================================================

TEST(CoOccurrenceIndexTest, GetRawRowReturnsStoredValuesInIdOrder) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "c", 3.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "b", 2.0).has_value());
  index.ApplyDecay(0.5, 1);

  const auto row = index.GetRawRow("a");
  ASSERT_TRUE(row.has_value());
  // Stored values carry no factor: the row still sits where it was written.
  EXPECT_EQ(row->decay_log, 0.0);
  EXPECT_EQ(row->neighbors, (ItemScores{{"b", 2.0}, {"c", 3.0}}));
  EXPECT_FALSE(index.GetRawRow("missing").has_value());
}

TEST(CoOccurrenceIndexTest, RawStateRoundTripsIntoAnotherIndex) {
  EventFeed source;
  source.Apply("ctx1", "a", 10);
  source.Apply("ctx1", "b", 20);
  source.index.ApplyDecay(0.5, 11);
  source.Apply("ctx2", "b", 30);
  source.Apply("ctx2", "c", 40);
  source.index.ApplyDecay(0.9, 12);
  source.Apply("ctx3", "d", 50);

  CoOccurrenceIndex copy;
  ASSERT_TRUE(copy.RestoreDecayState(source.index.GetDecayState()).has_value());
  for (const auto& item : source.index.GetRowItems()) {
    const auto row = source.index.GetRawRow(item);
    ASSERT_TRUE(row.has_value()) << item;
    ASSERT_TRUE(copy.RestoreRawRow(item, *row).has_value()) << item;
  }
  for (const auto& [item, stored] : source.index.GetStoredItemScores()) {
    ASSERT_TRUE(copy.RestoreStoredItemScore(item, stored).has_value()) << item;
  }

  const auto source_decay = source.index.GetDecayState();
  const auto copy_decay = copy.GetDecayState();
  EXPECT_EQ(copy_decay.decay_log, source_decay.decay_log);
  EXPECT_EQ(copy_decay.floor_log, source_decay.floor_log);
  EXPECT_EQ(copy_decay.popularity_base_log, source_decay.popularity_base_log);
  EXPECT_EQ(copy_decay.last_decay_time, 12U);

  for (const char* item : {"a", "b", "c", "d"}) {
    const auto source_row = source.index.GetRawRow(item);
    const auto copy_row = copy.GetRawRow(item);
    ASSERT_EQ(copy_row.has_value(), source_row.has_value()) << item;
    if (source_row.has_value()) {
      EXPECT_EQ(copy_row->decay_log, source_row->decay_log) << item;
      EXPECT_EQ(copy_row->neighbors, source_row->neighbors) << item;
    }
    EXPECT_EQ(copy.GetSimilar(item, 10), source.index.GetSimilar(item, 10)) << item;
  }
  EXPECT_EQ(copy.GetStoredItemScores(), source.index.GetStoredItemScores());
  EXPECT_EQ(copy.GetAllItemScores(), source.index.GetAllItemScores());
  EXPECT_EQ(copy.GetTopItems(10), source.index.GetTopItems(10));
}

TEST(CoOccurrenceIndexTest, RestoreRawRowRejectsRowsNoWriteCouldProduce) {
  using RawRow = CoOccurrenceIndex::RawRow;
  const double not_a_number = std::numeric_limits<double>::quiet_NaN();
  struct Case {
    const char* name;
    std::string item;
    RawRow row;
  };
  const std::vector<Case> cases = {
      {"empty item id", "", RawRow{0.0, {{"b", 1.0}}}},
      {"invalid neighbour id", "a", RawRow{0.0, {{"b c", 1.0}}}},
      {"self edge", "a", RawRow{0.0, {{"a", 1.0}}}},
      {"neighbour listed twice", "a", RawRow{0.0, {{"b", 1.0}, {"b", 2.0}}}},
      {"non-finite value", "a", RawRow{0.0, {{"b", not_a_number}}}},
      {"non-finite position", "a", RawRow{not_a_number, {{"b", 1.0}}}},
      {"position ahead of the index", "a", RawRow{1.0, {{"b", 1.0}}}},
  };

  for (const auto& test_case : cases) {
    CoOccurrenceIndex index;
    EXPECT_FALSE(index.RestoreRawRow(test_case.item, test_case.row).has_value()) << test_case.name;
    EXPECT_EQ(index.GetItemCount(), 0U) << test_case.name;
    EXPECT_EQ(index.GetGeneration(), 0U) << test_case.name;
  }

  // A row behind the index is what every decayed row looks like.
  CoOccurrenceIndex index;
  index.ApplyDecay(0.5, 1);
  ASSERT_TRUE(index.RestoreRawRow("a", RawRow{0.0, {{"b", 8.0}}}).has_value());
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 4.0F);
  // Only the listed direction is installed.
  EXPECT_EQ(index.GetScore("b", "a"), 0.0F);

  // An empty row removes the one it replaces.
  ASSERT_TRUE(index.RestoreRawRow("a", RawRow{0.0, {}}).has_value());
  EXPECT_FALSE(index.GetRawRow("a").has_value());
}

TEST(CoOccurrenceIndexTest, RestoreDecayStateRejectsInconsistentScalars) {
  using DecayState = CoOccurrenceIndex::DecayState;
  const double not_a_number = std::numeric_limits<double>::quiet_NaN();
  const double infinite = std::numeric_limits<double>::infinity();
  const double lowest = std::numeric_limits<double>::lowest();

  CoOccurrenceIndex index;
  EXPECT_FALSE(index.RestoreDecayState(DecayState{not_a_number, lowest, 0, 0.0}).has_value());
  EXPECT_FALSE(index.RestoreDecayState(DecayState{5.0, -infinite, 0, 0.0}).has_value());
  EXPECT_FALSE(index.RestoreDecayState(DecayState{5.0, lowest, 0, not_a_number}).has_value());
  EXPECT_FALSE(index.RestoreDecayState(DecayState{5.0, 6.0, 0, 0.0}).has_value());
  EXPECT_FALSE(index.RestoreDecayState(DecayState{5.0, lowest, 0, 6.0}).has_value());
  EXPECT_EQ(index.GetDecayLog(), 0.0);

  ASSERT_TRUE(index.RestoreDecayState(DecayState{5.0, 2.0, 1234, 4.0}).has_value());
  const auto restored = index.GetDecayState();
  EXPECT_EQ(restored.decay_log, 5.0);
  EXPECT_EQ(restored.floor_log, 2.0);
  EXPECT_EQ(restored.last_decay_time, 1234U);
  EXPECT_EQ(restored.popularity_base_log, 4.0);
  EXPECT_EQ(index.GetDecayLog(), 5.0);
  EXPECT_EQ(index.GetLastDecayTime(), 1234U);
}

TEST(CoOccurrenceIndexTest, RestoreStoredItemScoreRejectsInvalidInput) {
  CoOccurrenceIndex index;
  EXPECT_FALSE(index.RestoreStoredItemScore("", 1.0).has_value());
  EXPECT_FALSE(index.RestoreStoredItemScore("x y", 1.0).has_value());
  EXPECT_FALSE(index.RestoreStoredItemScore("x", std::numeric_limits<double>::quiet_NaN()).has_value());
  EXPECT_FALSE(index.RestoreStoredItemScore("x", std::numeric_limits<double>::infinity()).has_value());
  EXPECT_FALSE(index.RestoreStoredItemScore("x", -1.0).has_value());
  EXPECT_EQ(index.GetItemScoreCount(), 0U);

  ASSERT_TRUE(index.RestoreStoredItemScore("x", 5.0).has_value());
  EXPECT_EQ(index.GetAllItemScores(), (ItemScores{{"x", 5.0}}));
}

// ============================================================================
// Concurrency
// ============================================================================

TEST(CoOccurrenceIndexTest, ConcurrentTransitionsAllLand) {
  CoOccurrenceIndex index;
  constexpr int kThreads = 10;
  constexpr int kContextsPerThread = 100;
  std::atomic<int> failures{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&index, &failures, t]() {
      // Each thread owns its contexts; only the index is shared.
      EventStore store(test::FeedEventsConfig());
      const std::string own_item = "item" + std::to_string(t);
      for (int i = 0; i < kContextsPerThread; ++i) {
        const std::string ctx = "ctx" + std::to_string(i);
        const std::vector<std::pair<std::string, int>> events = {{own_item, 10}, {"common", 5}};
        for (const auto& [item, score] : events) {
          const auto result = store.ApplyEvent(ctx, item, score, EventType::SET, 1000, index.GetDecayLog());
          if (!result || !result->transition.has_value()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          index.ApplyTransition(*result->transition, {});
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  ASSERT_EQ(failures.load(), 0);
  for (int t = 0; t < kThreads; ++t) {
    EXPECT_FLOAT_EQ(index.GetScore("item" + std::to_string(t), "common"), 50.0F * kContextsPerThread) << t;
  }
  const auto top = index.GetTopItems(1);
  ASSERT_EQ(top.size(), 1U);
  EXPECT_EQ(top[0].first, "common");
  EXPECT_DOUBLE_EQ(top[0].second, 5.0 * kThreads * kContextsPerThread);
}

TEST(CoOccurrenceIndexTest, ConcurrentReadsWritesDecayAndSweep) {
  EventFeed feed;
  feed.Apply("ctx1", "item1", 10);
  feed.Apply("ctx1", "item2", 20);

  std::atomic<bool> stop{false};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&feed, &stop]() {
      const std::vector<SeedWeight> seeds = {SeedWeight{"item1", 0.5}, SeedWeight{"item2", 0.5}};
      while (!stop.load(std::memory_order_acquire)) {
        feed.index.GetSimilar("item1", 10);
        feed.index.GetScore("item1", "item2");
        feed.index.GetItemCount();
        feed.index.GetTopItems(5);
        feed.index.GetWeightedNeighborSums(seeds, true);
        feed.index.GetDecayLog();
      }
    });
  }

  // The feed's store is used by this thread alone.
  for (int i = 0; i < 2000; ++i) {
    feed.Apply("writer", "w" + std::to_string(i % 50), 10 + (i % 7) * 10, EventType::SET,
               2000 + static_cast<uint64_t>(i));
    if (i % 100 == 99) {
      feed.index.ApplyDecay(0.99, static_cast<uint64_t>(i));
    }
    if (i % 10 == 0) {
      feed.index.SweepSlice(std::chrono::microseconds(0));
    }
  }
  stop.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }

  // Twenty decays of 0.99 leave the first pair well above the threshold.
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), static_cast<float>(200.0 * std::pow(0.99, 20)));
  EXPECT_EQ(feed.index.GetStatistics().decay_runs, 20U);
}

// ============================================================================
// Lazy decay against an eager reference
// ============================================================================

/**
 * @brief Model that decays eagerly: every decay multiplies every value at once
 *
 * It keeps no decay position. Each state carries the fraction of its
 * contribution that is left, reset to one when its score changes, and a pair
 * is as fresh as the fresher of its two states.
 */
class EagerReference {
 public:
  void Apply(const std::string& ctx, const StateTransition& transition) {
    const std::string& item = transition.after.item_id;
    auto& remaining = remaining_[ctx];
    const bool known = transition.before.has_value();
    const double old_score = known ? transition.before->score : 0.0;
    const double old_remaining = known ? remaining.at(item) : 0.0;
    const double new_score = transition.after.score;
    const bool score_changed = !known || transition.before->score != transition.after.score;
    const double new_remaining = score_changed ? 1.0 : old_remaining;

    popularity_[item] += new_score * new_remaining - old_score * old_remaining;
    for (const auto& other : transition.others) {
      const double other_remaining = remaining.at(other.item_id);
      const double delta = other.score * (new_score * std::max(new_remaining, other_remaining) -
                                          old_score * std::max(old_remaining, other_remaining));
      edges_[{item, other.item_id}] += delta;
      edges_[{other.item_id, item}] += delta;
    }
    remaining[item] = new_remaining;
  }

  void Decay(double alpha) {
    for (auto& entry : edges_) {
      entry.second *= alpha;
    }
    for (auto& entry : popularity_) {
      entry.second *= alpha;
    }
    for (auto& context : remaining_) {
      for (auto& entry : context.second) {
        entry.second *= alpha;
      }
    }
  }

  /// The edge value, 0 when it counts as absent.
  double Edge(const std::string& from, const std::string& to) const {
    const auto found = edges_.find({from, to});
    return found == edges_.end() || std::abs(found->second) < kMinEdgeMagnitude ? 0.0 : found->second;
  }

  /// Every popularity score that counts as present, in ascending id order.
  ItemScores Popularity() const {
    ItemScores scores;
    for (const auto& [item, score] : popularity_) {
      if (score > kMinItemScore) {
        scores.emplace_back(item, score);
      }
    }
    return scores;
  }

 private:
  std::map<std::pair<std::string, std::string>, double> edges_;
  std::map<std::string, double> popularity_;
  std::map<std::string, std::map<std::string, double>> remaining_;  ///< ctx -> item -> fraction left
};

/// Compare every read API of @p index with @p reference over @p items.
void ExpectReadsMatchReference(const CoOccurrenceIndex& index, const EagerReference& reference,
                               const std::vector<std::string>& items, const std::vector<SeedWeight>& seeds) {
  const auto by_score = [](const auto& lhs, const auto& rhs) {
    if (lhs.second != rhs.second) {
      return lhs.second > rhs.second;
    }
    return lhs.first < rhs.first;
  };

  for (const auto& item : items) {
    ItemScores expected_similar;
    for (const auto& other : items) {
      if (other == item) {
        continue;
      }
      const double expected = reference.Edge(item, other);
      EXPECT_FLOAT_EQ(index.GetScore(item, other), static_cast<float>(expected)) << item << " " << other;
      if (expected > 0.0) {
        expected_similar.emplace_back(other, expected);
      }
    }
    std::sort(expected_similar.begin(), expected_similar.end(), by_score);

    const auto similar = index.GetSimilar(item, static_cast<int>(items.size()));
    ASSERT_EQ(similar.size(), expected_similar.size()) << item;
    std::set<std::string> similar_ids;
    std::set<std::string> expected_ids;
    for (size_t rank = 0; rank < similar.size(); ++rank) {
      EXPECT_FLOAT_EQ(similar[rank].second, static_cast<float>(expected_similar[rank].second))
          << item << " rank " << rank;
      similar_ids.insert(similar[rank].first);
      expected_ids.insert(expected_similar[rank].first);
    }
    EXPECT_EQ(similar_ids, expected_ids) << item;
    EXPECT_EQ(index.GetNeighborCount(item), expected_similar.size()) << item;
  }

  std::map<std::string, double> expected_sums;
  for (const auto& seed : seeds) {
    for (const auto& other : items) {
      const double edge = other == seed.item_id ? 0.0 : reference.Edge(seed.item_id, other);
      if (edge > 0.0) {
        expected_sums[other] += seed.weight * edge;
      }
    }
  }
  const auto sums = index.GetWeightedNeighborSums(seeds, false).sums;
  EXPECT_EQ(sums.size(), expected_sums.size());
  for (const auto& [neighbor, expected] : expected_sums) {
    const auto found = sums.find(neighbor);
    ASSERT_TRUE(found != sums.end()) << neighbor;
    ExpectRelativelyNear(found->second, expected, "weighted sum of " + neighbor);
  }

  const ItemScores expected_popularity = reference.Popularity();
  const auto popularity = index.GetAllItemScores();
  ASSERT_EQ(popularity.size(), expected_popularity.size());
  for (size_t i = 0; i < popularity.size(); ++i) {
    EXPECT_EQ(popularity[i].first, expected_popularity[i].first);
    ExpectRelativelyNear(popularity[i].second, expected_popularity[i].second, "popularity of " + popularity[i].first);
  }

  ItemScores expected_top = expected_popularity;
  std::sort(expected_top.begin(), expected_top.end(), by_score);
  for (const size_t count : {size_t{1}, size_t{3}, items.size()}) {
    const auto top = index.GetTopItems(count);
    ASSERT_EQ(top.size(), std::min(count, expected_top.size())) << count;
    for (size_t rank = 0; rank < top.size(); ++rank) {
      ExpectRelativelyNear(top[rank].second, expected_top[rank].second, "top item rank " + std::to_string(rank));
    }
  }
}

TEST(LazyDecayTest, MatchesEagerReferenceAcrossReadApis) {
  constexpr int kContexts = 5;
  constexpr int kItems = 8;
  constexpr int kOperations = 400;
  const double alphas[] = {0.5, 0.9, 1.0};

  std::vector<std::string> items;
  for (int i = 0; i < kItems; ++i) {
    items.push_back("i" + std::to_string(i));
  }
  const std::vector<SeedWeight> seeds = {SeedWeight{"i0", 0.5}, SeedWeight{"i3", 0.3}, SeedWeight{"i5", 0.2}};

  EventFeed feed;
  EagerReference reference;
  std::mt19937 rng(20241201);
  std::uniform_int_distribution<int> any_context(0, kContexts - 1);
  std::uniform_int_distribution<int> any_item(0, kItems - 1);
  std::uniform_int_distribution<int> any_step(0, 10);
  std::uniform_int_distribution<int> any_verb(0, 9);

  for (int op = 1; op <= kOperations; ++op) {
    const std::string ctx = "c" + std::to_string(any_context(rng));
    const std::string& item = items[static_cast<size_t>(any_item(rng))];
    const int score = any_step(rng) * 10;
    const int verb = any_verb(rng);
    const EventType type = verb < 4 ? EventType::SET : (verb < 8 ? EventType::ADD : EventType::DEL);
    // Timestamps only grow, so an event that leaves the score alone still moves the timestamp.
    const auto result = feed.Apply(ctx, item, score, type, 1000 + static_cast<uint64_t>(op));
    ASSERT_TRUE(result.transition.has_value()) << op;
    reference.Apply(ctx, *result.transition);

    if (op % 25 == 0) {
      // One full clear in the middle; the other decays compound to no less than 1/20 between clears.
      const double alpha = op == kOperations / 2 ? 0.0 : alphas[(op / 25) % 3];
      feed.index.ApplyDecay(alpha, static_cast<uint64_t>(op));
      reference.Decay(alpha);
    }
    if (op % 5 == 0) {
      feed.index.SweepSlice(std::chrono::microseconds(0));
    }
    if (op % 50 == 0) {
      SCOPED_TRACE("after operation " + std::to_string(op));
      ExpectReadsMatchReference(feed.index, reference, items, seeds);
    }
  }
}

TEST(LazyDecayTest, AlphaOneOnlyRecordsTheTime) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 10.0).has_value());
  index.RestoreItemScore("a", 5.0);
  const uint64_t generation = index.GetGeneration();

  index.ApplyDecay(1.0, 500);

  EXPECT_EQ(index.GetLastDecayTime(), 500U);
  EXPECT_EQ(index.GetDecayLog(), 0.0);
  EXPECT_EQ(index.GetGeneration(), generation);
  EXPECT_EQ(index.GetStatistics().decay_runs, 0U);
  EXPECT_EQ(index.GetScore("a", "b"), 10.0F);
  EXPECT_EQ(index.GetAllItemScores(), (ItemScores{{"a", 5.0}}));
}

TEST(LazyDecayTest, DecayAdvancesThePositionWithoutTouchingRows) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 10.0).has_value());

  index.ApplyDecay(0.5, 500);
  index.ApplyDecay(0.5, 600);

  EXPECT_DOUBLE_EQ(index.GetDecayLog(), 2.0 * std::log(2.0));
  EXPECT_EQ(index.GetStatistics().decay_runs, 2U);
  const auto row = index.GetRawRow("a");
  ASSERT_TRUE(row.has_value());
  EXPECT_EQ(row->decay_log, 0.0);
  EXPECT_EQ(row->neighbors, (ItemScores{{"b", 10.0}}));
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 2.5F);
}

TEST(LazyDecayTest, LastDecayTimeNeverMovesBack) {
  CoOccurrenceIndex index;
  index.ApplyDecay(0.5, 500);
  index.ApplyDecay(0.5, 300);
  EXPECT_EQ(index.GetLastDecayTime(), 500U);

  index.ApplyDecay(1.0, 400);
  EXPECT_EQ(index.GetLastDecayTime(), 500U);
  index.ApplyDecay(1.0, 700);
  EXPECT_EQ(index.GetLastDecayTime(), 700U);
}

TEST(LazyDecayTest, AlphaZeroClearsAndRaisesTheFloor) {
  EventFeed feed;
  feed.Apply("ctx1", "a", 10);
  feed.Apply("ctx1", "b", 10);
  feed.index.ApplyDecay(0.5, 6);
  const auto before = feed.index.GetDecayState();

  feed.index.ApplyDecay(0.0, 7);

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetItemScoreCount(), 0U);
  const auto after = feed.index.GetDecayState();
  EXPECT_EQ(after.floor_log, before.decay_log);
  EXPECT_EQ(after.decay_log, before.decay_log + 1.0);
  EXPECT_EQ(after.popularity_base_log, after.decay_log);
  EXPECT_EQ(after.last_decay_time, 7U);
  EXPECT_EQ(feed.index.GetStatistics().decay_runs, 2U);
}

// A state set before a full clear has nothing left in the index, so changing
// it afterwards takes nothing back from what other contexts added since.
TEST(LazyDecayTest, StateFromBeforeAFullClearRetractsNothing) {
  EventFeed feed;
  feed.Apply("ctx1", "a", 10);
  feed.Apply("ctx1", "b", 10);
  feed.index.ApplyDecay(0.0, 1);

  feed.Apply("ctx2", "a", 5);
  feed.Apply("ctx2", "b", 5);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 25.0F);

  feed.Apply("ctx1", "a", 0, EventType::DEL);

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 25.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"a", 5.0}, {"b", 5.0}}));

  // Scored again, the states count from where they are set.
  feed.Apply("ctx1", "b", 20);
  feed.Apply("ctx1", "a", 10);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 225.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"a", 15.0}, {"b", 25.0}}));
}

// The decay of a pair counts from the newer of its two states.
TEST(LazyDecayTest, PairIsAsOldAsItsNewerState) {
  EventFeed feed;
  feed.Apply("ctx", "c", 10);
  feed.Apply("ctx", "d", 10);
  feed.index.ApplyDecay(0.5, 1);
  ASSERT_FLOAT_EQ(feed.index.GetScore("c", "d"), 50.0F);

  feed.Apply("ctx", "c", 30);
  EXPECT_FLOAT_EQ(feed.index.GetScore("c", "d"), 300.0F);
  // Popularity is per state: d keeps decaying from where it was set.
  ExpectItemScoresNear(feed.index.GetAllItemScores(), ItemScores{{"c", 30.0}, {"d", 5.0}});

  // The same holds across a full clear.
  feed.index.ApplyDecay(0.0, 2);
  feed.Apply("ctx", "c", 40);
  EXPECT_FLOAT_EQ(feed.index.GetScore("c", "d"), 400.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"c", 40.0}}));

  // Taking the older state away subtracts exactly what the pair holds.
  feed.Apply("ctx", "d", 0, EventType::DEL);
  EXPECT_EQ(feed.index.GetScore("c", "d"), 0.0F);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
}

TEST(LazyDecayTest, TimestampOnlyChangeDoesNotRewindDecay) {
  EventFeed feed;
  feed.Apply("ctx", "a", 10, EventType::SET, 1000);
  feed.Apply("ctx", "b", 10, EventType::SET, 1000);
  feed.index.ApplyDecay(0.5, 1);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);

  const auto resent = feed.Apply("ctx", "b", 10, EventType::SET, 2000);
  ASSERT_TRUE(resent.transition.has_value());
  EXPECT_EQ(resent.transition->after.decay_log, 0.0);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);
  ExpectItemScoresNear(feed.index.GetAllItemScores(), ItemScores{{"a", 5.0}, {"b", 5.0}});

  // A score change does take the current position.
  const auto rescored = feed.Apply("ctx", "b", 20, EventType::SET, 2000);
  ASSERT_TRUE(rescored.transition.has_value());
  EXPECT_EQ(rescored.transition->after.decay_log, feed.index.GetDecayLog());
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 200.0F);
  ExpectItemScoresNear(feed.index.GetAllItemScores(), ItemScores{{"a", 5.0}, {"b", 20.0}});
}

TEST(LazyDecayTest, WriteBringsOnlyTheRowsItTouchesToTheCurrentPosition) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 100.0).has_value());
  index.ApplyDecay(0.5, 1);

  ASSERT_TRUE(index.SetScore("a", "c", 7.0).has_value());

  const auto row_a = index.GetRawRow("a");
  ASSERT_TRUE(row_a.has_value());
  EXPECT_EQ(row_a->decay_log, index.GetDecayLog());
  ExpectItemScoresNear(row_a->neighbors, ItemScores{{"b", 50.0}, {"c", 7.0}});
  const auto row_b = index.GetRawRow("b");
  ASSERT_TRUE(row_b.has_value());
  EXPECT_EQ(row_b->decay_log, 0.0);
  EXPECT_EQ(row_b->neighbors, (ItemScores{{"a", 100.0}}));

  // Both directions read the same value whatever position their rows sit at.
  EXPECT_EQ(index.GetScore("a", "b"), index.GetScore("b", "a"));
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 50.0F);

  // Each seed's row brings its own factor into a weighted sum.
  const auto sums = index.GetWeightedNeighborSums({SeedWeight{"a", 0.5}, SeedWeight{"b", 0.5}}, false).sums;
  ASSERT_EQ(sums.size(), 3U);
  EXPECT_DOUBLE_EQ(sums.at("a"), 25.0);
  EXPECT_DOUBLE_EQ(sums.at("b"), 25.0);
  EXPECT_DOUBLE_EQ(sums.at("c"), 3.5);
}

// A popularity entry at or below the threshold counts as absent whether or not
// the sweeper already removed it, so the next write yields the same score.
TEST(LazyDecayTest, SubThresholdPopularityCountsAsAbsentWithOrWithoutASweep) {
  EventFeed swept;
  EventFeed unswept;
  for (EventFeed* feed : {&swept, &unswept}) {
    feed->Apply("ctx1", "x", 1);
    for (uint64_t i = 0; i < 25; ++i) {
      feed->index.ApplyDecay(0.5, i + 1);
    }
    EXPECT_TRUE(feed->index.GetAllItemScores().empty());
  }
  swept.index.SweepSlice(std::chrono::seconds(1));
  ASSERT_EQ(swept.index.GetItemScoreCount(), 0U);
  ASSERT_EQ(unswept.index.GetItemScoreCount(), 1U);

  for (EventFeed* feed : {&swept, &unswept}) {
    feed->Apply("ctx2", "x", 40);
  }

  const auto swept_scores = swept.index.GetAllItemScores();
  const auto unswept_scores = unswept.index.GetAllItemScores();
  ASSERT_EQ(swept_scores.size(), 1U);
  EXPECT_DOUBLE_EQ(swept_scores[0].second, 40.0);
  // Not merely close: the leftover is not added in either index.
  EXPECT_EQ(unswept_scores, swept_scores);
  EXPECT_EQ(unswept.index.GetTopItems(1), swept.index.GetTopItems(1));
}

TEST(LazyDecayTest, PopularityBaseMovesBeforeStoredValuesOverflow) {
  CoOccurrenceIndex index;
  // Nothing is stored yet, so these decays only move the position: five steps of 118 reach 590.
  for (uint64_t i = 0; i < 5; ++i) {
    index.ApplyDecay(std::exp(-118.0), i + 1);
  }
  ASSERT_NEAR(index.GetDecayLog(), 590.0, 1e-9);
  index.RestoreItemScore("a", 3e6);
  index.RestoreItemScore("b", 2e6);
  index.RestoreItemScore("c", 1e6);

  // Fourteen halvings stop just short of the rebase gap.
  for (uint64_t i = 0; i < 14; ++i) {
    index.ApplyDecay(0.5, 10 + i);
  }
  ASSERT_LT(index.GetDecayLog(), kPopularityRebaseLog);
  EXPECT_EQ(index.GetDecayState().popularity_base_log, 0.0);
  ExpectRelativelyNear(index.GetTopItems(1)[0].second, 3e6 / 16384.0, "before the rebase");

  index.ApplyDecay(0.5, 30);

  ASSERT_GT(index.GetDecayLog(), kPopularityRebaseLog);
  EXPECT_EQ(index.GetDecayState().popularity_base_log, index.GetDecayLog());
  const auto top = index.GetTopItems(3);
  ASSERT_EQ(top.size(), 3U);
  EXPECT_EQ(top[0].first, "a");
  EXPECT_EQ(top[1].first, "b");
  EXPECT_EQ(top[2].first, "c");
  ExpectRelativelyNear(top[0].second, 3e6 / 32768.0, "a");
  ExpectRelativelyNear(top[1].second, 2e6 / 32768.0, "b");
  ExpectRelativelyNear(top[2].second, 1e6 / 32768.0, "c");
  // With the base at the current position, stored and effective values coincide.
  EXPECT_EQ(index.GetStoredItemScores(), index.GetAllItemScores());

  index.RestoreItemScore("d", 40.0);
  EXPECT_EQ(index.GetTopItems(4)[2], (std::pair<std::string, double>{"d", 40.0}));
}

// ============================================================================
// Retraction stops at zero
// ============================================================================

TEST(SaturatingRetractionTest, RetractingAPrunedEdgeNeverGoesNegative) {
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = 2;
  EventFeed feed(config);
  feed.Apply("ctx1", "A", 10);
  feed.Apply("ctx1", "X", 10);
  feed.Apply("ctx2", "A", 100);
  feed.Apply("ctx2", "B", 100);
  feed.Apply("ctx3", "A", 100);
  feed.Apply("ctx3", "C", 100);
  // The cap dropped A-X, the weakest of A's three edges.
  ASSERT_EQ(feed.index.GetScore("A", "X"), 0.0F);

  ASSERT_TRUE(feed.RemoveContext("ctx3"));
  feed.Apply("ctx1", "A", 0, EventType::DEL);

  // The retraction of ctx1's A-X contribution finds nothing to subtract from.
  EXPECT_EQ(feed.index.GetScore("A", "X"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("X", "A"), 0.0F);
  for (const char* item : {"A", "B", "C", "X"}) {
    for (const auto& [neighbor, score] : feed.index.GetAllNeighbors(item)) {
      EXPECT_GT(score, 0.0F) << item << " " << neighbor;
    }
  }
  EXPECT_FLOAT_EQ(feed.index.GetScore("A", "B"), 10000.0F);
  EXPECT_EQ(feed.index.GetStatistics().directed_pairs, 2U);
}

TEST(SaturatingRetractionTest, RetractionLargerThanWhatIsLeftStopsAtZero) {
  EventFeed feed;
  feed.Apply("ctx", "A", 10);
  feed.Apply("ctx", "X", 10);
  // Less is left than the state contributed: the edge and the popularity were partly lost.
  ASSERT_TRUE(feed.index.SetScore("A", "X", 30.0).has_value());
  feed.index.RestoreItemScore("A", 4.0);

  feed.Apply("ctx", "A", 0, EventType::DEL);

  EXPECT_EQ(feed.index.GetScore("A", "X"), 0.0F);
  EXPECT_TRUE(feed.index.GetAllNeighbors("A").empty());
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"X", 10.0}}));
}

TEST(SaturatingRetractionTest, ReplacementIsAddedOnTopOfTheStoppedRetraction) {
  EventFeed feed;
  feed.Apply("ctx", "A", 10);
  feed.Apply("ctx", "X", 10);
  ASSERT_TRUE(feed.index.SetScore("A", "X", 30.0).has_value());
  feed.index.RestoreItemScore("A", 4.0);

  feed.Apply("ctx", "A", 20);

  // max(0, 30 - 100) + 200 and max(0, 4 - 10) + 20.
  EXPECT_FLOAT_EQ(feed.index.GetScore("A", "X"), 200.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (ItemScores{{"A", 20.0}, {"X", 10.0}}));
}

// A value a negative signal already pushed to zero or below is not a leftover
// contribution, so the retraction is not what bounds it.
TEST(SaturatingRetractionTest, NonPositiveEdgeKeepsFalling) {
  EventFeed feed;
  feed.Apply("ctx", "A", 10);
  feed.Apply("ctx", "X", 10);
  ASSERT_TRUE(feed.index.SetScore("A", "X", -5.0).has_value());

  feed.Apply("ctx", "A", 0, EventType::DEL);

  EXPECT_FLOAT_EQ(feed.index.GetScore("A", "X"), -105.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("X", "A"), -105.0F);
}

// ============================================================================
// Ordered popularity entries
// ============================================================================

/// Expect GetTopItems to agree with a full sort for every count in @p counts.
void ExpectTopItemsMatchFullSort(const CoOccurrenceIndex& index, const std::vector<size_t>& counts) {
  const ItemScores sorted = test::SortedItemScores(index);
  for (const size_t count : counts) {
    SCOPED_TRACE("count " + std::to_string(count));
    test::ExpectTopItems(index.GetTopItems(count), sorted, count);
  }
}

TEST(TopItemsCacheTest, DemotedEntryYieldsToAnOutsider) {
  // Ten more items than the ordered set holds, with distinct scores above 50.
  constexpr size_t kItemCount = kTopItemsCacheCapacity + 10;
  EventFeed feed;
  for (size_t i = 1; i < kItemCount; ++i) {
    feed.index.RestoreItemScore("item" + std::to_string(i), 50.0 + static_cast<double>(kItemCount - i) * 1e-3);
  }

  // The newcomer enters at the top, pushing the worst ordered entry outside.
  feed.Apply("ctx", "item0", 100);
  ASSERT_EQ(feed.index.GetTopItems(1), (ItemScores{{"item0", 100.0}}));

  // Demoted below every other item, it must not keep the place of an item outside the set.
  feed.Apply("ctx", "item0", 20);

  ExpectTopItemsMatchFullSort(feed.index,
                              {1, kTopItemsCacheCapacity - 1, kTopItemsCacheCapacity, kItemCount, kItemCount + 5});
  const auto cached = feed.index.GetTopItems(kTopItemsCacheCapacity);
  ASSERT_EQ(cached.size(), kTopItemsCacheCapacity);
  EXPECT_GT(cached.back().second, 50.0);
  EXPECT_TRUE(std::none_of(cached.begin(), cached.end(), [](const auto& entry) { return entry.first == "item0"; }));
  const auto all = feed.index.GetTopItems(kItemCount);
  ASSERT_EQ(all.size(), kItemCount);
  EXPECT_EQ(all.back(), (std::pair<std::string, double>{"item0", 20.0}));
}

TEST(TopItemsCacheTest, RunOfDemotionsStaysConsistentWithAFullSort) {
  constexpr size_t kItemCount = kTopItemsCacheCapacity + 10;
  constexpr size_t kDemotions = kTopItemsRebuildSlack + 1;
  CoOccurrenceIndex index;
  for (size_t i = 1; i <= kItemCount; ++i) {
    index.RestoreItemScore("item" + std::to_string(i), 50.0 + static_cast<double>(kItemCount - i) * 1e-3);
  }

  // The best entries drop below everything else, one more than the slack allows before a refill.
  for (size_t i = 1; i <= kDemotions; ++i) {
    index.RestoreItemScore("item" + std::to_string(i), 1.0 + static_cast<double>(i) * 1e-3);
    if (i == 1 || i == kTopItemsRebuildSlack || i == kDemotions) {
      SCOPED_TRACE("after demotion " + std::to_string(i));
      ExpectTopItemsMatchFullSort(index, {1, kTopItemsCacheCapacity - kDemotions, kTopItemsCacheCapacity, kItemCount});
    }
  }
}

TEST(TopItemsCacheTest, DecayKeepsTheOrderAndScalesTheScores) {
  constexpr size_t kItemCount = kTopItemsCacheCapacity + 10;
  CoOccurrenceIndex index;
  for (size_t i = 1; i <= kItemCount; ++i) {
    index.RestoreItemScore("item" + std::to_string(i), 50.0 + static_cast<double>(kItemCount - i) * 1e-3);
  }
  const auto before = index.GetTopItems(kItemCount);

  index.ApplyDecay(0.5, 1);

  const auto after = index.GetTopItems(kItemCount);
  ASSERT_EQ(after.size(), before.size());
  for (size_t rank = 0; rank < after.size(); ++rank) {
    ASSERT_EQ(after[rank].first, before[rank].first) << rank;
    ASSERT_DOUBLE_EQ(after[rank].second, before[rank].second * 0.5) << rank;
  }
}

// ============================================================================
// Sweeper
// ============================================================================

/// Everything the read APIs return for @p items.
struct Reads {
  std::map<std::string, std::vector<std::pair<std::string, float>>> similar;
  std::map<std::string, std::vector<std::pair<std::string, float>>> neighbors;
  std::map<std::string, std::pair<size_t, size_t>> neighbor_counts;
  std::map<std::pair<std::string, std::string>, float> scores;
  std::map<std::string, double> weighted_sums;
  ItemScores top_items;
  ItemScores item_scores;
  uint64_t generation{0};
};

Reads CaptureReads(const CoOccurrenceIndex& index, const std::vector<std::string>& items) {
  Reads reads;
  std::vector<SeedWeight> seeds;
  for (const auto& item : items) {
    reads.similar[item] = index.GetSimilar(item, static_cast<int>(items.size()));
    auto neighbors = index.GetAllNeighbors(item);
    std::sort(neighbors.begin(), neighbors.end());
    reads.neighbors[item] = std::move(neighbors);
    reads.neighbor_counts[item] = {index.GetNeighborCount(item), index.GetPositiveNeighborCount(item)};
    for (const auto& other : items) {
      reads.scores[{item, other}] = index.GetScore(item, other);
    }
    seeds.push_back(SeedWeight{item, 1.0 / static_cast<double>(items.size())});
  }
  const auto sums = index.GetWeightedNeighborSums(seeds, false).sums;
  reads.weighted_sums.insert(sums.begin(), sums.end());
  reads.top_items = index.GetTopItems(items.size());
  reads.item_scores = index.GetAllItemScores();
  reads.generation = index.GetGeneration();
  return reads;
}

void ExpectSameReads(const Reads& actual, const Reads& expected) {
  EXPECT_EQ(actual.similar, expected.similar);
  EXPECT_EQ(actual.neighbors, expected.neighbors);
  EXPECT_EQ(actual.neighbor_counts, expected.neighbor_counts);
  EXPECT_EQ(actual.scores, expected.scores);
  EXPECT_EQ(actual.weighted_sums, expected.weighted_sums);
  EXPECT_EQ(actual.top_items, expected.top_items);
  EXPECT_EQ(actual.item_scores, expected.item_scores);
  EXPECT_EQ(actual.generation, expected.generation);
}

/// Edges and popularity entries on both sides of the threshold once decayed by 1e-4.
void PlantEntriesAroundTheThreshold(CoOccurrenceIndex& index) {
  ASSERT_TRUE(index.SetScore("a", "b", 1000.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "c", 1e-3).has_value());
  ASSERT_TRUE(index.SetScore("d", "e", 1e-3).has_value());
  index.RestoreItemScore("a", 500.0);
  index.RestoreItemScore("c", 1e-3);
  index.RestoreItemScore("d", 50.0);
  index.ApplyDecay(1e-4, 1);
}

TEST(CoOccurrenceSweepTest, SweepDoesNotChangeAnyReadAboveThreshold) {
  const std::vector<std::string> items = {"a", "b", "c", "d", "e", "f", "g", "h"};
  CoOccurrenceIndex index;
  PlantEntriesAroundTheThreshold(index);
  // Later writes leave the rows at different positions.
  ASSERT_TRUE(index.SetScore("f", "g", 7.0).has_value());
  ASSERT_TRUE(index.SetScore("b", "h", 3.0).has_value());
  ASSERT_FLOAT_EQ(index.GetScore("a", "b"), 0.1F);
  ASSERT_EQ(index.GetScore("a", "c"), 0.0F);

  const Reads before = CaptureReads(index, items);
  index.SweepSlice(std::chrono::seconds(1));
  ASSERT_EQ(index.GetStatistics().sweep_passes, 1U);

  ExpectSameReads(CaptureReads(index, items), before);
  // The surviving edge keeps the value and the position it was stored with.
  const auto row = index.GetRawRow("a");
  ASSERT_TRUE(row.has_value());
  EXPECT_EQ(row->decay_log, 0.0);
  EXPECT_EQ(row->neighbors, (ItemScores{{"b", 1000.0}}));
}

TEST(CoOccurrenceSweepTest, SubThresholdEntriesAreGoneAfterOnePass) {
  CoOccurrenceIndex index;
  PlantEntriesAroundTheThreshold(index);
  ASSERT_EQ(index.GetStatistics().directed_pairs, 6U);
  ASSERT_EQ(index.GetItemScoreCount(), 3U);

  index.SweepSlice(std::chrono::seconds(1));

  const auto stats = index.GetStatistics();
  EXPECT_EQ(stats.sweep_passes, 1U);
  EXPECT_EQ(stats.sweep_removed, 4U);
  EXPECT_EQ(stats.directed_pairs, 2U);
  auto rows = index.GetRowItems();
  std::sort(rows.begin(), rows.end());
  EXPECT_EQ(rows, (std::vector<std::string>{"a", "b"}));
  EXPECT_EQ(index.GetItemScoreCount(), 2U);
  const auto stored = index.GetStoredItemScores();
  ASSERT_EQ(stored.size(), 2U);
  EXPECT_EQ(stored[0].first, "a");
  EXPECT_EQ(stored[1].first, "d");
}

TEST(CoOccurrenceSweepTest, ZeroBudgetSliceStillMakesProgress) {
  CoOccurrenceIndex index;
  PlantEntriesAroundTheThreshold(index);

  // One bucket per call at least, so a bounded number of calls completes a pass.
  int slices = 0;
  while (index.GetStatistics().sweep_passes == 0 && slices < 100000) {
    index.SweepSlice(std::chrono::microseconds(0));
    ++slices;
  }

  const auto stats = index.GetStatistics();
  EXPECT_EQ(stats.sweep_passes, 1U);
  EXPECT_GT(slices, 1);
  EXPECT_EQ(stats.directed_pairs, 2U);
  EXPECT_EQ(index.GetItemScoreCount(), 2U);
}

// A rehash moves rows into buckets the cursor already passed; the pass must
// start over rather than skip them.
TEST(CoOccurrenceSweepTest, CursorRestartsAfterARehash) {
  constexpr int kInitialPairs = 50;
  constexpr int kLaterPairs = 1000;
  constexpr int kSlicesBeforeRehash = 20;
  CoOccurrenceIndex index;
  const auto plant = [&index](int first, int count) {
    for (int i = first; i < first + count; ++i) {
      // Below the threshold from the start: every one of these is the sweeper's to remove.
      ASSERT_TRUE(index.SetScore("p" + std::to_string(i), "q" + std::to_string(i), 1e-9).has_value());
    }
  };

  plant(0, kInitialPairs);
  for (int i = 0; i < kSlicesBeforeRehash; ++i) {
    index.SweepSlice(std::chrono::microseconds(0));
  }
  ASSERT_EQ(index.GetStatistics().sweep_passes, 0U);

  plant(kInitialPairs, kLaterPairs);
  int slices = 0;
  while (index.GetStatistics().sweep_passes == 0 && slices < 1000000) {
    index.SweepSlice(std::chrono::microseconds(0));
    ++slices;
  }

  const auto stats = index.GetStatistics();
  ASSERT_EQ(stats.sweep_passes, 1U);
  EXPECT_EQ(stats.directed_pairs, 0U);
  EXPECT_EQ(stats.sweep_removed, 2U * (kInitialPairs + kLaterPairs));
  EXPECT_EQ(index.GetItemCount(), 0U);
}

// ============================================================================
// Popularity normalization
// ============================================================================

/// A returned score within 1e-6 relative of the hand-computed double.
void ExpectNormNear(float actual, double expected, const std::string& what) {
  EXPECT_NEAR(static_cast<double>(actual), expected, 1e-6 * expected) << what;
}

/// Seed "s" with popularity 3, "niche" with C=1, P=1 and "hub" with C=3, P=9: 1/sqrt(3) exceeds 3/sqrt(27)
/// by one ulp as doubles, both round to one float, and name order is the reverse of double order.
void FeedFloatTiePair(EventFeed& feed) {
  feed.Apply("ctx1", "s", 1);
  feed.Apply("ctx1", "niche", 1);
  feed.Apply("ctx2", "s", 1);
  feed.Apply("ctx2", "hub", 3);
  feed.Apply("ctx3", "s", 1);
  feed.Apply("ctx4", "hub", 6);
}

TEST(CoOccurrenceNormTest, PopularityNormDividesByTheRootOfBothPopularities) {
  EventFeed feed;
  feed.Apply("ctx1", "s", 2);
  feed.Apply("ctx1", "a", 3);
  feed.Apply("ctx2", "s", 4);
  feed.Apply("ctx2", "a", 5);
  feed.Apply("ctx2", "b", 1);
  feed.Apply("ctx3", "b", 10);
  // Halves every edge and popularity: C_sa 13, C_sb 2, C_ab 2.5; P_s 3, P_a 4, P_b 5.5.
  feed.index.ApplyDecay(0.5, 1);

  const auto from_s = feed.index.GetSimilar("s", 10, EdgeNorm::kPopularity);
  ASSERT_EQ(from_s.size(), 2U);
  EXPECT_EQ(from_s[0].first, "a");
  ExpectNormNear(from_s[0].second, 13.0 / std::sqrt(3.0 * 4.0), "s-a");
  EXPECT_EQ(from_s[1].first, "b");
  ExpectNormNear(from_s[1].second, 2.0 / std::sqrt(3.0 * 5.5), "s-b");

  const auto from_b = feed.index.GetSimilar("b", 10, EdgeNorm::kPopularity);
  ASSERT_EQ(from_b.size(), 2U);
  EXPECT_EQ(from_b[0].first, "a");
  ExpectNormNear(from_b[0].second, 2.5 / std::sqrt(5.5 * 4.0), "b-a");
  EXPECT_EQ(from_b[1].first, "s");
  ExpectNormNear(from_b[1].second, 2.0 / std::sqrt(5.5 * 3.0), "b-s");
}

TEST(CoOccurrenceNormTest, PopularityBelowTheFloorIsNotDividedBy) {
  EventFeed feed;
  feed.Apply("ctx1", "s", 1);
  feed.Apply("ctx1", "x", 1);
  feed.Apply("ctx2", "s", 1);
  feed.Apply("ctx2", "y", 1);
  feed.Apply("ctx3", "y", 7);
  // A quarter of everything: C_sx 0.25, C_sy 0.25; P_s 0.5, P_x 0.25, P_y 2.
  feed.index.ApplyDecay(0.25, 1);

  const auto raw = feed.index.GetSimilar("s", 10);
  ASSERT_EQ(raw.size(), 2U);
  const auto normalized = feed.index.GetSimilar("s", 10, EdgeNorm::kPopularity);
  ASSERT_EQ(normalized.size(), 2U);
  // Both popularities are below the floor, so the edge comes back unchanged.
  EXPECT_EQ(normalized[0].first, "x");
  EXPECT_EQ(normalized[0].second, feed.index.GetScore("s", "x"));
  EXPECT_EQ(normalized[1].first, "y");
  ExpectNormNear(normalized[1].second, 0.25 / std::sqrt(1.0 * 2.0), "s-y");
}

TEST(CoOccurrenceNormTest, TiesOnTheReturnedFloatOrderByName) {
  const double niche = 1.0 / std::sqrt(3.0 * 1.0);
  const double hub = 3.0 / std::sqrt(3.0 * 9.0);
  ASSERT_GT(niche, hub);
  ASSERT_EQ(static_cast<float>(niche), static_cast<float>(hub));

  EventFeed feed;
  FeedFloatTiePair(feed);
  ASSERT_EQ(feed.index.GetItemScores({"s", "niche", "hub"}), (std::vector<double>{3.0, 1.0, 9.0}));
  ASSERT_EQ(feed.index.GetScore("s", "niche"), 1.0F);
  ASSERT_EQ(feed.index.GetScore("s", "hub"), 3.0F);

  const auto similar = feed.index.GetSimilar("s", 10, EdgeNorm::kPopularity);
  ASSERT_EQ(similar.size(), 2U);
  EXPECT_EQ(similar[0].first, "hub");
  EXPECT_EQ(similar[1].first, "niche");
  EXPECT_EQ(similar[0].second, similar[1].second);
  EXPECT_EQ(similar[0].second, static_cast<float>(niche));

  // The top-k cut falls on the same float order.
  const auto first = feed.index.GetSimilar("s", 1, EdgeNorm::kPopularity);
  ASSERT_EQ(first.size(), 1U);
  EXPECT_EQ(first[0].first, "hub");
}

TEST(CoOccurrenceNormTest, SingleSeedWeightedSumIsBitEqualToGetSimilar) {
  EventFeed feed;
  FeedFloatTiePair(feed);
  feed.Apply("ctx5", "s", 4);
  feed.Apply("ctx5", "other", 2);
  feed.index.ApplyDecay(0.7, 1);

  const auto similar = feed.index.GetSimilar("s", 10, EdgeNorm::kPopularity);
  const auto sums = feed.index.GetWeightedNeighborSums({SeedWeight{"s", 1.0}}, true, EdgeNorm::kPopularity);
  ASSERT_EQ(similar.size(), 3U);
  ASSERT_EQ(sums.sums.size(), similar.size());
  for (const auto& [neighbor, score] : similar) {
    ASSERT_EQ(sums.sums.count(neighbor), 1U) << neighbor;
    EXPECT_EQ(static_cast<float>(sums.sums.at(neighbor)), score) << neighbor;
    const auto& contributions = sums.contributions.at(neighbor);
    ASSERT_EQ(contributions.size(), 1U) << neighbor;
    EXPECT_EQ(contributions[0].seed_id, "s");
    EXPECT_EQ(contributions[0].value, sums.sums.at(neighbor)) << neighbor;
  }
}

TEST(CoOccurrenceNormTest, ItemScoresFollowTheInputOrderAndReadAbsentAsZero) {
  CoOccurrenceIndex index;
  index.RestoreItemScore("b", 5.0);
  index.RestoreItemScore("a", 2.0);
  index.RestoreItemScore("tiny", 1e-7);
  ASSERT_EQ(index.GetItemScoreCount(), 3U);

  EXPECT_EQ(index.GetItemScores({"b", "missing", "a", "tiny", "b"}), (std::vector<double>{5.0, 0.0, 2.0, 0.0, 5.0}));
  EXPECT_TRUE(index.GetItemScores({}).empty());
}

TEST(CoOccurrenceNormTest, PopularityGenerationAdvancesOnlyWhenAReaderVisibleScoreChanges) {
  EventFeed feed;
  feed.Apply("ctx_faded", "faded", 1);
  feed.Apply("ctx_gone", "gone", 1);
  // Twenty-five halvings leave both entries stored but at or below the threshold.
  for (uint64_t i = 0; i < 25; ++i) {
    feed.index.ApplyDecay(0.5, i + 1);
  }
  ASSERT_EQ(feed.index.GetItemScores({"faded", "gone"}), (std::vector<double>{0.0, 0.0}));
  ASSERT_EQ(feed.index.GetItemScoreCount(), 2U);
  uint64_t generation = feed.index.GetPopularityGeneration();

  // Writes that leave every value a reader sees as it was.
  feed.Apply("ctx_faded", "faded", 0, EventType::DEL);
  EXPECT_TRUE(feed.index.RemoveItem("gone"));
  ASSERT_EQ(feed.index.GetItemScoreCount(), 0U);
  feed.index.RestoreItemScore("restored", 5.0);
  feed.index.ApplyDecay(0.5, 100);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), generation);

  feed.Apply("ctx1", "a", 5);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), ++generation) << "new score";
  feed.Apply("ctx1", "a", 8);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), ++generation) << "changed score";
  feed.Apply("ctx1", "a", 0, EventType::DEL);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), ++generation) << "score dropped to zero";
  feed.Apply("ctx2", "b", 3);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), ++generation) << "new score";
  EXPECT_TRUE(feed.index.RemoveItem("b"));
  EXPECT_EQ(feed.index.GetPopularityGeneration(), ++generation) << "removed above the threshold";
}

TEST(CoOccurrenceNormTest, SweepingSubThresholdScoresLeavesThePopularityGenerationAlone) {
  EventFeed feed;
  feed.Apply("ctx1", "faded", 1);
  feed.Apply("ctx2", "kept", 100);
  // 2^-25 takes 1 below the threshold and leaves 100 above it.
  for (uint64_t i = 0; i < 25; ++i) {
    feed.index.ApplyDecay(0.5, i + 1);
  }
  ASSERT_EQ(feed.index.GetItemScoreCount(), 2U);
  const auto before = feed.index.GetItemScores({"faded", "kept"});
  ASSERT_EQ(before[0], 0.0);
  ASSERT_GT(before[1], 0.0);
  const uint64_t generation = feed.index.GetPopularityGeneration();

  feed.index.SweepSlice(std::chrono::seconds(1));

  ASSERT_EQ(feed.index.GetItemScoreCount(), 1U);
  EXPECT_EQ(feed.index.GetItemScores({"faded", "kept"}), before);
  EXPECT_EQ(feed.index.GetPopularityGeneration(), generation);
}

}  // namespace
}  // namespace nvecd::events
