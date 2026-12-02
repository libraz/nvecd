/**
 * @file item_lifecycle_test.cpp
 * @brief Unit tests for item deletion and per-item popularity scores in the event layer
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"

namespace nvecd::events {
namespace {

using test::EventFeed;
using test::ExpectTopItems;
using test::SortedItemScores;

constexpr size_t kCapacity = kTopItemsCacheCapacity;

config::EventsConfig MakeConfig() {
  config::EventsConfig config;
  config.context_buffer_size = 8;
  config.dedup_window_sec = 60;
  config.dedup_cache_size = 128;
  return config;
}

std::vector<std::string> ItemIds(const std::vector<ItemState>& states) {
  std::vector<std::string> ids;
  ids.reserve(states.size());
  for (const auto& state : states) {
    ids.push_back(state.item_id);
  }
  return ids;
}

using Scores = std::vector<std::pair<std::string, double>>;

std::string ItemId(size_t index) {
  return "item" + std::to_string(index);
}

// Restores item0..item<count-1> with distinct scores step, 2*step, ...
void FillDistinct(CoOccurrenceIndex& index, size_t count, double step) {
  for (size_t i = 0; i < count; ++i) {
    index.RestoreItemScore(ItemId(i), step * static_cast<double>(i + 1));
  }
}

// The best count popularity scores by brute-force sort: score descending, then ascending id.
Scores ReferenceTop(const CoOccurrenceIndex& index, size_t count) {
  Scores all = SortedItemScores(index);
  if (all.size() > count) {
    all.resize(count);
  }
  return all;
}

void ExpectScoresNear(const Scores& actual, const Scores& expected) {
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(actual[i].first, expected[i].first) << "at " << i;
    EXPECT_NEAR(actual[i].second, expected[i].second, 1e-9 * expected[i].second) << "at " << i;
  }
}

TEST(ContextStateTest, ItemDeletePurgesTheStateFromEveryContext) {
  EventStore store(MakeConfig());
  ASSERT_TRUE(store.ApplyEvent("a", "x", 10, EventType::ADD, 1000, 0.0));
  ASSERT_TRUE(store.ApplyEvent("b", "x", 10, EventType::ADD, 1001, 0.0));
  ASSERT_TRUE(store.ApplyEvent("a", "y", 10, EventType::ADD, 1002, 0.0));
  ASSERT_TRUE(store.ApplyEvent("c", "y", 10, EventType::ADD, 1003, 0.0));
  ASSERT_TRUE(store.ApplyEvent("a", "x", 20, EventType::ADD, 1004, 0.0));
  ASSERT_EQ(ItemIds(store.GetStates("a")), (std::vector<std::string>{"y", "x"}));

  const auto deletion = store.DeleteItem("x");
  EXPECT_TRUE(deletion.newly_deleted);
  // One state per context that held the item.
  EXPECT_EQ(deletion.states_removed, 2U);
  EXPECT_EQ(deletion.contexts_removed, 1U);

  EXPECT_EQ(ItemIds(store.GetStates("a")), (std::vector<std::string>{"y"}));
  EXPECT_TRUE(store.GetStates("b").empty());
  EXPECT_FALSE(store.HasContext("b"));
  EXPECT_EQ(ItemIds(store.GetStates("c")), (std::vector<std::string>{"y"}));
  EXPECT_EQ(store.GetContextCount(), 2U);
  EXPECT_EQ(store.GetStatistics().stored_states, 2U);
  // The recency list loses the emptied context and keeps the others in order.
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"c", "a"}));
  EXPECT_TRUE(store.IsItemDeleted("x"));
  EXPECT_FALSE(store.IsItemDeleted("y"));

  const auto again = store.DeleteItem("x");
  EXPECT_FALSE(again.newly_deleted);
  EXPECT_EQ(again.states_removed, 0U);
  EXPECT_EQ(again.contexts_removed, 0U);
  EXPECT_EQ(store.GetDeletedItems(), (std::vector<std::string>{"x"}));
}

TEST(ContextStateTest, ItemDeleteThenContextRemovalLeavesNothingBehind) {
  EventFeed feed;
  feed.Apply("u", "x", 50);
  feed.Apply("u", "y", 40);
  feed.Apply("v", "x", 30);
  feed.Apply("v", "y", 20);
  ASSERT_EQ(feed.index.GetScore("x", "y"), 2600.0F);

  feed.store.DeleteItem("x");
  feed.index.RemoveItem("x");
  EXPECT_EQ(feed.index.GetScore("y", "x"), 0.0F);
  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"y", 60.0}}));

  // The purged states are not retracted again: the contexts only hold y now.
  ASSERT_TRUE(feed.RemoveContext("u"));
  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"y", 20.0}}));
  ASSERT_TRUE(feed.RemoveContext("v"));
  EXPECT_TRUE(feed.index.GetAllItemScores().empty());
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetItemScoreCount(), 0U);
}

TEST(ItemLifecycleTest, RemoveItemErasesRowReverseEdgesAndScore) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("x", "y", 5.0));
  ASSERT_TRUE(index.SetScore("x", "z", 3.0));
  ASSERT_TRUE(index.SetScore("y", "z", 2.0));
  ASSERT_TRUE(index.SetScore("x", "w", 1.0));
  index.RestoreItemScore("x", 40.0);
  index.RestoreItemScore("y", 10.0);
  const uint64_t generation = index.GetGeneration();

  EXPECT_TRUE(index.RemoveItem("x"));
  EXPECT_EQ(index.GetGeneration(), generation + 1);
  EXPECT_TRUE(index.GetAllNeighbors("x").empty());
  EXPECT_EQ(index.GetScore("y", "x"), 0.0F);
  EXPECT_EQ(index.GetScore("z", "x"), 0.0F);
  EXPECT_EQ(index.GetScore("y", "z"), 2.0F);
  // w had x as its only neighbour, so its row is gone too.
  EXPECT_TRUE(index.GetAllNeighbors("w").empty());
  EXPECT_EQ(index.GetItemCount(), 2U);
  EXPECT_EQ(index.GetAllItemScores(), (Scores{{"y", 10.0}}));

  EXPECT_FALSE(index.RemoveItem("x"));
  EXPECT_EQ(index.GetGeneration(), generation + 1);
}

TEST(ItemLifecycleTest, DeletedItemEventIsDroppedAndCounted) {
  EventStore store(MakeConfig());
  store.DeleteItem("x");

  auto prepared = store.PrepareEvent("ctx", "x", 10, EventType::ADD, 1000);
  ASSERT_TRUE(prepared);
  EXPECT_TRUE(prepared->deleted_item);
  EXPECT_FALSE(prepared->deduped);

  for (const EventType type : {EventType::ADD, EventType::SET, EventType::DEL}) {
    auto result = store.ApplyEvent("ctx", "x", 10, type, 1000, 0.0);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->deleted_item);
    EXPECT_FALSE(result->deduped);
    EXPECT_FALSE(result->transition.has_value());
  }
  auto replayed = store.ReplayEvent("ctx", Event("x", 10, 1001, EventType::ADD), 0.0);
  ASSERT_TRUE(replayed);
  EXPECT_TRUE(replayed->deleted_item);

  EXPECT_TRUE(store.GetStates("ctx").empty());
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 0U);
  EXPECT_EQ(stats.deduped_events, 0U);
  EXPECT_EQ(stats.deleted_item_events_dropped, 4U);
  EXPECT_EQ(stats.deleted_items, 1U);
  EXPECT_EQ(stats.active_contexts, 0U);
}

TEST(ItemLifecycleTest, DeletedItemEventLeavesTheDedupWindowUntouched) {
  EventStore store(MakeConfig());
  store.DeleteItem("x");
  const size_t before = store.MemoryUsage();

  ASSERT_TRUE(store.ApplyEvent("ctx", "x", 10, EventType::ADD, 1000, 0.0));
  ASSERT_TRUE(store.ApplyEvent("ctx", "x", 50, EventType::SET, 1000, 0.0));
  ASSERT_TRUE(store.ApplyEvent("ctx", "x", 0, EventType::DEL, 1000, 0.0));
  EXPECT_EQ(store.MemoryUsage(), before);

  // Control: the same event for a live item does populate the window and the context.
  ASSERT_TRUE(store.ApplyEvent("ctx", "y", 10, EventType::ADD, 1000, 0.0));
  EXPECT_GT(store.MemoryUsage(), before);
  auto retry = store.ApplyEvent("ctx", "y", 10, EventType::ADD, 1000, 0.0);
  ASSERT_TRUE(retry);
  EXPECT_TRUE(retry->deduped);
}

TEST(ItemLifecycleTest, ClearAndSwapStateCarryDeletedItems) {
  EventStore live(MakeConfig());
  live.DeleteItem("x");
  ASSERT_TRUE(live.ApplyEvent("ctx", "x", 10, EventType::ADD, 1000, 0.0));
  EventStore staged(MakeConfig());
  ASSERT_TRUE(staged.RestoreDeletedItem("z"));
  const size_t staged_memory_with_tombstone = staged.MemoryUsage();
  EXPECT_GT(staged_memory_with_tombstone, EventStore(MakeConfig()).MemoryUsage());

  live.SwapState(staged);
  EXPECT_EQ(live.GetDeletedItems(), (std::vector<std::string>{"z"}));
  EXPECT_EQ(live.GetStatistics().deleted_item_events_dropped, 0U);
  EXPECT_EQ(staged.GetDeletedItems(), (std::vector<std::string>{"x"}));
  EXPECT_EQ(staged.GetStatistics().deleted_item_events_dropped, 1U);

  live.Clear();
  EXPECT_TRUE(live.GetDeletedItems().empty());
  EXPECT_FALSE(live.IsItemDeleted("z"));
  EXPECT_EQ(live.GetStatistics().deleted_items, 0U);
  ASSERT_TRUE(live.ApplyEvent("ctx", "z", 10, EventType::ADD, 1000, 0.0));
  EXPECT_EQ(ItemIds(live.GetStates("ctx")), (std::vector<std::string>{"z"}));

  staged.Clear();
  EXPECT_EQ(staged.GetStatistics().deleted_item_events_dropped, 0U);

  auto invalid = staged.RestoreDeletedItem("");
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().message(), "ID cannot be empty");
}

TEST(ItemLifecycleTest, ItemScoreIsTheSumOfTheItemsStatesAcrossContexts) {
  EventFeed feed;
  const uint64_t generation = feed.index.GetGeneration();

  feed.Apply("u", "x", 10, EventType::ADD);
  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"x", 10.0}}));
  feed.Apply("u", "x", 80, EventType::SET);
  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"x", 80.0}}));
  feed.Apply("v", "x", 20, EventType::SET);
  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"x", 100.0}}));
  feed.Apply("u", "x", 0, EventType::DEL);
  feed.Apply("u", "y", 0, EventType::ADD);
  feed.Apply("w", "z", 7, EventType::ADD);

  EXPECT_EQ(feed.index.GetAllItemScores(), (Scores{{"x", 20.0}, {"z", 7.0}}));
  EXPECT_EQ(feed.index.GetItemScoreCount(), 2U);
  // No pair of positive states ever shared a context, so no edge changed.
  EXPECT_EQ(feed.index.GetGeneration(), generation);
}

TEST(ItemLifecycleTest, DecayScalesItemScoresAndDropsTiny) {
  CoOccurrenceIndex index;
  index.RestoreItemScore("x", 100.0);
  index.RestoreItemScore("y", 1.5e-6);

  index.ApplyDecay(0.5, 1000);
  ExpectScoresNear(index.GetAllItemScores(), (Scores{{"x", 50.0}}));

  index.ApplyDecay(1.5, 2000);  // invalid alpha is ignored
  ExpectScoresNear(index.GetAllItemScores(), (Scores{{"x", 50.0}}));
  EXPECT_EQ(index.GetLastDecayTime(), 1000U);

  index.ApplyDecay(0.0, 3000);
  EXPECT_TRUE(index.GetAllItemScores().empty());
  EXPECT_EQ(index.GetItemScoreCount(), 0U);
}

TEST(ItemLifecycleTest, PruningKeepsItemScores) {
  CoOccurrenceIndex::Config config;
  config.min_support = 10.0F;
  CoOccurrenceIndex index(config);
  ASSERT_TRUE(index.SetScore("x", "y", 5.0));
  index.RestoreItemScore("x", 30.0);

  index.Prune();
  EXPECT_TRUE(index.GetAllNeighbors("x").empty());
  EXPECT_EQ(index.GetItemCount(), 0U);
  EXPECT_EQ(index.GetAllItemScores(), (Scores{{"x", 30.0}}));

  // Decay takes the edge below min_support but popularity uses its own threshold.
  ASSERT_TRUE(index.SetScore("x", "y", 12.0));
  index.ApplyDecay(0.5, 1000);
  EXPECT_TRUE(index.GetAllNeighbors("x").empty());
  ExpectScoresNear(index.GetAllItemScores(), (Scores{{"x", 15.0}}));
}

TEST(ItemLifecycleTest, GetTopItemsOrdersByScoreThenId) {
  CoOccurrenceIndex index;
  index.RestoreItemScore("a", 5.0);
  index.RestoreItemScore("b", 9.0);
  index.RestoreItemScore("c", 5.0);
  index.RestoreItemScore("d", 1.0);

  EXPECT_EQ(index.GetTopItems(3), (Scores{{"b", 9.0}, {"a", 5.0}, {"c", 5.0}}));
  EXPECT_EQ(index.GetTopItems(2), (Scores{{"b", 9.0}, {"a", 5.0}}));
  EXPECT_EQ(index.GetTopItems(10), (Scores{{"b", 9.0}, {"a", 5.0}, {"c", 5.0}, {"d", 1.0}}));
  EXPECT_TRUE(index.GetTopItems(0).empty());
}

TEST(ItemLifecycleTest, WeightedNeighborSumsCoverEverySeedRow) {
  CoOccurrenceIndex index;
  ASSERT_TRUE(index.SetScore("s1", "a", 10.0));
  ASSERT_TRUE(index.SetScore("s1", "b", 4.0));
  ASSERT_TRUE(index.SetScore("s2", "a", 2.0));
  ASSERT_TRUE(index.SetScore("s2", "s1", 3.0));
  ASSERT_TRUE(index.SetScore("s2", "c", -1.0));
  const std::vector<SeedWeight> seeds{{"s1", 0.75}, {"s2", 0.25}, {"s3", 0.0}};

  const auto plain = index.GetWeightedNeighborSums(seeds, false);
  EXPECT_TRUE(plain.contributions.empty());
  ASSERT_EQ(plain.sums.size(), 4U);
  EXPECT_DOUBLE_EQ(plain.sums.at("a"), 0.75 * 10.0 + 0.25 * 2.0);
  EXPECT_DOUBLE_EQ(plain.sums.at("b"), 0.75 * 4.0);
  // Each seed is a neighbour of the other and is summed like any item.
  EXPECT_DOUBLE_EQ(plain.sums.at("s1"), 0.25 * 3.0);
  EXPECT_DOUBLE_EQ(plain.sums.at("s2"), 0.75 * 3.0);
  EXPECT_EQ(plain.sums.count("c"), 0U);

  const auto detailed = index.GetWeightedNeighborSums(seeds, true);
  EXPECT_EQ(detailed.sums, plain.sums);
  const auto& a_parts = detailed.contributions.at("a");
  ASSERT_EQ(a_parts.size(), 2U);
  EXPECT_EQ(a_parts[0].seed_id, "s1");
  EXPECT_DOUBLE_EQ(a_parts[0].value, 7.5);
  EXPECT_EQ(a_parts[1].seed_id, "s2");
  EXPECT_DOUBLE_EQ(a_parts[1].value, 0.5);
  EXPECT_EQ(detailed.contributions.count("c"), 0U);
}

TEST(ItemLifecycleTest, ConcurrentDeleteItemAndIngest) {
  constexpr int kWriters = 4;
  constexpr int kWritesPerWriter = 2000;
  constexpr int kContexts = 128;
  constexpr uint64_t kFirstTimestamp = 1000;
  const std::string target = "x";
  const std::vector<std::string> items{target, "y", "z"};
  EventStore store(MakeConfig());

  ASSERT_TRUE(store.ApplyEvent("before", target, 10, EventType::ADD, kFirstTimestamp, 0.0));
  ASSERT_TRUE(store.ApplyEvent("before", target, 20, EventType::ADD, kFirstTimestamp, 0.0));
  ASSERT_EQ(ItemIds(store.GetStates("before")), (std::vector<std::string>{target}));

  std::atomic<int> writers_started{0};
  std::atomic<bool> deletion_finished{false};
  std::atomic<bool> ingest_failed{false};
  std::vector<std::thread> writers;
  writers.reserve(kWriters);
  for (int writer = 0; writer < kWriters; ++writer) {
    writers.emplace_back([&, writer]() {
      for (int i = 0; i < kWritesPerWriter; ++i) {
        const std::string ctx = "ctx_" + std::to_string((i + writer) % kContexts);
        const auto& item = items[static_cast<size_t>(i) % items.size()];
        const auto timestamp = kFirstTimestamp + static_cast<uint64_t>(writer * kWritesPerWriter + i);
        if (!store.ApplyEvent(ctx, item, 10, EventType::ADD, timestamp, 0.0)) {
          ingest_failed.store(true);
        }
        if (i == 0) {
          writers_started.fetch_add(1);
          while (writers_started.load() != kWriters) {
            std::this_thread::yield();
          }
        }
      }

      // Attempt another target write even if all mixed writes finished first.
      while (!deletion_finished.load()) {
        std::this_thread::yield();
      }
      if (!store.ApplyEvent("after_" + std::to_string(writer), target, 10, EventType::ADD,
                            kFirstTimestamp + kWriters * kWritesPerWriter, 0.0)) {
        ingest_failed.store(true);
      }
    });
  }

  std::thread deleter([&]() {
    while (writers_started.load() != kWriters) {
      std::this_thread::yield();
    }
    store.DeleteItem(target);
    deletion_finished.store(true);
  });
  for (auto& writer : writers) {
    writer.join();
  }
  deleter.join();

  EXPECT_FALSE(ingest_failed.load());
  EXPECT_TRUE(store.IsItemDeleted(target));
  // Every writer's post-delete target write went through the dropped path.
  EXPECT_GE(store.GetStatistics().deleted_item_events_dropped, static_cast<uint64_t>(kWriters));
  EXPECT_TRUE(store.GetStates("before").empty());
  bool found_live_state = false;
  for (const auto& ctx : store.GetContextsByWriteRecency()) {
    for (const auto& state : store.GetStates(ctx)) {
      EXPECT_NE(state.item_id, target) << ctx;
      found_live_state |= state.item_id == "y" || state.item_id == "z";
    }
  }
  EXPECT_TRUE(found_live_state);
}

TEST(ItemLifecycleTest, TopItemsTrackChangesAcrossTheCachedBoundary) {
  EventFeed feed;
  CoOccurrenceIndex& index = feed.index;
  FillDistinct(index, kCapacity + 5, 10.0);  // item0..item4 sit below the cached worst, item5 = 60

  // An outsider climbs past the cached worst.
  index.RestoreItemScore("item0", 65.0);
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));

  // A cached item moves to the top.
  index.RestoreItemScore("item6", 200070.0);
  EXPECT_EQ(index.GetTopItems(1), (Scores{{"item6", 200070.0}}));
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));

  // A new item beats the cached worst; an outsider that rises but stays below changes nothing.
  feed.Apply("u", "fresh", 66);
  feed.Apply("u", "item1", 5, EventType::ADD);  // 25
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));
  EXPECT_EQ(index.GetTopItems(kCapacity + 6), ReferenceTop(index, kCapacity + 6));
}

TEST(ItemLifecycleTest, TopItemsRefillAfterRemoveItem) {
  CoOccurrenceIndex index;
  FillDistinct(index, kCapacity + 2, 10.0);  // item0 = 10 and item1 = 20 sit below the cache

  ASSERT_TRUE(index.RemoveItem(ItemId(kCapacity + 1)));  // the top, a cached item
  // Whether or not item1 took the freed slot, item0 rising to 11 stays behind it.
  index.RestoreItemScore("item0", 11.0);
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));

  ASSERT_TRUE(index.RemoveItem("item0"));  // an outsider
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));
}

TEST(ItemLifecycleTest, TopItemsBeyondTheCacheFallBackToTheScan) {
  CoOccurrenceIndex index;
  FillDistinct(index, kCapacity + 3, 1.0);

  EXPECT_EQ(index.GetTopItems(kCapacity + 2), ReferenceTop(index, kCapacity + 2));
  const auto everything = index.GetTopItems(kCapacity + 10);
  EXPECT_EQ(everything.size(), kCapacity + 3);
  EXPECT_EQ(everything, ReferenceTop(index, kCapacity + 3));
}

TEST(ItemLifecycleTest, TopItemsFollowRestoreItemScoreDecrease) {
  CoOccurrenceIndex index;
  FillDistinct(index, kCapacity + 1, 10.0);  // item0 = 10 sits below the cache

  // The top item drops below everything; item0 must take its place.
  index.RestoreItemScore(ItemId(kCapacity), 1.0);
  EXPECT_EQ(index.GetTopItems(1), (Scores{{ItemId(kCapacity - 1), 10.0 * static_cast<double>(kCapacity)}}));
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));

  // Restoring the outsider high brings it back to the top.
  index.RestoreItemScore(ItemId(kCapacity), 1e9);
  EXPECT_EQ(index.GetTopItems(kCapacity), ReferenceTop(index, kCapacity));

  // Below capacity a decrease reorders without losing anyone.
  CoOccurrenceIndex small;
  small.RestoreItemScore("a", 9.0);
  small.RestoreItemScore("b", 5.0);
  small.RestoreItemScore("a", 1.0);
  EXPECT_EQ(small.GetTopItems(2), (Scores{{"b", 5.0}, {"a", 1.0}}));
}

TEST(ItemLifecycleTest, ClearAndSwapStateCarryTopItems) {
  CoOccurrenceIndex live;
  live.RestoreItemScore("live_a", 3.0);
  live.RestoreItemScore("live_b", 2.0);
  CoOccurrenceIndex staged;
  staged.RestoreItemScore("staged_a", 9.0);
  staged.RestoreItemScore("staged_b", 1.0);
  staged.RestoreItemScore("staged_c", 5.0);

  live.SwapState(staged);
  EXPECT_EQ(live.GetTopItems(2), (Scores{{"staged_a", 9.0}, {"staged_c", 5.0}}));
  EXPECT_EQ(staged.GetTopItems(2), (Scores{{"live_a", 3.0}, {"live_b", 2.0}}));
  live.RestoreItemScore("staged_b", 11.0);
  EXPECT_EQ(live.GetTopItems(1), (Scores{{"staged_b", 11.0}}));

  live.Clear();
  EXPECT_TRUE(live.GetTopItems(1).empty());
  live.RestoreItemScore("fresh", 4.0);
  EXPECT_EQ(live.GetTopItems(1), (Scores{{"fresh", 4.0}}));
}

TEST(ItemLifecycleTest, SwapStateCarriesTheDecayPosition) {
  CoOccurrenceIndex live;
  CoOccurrenceIndex staged;
  staged.ApplyDecay(0.5, 4000);
  staged.RestoreItemScore("staged_a", 8.0);
  ASSERT_TRUE(staged.SetScore("staged_a", "staged_b", 6.0));
  const double staged_log = staged.GetDecayLog();
  ASSERT_GT(staged_log, 0.0);

  live.SwapState(staged);
  EXPECT_EQ(live.GetDecayLog(), staged_log);
  EXPECT_EQ(live.GetLastDecayTime(), 4000U);
  EXPECT_EQ(staged.GetDecayLog(), 0.0);
  EXPECT_EQ(staged.GetLastDecayTime(), 0U);
  // The values came with the position they are expressed at, so they read back unchanged.
  ExpectScoresNear(live.GetTopItems(1), (Scores{{"staged_a", 8.0}}));
  EXPECT_FLOAT_EQ(live.GetScore("staged_a", "staged_b"), 6.0F);
}

TEST(ItemLifecycleTest, TopItemsMatchFullSortReference) {
  constexpr size_t kUniverse = kCapacity + 300;
  constexpr size_t kContexts = 200;
  constexpr int kSteps = 20000;
  constexpr int kCheckEvery = 500;
  std::mt19937 rng(12345);
  std::uniform_int_distribution<size_t> pick(0, kUniverse - 1);
  std::uniform_int_distribution<size_t> pick_context(0, kContexts - 1);
  std::uniform_int_distribution<int> event_score(1, 100);
  std::uniform_real_distribution<double> restored(0.5, 2000.0);
  std::uniform_int_distribution<int> operation(0, 999);

  EventFeed feed;
  CoOccurrenceIndex& index = feed.index;
  for (size_t i = 0; i < kCapacity + 50; ++i) {
    index.RestoreItemScore(ItemId(i), restored(rng));
  }

  // Phases with and without removals alternate, so the item count swings about 100 across the
  // capacity and crosses it downward through removals and upward through ingest in every pair.
  constexpr int kPhaseSteps = 4000;
  // Scaled to the universe so removals outpace first-time ingest by the same margin at any capacity.
  constexpr int kRemovalPerMille = static_cast<int>(600000 / kUniverse);
  constexpr int kMinChecksPerSide = 5;
  const std::vector<size_t> counts{1, kCapacity / 2, kCapacity, kCapacity + 1};
  int checks_above = 0;
  int checks_at_or_below = 0;
  for (int step = 0; step < kSteps; ++step) {
    const int removal_share = (step / kPhaseSteps) % 2 == 0 ? kRemovalPerMille : 0;
    const int kind = operation(rng);
    if (kind < removal_share) {
      index.RemoveItem(ItemId(pick(rng)));
    } else if (kind < removal_share + 2) {
      index.ApplyDecay(0.9, static_cast<uint64_t>(step));
    } else if (kind % 9 == 0) {
      index.RestoreItemScore(ItemId(pick(rng)), restored(rng));
    } else {
      // Raises, lowers and clears alike: the state decides what the event does to the popularity.
      const std::string ctx = "ctx" + std::to_string(pick_context(rng));
      feed.Apply(ctx, ItemId(pick(rng)), event_score(rng), kind % 2 == 0 ? EventType::SET : EventType::ADD,
                 static_cast<uint64_t>(step));
    }

    if (step % kCheckEvery == kCheckEvery - 1) {
      if (index.GetAllItemScores().size() > kCapacity) {
        ++checks_above;
      } else {
        ++checks_at_or_below;
      }
      const Scores sorted = SortedItemScores(index);
      for (const size_t count : counts) {
        SCOPED_TRACE("step " + std::to_string(step) + ", count " + std::to_string(count));
        ExpectTopItems(index.GetTopItems(count), sorted, count);
      }
    }
  }
  // Both sides of the cache boundary must have been compared, not just one.
  EXPECT_GE(checks_above, kMinChecksPerSide);
  EXPECT_GE(checks_at_or_below, kMinChecksPerSide);
}

}  // namespace
}  // namespace nvecd::events
