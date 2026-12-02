/**
 * @file event_store_memory_test.cpp
 * @brief Footprint of the event store's states and the item id references they hold
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../utils/heap_probe.h"
#include "config/config.h"
#include "events/event_store.h"

namespace nvecd::events {
namespace {

config::EventsConfig MakeConfig(uint32_t buffer_size, uint32_t max_contexts = 0, bool retract = false) {
  config::EventsConfig config;
  config.context_buffer_size = buffer_size;
  config.max_contexts = max_contexts;
  config.retract_on_evict = retract;
  config.dedup_cache_size = 0;
  return config;
}

ItemState MakeState(const std::string& item_id, int score, uint64_t timestamp) {
  ItemState state;
  state.item_id = item_id;
  state.score = score;
  state.timestamp = timestamp;
  return state;
}

EventStore::IngestResult Set(EventStore& store, const std::string& ctx, const std::string& item_id, int score,
                             uint64_t timestamp = 1000) {
  auto result = store.ApplyEvent(ctx, item_id, score, EventType::SET, timestamp, 0.0);
  if (!result) {
    ADD_FAILURE() << "event rejected: " << result.error().message();
    return {};
  }
  return *result;
}

std::vector<std::string> Names(const std::vector<ItemState>& states) {
  std::vector<std::string> names;
  names.reserve(states.size());
  for (const auto& state : states) {
    names.push_back(state.item_id);
  }
  return names;
}

/// Distinct item names held by any context of @p store.
size_t ReachableItemCount(const EventStore& store) {
  std::set<std::string> items;
  for (const auto& ctx : store.GetContextsByWriteRecency()) {
    for (const auto& state : store.GetStates(ctx)) {
      items.insert(state.item_id);
    }
  }
  return items.size();
}

void ExpectReferencesMatchStates(const EventStore& store, const char* where) {
  EXPECT_EQ(store.LiveItemIdCountForTest(), ReachableItemCount(store)) << where;
}

// ============================================================================
// Footprint
// ============================================================================

TEST(EventStoreMemoryTest, StatesCostAtMostFortyBytesEach) {
  if (!test::HeapProbeMeasuresThisBuild()) {
    GTEST_SKIP() << test::kHeapProbeSkipReason;
  }
  constexpr size_t kContexts = 10000;
  constexpr size_t kStatesPerContext = 50;
  constexpr size_t kItemPool = 1000;
  constexpr double kMaxBytesPerState = 40.0;

  const size_t before = test::HeapBytesInUse();
  auto store = std::make_unique<EventStore>(MakeConfig(static_cast<uint32_t>(kStatesPerContext)));
  for (size_t ctx = 0; ctx < kContexts; ++ctx) {
    const std::string ctx_name = "ctx" + std::to_string(ctx);
    for (size_t i = 0; i < kStatesPerContext; ++i) {
      // Distinct within a context, shared across contexts.
      const std::string item = "item" + std::to_string((ctx * 7 + i) % kItemPool);
      ASSERT_TRUE(store->RestoreState(ctx_name, MakeState(item, 50, 1000 + i)).has_value());
    }
  }
  const size_t after = test::HeapBytesInUse();
  ASSERT_GT(after, before);

  const auto growth = static_cast<double>(after - before);
  const double states = static_cast<double>(kContexts * kStatesPerContext);
  EXPECT_EQ(store->GetStatistics().stored_states, kContexts * kStatesPerContext);
  EXPECT_LE(growth / states, kMaxBytesPerState) << "heap growth " << growth << " bytes";

  const auto estimate = static_cast<double>(store->MemoryUsage());
  EXPECT_LE(std::abs(estimate - growth), 0.2 * growth) << "MemoryUsage " << estimate << " vs heap " << growth;
  EXPECT_EQ(store->LiveItemIdCountForTest(), kItemPool);
}

// ============================================================================
// One reference per state: every site that drops a state
// ============================================================================

TEST(EventStoreMemoryTest, BufferOverflowReleasesTheDroppedState) {
  EventStore store(MakeConfig(2));
  Set(store, "a", "x", 1);
  Set(store, "a", "y", 2);
  Set(store, "b", "y", 3);
  ExpectReferencesMatchStates(store, "filled");

  Set(store, "a", "z", 4);
  EXPECT_EQ(Names(store.GetStates("a")), (std::vector<std::string>{"y", "z"}));
  EXPECT_EQ(store.LiveItemIdCountForTest(), 2U);
  ExpectReferencesMatchStates(store, "x dropped");

  // y is still held by b after a drops it.
  Set(store, "a", "w", 5);
  EXPECT_EQ(Names(store.GetStates("a")), (std::vector<std::string>{"z", "w"}));
  ExpectReferencesMatchStates(store, "y dropped from a");
}

TEST(EventStoreMemoryTest, ContextEvictionReleasesTheEvictedStates) {
  for (const bool retract : {false, true}) {
    EventStore store(MakeConfig(4, 2, retract));
    Set(store, "a", "p", 1);
    Set(store, "a", "q", 2);
    Set(store, "b", "q", 3);
    Set(store, "b", "r", 4);
    ExpectReferencesMatchStates(store, "filled");

    const auto result = Set(store, "c", "s", 5);
    EXPECT_FALSE(store.HasContext("a"));
    if (retract) {
      EXPECT_EQ(Names(result.evicted_context), (std::vector<std::string>{"p", "q"}));
    } else {
      EXPECT_TRUE(result.evicted_context.empty());
    }
    EXPECT_EQ(store.LiveItemIdCountForTest(), 3U) << "retract " << retract;
    ExpectReferencesMatchStates(store, "a evicted");
  }
}

TEST(EventStoreMemoryTest, EnforceLimitsReleasesWhatItDrops) {
  EventStore store(MakeConfig(2, 2, true));
  for (const auto& [ctx, items] : std::vector<std::pair<std::string, std::vector<std::string>>>{
           {"ctx0", {"a", "b", "c"}}, {"ctx1", {"c", "d", "e"}}, {"ctx2", {"e", "f", "g"}}}) {
    for (const auto& item : items) {
      ASSERT_TRUE(store.RestoreState(ctx, MakeState(item, 10, 1000)).has_value());
    }
  }
  ExpectReferencesMatchStates(store, "restored");

  const auto evicted = store.EnforceLimits();
  ASSERT_EQ(evicted.size(), 3U);
  EXPECT_EQ(Names(evicted[0].states), (std::vector<std::string>{"a", "b", "c"}));
  EXPECT_EQ(Names(evicted[1].states), (std::vector<std::string>{"c", "d", "e"}));
  EXPECT_EQ(evicted[1].dropped, 1U);
  EXPECT_EQ(Names(evicted[2].states), (std::vector<std::string>{"e", "f", "g"}));
  EXPECT_EQ(Names(store.GetStates("ctx1")), (std::vector<std::string>{"d", "e"}));
  EXPECT_EQ(Names(store.GetStates("ctx2")), (std::vector<std::string>{"f", "g"}));
  EXPECT_EQ(store.LiveItemIdCountForTest(), 4U);
  ExpectReferencesMatchStates(store, "limits enforced");
}

TEST(EventStoreMemoryTest, RemoveContextReleasesItsStates) {
  EventStore store(MakeConfig(8));
  Set(store, "a", "x", 1);
  Set(store, "a", "y", 2);
  Set(store, "b", "y", 3);

  const auto removed = store.RemoveContext("a");
  ASSERT_TRUE(removed.has_value());
  EXPECT_EQ(Names(*removed), (std::vector<std::string>{"x", "y"}));
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U);
  ExpectReferencesMatchStates(store, "a removed");

  ASSERT_TRUE(store.RemoveContext("b").has_value());
  EXPECT_EQ(store.LiveItemIdCountForTest(), 0U);
}

TEST(EventStoreMemoryTest, ClearReleasesEverything) {
  EventStore store(MakeConfig(8));
  Set(store, "a", "x", 1);
  Set(store, "b", "y", 2);

  store.Clear();
  EXPECT_EQ(store.LiveItemIdCountForTest(), 0U);

  Set(store, "c", "y", 3);
  EXPECT_EQ(Names(store.GetStates("c")), (std::vector<std::string>{"y"}));
  ExpectReferencesMatchStates(store, "reused after clear");
}

TEST(EventStoreMemoryTest, SwapStateMovesTheReferencesWithTheStates) {
  EventStore live(MakeConfig(8));
  Set(live, "a", "x", 1);
  Set(live, "a", "y", 2);

  // Opposite assignment order, so the two stores give the same id to different names.
  EventStore staged(MakeConfig(8));
  Set(staged, "b", "z", 3);
  Set(staged, "b", "w", 4);
  Set(staged, "b", "x", 5);

  live.SwapState(staged);
  EXPECT_EQ(Names(live.GetStates("b")), (std::vector<std::string>{"z", "w", "x"}));
  EXPECT_EQ(Names(staged.GetStates("a")), (std::vector<std::string>{"x", "y"}));
  EXPECT_EQ(live.LiveItemIdCountForTest(), 3U);
  EXPECT_EQ(staged.LiveItemIdCountForTest(), 2U);
  ExpectReferencesMatchStates(live, "live after swap");
  ExpectReferencesMatchStates(staged, "staged after swap");

  // The swapped-in table resolves later events onto the existing states.
  const auto result = Set(live, "b", "w", 9);
  ASSERT_TRUE(result.transition.has_value());
  ASSERT_TRUE(result.transition->before.has_value());
  EXPECT_EQ(result.transition->before->item_id, "w");
  EXPECT_EQ(result.transition->before->score, 4);
  ExpectReferencesMatchStates(live, "event after swap");
}

TEST(EventStoreMemoryTest, ItemDeleteReleasesEveryPurgedState) {
  EventStore store(MakeConfig(8));
  Set(store, "a", "x", 1);
  Set(store, "a", "y", 2);
  Set(store, "b", "x", 3);

  const auto deletion = store.DeleteItem("x");
  EXPECT_EQ(deletion.states_removed, 2U);
  EXPECT_EQ(deletion.contexts_removed, 1U);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U);
  ExpectReferencesMatchStates(store, "x deleted");

  // An item no state holds is deleted without taking a reference.
  EXPECT_EQ(store.DeleteItem("never-seen").states_removed, 0U);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U);
}

TEST(EventStoreMemoryTest, OperationsThatStoreNothingLeaveNoReference) {
  EventStore store(MakeConfig(8));
  Set(store, "a", "x", 1);
  store.DeleteItem("gone");

  ASSERT_TRUE(store.PrepareEvent("a", "fresh", 5, EventType::SET, 1000).has_value());
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U) << "read path";

  EXPECT_TRUE(Set(store, "a", "gone", 5).deleted_item);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U) << "deleted item";

  EXPECT_TRUE(Set(store, "a", "x", 1).deduped);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U) << "no-op event";

  EXPECT_FALSE(store.RestoreState("a", MakeState("x", 9, 1000)).has_value());
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U) << "rejected restore";
  ExpectReferencesMatchStates(store, "after no-ops");
}

// ============================================================================
// Ids never leak into an ordering or swap names
// ============================================================================

TEST(EventStoreMemoryTest, OutputsDoNotDependOnIdAssignmentOrder) {
  // Each store first sees the names in a different order, so their ids disagree
  // with each other and, in `reversed`, with name order.
  EventStore forward(MakeConfig(3, 0, true));
  EventStore reversed(MakeConfig(3, 0, true));
  for (const char* item : {"a", "b", "c", "d"}) {
    Set(forward, std::string("anchor-") + item, item, 1);
  }
  for (const char* item : {"d", "c", "b", "a"}) {
    Set(reversed, std::string("anchor-") + item, item, 1);
  }

  for (EventStore* store : {&forward, &reversed}) {
    Set(*store, "ctx", "c", 10, 2000);
    Set(*store, "ctx", "a", 10, 2000);
    Set(*store, "ctx", "d", 10, 2000);
  }
  // Equal scores and timestamps: only the write order may decide.
  EXPECT_EQ(Names(forward.GetStates("ctx")), (std::vector<std::string>{"c", "a", "d"}));
  EXPECT_EQ(Names(reversed.GetStates("ctx")), (std::vector<std::string>{"c", "a", "d"}));

  const auto forward_result = Set(forward, "ctx", "b", 10, 2000);
  const auto reversed_result = Set(reversed, "ctx", "b", 10, 2000);
  ASSERT_TRUE(forward_result.transition.has_value());
  ASSERT_TRUE(reversed_result.transition.has_value());
  EXPECT_EQ(Names(forward_result.transition->others), (std::vector<std::string>{"a", "d"}));
  EXPECT_EQ(Names(reversed_result.transition->others), (std::vector<std::string>{"a", "d"}));
  ASSERT_TRUE(forward_result.transition->evicted.has_value());
  ASSERT_TRUE(reversed_result.transition->evicted.has_value());
  EXPECT_EQ(forward_result.transition->evicted->item_id, "c");
  EXPECT_EQ(reversed_result.transition->evicted->item_id, "c");

  for (const char* item : {"d", "b", "c"}) {
    forward.DeleteItem(item);
    reversed.DeleteItem(item);
  }
  EXPECT_EQ(forward.GetDeletedItems(), (std::vector<std::string>{"b", "c", "d"}));
  EXPECT_EQ(reversed.GetDeletedItems(), (std::vector<std::string>{"b", "c", "d"}));
}

TEST(EventStoreMemoryTest, StateDroppedAndRecreatedInOneEventKeepsItsName) {
  for (const bool retract : {false, true}) {
    // Evicting "a" drops the only references to "c" and "a" before "a" is stored again.
    EventStore store(MakeConfig(4, 1, retract));
    Set(store, "a", "c", 1);
    Set(store, "a", "a", 2);

    const auto result = Set(store, "b", "a", 7);
    ASSERT_TRUE(result.transition.has_value());
    EXPECT_FALSE(result.transition->before.has_value());
    EXPECT_EQ(result.transition->after.item_id, "a");
    EXPECT_EQ(Names(store.GetStates("b")), (std::vector<std::string>{"a"}));
    EXPECT_EQ(store.LiveItemIdCountForTest(), 1U);

    // A name seen after the drop gets its own id rather than the stored state's.
    Set(store, "b", "c", 3);
    const auto states = store.GetStates("b");
    ASSERT_EQ(states.size(), 2U);
    EXPECT_EQ(states[0].item_id, "a");
    EXPECT_EQ(states[0].score, 7);
    EXPECT_EQ(states[1].item_id, "c");
    EXPECT_EQ(states[1].score, 3);
    ExpectReferencesMatchStates(store, "after recreate");
  }
}

TEST(EventStoreMemoryTest, StateReplacedInPlaceKeepsItsName) {
  EventStore store(MakeConfig(1));
  Set(store, "ctx", "only", 5);

  // The replaced state held the only reference to its name.
  const auto result = Set(store, "ctx", "only", 9);
  ASSERT_TRUE(result.transition.has_value());
  ASSERT_TRUE(result.transition->before.has_value());
  EXPECT_EQ(result.transition->before->item_id, "only");
  EXPECT_EQ(result.transition->before->score, 5);

  const auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].item_id, "only");
  EXPECT_EQ(states[0].score, 9);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 1U);
}

}  // namespace
}  // namespace nvecd::events
