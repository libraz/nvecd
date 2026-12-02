/**
 * @file co_occurrence_memory_test.cpp
 * @brief Footprint, id reference accounting and name-ordered ties of CoOccurrenceIndex
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../utils/heap_probe.h"
#include "events/co_occurrence_index.h"
#include "events/item_state.h"

namespace nvecd::events {

/**
 * @brief Test-only access to the index's id table and containers
 */
class CoOccurrenceIndexTestHelper {
 public:
  /// Ids the index's table holds a reference to.
  static size_t LiveIds(const CoOccurrenceIndex& index) {
    auto lock = index.AcquireReadLock();
    return index.ids_.LiveCount();
  }

  /// Distinct ids reachable from rows, neighbour keys, popularity entries and the top-items cache.
  static size_t ReachableIds(const CoOccurrenceIndex& index) {
    auto lock = index.AcquireReadLock();
    std::set<uint32_t> ids;
    for (uint32_t id = 0; id < index.rows_.size(); ++id) {
      const auto& neighbors = index.rows_[id].neighbors;
      if (neighbors.Empty()) {
        continue;
      }
      ids.insert(id);
      neighbors.ForEach([&ids](uint32_t neighbor, double /*stored*/) { ids.insert(neighbor); });
    }
    index.item_scores_.ForEach([&ids](uint32_t id, double /*stored*/) { ids.insert(id); });
    for (const auto& entry : index.top_items_) {
      ids.insert(entry.second);
    }
    return ids.size();
  }

  /// Id currently bound to @p name, if any.
  static std::optional<uint32_t> IdOf(const CoOccurrenceIndex& index, const std::string& name) {
    auto lock = index.AcquireReadLock();
    return index.ids_.Find(name);
  }
};

namespace {

using Helper = CoOccurrenceIndexTestHelper;

/// A 16-character item name.
std::string NameOf(uint32_t index) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "item%012u", index);
  return buffer;
}

void ExpectReferencesBalanced(const CoOccurrenceIndex& index) {
  EXPECT_EQ(Helper::LiveIds(index), Helper::ReachableIds(index));
}

// ============================================================================
// Footprint
// ============================================================================

TEST(CoOccurrenceMemoryTest, DirectedEdgeCostsAtMostFortyBytes) {
  if (!test::HeapProbeMeasuresThisBuild()) {
    GTEST_SKIP() << test::kHeapProbeSkipReason;
  }
  constexpr uint32_t kItems = 10000;
  // Each item links to the next 16, so every item ends with 32 neighbours.
  constexpr uint32_t kHalfDegree = 16;
  constexpr size_t kDirectedEdges = static_cast<size_t>(kItems) * 2 * kHalfDegree;

  std::vector<std::string> names;
  names.reserve(kItems);
  for (uint32_t i = 0; i < kItems; ++i) {
    names.push_back(NameOf(i));
  }
  ASSERT_EQ(names.front().size(), 16U);

  CoOccurrenceIndex index;
  const size_t empty_usage = index.MemoryUsage();
  const size_t heap_before = test::HeapBytesInUse();
  for (uint32_t i = 0; i < kItems; ++i) {
    for (uint32_t step = 1; step <= kHalfDegree; ++step) {
      ASSERT_TRUE(index.SetScore(names[i], names[(i + step) % kItems], 1.0 + step).has_value());
    }
  }
  const size_t heap_after = test::HeapBytesInUse();
  ASSERT_EQ(index.GetStatistics().directed_pairs, kDirectedEdges);

  const auto grown = static_cast<double>(heap_after - heap_before);
  EXPECT_LE(grown / static_cast<double>(kDirectedEdges), 40.0);
  const auto reported = static_cast<double>(index.MemoryUsage() - empty_usage);
  EXPECT_GT(reported, grown * 0.8);
  EXPECT_LT(reported, grown * 1.2);
}

// ============================================================================
// Reference accounting: every site that drops a reference
// ============================================================================

TEST(CoOccurrenceMemoryTest, ReadsNeverAssignIds) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 1.0).has_value());
  const size_t live = Helper::LiveIds(index);

  EXPECT_EQ(index.GetScore("a", "missing"), 0.0F);
  EXPECT_EQ(index.GetScore("missing", "a"), 0.0F);
  EXPECT_TRUE(index.GetSimilar("missing", 10).empty());
  EXPECT_FALSE(index.GetRawRow("missing").has_value());
  EXPECT_EQ(index.GetNeighborCount("missing"), 0U);
  EXPECT_TRUE(index.GetWeightedNeighborSums({SeedWeight{"missing", 1.0}}, true).sums.empty());

  EXPECT_EQ(Helper::LiveIds(index), live);
  EXPECT_FALSE(Helper::IdOf(index, "missing").has_value());
}

