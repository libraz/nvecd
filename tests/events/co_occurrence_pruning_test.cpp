/**
 * @file co_occurrence_pruning_test.cpp
 * @brief Tests for the CoOccurrenceIndex retention bounds
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"

namespace nvecd::events {
namespace {

using test::EventFeed;

CoOccurrenceIndex::Config Bounds(uint32_t max_neighbors, float min_support = 0.0F) {
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = max_neighbors;
  config.min_support = min_support;
  return config;
}

// ============================================================================
// max_neighbors_per_item
// ============================================================================

TEST(CoOccurrencePruningTest, MaxNeighborsLimitsEveryRowOnWrite) {
  EventFeed feed(Bounds(2));
  const std::vector<std::string> items = {"item0", "item1", "item2", "item3", "item4"};
  feed.Apply("ctx", "item0", 10);
  feed.Apply("ctx", "item1", 10);
  feed.Apply("ctx", "item2", 20);
  feed.Apply("ctx", "item3", 30);
  feed.Apply("ctx", "item4", 40);

  for (const auto& item : items) {
    EXPECT_LE(feed.index.GetNeighborCount(item), 2U) << item;
  }
  // The weakest edge of the context is the first one a full row gives up.
  EXPECT_EQ(feed.index.GetScore("item0", "item1"), 0.0F);
  // The strongest one fits in both of its rows.
  EXPECT_FLOAT_EQ(feed.index.GetScore("item3", "item4"), 1200.0F);
}

TEST(CoOccurrencePruningTest, MaxNeighborsPreservesSymmetry) {
  EventFeed feed(Bounds(2));
  const std::vector<std::string> items = {"item0", "item1", "item2", "item3", "item4"};
  int score = 10;
  for (const auto& item : items) {
    feed.Apply("ctx", item, score);
    score += 10;
  }

  // An edge trimmed from one row is gone from the other as well.
  for (const auto& first : items) {
    for (const auto& second : items) {
      EXPECT_EQ(feed.index.GetScore(first, second), feed.index.GetScore(second, first)) << first << " " << second;
    }
  }
  const auto stats = feed.index.GetStatistics();
  EXPECT_EQ(stats.directed_pairs, stats.co_pairs * 2);
}

TEST(CoOccurrencePruningTest, MaxNeighborsZeroMeansUnlimited) {
  EventFeed feed(Bounds(0));
  feed.Apply("ctx", "item0", 10);
  feed.Apply("ctx", "item1", 10);
  feed.Apply("ctx", "item2", 20);
  feed.Apply("ctx", "item3", 30);
  feed.Apply("ctx", "item4", 40);

  EXPECT_EQ(feed.index.GetNeighborCount("item0"), 4U);
}

// Edges tied at the cap boundary are kept by ascending id, whatever order the
// hash map held them in.
TEST(CoOccurrencePruningTest, TiedEdgesAtNeighborCapKeepLowestIds) {
  EventFeed feed(Bounds(2));
  for (const char* item : {"hub", "x4", "x2", "x3", "x1"}) {
    feed.Apply("ctx", item, 10);
  }

  EXPECT_EQ(feed.index.GetNeighborCount("hub"), 2U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("hub", "x1"), 100.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("hub", "x2"), 100.0F);
  EXPECT_EQ(feed.index.GetScore("hub", "x3"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("hub", "x4"), 0.0F);
}

TEST(CoOccurrencePruningTest, MaxNeighborsExactLimit) {
  EventFeed feed(Bounds(3));
  feed.Apply("ctx", "item0", 10);
  feed.Apply("ctx", "item1", 10);
  feed.Apply("ctx", "item2", 20);
  feed.Apply("ctx", "item3", 30);

  // Exactly three neighbours each: nothing is trimmed.
  for (const char* item : {"item0", "item1", "item2", "item3"}) {
    EXPECT_EQ(feed.index.GetNeighborCount(item), 3U) << item;
  }
}

TEST(CoOccurrencePruningTest, HubSharedByManyContextsStaysBounded) {
  EventFeed feed(Bounds(2));
  for (int i = 0; i < 20; ++i) {
    const std::string ctx = "ctx" + std::to_string(i);
    const std::string leaf = "leaf" + std::to_string(i);
    feed.Apply(ctx, "hub", 10);
    feed.Apply(ctx, leaf, i + 1);
    EXPECT_LE(feed.index.GetNeighborCount("hub"), 2U);
    EXPECT_LE(feed.index.GetNeighborCount(leaf), 2U);
  }

  // The hub keeps its two strongest leaves.
  EXPECT_FLOAT_EQ(feed.index.GetScore("hub", "leaf19"), 200.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("hub", "leaf18"), 190.0F);
  EXPECT_EQ(feed.index.GetScore("hub", "leaf17"), 0.0F);
}

// ============================================================================
// min_support
// ============================================================================

TEST(CoOccurrencePruningTest, MinSupportDropsWeakEdgesOnWrite) {
  EventFeed feed(Bounds(0, 50.0F));
  feed.Apply("ctx", "item0", 10);
  feed.Apply("ctx", "item1", 1);   // 10 with item0 and item2
  feed.Apply("ctx", "item2", 10);  // 100 with item0

  EXPECT_EQ(feed.index.GetScore("item0", "item1"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("item1", "item2"), 0.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item0", "item2"), 100.0F);
  // The weak edges are not stored at all.
  EXPECT_EQ(feed.index.GetStatistics().directed_pairs, 2U);
}

// min_support is part of every write, so a roomy neighbour cap does not keep
// the weak edges a write just created.
TEST(CoOccurrencePruningTest, MinSupportAppliesBelowTheNeighborCap) {
  EventFeed feed(Bounds(100, 50.0F));
  feed.Apply("ctx", "weak1", 1);
  feed.Apply("ctx", "weak2", 1);
  feed.Apply("ctx", "strong1", 10);
  feed.Apply("ctx", "strong2", 10);

  EXPECT_EQ(feed.index.GetNeighborCount("weak1"), 0U);
  EXPECT_EQ(feed.index.GetNeighborCount("strong1"), 1U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("strong1", "strong2"), 100.0F);
}

TEST(CoOccurrencePruningTest, MinSupportHidesAndPruneRemovesBothDirections) {
  CoOccurrenceIndex index(Bounds(0, 200.0F));
  ASSERT_TRUE(index.SetScore("item1", "item2", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item1", "item3", 300.0).has_value());

  // A direct write stores the edge; reads already treat it as absent.
  EXPECT_EQ(index.GetStatistics().directed_pairs, 4U);
  EXPECT_EQ(index.GetScore("item1", "item2"), 0.0F);
  EXPECT_EQ(index.GetScore("item2", "item1"), 0.0F);

  index.Prune();

  EXPECT_EQ(index.GetStatistics().directed_pairs, 2U);
  EXPECT_EQ(index.GetScore("item1", "item2"), 0.0F);
  EXPECT_EQ(index.GetScore("item2", "item1"), 0.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item1", "item3"), 300.0F);
}

TEST(CoOccurrencePruningTest, MinSupportZeroMeansNoPruning) {
  CoOccurrenceIndex index(Bounds(0, 0.0F));
  ASSERT_TRUE(index.SetScore("item1", "item2", 0.001).has_value());
  index.Prune();

  EXPECT_FLOAT_EQ(index.GetScore("item1", "item2"), 0.001F);
}

// ============================================================================
// Decay and the threshold
// ============================================================================

TEST(CoOccurrencePruningTest, DecayedEdgeBelowMinSupportReadsAsAbsent) {
  CoOccurrenceIndex index(Bounds(0, 10.0F));
  ASSERT_TRUE(index.SetScore("item1", "item2", 20.0).has_value());
  ASSERT_TRUE(index.SetScore("item1", "item3", 100.0).has_value());

  // 20 * 0.4 = 8 is below the threshold, 100 * 0.4 = 40 is not.
  index.ApplyDecay(0.4, 1);

  EXPECT_EQ(index.GetScore("item1", "item2"), 0.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item1", "item3"), 40.0F);
  EXPECT_EQ(index.GetNeighborCount("item1"), 1U);
}

TEST(CoOccurrencePruningTest, DecayWithoutMinSupportUsesDefaultThreshold) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("item1", "item2", 1.0).has_value());
  ASSERT_TRUE(index.SetScore("item1", "item3", 1e-6).has_value());

  index.ApplyDecay(0.5, 1);

  EXPECT_FLOAT_EQ(index.GetScore("item1", "item2"), 0.5F);
  EXPECT_EQ(index.GetScore("item1", "item3"), 0.0F);
}

// ============================================================================
// Explicit Prune()
// ============================================================================

TEST(CoOccurrencePruningTest, CombinedPruning) {
  CoOccurrenceIndex index(Bounds(2, 50.0F));
  ASSERT_TRUE(index.SetScore("item0", "item1", 10.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item2", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item3", 200.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item4", 30.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item5", 60.0).has_value());

  index.Prune();

  // min_support removes item1 and item4; the cap then keeps the two strongest of the rest.
  EXPECT_EQ(index.GetScore("item0", "item1"), 0.0F);
  EXPECT_EQ(index.GetScore("item0", "item4"), 0.0F);
  EXPECT_EQ(index.GetScore("item0", "item5"), 0.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item0", "item3"), 200.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item0", "item2"), 100.0F);
  EXPECT_EQ(index.GetStatistics().directed_pairs, 4U);
}

TEST(CoOccurrencePruningTest, PruneOnExistingData) {
  CoOccurrenceIndex index(Bounds(1));
  ASSERT_TRUE(index.SetScore("item0", "item1", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item2", 200.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item3", 300.0).has_value());

  // A direct write does not enforce the cap.
  EXPECT_EQ(index.GetNeighborCount("item0"), 3U);

  index.Prune();

  EXPECT_EQ(index.GetNeighborCount("item0"), 1U);
  EXPECT_FLOAT_EQ(index.GetScore("item0", "item3"), 300.0F);
}

TEST(CoOccurrencePruningTest, PruneRanksNegativeEdgesByMagnitude) {
  CoOccurrenceIndex index(Bounds(1));
  ASSERT_TRUE(index.SetScore("item0", "item1", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item2", -300.0).has_value());

  index.Prune();

  EXPECT_EQ(index.GetScore("item0", "item1"), 0.0F);
  EXPECT_FLOAT_EQ(index.GetScore("item0", "item2"), -300.0F);
}

TEST(CoOccurrencePruningTest, PruneEmptyIndex) {
  CoOccurrenceIndex index(Bounds(5, 10.0F));
  index.Prune();
  EXPECT_EQ(index.GetItemCount(), 0U);
  EXPECT_EQ(index.GetGeneration(), 0U);
}

TEST(CoOccurrencePruningTest, PruneThatTrimsALiveEdgeAdvancesGeneration) {
  CoOccurrenceIndex index(Bounds(1));
  ASSERT_TRUE(index.SetScore("item0", "item1", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item0", "item2", 50.0).has_value());
  const uint64_t generation = index.GetGeneration();

  index.Prune();

  EXPECT_GT(index.GetGeneration(), generation);
  EXPECT_EQ(index.GetScore("item0", "item2"), 0.0F);
}

// Readers already treat a sub-threshold edge as absent, so removing it changes no result.
TEST(CoOccurrencePruningTest, PruneThatOnlyDropsSubThresholdEdgesKeepsGeneration) {
  CoOccurrenceIndex index(Bounds(0, 200.0F));
  ASSERT_TRUE(index.SetScore("item1", "item2", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("item1", "item3", 300.0).has_value());
  const uint64_t generation = index.GetGeneration();

  index.Prune();

  EXPECT_EQ(index.GetStatistics().directed_pairs, 2U);
  EXPECT_EQ(index.GetGeneration(), generation);
}

TEST(CoOccurrencePruningTest, PruneNeverRewritesStoredValues) {
  CoOccurrenceIndex index(Bounds(1));
  ASSERT_TRUE(index.SetScore("a", "b", 100.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "c", 40.0).has_value());
  index.ApplyDecay(0.5, 1);
  ASSERT_GT(index.GetDecayLog(), 0.0);

  index.Prune();

  // The row keeps the position and the value it was written with; the factor stays with the reader.
  const auto row = index.GetRawRow("a");
  ASSERT_TRUE(row.has_value());
  EXPECT_EQ(row->decay_log, 0.0);
  ASSERT_EQ(row->neighbors.size(), 1U);
  EXPECT_EQ(row->neighbors[0].first, "b");
  EXPECT_EQ(row->neighbors[0].second, 100.0);
  EXPECT_FLOAT_EQ(index.GetScore("a", "b"), 50.0F);
  EXPECT_FALSE(index.GetRawRow("c").has_value());
}

// Removing a context enforces the bounds once, after every state is retracted.
TEST(CoOccurrencePruningTest, ContextRemovalLeavesEveryRowWithinTheCap) {
  EventFeed feed(Bounds(2));
  const std::vector<std::string> items = {"a", "b", "c", "d", "e"};
  int score = 10;
  for (const auto& item : items) {
    feed.Apply("one", item, score);
    feed.Apply("two", item, score);
    score += 10;
  }

  ASSERT_TRUE(feed.RemoveContext("one"));

  for (const auto& item : items) {
    EXPECT_LE(feed.index.GetNeighborCount(item), 2U) << item;
  }
  for (const auto& first : items) {
    for (const auto& second : items) {
      EXPECT_GE(feed.index.GetScore(first, second), 0.0F) << first << " " << second;
    }
  }
}

// ============================================================================
// Default config
// ============================================================================

TEST(CoOccurrencePruningTest, DefaultConfigNoPruning) {
  EventFeed feed;
  feed.Apply("ctx", "item0", 10);
  for (int i = 1; i <= 5; ++i) {
    feed.Apply("ctx", "item" + std::to_string(i), i);
  }

  EXPECT_EQ(feed.index.GetNeighborCount("item0"), 5U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("item1", "item2"), 2.0F);
}

}  // namespace
}  // namespace nvecd::events