TEST(CoOccurrenceMemoryTest, ItemDeleteReleasesItsReferences) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 1.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "c", 2.0).has_value());
  ASSERT_TRUE(index.SetScore("b", "c", 3.0).has_value());
  index.RestoreItemScore("a", 5.0);
  index.RestoreItemScore("d", 3.0);
  ExpectReferencesBalanced(index);

  EXPECT_TRUE(index.RemoveItem("a"));
  ExpectReferencesBalanced(index);
  EXPECT_FALSE(Helper::IdOf(index, "a").has_value());

  index.RemoveItem("b");
  index.RemoveItem("c");
  index.RemoveItem("d");
  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), 0U);
}

TEST(CoOccurrenceMemoryTest, DecayWithAlphaZeroReleasesEverything) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 1.0).has_value());
  ASSERT_TRUE(index.SetScore("b", "c", 2.0).has_value());
  index.RestoreItemScore("a", 5.0);
  index.RestoreItemScore("d", 3.0);

  index.ApplyDecay(0.0, 1);
  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), 0U);

  // The index keeps working after the clear.
  ASSERT_TRUE(index.SetScore("c", "d", 4.0).has_value());
  index.RestoreItemScore("c", 1.0);
  ExpectReferencesBalanced(index);
  EXPECT_FLOAT_EQ(index.GetScore("d", "c"), 4.0F);
}

TEST(CoOccurrenceMemoryTest, SweepReleasesWhatItRemoves) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 1000.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "c", 1e-3).has_value());
  ASSERT_TRUE(index.SetScore("d", "e", 1e-3).has_value());
  index.RestoreItemScore("a", 500.0);
  index.RestoreItemScore("c", 1e-3);
  index.RestoreItemScore("d", 50.0);
  index.ApplyDecay(1e-4, 1);
  ExpectReferencesBalanced(index);

  index.SweepSlice(std::chrono::seconds(1));
  ASSERT_EQ(index.GetStatistics().sweep_passes, 1U);

  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), 3U);
  EXPECT_FALSE(Helper::IdOf(index, "c").has_value());
  EXPECT_FALSE(Helper::IdOf(index, "e").has_value());
}

TEST(CoOccurrenceMemoryTest, EvictionAtTheNeighborCapReleasesTheVictims) {
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = 2;
  CoOccurrenceIndex index(config);

  StateTransition transition;
  transition.after = ItemState{"x", 10, 1000, 0.0};
  transition.others = {ItemState{"a", 1, 1000, 0.0}, ItemState{"b", 2, 1000, 0.0}, ItemState{"c", 3, 1000, 0.0},
                       ItemState{"d", 4, 1000, 0.0}};
  index.ApplyTransition(transition, {});

  EXPECT_EQ(index.GetAllNeighbors("x").size(), 2U);
  EXPECT_FLOAT_EQ(index.GetScore("x", "d"), 40.0F);
  EXPECT_FLOAT_EQ(index.GetScore("x", "c"), 30.0F);
  ExpectReferencesBalanced(index);
  EXPECT_FALSE(Helper::IdOf(index, "a").has_value());
  EXPECT_FALSE(Helper::IdOf(index, "b").has_value());
}

TEST(CoOccurrenceMemoryTest, RestoringRawRowsReleasesReplacedNeighbors) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("a", "b", 1.0).has_value());
  ASSERT_TRUE(index.SetScore("a", "c", 2.0).has_value());

  CoOccurrenceIndex::RawRow replacement;
  replacement.neighbors = {{"d", 3.0}};
  ASSERT_TRUE(index.RestoreRawRow("a", replacement).has_value());
  ExpectReferencesBalanced(index);
  EXPECT_FLOAT_EQ(index.GetScore("a", "d"), 3.0F);
  EXPECT_EQ(index.GetScore("a", "b"), 0.0F);

  // b's row was its last holder.
  ASSERT_TRUE(index.RestoreRawRow("b", CoOccurrenceIndex::RawRow{}).has_value());
  ExpectReferencesBalanced(index);
  EXPECT_FALSE(Helper::IdOf(index, "b").has_value());
}

TEST(CoOccurrenceMemoryTest, TopItemsReplacementReleasesDisplacedEntries) {
  const size_t count = kTopItemsCacheCapacity + 100;
  CoOccurrenceIndex index;
  // Ascending scores: every later entry displaces the cache's worst.
  for (size_t i = 0; i < count; ++i) {
    index.RestoreItemScore(NameOf(static_cast<uint32_t>(i)), 1.0 + static_cast<double>(i));
  }
  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), count);

  // Lowered below the cache's worst, the best entry leaves the cache but keeps its popularity.
  const std::string best = NameOf(static_cast<uint32_t>(count - 1));
  index.RestoreItemScore(best, 0.5);
  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), count);

  // Removing from the top shrinks the cache until a rescan refills it.
  for (size_t i = count; i-- > 0;) {
    index.RemoveItem(NameOf(static_cast<uint32_t>(i)));
    if (i == count / 2) {
      ExpectReferencesBalanced(index);
    }
  }
  ExpectReferencesBalanced(index);
  EXPECT_EQ(Helper::LiveIds(index), 0U);
}

TEST(CoOccurrenceMemoryTest, IndexEmptiedByDeletesHoldsNoMemory) {
  const size_t fresh = CoOccurrenceIndex().MemoryUsage();
  CoOccurrenceIndex index;
  for (uint32_t i = 0; i < 100; ++i) {
    ASSERT_TRUE(index.SetScore(NameOf(i), NameOf(i + 1), 1.0).has_value());
    index.RestoreItemScore(NameOf(i), 2.0);
  }
  for (uint32_t i = 0; i <= 100; ++i) {
    index.RemoveItem(NameOf(i));
  }
  EXPECT_EQ(Helper::LiveIds(index), 0U);
  EXPECT_EQ(index.MemoryUsage(), fresh);

  ASSERT_TRUE(index.SetScore("p", "q", 1.0).has_value());
  EXPECT_EQ(Helper::IdOf(index, "p"), std::optional<uint32_t>(0));
  EXPECT_FLOAT_EQ(index.GetScore("q", "p"), 1.0F);
  ExpectReferencesBalanced(index);
}

TEST(CoOccurrenceMemoryTest, IndexEmptiedBySweepHoldsNoMemory) {
  const size_t fresh = CoOccurrenceIndex().MemoryUsage();
  CoOccurrenceIndex index;
  for (uint32_t i = 0; i < 100; ++i) {
    // Below the threshold from the start: every entry is the sweeper's to remove.
    ASSERT_TRUE(index.SetScore(NameOf(2 * i), NameOf(2 * i + 1), 1e-9).has_value());
    index.RestoreItemScore(NameOf(2 * i), 1e-9);
  }
  index.SweepSlice(std::chrono::seconds(1));
  ASSERT_EQ(index.GetStatistics().sweep_passes, 1U);
  EXPECT_EQ(Helper::LiveIds(index), 0U);
  EXPECT_EQ(index.MemoryUsage(), fresh);

  ASSERT_TRUE(index.SetScore("p", "q", 1.0).has_value());
  EXPECT_EQ(Helper::IdOf(index, "p"), std::optional<uint32_t>(0));
  EXPECT_FLOAT_EQ(index.GetScore("q", "p"), 1.0F);
  ExpectReferencesBalanced(index);
}

// ============================================================================
// Id stability within one operation
// ============================================================================

TEST(CoOccurrenceMemoryTest, RowDroppedAndRecreatedInOneTransitionKeepsItsId) {
  // Both recreation orders, so whichever order the dropped rows were freed in, one would swap ids.
  for (const bool y_first : {true, false}) {
    SCOPED_TRACE(y_first ? "y first" : "z first");
    CoOccurrenceIndex index;
    ASSERT_TRUE(index.SetScore("x", "y", 1.0).has_value());
    ASSERT_TRUE(index.SetScore("x", "z", 1.0).has_value());
    // Both edges fall below the threshold, so the transition drops every row before rebuilding them.
    index.ApplyDecay(1e-9, 1);
    const auto x_id = Helper::IdOf(index, "x");
    const auto y_id = Helper::IdOf(index, "y");
    const auto z_id = Helper::IdOf(index, "z");
    ASSERT_TRUE(x_id.has_value() && y_id.has_value() && z_id.has_value());

    const double now = index.GetDecayLog();
    StateTransition transition;
    transition.after = ItemState{"x", 10, 1000, now};
    const ItemState y{"y", 10, 1000, now};
    const ItemState z{"z", 10, 1000, now};
    transition.others = y_first ? std::vector<ItemState>{y, z} : std::vector<ItemState>{z, y};
    index.ApplyTransition(transition, {});

    EXPECT_EQ(Helper::IdOf(index, "x"), x_id);
    EXPECT_EQ(Helper::IdOf(index, "y"), y_id);
    EXPECT_EQ(Helper::IdOf(index, "z"), z_id);
    EXPECT_FLOAT_EQ(index.GetScore("x", "y"), 100.0F);
    EXPECT_FLOAT_EQ(index.GetScore("z", "x"), 100.0F);
    ExpectReferencesBalanced(index);
  }
}

// ============================================================================
// Ties order by name, never by id
// ============================================================================

TEST(CoOccurrenceMemoryTest, SimilarTiesOrderByName) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("x", "b", 5.0).has_value());
  ASSERT_TRUE(index.SetScore("x", "a", 5.0).has_value());
  ASSERT_LT(*Helper::IdOf(index, "b"), *Helper::IdOf(index, "a"));

  const auto first = index.GetSimilar("x", 1);
  ASSERT_EQ(first.size(), 1U);
  EXPECT_EQ(first[0].first, "a");
  const auto both = index.GetSimilar("x", 2);
  ASSERT_EQ(both.size(), 2U);
  EXPECT_EQ(both[0].first, "a");
  EXPECT_EQ(both[1].first, "b");
}

TEST(CoOccurrenceMemoryTest, TopItemTiesOrderByName) {
  CoOccurrenceIndex index;
  index.RestoreItemScore("b", 5.0);
  index.RestoreItemScore("a", 5.0);
  ASSERT_LT(*Helper::IdOf(index, "b"), *Helper::IdOf(index, "a"));

  const auto top = index.GetTopItems(2);
  ASSERT_EQ(top.size(), 2U);
  EXPECT_EQ(top[0].first, "a");
  EXPECT_EQ(top[1].first, "b");
  const auto first = index.GetTopItems(1);
  ASSERT_EQ(first.size(), 1U);
  EXPECT_EQ(first[0].first, "a");
}

TEST(CoOccurrenceMemoryTest, PruneVictimTiesOrderByName) {
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = 1;
  CoOccurrenceIndex index(config);
  ASSERT_TRUE(index.SetScore("x", "b", 5.0).has_value());
  ASSERT_TRUE(index.SetScore("x", "a", 5.0).has_value());
  ASSERT_LT(*Helper::IdOf(index, "b"), *Helper::IdOf(index, "a"));

  index.Prune();

  const auto neighbors = index.GetAllNeighbors("x");
  ASSERT_EQ(neighbors.size(), 1U);
  EXPECT_EQ(neighbors[0].first, "a");
  EXPECT_EQ(index.GetScore("b", "x"), 0.0F);
  ExpectReferencesBalanced(index);
  EXPECT_FALSE(Helper::IdOf(index, "b").has_value());
}

// With a cap of one, trimming a first drops a-c and keeps a-b, which trimming b then drops for b-d;
// trimming b first would leave a free to keep a-c. Rows must be visited by name, not by id.
TEST(CoOccurrenceMemoryTest, PruneVisitsRowsInNameOrder) {
  using Edges = std::vector<std::pair<std::string, std::string>>;
  const std::vector<std::pair<Edges, std::vector<double>>> orders = {
      {{{"a", "b"}, {"a", "c"}, {"b", "d"}}, {5.0, 4.0, 6.0}},
      {{{"b", "d"}, {"a", "c"}, {"a", "b"}}, {6.0, 4.0, 5.0}},
  };
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = 1;

  std::vector<Edges> results;
  for (const auto& [edges, scores] : orders) {
    CoOccurrenceIndex index(config);
    for (size_t i = 0; i < edges.size(); ++i) {
      ASSERT_TRUE(index.SetScore(edges[i].first, edges[i].second, scores[i]).has_value());
    }
    index.Prune();
    Edges remaining;
    for (const char* item : {"a", "b", "c", "d"}) {
      for (const auto& [neighbor, score] : index.GetAllNeighbors(item)) {
        remaining.emplace_back(item, neighbor);
      }
    }
    std::sort(remaining.begin(), remaining.end());
    results.push_back(std::move(remaining));
    ExpectReferencesBalanced(index);
  }

  // The two insertion orders assign different ids to the same names.
  EXPECT_EQ(results[0], results[1]);
  EXPECT_EQ(results[0], (Edges{{"b", "d"}, {"d", "b"}}));
}

}  // namespace
}  // namespace nvecd::events
