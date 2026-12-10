/**
 * @file event_store_test.cpp
 * @brief Unit tests for EventStore
 */

#include "events/event_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/index_ingest.h"

namespace nvecd::events {
namespace {

// Helper to create default config
config::EventsConfig MakeConfig(uint32_t buffer_size = 50) {
  config::EventsConfig config;
  config.context_buffer_size = buffer_size;
  config.decay_interval_sec = 3600;
  config.decay_factor = 0.99;
  return config;
}

// Config without the ADD dedup window, so only the state decides what an event does.
config::EventsConfig MakeStateConfig(uint32_t buffer_size = 50) {
  auto config = MakeConfig(buffer_size);
  config.dedup_cache_size = 0;
  return config;
}

utils::Expected<EventStore::IngestResult, utils::Error> Apply(EventStore& store, const std::string& ctx,
                                                              const std::string& item_id, int score,
                                                              EventType type = EventType::ADD, uint64_t timestamp = 0,
                                                              double decay_log = 0.0) {
  return store.ApplyEvent(ctx, item_id, score, type, timestamp, decay_log);
}

std::vector<std::string> ItemIds(const std::vector<ItemState>& states) {
  std::vector<std::string> ids;
  ids.reserve(states.size());
  for (const auto& state : states) {
    ids.push_back(state.item_id);
  }
  return ids;
}

ItemState MakeState(const std::string& item_id, int score, uint64_t timestamp, double decay_log = 0.0) {
  ItemState state;
  state.item_id = item_id;
  state.score = score;
  state.timestamp = timestamp;
  state.decay_log = decay_log;
  return state;
}

// ============================================================================
// Basic Operations
// ============================================================================

TEST(EventStoreTest, ConstructEmpty) {
  auto config = MakeConfig();
  EventStore store(config);

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
  EXPECT_TRUE(store.GetContextsByWriteRecency().empty());
}

TEST(EventStoreTest, ApplySingleEvent) {
  auto config = MakeConfig();
  EventStore store(config);

  auto result = Apply(store, "user1", "item1", 10);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_FALSE(result->deduped);
  EXPECT_FALSE(result->deleted_item);
  ASSERT_TRUE(result->transition.has_value());

  EXPECT_EQ(store.GetContextCount(), 1);
  EXPECT_EQ(store.GetTotalEventCount(), 1);
  EXPECT_TRUE(store.HasContext("user1"));

  auto states = store.GetStates("user1");
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].item_id, "item1");
  EXPECT_EQ(states[0].score, 10);
  // Timestamp 0 resolves to the current time.
  EXPECT_GT(states[0].timestamp, 0);
}

TEST(EventStoreTest, ApplyMultipleEventsToSameContext) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "item1", 10).has_value());
  ASSERT_TRUE(Apply(store, "user1", "item2", 20).has_value());
  ASSERT_TRUE(Apply(store, "user1", "item3", 30).has_value());

  EXPECT_EQ(store.GetContextCount(), 1);
  EXPECT_EQ(store.GetTotalEventCount(), 3);
  EXPECT_EQ(ItemIds(store.GetStates("user1")), (std::vector<std::string>{"item1", "item2", "item3"}));
}

TEST(EventStoreTest, ApplyEventsToMultipleContexts) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "item1", 10).has_value());
  ASSERT_TRUE(Apply(store, "user2", "item2", 20).has_value());
  ASSERT_TRUE(Apply(store, "user3", "item3", 30).has_value());

  EXPECT_EQ(store.GetContextCount(), 3);
  EXPECT_EQ(store.GetTotalEventCount(), 3);
  EXPECT_EQ(store.GetContextsByWriteRecency().size(), 3);
  EXPECT_EQ(ItemIds(store.GetStates("user1")), (std::vector<std::string>{"item1"}));
  EXPECT_EQ(ItemIds(store.GetStates("user2")), (std::vector<std::string>{"item2"}));
}

// ============================================================================
// Validation
// ============================================================================

TEST(EventStoreTest, EmptyContext) {
  auto config = MakeConfig();
  EventStore store(config);

  auto result = Apply(store, "", "item1", 10);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), utils::ErrorCode::kInvalidArgument);
  EXPECT_NE(result.error().message().find("Context"), std::string::npos);

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
}

TEST(EventStoreTest, EmptyId) {
  auto config = MakeConfig();
  EventStore store(config);

  auto result = Apply(store, "user1", "", 10);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), utils::ErrorCode::kInvalidArgument);
  EXPECT_NE(result.error().message().find("ID"), std::string::npos);

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
}

TEST(EventStoreTest, ScoreOutsideRangeRejected) {
  auto config = MakeConfig();
  EventStore store(config);

  for (const int score : {-5, -1, 101, 1000000}) {
    for (const auto type : {EventType::ADD, EventType::SET}) {
      auto result = Apply(store, "user1", "item1", score, type);
      ASSERT_FALSE(result.has_value()) << score;
      EXPECT_EQ(result.error().code(), utils::ErrorCode::kEventInvalidScore) << score;
    }
  }
  EXPECT_EQ(store.GetContextCount(), 0);
}

TEST(EventStoreTest, RangeBoundsAccepted) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "low", 0, EventType::SET).has_value());
  ASSERT_TRUE(Apply(store, "user1", "high", 100, EventType::SET).has_value());

  auto states = store.GetStates("user1");
  ASSERT_EQ(states.size(), 2);
  EXPECT_EQ(states[0].score, 0);
  EXPECT_EQ(states[1].score, 100);
}

TEST(EventStoreTest, DelIgnoresItsScoreArgument) {
  EventStore store(MakeStateConfig());

  ASSERT_TRUE(Apply(store, "user1", "item1", 40, EventType::SET, 1000).has_value());
  auto result = Apply(store, "user1", "item1", 77, EventType::DEL, 1000);
  ASSERT_TRUE(result.has_value()) << result.error().message();

  auto states = store.GetStates("user1");
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].score, 0);
}

// ============================================================================
// Query Operations
// ============================================================================

TEST(EventStoreTest, GetStatesNonexistentContext) {
  auto config = MakeConfig();
  EventStore store(config);

  EXPECT_TRUE(store.GetStates("nonexistent").empty());
  EXPECT_FALSE(store.HasContext("nonexistent"));
}

TEST(EventStoreTest, ContextsAreOrderedLeastRecentlyWrittenFirst) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "item1", 10).has_value());
  ASSERT_TRUE(Apply(store, "user2", "item2", 20).has_value());
  ASSERT_TRUE(Apply(store, "user3", "item3", 30).has_value());
  ASSERT_TRUE(Apply(store, "user1", "item4", 40).has_value());

  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"user2", "user3", "user1"}));
}

// A snapshot writes contexts in GetContextsByWriteRecency() order, so restoring
// them in that order has to keep the same context next in line for eviction.
TEST(EventStoreTest, RestoringContextsInSerializedOrderKeepsEvictionOrder) {
  auto config = MakeConfig();
  config.max_contexts = 3;
  EventStore original(config);
  ASSERT_TRUE(Apply(original, "a", "item1", 10).has_value());
  ASSERT_TRUE(Apply(original, "b", "item2", 20).has_value());
  ASSERT_TRUE(Apply(original, "c", "item3", 30).has_value());
  ASSERT_TRUE(Apply(original, "a", "item4", 40).has_value());  // "b" is now the oldest

  EventStore restored(config);
  for (const auto& ctx : original.GetContextsByWriteRecency()) {
    for (const auto& state : original.GetStates(ctx)) {
      ASSERT_TRUE(restored.RestoreState(ctx, state).has_value());
    }
  }
  ASSERT_TRUE(Apply(restored, "d", "item5", 50).has_value());

  EXPECT_FALSE(restored.HasContext("b"));
  EXPECT_TRUE(restored.HasContext("a"));
  EXPECT_TRUE(restored.HasContext("c"));
}

// ============================================================================
// Clear Operations
// ============================================================================

TEST(EventStoreTest, ClearEmpty) {
  auto config = MakeConfig();
  EventStore store(config);

  store.Clear();

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
}

TEST(EventStoreTest, ClearWithData) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "item1", 10).has_value());
  ASSERT_TRUE(Apply(store, "user2", "item2", 20).has_value());

  EXPECT_EQ(store.GetContextCount(), 2);
  EXPECT_EQ(store.GetTotalEventCount(), 2);

  store.Clear();

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
  EXPECT_TRUE(store.GetContextsByWriteRecency().empty());
  EXPECT_TRUE(store.GetStates("user1").empty());
}

TEST(EventStoreTest, ReuseAfterClear) {
  auto config = MakeConfig();
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "user1", "item1", 10).has_value());
  store.Clear();

  ASSERT_TRUE(Apply(store, "user2", "item2", 20).has_value());

  EXPECT_EQ(store.GetContextCount(), 1);
  EXPECT_EQ(store.GetTotalEventCount(), 1);
  EXPECT_EQ(ItemIds(store.GetStates("user2")), (std::vector<std::string>{"item2"}));
}

// ============================================================================
// Concurrency Tests
// ============================================================================

TEST(EventStoreTest, ConcurrentWrites) {
  auto config = MakeConfig();
  EventStore store(config);

  constexpr int num_threads = 10;
  constexpr int events_per_thread = 100;

  std::vector<std::thread> threads;
  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back([&store, t]() {
      std::string ctx = "user" + std::to_string(t);
      for (int i = 0; i < events_per_thread; ++i) {
        auto result = Apply(store, ctx, "item" + std::to_string(i), i);
        EXPECT_TRUE(result.has_value());
      }
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }

  // Every event creates a state for a new item, so every one counts.
  EXPECT_EQ(store.GetContextCount(), num_threads);
  EXPECT_EQ(store.GetTotalEventCount(), num_threads * events_per_thread);
  EXPECT_EQ(store.GetStatistics().stored_states, static_cast<size_t>(num_threads) * config.context_buffer_size);
}

TEST(EventStoreTest, ConcurrentReadsAndWrites) {
  auto config = MakeConfig();
  EventStore store(config);

  // Add initial data
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(Apply(store, "user1", "item" + std::to_string(i), i).has_value());
  }

  std::atomic<bool> stop{false};
  std::atomic<int> read_count{0};

  // Writer thread
  std::thread writer([&store, &stop]() {
    int counter = 100;
    while (!stop.load()) {
      // Keep the score within the valid [0, 100] range while item IDs stay unique.
      Apply(store, "user1", "item" + std::to_string(counter), counter % 101);
      ++counter;
      std::this_thread::sleep_for(std::chrono::microseconds(10));
    }
  });

  // Reader threads
  std::vector<std::thread> readers;
  for (int i = 0; i < 5; ++i) {
    readers.emplace_back([&store, &stop, &read_count]() {
      while (!stop.load()) {
        auto states = store.GetStates("user1");
        EXPECT_GT(states.size(), 0);
        read_count.fetch_add(1);
      }
    });
  }

  // Run for a short time
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop.store(true);

  writer.join();
  for (auto& reader : readers) {
    reader.join();
  }

  EXPECT_GT(read_count.load(), 0);
}

// ============================================================================
// Edge Cases
// ============================================================================

TEST(EventStoreTest, VeryLongStrings) {
  auto config = MakeConfig();
  EventStore store(config);

  std::string long_ctx(10000, 'a');
  std::string long_id(10000, 'b');

  auto result = Apply(store, long_ctx, long_id, 10);
  ASSERT_TRUE(result.has_value());

  auto states = store.GetStates(long_ctx);
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].item_id, long_id);
}

TEST(EventStoreTest, SpecialCharacters) {
  auto config = MakeConfig();
  EventStore store(config);

  std::string special_ctx = "user@#$%^&*()";
  std::string special_id = "item:42/\xE3\x81\x82";

  auto result = Apply(store, special_ctx, special_id, 10);
  ASSERT_TRUE(result.has_value()) << result.error().message();

  auto states = store.GetStates(special_ctx);
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].item_id, special_id);
}

TEST(EventStoreTest, FramingBreakingIdentifiersRejected) {
  auto config = MakeConfig();
  EventStore store(config);

  // Ids are written unescaped into the count-framed response, so an id able to
  // carry a newline or a space lets one surface corrupt another's framing.
  const std::vector<std::string> framing_breaking_ids = {"item\n", "item\r\nOK", "item id", "item\t2",
                                                         std::string("item\0x", 6)};
  for (const std::string& id : framing_breaking_ids) {
    auto result = Apply(store, "user1", id, 10);
    EXPECT_FALSE(result.has_value()) << "accepted id: " << id;
    EXPECT_FALSE(store.RestoreState("user1", MakeState(id, 10, 1000)).has_value()) << "restored id: " << id;
  }
  for (const std::string& ctx : {std::string("user\n1"), std::string("user 1")}) {
    auto result = Apply(store, ctx, "item1", 10);
    EXPECT_FALSE(result.has_value()) << "accepted ctx: " << ctx;
    EXPECT_FALSE(store.RestoreState(ctx, MakeState("item1", 10, 1000)).has_value()) << "restored ctx: " << ctx;
  }

  EXPECT_EQ(store.GetContextCount(), 0);
  EXPECT_EQ(store.GetTotalEventCount(), 0);
}

// ============================================================================
// Live / Restore Validation Symmetry
// ============================================================================

// One candidate event in the exact form it would be logged. A row is either
// accepted by both paths or rejected by both: the restore path may keep score
// values, types and timestamps verbatim, but it is not exempt from the
// invariants those values have to satisfy.
struct StoredFormCase {
  const char* name;
  std::string ctx;
  Event event;
  bool storable;
};

std::vector<StoredFormCase> StoredFormCases() {
  return {
      {"add lower bound", "user1", Event("item1", 0, 1000, EventType::ADD), true},
      {"add upper bound", "user1", Event("item2", 100, 1001, EventType::ADD), true},
      {"set mid range", "user1", Event("item3", 50, 1002, EventType::SET), true},
      {"del zero score", "user1", Event("item4", 0, 1003, EventType::DEL), true},
      {"add above range", "user1", Event("item5", 101, 1004, EventType::ADD), false},
      {"add negative score", "user1", Event("item6", -1, 1005, EventType::ADD), false},
      {"set far above range", "user1", Event("item7", 1000000, 1006, EventType::SET), false},
      {"del sentinel score", "user1", Event("item8", -1, 1007, EventType::DEL), false},
      {"del weighted score", "user1", Event("item9", 5, 1008, EventType::DEL), false},
      {"empty context", "", Event("item10", 10, 1009, EventType::ADD), false},
      {"empty id", "user1", Event("", 10, 1010, EventType::ADD), false},
      {"id with newline", "user1", Event("item\n11", 10, 1011, EventType::ADD), false},
      {"id with space", "user1", Event("item 12", 10, 1012, EventType::ADD), false},
      {"context with carriage return", "user\r1", Event("item13", 10, 1013, EventType::ADD), false},
  };
}

TEST(EventStoreTest, RestoreAndReplayRejectEverythingTheLivePathRejects) {
  for (const auto& test_case : StoredFormCases()) {
    auto config = MakeConfig();
    EventStore restored_store(config);
    EventStore replayed_store(config);

    auto restored = restored_store.RestoreLegacyEvent(test_case.ctx, test_case.event);
    auto replayed = replayed_store.ReplayEvent(test_case.ctx, test_case.event, 0.0);
    EXPECT_EQ(restored.has_value(), test_case.storable) << test_case.name;
    EXPECT_EQ(replayed.has_value(), test_case.storable) << test_case.name;
    for (const EventStore* store : {&restored_store, &replayed_store}) {
      if (!test_case.storable) {
        EXPECT_EQ(store->GetContextCount(), 0U) << test_case.name;
        continue;
      }
      // The item is new to the context, so every verb leaves the event's score and timestamp.
      auto states = store->GetStates(test_case.ctx);
      ASSERT_EQ(states.size(), 1U) << test_case.name;
      EXPECT_EQ(states[0].item_id, test_case.event.item_id) << test_case.name;
      EXPECT_EQ(states[0].score, test_case.event.score) << test_case.name;
      EXPECT_EQ(states[0].timestamp, test_case.event.timestamp) << test_case.name;
    }
  }
}

TEST(EventStoreTest, LivePathStoresExactlyTheFormsTheRestorePathAccepts) {
  for (const auto& test_case : StoredFormCases()) {
    auto config = MakeConfig();
    EventStore store(config);

    auto live = Apply(store, test_case.ctx, test_case.event.item_id, test_case.event.score, test_case.event.type,
                      test_case.event.timestamp);
    if (test_case.storable) {
      ASSERT_TRUE(live.has_value()) << test_case.name << ": " << live.error().message();
      auto states = store.GetStates(test_case.ctx);
      ASSERT_EQ(states.size(), 1U) << test_case.name;
      EXPECT_EQ(states[0].score, test_case.event.score) << test_case.name;
      EXPECT_EQ(states[0].timestamp, test_case.event.timestamp) << test_case.name;
      continue;
    }

    // A non-storable row is either refused outright or normalized into a
    // different, storable form (a DEL always stores score 0). What must never
    // happen is the row reaching a context in the form the restore path refuses.
    if (live.has_value()) {
      EXPECT_EQ(test_case.event.type, EventType::DEL) << test_case.name;
      auto states = store.GetStates(test_case.ctx);
      ASSERT_EQ(states.size(), 1U) << test_case.name;
      EXPECT_EQ(states[0].score, 0) << test_case.name;
    } else {
      EXPECT_EQ(store.GetContextCount(), 0U) << test_case.name;
    }
  }
}

TEST(EventStoreTest, PrepareEventAgreesWithTheStoredForm) {
  for (const auto& test_case : StoredFormCases()) {
    auto config = MakeConfig();
    EventStore store(config);

    auto prepared = store.PrepareEvent(test_case.ctx, test_case.event.item_id, test_case.event.score,
                                       test_case.event.type, test_case.event.timestamp);
    auto live = Apply(store, test_case.ctx, test_case.event.item_id, test_case.event.score, test_case.event.type,
                      test_case.event.timestamp);
    ASSERT_EQ(prepared.has_value(), live.has_value()) << test_case.name;
    if (prepared) {
      auto replay_check = store.ReplayEvent("preview", prepared->event, 0.0);
      EXPECT_TRUE(replay_check.has_value()) << test_case.name << ": " << replay_check.error().message();
    }
  }
}

TEST(EventStoreTest, InvalidEventTypesAreRejectedByEveryIngestionPath) {
  auto config = MakeConfig();
  config.dedup_window_sec = 60;
  config.dedup_cache_size = 100;
  EventStore store(config);
  for (const auto raw_type : {3U, 255U}) {
    const auto invalid_type = static_cast<EventType>(raw_type);
    const Event invalid_event("item", 42, 1000, invalid_type);

    EXPECT_FALSE(EventValidator::Validate("ctx", invalid_event)) << raw_type;
    EXPECT_FALSE(store.PrepareEvent("ctx", "item", 42, invalid_type, 1000)) << raw_type;
    EXPECT_FALSE(Apply(store, "ctx", "item", 42, invalid_type, 1000)) << raw_type;
    EXPECT_FALSE(store.ReplayEvent("ctx", invalid_event, 0.0)) << raw_type;
    EXPECT_FALSE(store.RestoreLegacyEvent("ctx", invalid_event)) << raw_type;
  }

  EXPECT_TRUE(store.GetStates("ctx").empty());
  EXPECT_EQ(store.GetStatistics().total_events, 0U);
  EXPECT_EQ(store.GetStatistics().deduped_events, 0U);

  // A rejected enum must not seed any state that changes a later valid write.
  auto valid = Apply(store, "ctx", "item", 42, EventType::ADD, 1001);
  ASSERT_TRUE(valid);
  EXPECT_FALSE(valid->deduped);
}

// ============================================================================
// State Transitions
// ============================================================================

TEST(ContextStateTest, AddAccumulatesAndSaturatesAtTheMaximum) {
  EventStore store(MakeStateConfig());

  auto first = Apply(store, "ctx", "item", 60, EventType::ADD, 1000);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(first->transition.has_value());
  EXPECT_FALSE(first->transition->before.has_value());
  EXPECT_EQ(first->transition->after.score, 60);

  auto second = Apply(store, "ctx", "item", 30, EventType::ADD, 1001);
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(second->transition.has_value());
  ASSERT_TRUE(second->transition->before.has_value());
  EXPECT_EQ(second->transition->before->score, 60);
  EXPECT_EQ(second->transition->after.score, 90);

  auto third = Apply(store, "ctx", "item", 30, EventType::ADD, 1002);
  ASSERT_TRUE(third.has_value());
  ASSERT_TRUE(third->transition.has_value());
  EXPECT_EQ(third->transition->after.score, kMaxStateScore);

  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].score, 100);
  EXPECT_EQ(states[0].timestamp, 1002U);
  EXPECT_EQ(store.GetTotalEventCount(), 3U);
}

TEST(ContextStateTest, SetOverwritesAndDelZeroesWhileTheStateStays) {
  EventStore store(MakeStateConfig());

  ASSERT_TRUE(Apply(store, "ctx", "item", 80, EventType::SET, 1000).has_value());
  auto lowered = Apply(store, "ctx", "item", 25, EventType::SET, 1000);
  ASSERT_TRUE(lowered.has_value());
  ASSERT_TRUE(lowered->transition.has_value());
  EXPECT_EQ(lowered->transition->before->score, 80);
  EXPECT_EQ(lowered->transition->after.score, 25);

  auto deleted = Apply(store, "ctx", "item", 0, EventType::DEL, 1000);
  ASSERT_TRUE(deleted.has_value());
  ASSERT_TRUE(deleted->transition.has_value());
  EXPECT_EQ(deleted->transition->after.score, 0);

  // The state survives with score 0, so the item still counts as seen.
  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].item_id, "item");
  EXPECT_EQ(states[0].score, 0);
  EXPECT_TRUE(store.HasContext("ctx"));
}

TEST(ContextStateTest, TimestampIsTheMaxOfTheStateAndTheEvent) {
  EventStore store(MakeStateConfig());

  ASSERT_TRUE(Apply(store, "ctx", "item", 10, EventType::SET, 1000).has_value());

  // A SET older than the state changes nothing, so it neither overwrites the score nor moves the timestamp.
  auto late = Apply(store, "ctx", "item", 20, EventType::SET, 500);
  ASSERT_TRUE(late.has_value());
  EXPECT_TRUE(late->deduped);
  EXPECT_FALSE(late->transition.has_value());

  auto newer = Apply(store, "ctx", "item", 30, EventType::SET, 2000);
  ASSERT_TRUE(newer.has_value());
  ASSERT_TRUE(newer->transition.has_value());
  EXPECT_EQ(newer->transition->after.timestamp, 2000U);

  auto late_add = Apply(store, "ctx", "item", 5, EventType::ADD, 1);
  ASSERT_TRUE(late_add.has_value());
  ASSERT_TRUE(late_add->transition.has_value());
  EXPECT_EQ(late_add->transition->after.score, 35);
  EXPECT_EQ(late_add->transition->after.timestamp, 2000U);
}

TEST(ContextStateTest, EventThatChangesNothingIsDedupedAndNotStored) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "full", 100, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "zero", 0, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "mid", 40, EventType::SET, 1000).has_value());
  const auto before = store.GetStates("ctx");
  const uint64_t total_before = store.GetTotalEventCount();

  struct NoOp {
    const char* name;
    const char* item;
    int score;
    EventType type;
    uint64_t timestamp;
  };
  const std::vector<NoOp> no_ops = {
      {"same SET, same timestamp", "mid", 40, EventType::SET, 1000},
      {"same SET, older timestamp", "mid", 40, EventType::SET, 900},
      {"ADD 0, same timestamp", "mid", 0, EventType::ADD, 1000},
      {"ADD onto a saturated state", "full", 5, EventType::ADD, 1000},
      {"DEL of a score-0 state", "zero", 0, EventType::DEL, 1000},
      {"SET 0 of a score-0 state, older timestamp", "zero", 0, EventType::SET, 1},
  };
  for (const auto& no_op : no_ops) {
    const auto prepared = store.PrepareEvent("ctx", no_op.item, no_op.score, no_op.type, no_op.timestamp);
    ASSERT_TRUE(prepared.has_value()) << no_op.name;
    EXPECT_TRUE(prepared->deduped) << no_op.name;

    const auto result = Apply(store, "ctx", no_op.item, no_op.score, no_op.type, no_op.timestamp);
    ASSERT_TRUE(result.has_value()) << no_op.name;
    EXPECT_TRUE(result->deduped) << no_op.name;
    EXPECT_FALSE(result->transition.has_value()) << no_op.name;
  }

  const auto after = store.GetStates("ctx");
  ASSERT_EQ(after.size(), before.size());
  for (size_t i = 0; i < after.size(); ++i) {
    EXPECT_EQ(after[i].item_id, before[i].item_id);
    EXPECT_EQ(after[i].score, before[i].score);
    EXPECT_EQ(after[i].timestamp, before[i].timestamp);
  }
  EXPECT_EQ(store.GetTotalEventCount(), total_before);
  EXPECT_EQ(store.GetStatistics().deduped_events, no_ops.size());
}

TEST(ContextStateTest, EventThatChangesNothingDoesNotTouchContextRecency) {
  auto config = MakeStateConfig();
  config.max_contexts = 2;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "first", "item", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "second", "item", 10, EventType::SET, 1000).has_value());

  auto repeat = Apply(store, "first", "item", 10, EventType::SET, 1000);
  ASSERT_TRUE(repeat.has_value());
  ASSERT_TRUE(repeat->deduped);
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"first", "second"}));

  // "first" is still the least recently written, so it is the one evicted.
  ASSERT_TRUE(Apply(store, "third", "item", 10, EventType::SET, 1000).has_value());
  EXPECT_FALSE(store.HasContext("first"));
  EXPECT_TRUE(store.HasContext("second"));
}

TEST(ContextStateTest, FirstEventForAnItemAlwaysCreatesAState) {
  EventStore store(MakeStateConfig());

  auto del = Apply(store, "ctx", "never_seen", 0, EventType::DEL, 1000);
  ASSERT_TRUE(del.has_value());
  EXPECT_FALSE(del->deduped);
  ASSERT_TRUE(del->transition.has_value());
  EXPECT_FALSE(del->transition->before.has_value());
  EXPECT_EQ(del->transition->after.score, 0);

  auto add_zero = Apply(store, "ctx", "viewed", 0, EventType::ADD, 1000);
  ASSERT_TRUE(add_zero.has_value());
  EXPECT_FALSE(add_zero->deduped);
  ASSERT_TRUE(add_zero->transition.has_value());

  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"never_seen", "viewed"}));
  EXPECT_EQ(store.GetTotalEventCount(), 2U);
}

TEST(ContextStateTest, ChangedStateMovesToTheEndOfTheList) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "a", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "b", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "c", 10, EventType::SET, 1000).has_value());

  auto result = Apply(store, "ctx", "a", 20, EventType::SET, 1000);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->transition.has_value());
  EXPECT_EQ(ItemIds(result->transition->others), (std::vector<std::string>{"b", "c"}));
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"b", "c", "a"}));
  EXPECT_EQ(store.GetStatistics().stored_states, 3U);
}

TEST(ContextStateTest, TimestampOnlyChangeKeepsTheDecayPosition) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 10, EventType::SET, 1000, 0.5).has_value());

  auto moved = Apply(store, "ctx", "item", 10, EventType::SET, 2000, 1.5);
  ASSERT_TRUE(moved.has_value());
  EXPECT_FALSE(moved->deduped);
  ASSERT_TRUE(moved->transition.has_value());
  EXPECT_EQ(moved->transition->after.score, 10);
  EXPECT_EQ(moved->transition->after.timestamp, 2000U);
  EXPECT_EQ(moved->transition->after.decay_log, 0.5);

  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].timestamp, 2000U);
  EXPECT_EQ(states[0].decay_log, 0.5);

  // An ADD 0 with a newer timestamp is a timestamp-only change as well.
  auto touched = Apply(store, "ctx", "item", 0, EventType::ADD, 3000, 2.5);
  ASSERT_TRUE(touched.has_value());
  ASSERT_TRUE(touched->transition.has_value());
  EXPECT_EQ(touched->transition->after.timestamp, 3000U);
  EXPECT_EQ(touched->transition->after.decay_log, 0.5);
}

TEST(ContextStateTest, ScoreChangeTakesTheCurrentDecayPosition) {
  EventStore store(MakeStateConfig());

  auto created = Apply(store, "ctx", "item", 10, EventType::SET, 1000, 0.5);
  ASSERT_TRUE(created.has_value());
  ASSERT_TRUE(created->transition.has_value());
  EXPECT_EQ(created->transition->after.decay_log, 0.5);

  // The timestamp stays where it was, yet the score moved, so the position does too.
  auto changed = Apply(store, "ctx", "item", 20, EventType::SET, 1000, 3.25);
  ASSERT_TRUE(changed.has_value());
  ASSERT_TRUE(changed->transition.has_value());
  EXPECT_EQ(changed->transition->before->decay_log, 0.5);
  EXPECT_EQ(changed->transition->after.decay_log, 3.25);
  EXPECT_EQ(store.GetStates("ctx")[0].decay_log, 3.25);
}

// A state stamped ahead of the server's clock, so an unstamped event resolves to an older time.
constexpr uint64_t kFutureTimestamp = 4'000'000'000ULL;

/// Expect every path to dedup @p type @p score at @p timestamp for "item" in "ctx" and to leave the store as it was.
void ExpectStaleOverwriteChangesNothing(EventStore& store, int score, EventType type, uint64_t timestamp) {
  const auto states_before = store.GetStates("ctx");
  const auto order_before = store.GetContextsByWriteRecency();
  const auto stats_before = store.GetStatistics();

  const auto prepared = store.PrepareEvent("ctx", "item", score, type, timestamp);
  ASSERT_TRUE(prepared.has_value());
  EXPECT_TRUE(prepared->deduped);
  const auto live = Apply(store, "ctx", "item", score, type, timestamp, 9.0);
  ASSERT_TRUE(live.has_value());
  EXPECT_TRUE(live->deduped);
  EXPECT_FALSE(live->transition.has_value());
  const auto replayed = store.ReplayEvent("ctx", Event("item", score, timestamp, type), 9.0);
  ASSERT_TRUE(replayed.has_value());
  EXPECT_TRUE(replayed->deduped);
  EXPECT_FALSE(replayed->transition.has_value());
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("item", score, timestamp, type)).has_value());

  const auto states_after = store.GetStates("ctx");
  ASSERT_EQ(states_after.size(), states_before.size());
  for (size_t i = 0; i < states_after.size(); ++i) {
    EXPECT_EQ(states_after[i].item_id, states_before[i].item_id);
    EXPECT_EQ(states_after[i].score, states_before[i].score);
    EXPECT_EQ(states_after[i].timestamp, states_before[i].timestamp);
    EXPECT_EQ(states_after[i].decay_log, states_before[i].decay_log);
  }
  EXPECT_EQ(store.GetContextsByWriteRecency(), order_before);
  const auto stats_after = store.GetStatistics();
  EXPECT_EQ(stats_after.total_events, stats_before.total_events);
  EXPECT_EQ(stats_after.deduped_events, stats_before.deduped_events + 3);
}

TEST(ContextStateTest, SetOlderThanTheStateChangesNothing) {
  auto config = MakeStateConfig();
  config.max_contexts = 2;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, 1000, 0.5).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "other", 10, EventType::SET, 1001).has_value());
  ASSERT_TRUE(Apply(store, "newer", "item", 10, EventType::SET, 1002).has_value());

  ExpectStaleOverwriteChangesNothing(store, 80, EventType::SET, 999);
  ExpectStaleOverwriteChangesNothing(store, 0, EventType::SET, 999);
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"item", "other"}));
  EXPECT_EQ(store.GetStates("ctx")[0].score, 40);
}

TEST(ContextStateTest, DelOlderThanTheStateChangesNothing) {
  auto config = MakeStateConfig();
  config.max_contexts = 2;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, 1000, 0.5).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "other", 10, EventType::SET, 1001).has_value());
  ASSERT_TRUE(Apply(store, "newer", "item", 10, EventType::SET, 1002).has_value());

  // Deduped, so no transition and therefore no negative signal.
  ExpectStaleOverwriteChangesNothing(store, 0, EventType::DEL, 999);
  EXPECT_EQ(store.GetStates("ctx")[0].score, 40);

  // The same DEL at the state's own timestamp applies.
  const auto current = Apply(store, "ctx", "item", 0, EventType::DEL, 1000);
  ASSERT_TRUE(current.has_value());
  ASSERT_TRUE(current->transition.has_value());
  EXPECT_EQ(current->transition->after.score, 0);
  EXPECT_TRUE(current->transition->negative_signal);
}

TEST(ContextStateTest, AddOlderThanTheStateStillAdds) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, 1000).has_value());

  const auto live = Apply(store, "ctx", "item", 30, EventType::ADD, 500);
  ASSERT_TRUE(live.has_value());
  ASSERT_TRUE(live->transition.has_value());
  EXPECT_EQ(live->transition->after.score, 70);
  EXPECT_EQ(live->transition->after.timestamp, 1000U);

  const auto replayed = store.ReplayEvent("ctx", Event("item", 20, 600, EventType::ADD), 0.0);
  ASSERT_TRUE(replayed.has_value());
  ASSERT_TRUE(replayed->transition.has_value());
  EXPECT_EQ(replayed->transition->after.score, 90);
  EXPECT_EQ(replayed->transition->after.timestamp, 1000U);
}

TEST(ContextStateTest, SameSecondSetAppliesInArrivalOrder) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, 1000).has_value());

  // DEL then SET within one second re-engages the item: each event of the same second applies as it arrives.
  const auto deleted = Apply(store, "ctx", "item", 0, EventType::DEL, 1000);
  ASSERT_TRUE(deleted.has_value());
  ASSERT_TRUE(deleted->transition.has_value());
  EXPECT_EQ(deleted->transition->after.score, 0);
  const auto set = Apply(store, "ctx", "item", 70, EventType::SET, 1000);
  ASSERT_TRUE(set.has_value());
  ASSERT_TRUE(set->transition.has_value());
  EXPECT_EQ(set->transition->after.score, 70);
  const auto lowered = Apply(store, "ctx", "item", 20, EventType::SET, 1000);
  ASSERT_TRUE(lowered.has_value());
  ASSERT_TRUE(lowered->transition.has_value());

  const auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].score, 20);
  EXPECT_EQ(states[0].timestamp, 1000U);
}

TEST(ContextStateTest, UnstampedSetIsNeverOlderThanTheState) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, kFutureTimestamp).has_value());

  // An explicit time before the state changes nothing.
  const auto explicit_late = Apply(store, "ctx", "item", 90, EventType::SET, kFutureTimestamp - 1);
  ASSERT_TRUE(explicit_late.has_value());
  EXPECT_TRUE(explicit_late->deduped);

  // Without a timestamp the SET takes the state's time, which is later than the clock, and applies.
  const auto prepared = store.PrepareEvent("ctx", "item", 80, EventType::SET, 0);
  ASSERT_TRUE(prepared.has_value());
  EXPECT_FALSE(prepared->deduped);
  EXPECT_EQ(prepared->event.timestamp, kFutureTimestamp);
  const auto unstamped = Apply(store, "ctx", "item", 80, EventType::SET, 0);
  ASSERT_TRUE(unstamped.has_value());
  ASSERT_TRUE(unstamped->transition.has_value());
  EXPECT_EQ(unstamped->transition->after.score, 80);
  EXPECT_EQ(unstamped->transition->after.timestamp, kFutureTimestamp);

  // Repeating it leaves the state as it is.
  const auto repeat = Apply(store, "ctx", "item", 80, EventType::SET, 0);
  ASSERT_TRUE(repeat.has_value());
  EXPECT_TRUE(repeat->deduped);

  const auto del_prepared = store.PrepareEvent("ctx", "item", 0, EventType::DEL, 0);
  ASSERT_TRUE(del_prepared.has_value());
  EXPECT_EQ(del_prepared->event.timestamp, kFutureTimestamp);
  const auto deleted = Apply(store, "ctx", "item", 0, EventType::DEL, 0);
  ASSERT_TRUE(deleted.has_value());
  ASSERT_TRUE(deleted->transition.has_value());
  EXPECT_EQ(deleted->transition->after.score, 0);
  EXPECT_EQ(deleted->transition->after.timestamp, kFutureTimestamp);

  // A new item has no state to meet, so it takes the clock.
  const auto fresh = store.PrepareEvent("ctx", "fresh", 10, EventType::SET, 0);
  ASSERT_TRUE(fresh.has_value());
  EXPECT_LT(fresh->event.timestamp, kFutureTimestamp);
}

TEST(ContextStateTest, UnstampedAddKeepsTheClock) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 40, EventType::SET, kFutureTimestamp).has_value());

  const auto prepared = store.PrepareEvent("ctx", "item", 10, EventType::ADD, 0);
  ASSERT_TRUE(prepared.has_value());
  EXPECT_FALSE(prepared->deduped);
  EXPECT_GT(prepared->event.timestamp, 0U);
  EXPECT_LT(prepared->event.timestamp, kFutureTimestamp);

  // The sum applies; the state keeps the later of its own time and the clock.
  const auto added = Apply(store, "ctx", "item", 10, EventType::ADD, 0);
  ASSERT_TRUE(added.has_value());
  ASSERT_TRUE(added->transition.has_value());
  EXPECT_EQ(added->transition->after.score, 50);
  EXPECT_EQ(added->transition->after.timestamp, kFutureTimestamp);
}

TEST(ContextStateTest, NegativeSignalAccompaniesADelOfAPositiveOrAbsentState) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "liked", 30, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "seen", 0, EventType::SET, 1000).has_value());

  auto del_positive = Apply(store, "ctx", "liked", 0, EventType::DEL, 1000);
  ASSERT_TRUE(del_positive.has_value());
  ASSERT_TRUE(del_positive->transition.has_value());
  EXPECT_TRUE(del_positive->transition->negative_signal);

  auto del_absent = Apply(store, "ctx", "unknown", 0, EventType::DEL, 1000);
  ASSERT_TRUE(del_absent.has_value());
  ASSERT_TRUE(del_absent->transition.has_value());
  EXPECT_TRUE(del_absent->transition->negative_signal);

  // A newer timestamp makes this DEL a change, but the state already had no signal.
  auto del_zero = Apply(store, "ctx", "seen", 0, EventType::DEL, 2000);
  ASSERT_TRUE(del_zero.has_value());
  ASSERT_TRUE(del_zero->transition.has_value());
  EXPECT_FALSE(del_zero->transition->negative_signal);

  ASSERT_TRUE(Apply(store, "ctx", "rated", 30, EventType::SET, 1000).has_value());
  auto set_zero = Apply(store, "ctx", "rated", 0, EventType::SET, 1000);
  ASSERT_TRUE(set_zero.has_value());
  ASSERT_TRUE(set_zero->transition.has_value());
  EXPECT_FALSE(set_zero->transition->negative_signal);
}

TEST(ContextStateTest, FullContextDropsItsOldestStateForANewItem) {
  EventStore store(MakeStateConfig(3));
  ASSERT_TRUE(Apply(store, "ctx", "item1", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "item2", 20, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "item3", 30, EventType::SET, 1000).has_value());

  // Changing an item the context already holds needs no room.
  ASSERT_TRUE(Apply(store, "ctx", "item1", 15, EventType::SET, 1000).has_value());
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"item2", "item3", "item1"}));
  EXPECT_EQ(store.GetStatistics().states_evicted, 0U);

  auto result = Apply(store, "ctx", "item4", 40, EventType::SET, 1000);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->transition.has_value());
  EXPECT_FALSE(result->transition->before.has_value());
  EXPECT_EQ(ItemIds(result->transition->others), (std::vector<std::string>{"item3", "item1"}));
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"item3", "item1", "item4"}));

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.states_evicted, 1U);
  EXPECT_EQ(stats.stored_states, 3U);
  EXPECT_EQ(stats.total_events, 5U);
}

TEST(ContextStateTest, RepeatedOverflowKeepsTheNewestStates) {
  EventStore store(MakeStateConfig(2));
  for (int i = 1; i <= 10; ++i) {
    ASSERT_TRUE(Apply(store, "ctx", "item" + std::to_string(i), i * 10, EventType::SET, 1000).has_value());
  }

  EXPECT_EQ(store.GetTotalEventCount(), 10U);
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"item9", "item10"}));
  EXPECT_EQ(store.GetStatistics().states_evicted, 8U);
}

TEST(ContextStateTest, FullContextDropsItsOldestZeroStateBeforeAnyPositiveState) {
  auto config = MakeStateConfig(4);
  config.retract_on_evict = true;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "ctx", "p1", 10, EventType::SET, 1001).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "z1", 0, EventType::SET, 1002).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "p2", 20, EventType::SET, 1003).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "z2", 0, EventType::SET, 1004).has_value());

  // A positive state for a new item takes the room of the oldest score-0 state, not of the front.
  const auto positive = Apply(store, "ctx", "n1", 30, EventType::SET, 1005);
  ASSERT_TRUE(positive.has_value());
  ASSERT_TRUE(positive->transition.has_value());
  ASSERT_TRUE(positive->transition->evicted.has_value());
  EXPECT_EQ(positive->transition->evicted->item_id, "z1");
  EXPECT_EQ(positive->transition->evicted->score, 0);
  EXPECT_EQ(ItemIds(positive->transition->others), (std::vector<std::string>{"p1", "p2", "z2"}));
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"p1", "p2", "z2", "n1"}));

  // A score-0 state for a new item is kept while the list has an older score-0 state to give up.
  const auto zero = Apply(store, "ctx", "n2", 0, EventType::DEL, 1006);
  ASSERT_TRUE(zero.has_value());
  ASSERT_TRUE(zero->transition.has_value());
  EXPECT_TRUE(zero->transition->negative_signal);
  ASSERT_TRUE(zero->transition->evicted.has_value());
  EXPECT_EQ(zero->transition->evicted->item_id, "z2");
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"p1", "p2", "n1", "n2"}));

  // The newest state is the only score-0 one, so it is the one the next new item replaces.
  const auto next = Apply(store, "ctx", "n3", 40, EventType::SET, 1007);
  ASSERT_TRUE(next.has_value());
  ASSERT_TRUE(next->transition.has_value());
  ASSERT_TRUE(next->transition->evicted.has_value());
  EXPECT_EQ(next->transition->evicted->item_id, "n2");
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"p1", "p2", "n1", "n3"}));

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.states_evicted, 3U);
  EXPECT_EQ(stats.total_events, 7U);
  EXPECT_EQ(stats.deduped_events, 0U);
}

TEST(ContextStateTest, FullContextWithoutAZeroStateDropsTheFrontForAPositiveState) {
  auto config = MakeStateConfig(3);
  config.retract_on_evict = true;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "ctx", "a", 10, EventType::SET, 1001).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "b", 20, EventType::SET, 1002).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "c", 30, EventType::SET, 1003).has_value());

  const auto result = Apply(store, "ctx", "d", 40, EventType::SET, 1004);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->transition.has_value());
  ASSERT_TRUE(result->transition->evicted.has_value());
  EXPECT_EQ(result->transition->evicted->item_id, "a");
  EXPECT_EQ(result->transition->evicted->score, 10);
  EXPECT_EQ(ItemIds(store.GetStates("ctx")), (std::vector<std::string>{"b", "c", "d"}));
  EXPECT_EQ(store.GetStatistics().states_evicted, 1U);
}

TEST(ContextStateTest, ZeroScoreEventThatStoresNothingKeepsTheContextEvictionOrder) {
  auto config = MakeStateConfig(2);
  config.max_contexts = 2;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "first", "i1", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "first", "i2", 20, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "second", "j1", 10, EventType::SET, 1000).has_value());

  // "first" is full of positive states, so a score-0 state for a new item would be dropped on arrival.
  const auto prepared = store.PrepareEvent("first", "absent", 0, EventType::DEL, 2000);
  ASSERT_TRUE(prepared.has_value());
  EXPECT_TRUE(prepared->deduped);
  const auto result = Apply(store, "first", "absent", 0, EventType::DEL, 2000);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->deduped);
  EXPECT_FALSE(result->transition.has_value());
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"first", "second"}));

  // "first" is still the least recently written, so it is the one evicted.
  ASSERT_TRUE(Apply(store, "third", "k1", 10, EventType::SET, 1000).has_value());
  EXPECT_FALSE(store.HasContext("first"));
  EXPECT_TRUE(store.HasContext("second"));
}

TEST(ContextStateTest, ContextListIsAllocatedLazily) {
  constexpr uint32_t kBufferSize = 100000;
  EventStore store(MakeStateConfig(kBufferSize));
  const size_t empty = store.MemoryUsage();

  ASSERT_TRUE(Apply(store, "ctx", "item", 7, EventType::SET, 1000).has_value());

  // One state costs far less than a list reserved for the whole cap would.
  EXPECT_LT(store.MemoryUsage() - empty, static_cast<size_t>(kBufferSize) * sizeof(ItemState) / 100);
}

TEST(ContextStateTest, MaxContextsEvictsTheLeastRecentlyWrittenAndCountsIt) {
  auto config = MakeStateConfig();
  config.max_contexts = 2;
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "oldest", "item1", 10).has_value());
  ASSERT_TRUE(Apply(store, "recent", "item2", 20).has_value());
  // Touch oldest so recent becomes the LRU entry.
  ASSERT_TRUE(Apply(store, "oldest", "item3", 30).has_value());
  EXPECT_EQ(store.GetStatistics().contexts_evicted, 0U);
  ASSERT_TRUE(Apply(store, "new", "item4", 40).has_value());

  EXPECT_EQ(store.GetContextCount(), 2U);
  EXPECT_TRUE(store.HasContext("oldest"));
  EXPECT_FALSE(store.HasContext("recent"));
  EXPECT_TRUE(store.GetStates("recent").empty());
  EXPECT_TRUE(store.HasContext("new"));

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 1U);
  EXPECT_EQ(stats.active_contexts, 2U);
  EXPECT_EQ(stats.stored_states, 3U);
}

TEST(ContextStateTest, RemoveContextReturnsItsStatesAndForgetsIt) {
  auto config = MakeStateConfig();
  config.max_contexts = 2;
  EventStore store(config);
  ASSERT_TRUE(Apply(store, "gone", "a", 10, EventType::SET, 1000, 0.25).has_value());
  ASSERT_TRUE(Apply(store, "gone", "b", 0, EventType::SET, 1001, 0.25).has_value());
  ASSERT_TRUE(Apply(store, "kept", "a", 30, EventType::SET, 1002).has_value());

  auto removed = store.RemoveContext("gone");
  ASSERT_TRUE(removed.has_value());
  ASSERT_EQ(removed->size(), 2U);
  EXPECT_EQ((*removed)[0].item_id, "a");
  EXPECT_EQ((*removed)[0].score, 10);
  EXPECT_EQ((*removed)[0].timestamp, 1000U);
  EXPECT_EQ((*removed)[0].decay_log, 0.25);
  EXPECT_EQ((*removed)[1].item_id, "b");
  EXPECT_EQ((*removed)[1].score, 0);

  EXPECT_FALSE(store.HasContext("gone"));
  EXPECT_TRUE(store.GetStates("gone").empty());
  EXPECT_EQ(store.GetContextCount(), 1U);
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"kept"}));
  EXPECT_EQ(store.GetStatistics().stored_states, 1U);

  // Idempotent: an unknown context has nothing to return.
  EXPECT_FALSE(store.RemoveContext("gone").has_value());
  EXPECT_FALSE(store.RemoveContext("never_existed").has_value());

  // The removed context freed its slot, so a new one evicts nothing.
  ASSERT_TRUE(Apply(store, "next", "a", 10, EventType::SET, 1003).has_value());
  EXPECT_TRUE(store.HasContext("kept"));
  EXPECT_EQ(store.GetStatistics().contexts_evicted, 0U);
}

TEST(ContextStateTest, RemovedContextStartsOverOnItsNextEvent) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(Apply(store, "ctx", "item", 60, EventType::ADD, 1000).has_value());
  ASSERT_TRUE(store.RemoveContext("ctx").has_value());

  auto result = Apply(store, "ctx", "item", 60, EventType::ADD, 1000);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->transition.has_value());
  EXPECT_FALSE(result->transition->before.has_value());
  EXPECT_EQ(result->transition->after.score, 60);
}

// ============================================================================
// Restore Paths
// ============================================================================

TEST(ContextStateTest, RestoreStateAppendsTheStateVerbatim) {
  EventStore store(MakeStateConfig());

  ASSERT_TRUE(store.RestoreState("ctx", MakeState("a", 40, 1000, 1.75)).has_value());
  ASSERT_TRUE(store.RestoreState("ctx", MakeState("b", 0, 500, 0.0)).has_value());

  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[0].item_id, "a");
  EXPECT_EQ(states[0].score, 40);
  EXPECT_EQ(states[0].timestamp, 1000U);
  EXPECT_EQ(states[0].decay_log, 1.75);
  EXPECT_EQ(states[1].item_id, "b");
  EXPECT_EQ(states[1].score, 0);
  EXPECT_EQ(store.GetTotalEventCount(), 2U);
}

TEST(ContextStateTest, RestoreStateRejectsWhatNoTransitionCouldProduce) {
  EventStore store(MakeStateConfig());
  ASSERT_TRUE(store.RestoreState("ctx", MakeState("a", 40, 1000)).has_value());

  auto duplicate = store.RestoreState("ctx", MakeState("a", 50, 1001));
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(duplicate.error().code(), utils::ErrorCode::kEventStoreError);

  for (const int score : {-1, 101}) {
    auto out_of_range = store.RestoreState("ctx", MakeState("b", score, 1000));
    ASSERT_FALSE(out_of_range.has_value()) << score;
    EXPECT_EQ(out_of_range.error().code(), utils::ErrorCode::kEventInvalidScore) << score;
  }
  for (const double position : {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_FALSE(store.RestoreState("ctx", MakeState("c", 10, 1000, position)).has_value());
  }
  EXPECT_FALSE(store.RestoreState("", MakeState("d", 10, 1000)).has_value());
  EXPECT_FALSE(store.RestoreState("ctx", MakeState("", 10, 1000)).has_value());

  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].score, 40);
}

TEST(ContextStateTest, RestoreLegacyEventFoldsEventsIntoStates) {
  EventStore store(MakeConfig());

  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("a", 60, 1000, EventType::ADD)).has_value());
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("b", 10, 1001, EventType::SET)).has_value());
  // A repeat inside the dedup window still folds: the list is not judged again.
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("a", 60, 1001, EventType::ADD)).has_value());
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("b", 0, 1002, EventType::DEL)).has_value());

  auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[0].item_id, "a");
  EXPECT_EQ(states[0].score, 100);
  EXPECT_EQ(states[0].timestamp, 1001U);
  EXPECT_EQ(states[0].decay_log, 0.0);
  EXPECT_EQ(states[1].item_id, "b");
  EXPECT_EQ(states[1].score, 0);
  EXPECT_EQ(states[1].timestamp, 1002U);
  EXPECT_EQ(states[1].decay_log, 0.0);
}

// ============================================================================
// LRU Bookkeeping (incremental vs full-scan reference)
// ============================================================================

// Full-scan reference model of the context LRU: it recomputes the victim by
// scanning every tracked context. It lives here so production code cannot
// reach it, and so an edit that forgets to maintain the incremental structure
// fails mechanically.
class LruReference {
 public:
  void Write(const std::string& ctx, uint32_t max_contexts) {
    if (recency_.find(ctx) == recency_.end() && max_contexts > 0 && recency_.size() >= max_contexts) {
      const auto victim = std::min_element(recency_.begin(), recency_.end(),
                                           [](const auto& lhs, const auto& rhs) { return lhs.second < rhs.second; });
      recency_.erase(victim);
    }
    recency_[ctx] = ++sequence_;
  }

  void Remove(const std::string& ctx) { recency_.erase(ctx); }

  void Clear() { recency_.clear(); }

  void Swap(LruReference& other) {
    recency_.swap(other.recency_);
    std::swap(sequence_, other.sequence_);
  }

  std::vector<std::string> Contexts() const {
    std::vector<std::string> contexts;
    contexts.reserve(recency_.size());
    for (const auto& [ctx, _] : recency_) {
      contexts.push_back(ctx);
    }
    std::sort(contexts.begin(), contexts.end());
    return contexts;
  }

 private:
  std::map<std::string, uint64_t> recency_;
  uint64_t sequence_ = 0;
};

std::vector<std::string> SortedContexts(const EventStore& store) {
  auto contexts = store.GetContextsByWriteRecency();
  std::sort(contexts.begin(), contexts.end());
  return contexts;
}

TEST(EventStoreTest, IncrementalLruMatchesFullScanReference) {
  auto config = MakeConfig(4);
  config.max_contexts = 8;
  EventStore store(config);
  LruReference reference;

  // Deterministic mixed workload: new contexts, repeat writes to existing ones,
  // restores and removals, so every mutation kind that touches recency is exercised.
  // A restore leaves the caps to EnforceLimits(), which has to pick the victim a live write would.
  uint32_t state = 12345;
  const auto next = [&state]() {
    state = (state * 1664525U) + 1013904223U;
    return state;
  };

  for (int i = 0; i < 400; ++i) {
    const std::string ctx = "ctx" + std::to_string(next() % 20);
    const std::string item = "item" + std::to_string(i);
    if (i % 7 == 3) {
      store.RemoveContext(ctx);
      reference.Remove(ctx);
    } else if (i % 5 == 0) {
      ASSERT_TRUE(store.RestoreState(ctx, MakeState(item, 7, 2000 + static_cast<uint64_t>(i))).has_value());
      EXPECT_TRUE(store.EnforceLimits().empty());
      reference.Write(ctx, config.max_contexts);
    } else {
      ASSERT_TRUE(Apply(store, ctx, item, 7).has_value());
      reference.Write(ctx, config.max_contexts);
    }

    ASSERT_EQ(SortedContexts(store), reference.Contexts()) << "diverged at write " << i;
    ASSERT_LE(store.GetContextCount(), config.max_contexts) << "diverged at write " << i;
  }
}

TEST(EventStoreTest, ClearResetsLruBookkeeping) {
  auto config = MakeConfig(4);
  config.max_contexts = 3;
  EventStore store(config);
  LruReference reference;

  for (int i = 0; i < 6; ++i) {
    const std::string ctx = "ctx" + std::to_string(i);
    ASSERT_TRUE(Apply(store, ctx, "item" + std::to_string(i), 7).has_value());
    reference.Write(ctx, config.max_contexts);
  }
  ASSERT_EQ(SortedContexts(store), reference.Contexts());

  store.Clear();
  reference.Clear();
  EXPECT_EQ(SortedContexts(store), reference.Contexts());

  // A stale entry left behind by Clear() would evict the wrong context here.
  for (int i = 0; i < 5; ++i) {
    const std::string ctx = "fresh" + std::to_string(i);
    ASSERT_TRUE(Apply(store, ctx, "item" + std::to_string(i), 7).has_value());
    reference.Write(ctx, config.max_contexts);
    ASSERT_EQ(SortedContexts(store), reference.Contexts()) << "diverged at write " << i;
  }
}

TEST(EventStoreTest, SwapStateMovesLruBookkeepingWithTheContexts) {
  auto config = MakeConfig(4);
  config.max_contexts = 3;
  EventStore store(config);
  EventStore staged(config);
  LruReference store_reference;
  LruReference staged_reference;

  for (int i = 0; i < 3; ++i) {
    const std::string ctx = "live" + std::to_string(i);
    ASSERT_TRUE(Apply(store, ctx, "item" + std::to_string(i), 7).has_value());
    store_reference.Write(ctx, config.max_contexts);
  }
  for (int i = 0; i < 3; ++i) {
    const std::string ctx = "staged" + std::to_string(i);
    ASSERT_TRUE(staged.RestoreState(ctx, MakeState("item" + std::to_string(i), 7, 3000)).has_value());
    staged_reference.Write(ctx, config.max_contexts);
  }

  store.SwapState(staged);
  store_reference.Swap(staged_reference);
  ASSERT_EQ(SortedContexts(store), store_reference.Contexts());
  ASSERT_EQ(SortedContexts(staged), staged_reference.Contexts());

  // Eviction after the swap must follow the recency that came with the state.
  for (int i = 0; i < 4; ++i) {
    const std::string ctx = "after" + std::to_string(i);
    ASSERT_TRUE(Apply(store, ctx, "item" + std::to_string(i), 7).has_value());
    store_reference.Write(ctx, config.max_contexts);
    ASSERT_EQ(SortedContexts(store), store_reference.Contexts()) << "diverged at write " << i;
  }
}

TEST(EventStoreTest, SwapStateKeepsEvictionCountersCumulative) {
  auto config = MakeStateConfig(1);
  config.max_contexts = 1;
  EventStore store(config);
  EventStore staged(config);

  ASSERT_TRUE(Apply(store, "live1", "a", 7).has_value());
  ASSERT_TRUE(Apply(store, "live1", "b", 7).has_value());  // one state evicted
  ASSERT_TRUE(Apply(store, "live2", "a", 7).has_value());  // one context evicted
  ASSERT_TRUE(staged.RestoreState("staged1", MakeState("a", 7, 1000)).has_value());
  ASSERT_TRUE(staged.RestoreState("staged1", MakeState("b", 7, 1000)).has_value());
  ASSERT_TRUE(staged.RestoreState("staged2", MakeState("a", 7, 1000)).has_value());
  ASSERT_TRUE(staged.RestoreState("staged2", MakeState("b", 7, 1000)).has_value());
  // A restore drops nothing until the limits are enforced.
  EXPECT_EQ(staged.GetStatistics().states_evicted, 0U);
  EXPECT_EQ(staged.GetStatistics().contexts_evicted, 0U);
  // "staged1" goes as one context, its two states uncounted; "staged2" loses its older state.
  EXPECT_TRUE(staged.EnforceLimits().empty());
  EXPECT_EQ(staged.GetStatistics().states_evicted, 1U);
  EXPECT_EQ(staged.GetStatistics().contexts_evicted, 1U);

  store.SwapState(staged);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.states_evicted, 2U);
  EXPECT_EQ(stats.contexts_evicted, 2U);
  EXPECT_TRUE(store.HasContext("staged2"));
  EXPECT_EQ(ItemIds(store.GetStates("staged2")), (std::vector<std::string>{"b"}));
  // The staging store starts over; the live store keeps counting from the sum.
  EXPECT_EQ(staged.GetStatistics().states_evicted, 0U);
  EXPECT_EQ(staged.GetStatistics().contexts_evicted, 0U);
}

// ============================================================================
// Eviction reports and limits enforced after a restore
// ============================================================================

// Store with room for two states per context and two contexts.
config::EventsConfig MakeTightConfig(bool retract_on_evict) {
  auto config = MakeStateConfig(2);
  config.max_contexts = 2;
  config.retract_on_evict = retract_on_evict;
  return config;
}

// Contexts "a" (3 states), "b" (1) and "c" (4), restored in that order with distinct decay positions.
void RestoreThreeContexts(EventStore& store) {
  const std::vector<std::pair<std::string, int>> layout = {{"a", 3}, {"b", 1}, {"c", 4}};
  for (const auto& [ctx, count] : layout) {
    for (int i = 1; i <= count; ++i) {
      const auto state = MakeState(ctx + std::to_string(i), i * 10, 1000 + static_cast<uint64_t>(i), 0.25 * i);
      ASSERT_TRUE(store.RestoreState(ctx, state).has_value()) << ctx << i;
    }
  }
}

TEST(EventStoreTest, EvictionReportsNothingByDefault) {
  ASSERT_FALSE(config::EventsConfig{}.retract_on_evict);
  auto config = MakeStateConfig(2);
  config.max_contexts = 2;
  EventStore store(config);

  ASSERT_TRUE(Apply(store, "first", "i1", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, "first", "i2", 20, EventType::SET, 1000).has_value());
  const auto overflow = Apply(store, "first", "i3", 30, EventType::SET, 1000);
  ASSERT_TRUE(overflow.has_value());
  ASSERT_TRUE(overflow->transition.has_value());
  EXPECT_FALSE(overflow->transition->evicted.has_value());
  EXPECT_TRUE(overflow->evicted_context.empty());
  EXPECT_EQ(ItemIds(overflow->transition->others), (std::vector<std::string>{"i2"}));
  EXPECT_EQ(ItemIds(store.GetStates("first")), (std::vector<std::string>{"i2", "i3"}));

  ASSERT_TRUE(Apply(store, "second", "j1", 10, EventType::SET, 1000).has_value());
  const auto new_context = Apply(store, "third", "k1", 10, EventType::SET, 1000);
  ASSERT_TRUE(new_context.has_value());
  ASSERT_TRUE(new_context->transition.has_value());
  EXPECT_FALSE(new_context->transition->evicted.has_value());
  EXPECT_TRUE(new_context->evicted_context.empty());
  EXPECT_FALSE(store.HasContext("first"));

  // The drops happen and are counted either way.
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.states_evicted, 1U);
  EXPECT_EQ(stats.contexts_evicted, 1U);

  EventStore restored(config);
  RestoreThreeContexts(restored);
  EXPECT_TRUE(restored.EnforceLimits().empty());
  EXPECT_EQ(restored.GetContextCount(), 2U);
}

TEST(EventStoreTest, EvictionReportsTheDroppedStatesWhenRetracting) {
  EventStore store(MakeTightConfig(true));

  ASSERT_TRUE(Apply(store, "first", "i1", 10, EventType::SET, 1001, 0.5).has_value());
  ASSERT_TRUE(Apply(store, "first", "i2", 20, EventType::SET, 1002, 0.5).has_value());
  // Changing a state the context holds drops nothing.
  const auto overwrite = Apply(store, "first", "i1", 15, EventType::SET, 1003, 0.75);
  ASSERT_TRUE(overwrite.has_value());
  ASSERT_TRUE(overwrite->transition.has_value());
  EXPECT_FALSE(overwrite->transition->evicted.has_value());

  // A new item in a full context reports the oldest state, which is no longer among the others.
  const auto overflow = Apply(store, "first", "i3", 30, EventType::SET, 1004, 1.0);
  ASSERT_TRUE(overflow.has_value());
  ASSERT_TRUE(overflow->transition.has_value());
  ASSERT_TRUE(overflow->transition->evicted.has_value());
  EXPECT_EQ(overflow->transition->evicted->item_id, "i2");
  EXPECT_EQ(overflow->transition->evicted->score, 20);
  EXPECT_EQ(overflow->transition->evicted->timestamp, 1002U);
  EXPECT_EQ(overflow->transition->evicted->decay_log, 0.5);
  EXPECT_FALSE(overflow->transition->before.has_value());
  EXPECT_EQ(ItemIds(overflow->transition->others), (std::vector<std::string>{"i1"}));
  EXPECT_TRUE(overflow->evicted_context.empty());

  // The next new item drops the oldest state again; it was rewritten, so its newest score is reported.
  const auto second_overflow = Apply(store, "first", "i4", 40, EventType::SET, 1005, 1.0);
  ASSERT_TRUE(second_overflow.has_value());
  ASSERT_TRUE(second_overflow->transition.has_value());
  ASSERT_TRUE(second_overflow->transition->evicted.has_value());
  EXPECT_EQ(second_overflow->transition->evicted->item_id, "i1");
  EXPECT_EQ(second_overflow->transition->evicted->score, 15);
  EXPECT_EQ(second_overflow->transition->after.score, 40);
  EXPECT_EQ(ItemIds(store.GetStates("first")), (std::vector<std::string>{"i3", "i4"}));

  // A new context past the cap reports every state of the least recently written one.
  ASSERT_TRUE(Apply(store, "second", "j1", 10, EventType::SET, 1006, 1.0).has_value());
  const auto new_context = Apply(store, "third", "k1", 10, EventType::SET, 1007, 1.0);
  ASSERT_TRUE(new_context.has_value());
  ASSERT_TRUE(new_context->transition.has_value());
  EXPECT_FALSE(new_context->transition->evicted.has_value());
  EXPECT_TRUE(new_context->transition->others.empty());
  ASSERT_EQ(ItemIds(new_context->evicted_context), (std::vector<std::string>{"i3", "i4"}));
  EXPECT_EQ(new_context->evicted_context[0].score, 30);
  EXPECT_EQ(new_context->evicted_context[0].timestamp, 1004U);
  EXPECT_EQ(new_context->evicted_context[0].decay_log, 1.0);
  EXPECT_EQ(new_context->evicted_context[1].score, 40);
  EXPECT_FALSE(store.HasContext("first"));

  // An event that stores nothing reports nothing.
  const auto repeat = Apply(store, "third", "k1", 10, EventType::SET, 1007, 1.0);
  ASSERT_TRUE(repeat.has_value());
  EXPECT_TRUE(repeat->deduped);
  EXPECT_TRUE(repeat->evicted_context.empty());

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.states_evicted, 2U);
  EXPECT_EQ(stats.contexts_evicted, 1U);
}

TEST(EventStoreTest, EnforceLimitsDropsTheOldestContextsAndStates) {
  EventStore store(MakeTightConfig(false));
  RestoreThreeContexts(store);
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  // A restore holds everything it is given.
  EXPECT_EQ(store.GetContextCount(), 3U);
  EXPECT_EQ(store.GetStatistics().stored_states, 8U);

  EXPECT_TRUE(store.EnforceLimits().empty());

  // "a" was written longest ago; "c" keeps its two newest states.
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"b", "c"}));
  EXPECT_EQ(ItemIds(store.GetStates("b")), (std::vector<std::string>{"b1"}));
  EXPECT_EQ(ItemIds(store.GetStates("c")), (std::vector<std::string>{"c3", "c4"}));
  auto stats = store.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 1U);
  EXPECT_EQ(stats.states_evicted, 2U);
  EXPECT_EQ(stats.stored_states, 3U);

  // Within the limits there is nothing left to drop.
  EXPECT_TRUE(store.EnforceLimits().empty());
  stats = store.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 1U);
  EXPECT_EQ(stats.states_evicted, 2U);
  EXPECT_EQ(stats.stored_states, 3U);

  // The next new context evicts the context a live store would.
  ASSERT_TRUE(Apply(store, "d", "d1", 10, EventType::SET, 2000).has_value());
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"c", "d"}));
}

TEST(EventStoreTest, EnforceLimitsKeepsEverythingWhenMaxContextsIsZero) {
  auto config = MakeTightConfig(false);
  config.max_contexts = 0;
  EventStore store(config);
  RestoreThreeContexts(store);
  if (::testing::Test::HasFatalFailure()) {
    return;
  }

  EXPECT_TRUE(store.EnforceLimits().empty());

  // No context cap: only the per-context cap applies.
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"a", "b", "c"}));
  EXPECT_EQ(ItemIds(store.GetStates("a")), (std::vector<std::string>{"a2", "a3"}));
  EXPECT_EQ(ItemIds(store.GetStates("b")), (std::vector<std::string>{"b1"}));
  EXPECT_EQ(ItemIds(store.GetStates("c")), (std::vector<std::string>{"c3", "c4"}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 0U);
  EXPECT_EQ(stats.states_evicted, 3U);
  EXPECT_EQ(stats.stored_states, 5U);
}

TEST(EventStoreTest, EnforceLimitsReportsWhatItDropsWhenRetracting) {
  EventStore store(MakeTightConfig(true));
  RestoreThreeContexts(store);
  if (::testing::Test::HasFatalFailure()) {
    return;
  }

  const auto evicted = store.EnforceLimits();

  // The dropped context comes whole; the trimmed one comes as it was, dropped states first.
  ASSERT_EQ(evicted.size(), 2U);
  EXPECT_EQ(ItemIds(evicted[0].states), (std::vector<std::string>{"a1", "a2", "a3"}));
  EXPECT_EQ(evicted[0].dropped, 3U);
  EXPECT_EQ(ItemIds(evicted[1].states), (std::vector<std::string>{"c1", "c2", "c3", "c4"}));
  EXPECT_EQ(evicted[1].dropped, 2U);
  // States are reported verbatim.
  EXPECT_EQ(evicted[1].states[1].score, 20);
  EXPECT_EQ(evicted[1].states[1].timestamp, 1002U);
  EXPECT_EQ(evicted[1].states[1].decay_log, 0.5);

  // What stays is the same with and without the report.
  EXPECT_EQ(store.GetContextsByWriteRecency(), (std::vector<std::string>{"b", "c"}));
  EXPECT_EQ(ItemIds(store.GetStates("c")), (std::vector<std::string>{"c3", "c4"}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 1U);
  EXPECT_EQ(stats.states_evicted, 2U);
  EXPECT_TRUE(store.EnforceLimits().empty());
}

TEST(EventStoreTest, EnforceLimitsDropsZeroStatesBeforePositiveStates) {
  auto config = MakeStateConfig(2);
  config.retract_on_evict = true;
  EventStore store(config);
  const std::vector<std::pair<std::string, std::vector<int>>> layout = {{"a", {10, 0, 30, 0, 50}}, {"b", {0, 10, 0}}};
  for (const auto& [ctx, scores] : layout) {
    for (size_t i = 0; i < scores.size(); ++i) {
      const auto state = MakeState(ctx + std::to_string(i + 1), scores[i], 1001 + i, 0.25 * static_cast<double>(i));
      ASSERT_TRUE(store.RestoreState(ctx, state).has_value()) << ctx << i;
    }
  }

  const auto evicted = store.EnforceLimits();

  // "a" is three over: its two score-0 states go, then its oldest state. "b" is one over: its oldest score-0 state.
  EXPECT_EQ(ItemIds(store.GetStates("a")), (std::vector<std::string>{"a3", "a5"}));
  EXPECT_EQ(ItemIds(store.GetStates("b")), (std::vector<std::string>{"b2", "b3"}));
  ASSERT_EQ(evicted.size(), 2U);
  EXPECT_EQ(ItemIds(evicted[0].states), (std::vector<std::string>{"a2", "a4", "a1", "a3", "a5"}));
  EXPECT_EQ(evicted[0].dropped, 3U);
  EXPECT_EQ(ItemIds(evicted[1].states), (std::vector<std::string>{"b1", "b2", "b3"}));
  EXPECT_EQ(evicted[1].dropped, 1U);
  // States are reported verbatim.
  EXPECT_EQ(evicted[0].states[2].score, 10);
  EXPECT_EQ(evicted[0].states[2].timestamp, 1001U);
  EXPECT_EQ(evicted[0].states[1].decay_log, 0.75);
  EXPECT_EQ(store.GetStatistics().states_evicted, 4U);
  EXPECT_EQ(store.LiveItemIdCountForTest(), 4U);
}

// Trimming a list by d states at once leaves what dropping one state d times by the rule leaves.
TEST(EventStoreTest, EnforceLimitsMatchesApplyingTheRuleOncePerExcessState) {
  std::mt19937 rng(20261209);
  std::uniform_int_distribution<int> length(1, 12);
  std::uniform_int_distribution<int> score(0, 3);
  for (int round = 0; round < 200; ++round) {
    SCOPED_TRACE("round " + std::to_string(round));
    const auto limit = static_cast<uint32_t>(std::uniform_int_distribution<int>(1, 6)(rng));
    auto config = MakeStateConfig(limit);
    config.retract_on_evict = true;
    EventStore store(config);
    std::vector<ItemState> reference;
    const int count = length(rng);
    for (int i = 0; i < count; ++i) {
      const auto state = MakeState("i" + std::to_string(i), score(rng) * 10, 1000 + static_cast<uint64_t>(i));
      ASSERT_TRUE(store.RestoreState("ctx", state).has_value());
      reference.push_back(state);
    }

    // The rule, one drop at a time: the oldest score-0 state, else the oldest state.
    std::vector<std::string> victims;
    while (reference.size() > limit) {
      auto victim = std::find_if(reference.begin(), reference.end(), [](const ItemState& s) { return s.score == 0; });
      if (victim == reference.end()) {
        victim = reference.begin();
      }
      victims.push_back(victim->item_id);
      reference.erase(victim);
    }

    const auto evicted = store.EnforceLimits();
    EXPECT_EQ(ItemIds(store.GetStates("ctx")), ItemIds(reference));
    EXPECT_EQ(store.GetStatistics().states_evicted, victims.size());
    if (victims.empty()) {
      EXPECT_TRUE(evicted.empty());
      continue;
    }
    ASSERT_EQ(evicted.size(), 1U);
    EXPECT_EQ(evicted[0].dropped, victims.size());
    std::vector<std::string> reported = victims;
    for (const auto& id : ItemIds(reference)) {
      reported.push_back(id);
    }
    EXPECT_EQ(ItemIds(evicted[0].states), reported);
  }
}

// ============================================================================
// Memory Accounting (in-place scan vs full-copy reference)
// ============================================================================

// Full-copy reference estimate of the state payload: it materializes every
// stored state. The store's figure also carries container and cache
// bookkeeping, so it must be at least this large.
size_t ReferenceMemoryUsage(const EventStore& store) {
  size_t total = sizeof(EventStore);
  for (const auto& ctx : store.GetContextsByWriteRecency()) {
    total += sizeof(std::string) + ctx.capacity();
    const auto states = store.GetStates(ctx);
    for (const auto& state : states) {
      total += state.item_id.capacity();
    }
    total += sizeof(std::vector<ItemState>);
    total += states.size() * sizeof(ItemState);
  }
  return total;
}

TEST(EventStoreTest, MemoryUsageMatchesFullCopyReference) {
  constexpr uint32_t kBufferSize = 3;
  auto config = MakeConfig(kBufferSize);
  config.max_contexts = 4;
  EventStore store(config);

  EXPECT_GE(store.MemoryUsage(), ReferenceMemoryUsage(store)) << "empty store";

  // Append, overflow, restore, context eviction, removal and clear: every
  // mutation kind that can change the accounted set.
  for (int i = 0; i < 12; ++i) {
    ASSERT_TRUE(Apply(store, "ctx" + std::to_string(i % 6), "item" + std::to_string(i), 7).has_value());
    EXPECT_GE(store.MemoryUsage(), ReferenceMemoryUsage(store)) << "after event " << i;
    EXPECT_EQ(store.GetStatistics().memory_bytes, store.MemoryUsage()) << "after event " << i;
  }

  for (int i = 0; i < 4; ++i) {
    const auto restored = store.RestoreState("ctx" + std::to_string(i), MakeState("re" + std::to_string(i), 7, 4000));
    ASSERT_TRUE(restored.has_value());
    EXPECT_GE(store.MemoryUsage(), ReferenceMemoryUsage(store)) << "after restore " << i;
  }

  store.RemoveContext("ctx0");
  EXPECT_GE(store.MemoryUsage(), ReferenceMemoryUsage(store)) << "after removal";

  store.Clear();
  EXPECT_GE(store.MemoryUsage(), ReferenceMemoryUsage(store)) << "after clear";
}

// Per-context recency tracking and the dedup cache are part of the figure.
TEST(EventStoreTest, MemoryUsageGrowsByContextAndCacheBookkeeping) {
  EventStore store(MakeConfig(4));
  const size_t empty = store.MemoryUsage();

  ASSERT_TRUE(Apply(store, "ctx", "item", 7).has_value());
  ASSERT_TRUE(Apply(store, "ctx", "item", 9, EventType::SET).has_value());

  const size_t payload = sizeof(std::string) + sizeof(std::vector<ItemState>) + sizeof(ItemState);
  EXPECT_GE(store.MemoryUsage() - empty, payload + 2 * sizeof(std::string) + 2 * sizeof(void*));
}

TEST(EventStoreTest, RemovingAContextGivesItsMemoryBack) {
  auto config = MakeStateConfig(8);
  EventStore store(config);
  const size_t empty = store.MemoryUsage();

  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(Apply(store, "ctx", "item-with-a-heap-allocated-identifier-" + std::to_string(i), 7).has_value());
  }
  EXPECT_GT(store.MemoryUsage(), empty + 8 * sizeof(ItemState));

  ASSERT_TRUE(store.RemoveContext("ctx").has_value());
  // Bucket arrays stay reserved, so the figure returns to within their size of the empty store.
  EXPECT_LT(store.MemoryUsage(), empty + 8 * sizeof(ItemState));
}

// ============================================================================
// Eviction order matrix: pairwise over the incoming state, where the list's score-0 states sit, the
// retraction flag, the path that drops (a live write or a load trim) and negative signals.
// ============================================================================

enum class Incoming { kZeroNewItem, kPositiveNewItem, kExistingItem, kNone };
enum class ZeroInList { kNone, kOneOldest, kOneNewest, kSeveral };
enum class EvictionPath { kLive, kEnforceLimits };

struct EvictionOrderRow {
  Incoming incoming;
  ZeroInList zero_in_list;
  bool retract_on_evict;
  EvictionPath path;
  bool negative_signals;
};

constexpr EvictionOrderRow kEvictionOrderRows[] = {
    {Incoming::kExistingItem, ZeroInList::kNone, true, EvictionPath::kLive, false},
    {Incoming::kPositiveNewItem, ZeroInList::kOneOldest, false, EvictionPath::kLive, true},
    {Incoming::kNone, ZeroInList::kSeveral, false, EvictionPath::kEnforceLimits, false},
    {Incoming::kZeroNewItem, ZeroInList::kOneNewest, false, EvictionPath::kLive, true},
    {Incoming::kExistingItem, ZeroInList::kSeveral, false, EvictionPath::kLive, true},
    {Incoming::kNone, ZeroInList::kOneOldest, true, EvictionPath::kEnforceLimits, true},
    {Incoming::kZeroNewItem, ZeroInList::kSeveral, true, EvictionPath::kLive, false},
    {Incoming::kNone, ZeroInList::kOneNewest, true, EvictionPath::kEnforceLimits, false},
    {Incoming::kNone, ZeroInList::kNone, true, EvictionPath::kEnforceLimits, false},
    {Incoming::kZeroNewItem, ZeroInList::kNone, false, EvictionPath::kLive, true},
    {Incoming::kPositiveNewItem, ZeroInList::kNone, true, EvictionPath::kLive, false},
    {Incoming::kZeroNewItem, ZeroInList::kOneOldest, true, EvictionPath::kLive, false},
    {Incoming::kPositiveNewItem, ZeroInList::kSeveral, true, EvictionPath::kLive, true},
    {Incoming::kPositiveNewItem, ZeroInList::kOneNewest, false, EvictionPath::kLive, false},
    {Incoming::kExistingItem, ZeroInList::kOneNewest, false, EvictionPath::kLive, true},
    {Incoming::kExistingItem, ZeroInList::kOneOldest, true, EvictionPath::kLive, false},
};

constexpr uint32_t kMatrixLimit = 4;
constexpr const char* kMatrixContext = "ctx";
constexpr const char* kMatrixNewItem = "new";
constexpr const char* kMatrixExistingItem = "s2";
constexpr int kMatrixNewScore = 50;
constexpr int kMatrixRewrittenScore = 25;
constexpr double kMatrixNegativeWeight = 0.5;

/// The full list of a row, oldest first: s1..s4 scored 10..40, with the row's states at score 0.
std::vector<std::pair<std::string, int>> MatrixList(ZeroInList zero_in_list) {
  std::vector<std::pair<std::string, int>> list;
  for (int i = 1; i <= static_cast<int>(kMatrixLimit); ++i) {
    list.emplace_back("s" + std::to_string(i), i * 10);
  }
  switch (zero_in_list) {
    case ZeroInList::kNone:
      break;
    case ZeroInList::kOneOldest:
      list[0].second = 0;
      break;
    case ZeroInList::kOneNewest:
      list[3].second = 0;
      break;
    case ZeroInList::kSeveral:
      list[1].second = 0;
      list[3].second = 0;
      break;
  }
  return list;
}

/// What a new item drops from a row's full list: its oldest score-0 state, or s1 when it has none.
std::string MatrixVictim(ZeroInList zero_in_list) {
  switch (zero_in_list) {
    case ZeroInList::kNone:
    case ZeroInList::kOneOldest:
      return "s1";
    case ZeroInList::kOneNewest:
      return "s4";
    case ZeroInList::kSeveral:
      return "s2";
  }
  return "";
}

/// What a load trim to two states drops, in drop order: the score-0 states oldest first, then the oldest states.
std::vector<std::string> MatrixTrimVictims(ZeroInList zero_in_list) {
  switch (zero_in_list) {
    case ZeroInList::kNone:
    case ZeroInList::kOneOldest:
      return {"s1", "s2"};
    case ZeroInList::kOneNewest:
      return {"s4", "s1"};
    case ZeroInList::kSeveral:
      return {"s2", "s4"};
  }
  return {};
}

std::vector<std::string> Without(const std::vector<std::pair<std::string, int>>& list,
                                 const std::vector<std::string>& dropped) {
  std::vector<std::string> ids;
  for (const auto& [id, score] : list) {
    if (std::find(dropped.begin(), dropped.end(), id) == dropped.end()) {
      ids.push_back(id);
    }
  }
  return ids;
}

std::string EvictionOrderRowName(const ::testing::TestParamInfo<EvictionOrderRow>& info) {
  static const char* const kIncoming[] = {"ZeroNewItem", "PositiveNewItem", "ExistingItem", "Trim"};
  static const char* const kZeros[] = {"NoZero", "ZeroOldest", "ZeroNewest", "SeveralZeros"};
  const EvictionOrderRow& row = info.param;
  std::string name = kIncoming[static_cast<int>(row.incoming)];
  name += std::string("_") + kZeros[static_cast<int>(row.zero_in_list)];
  name += row.retract_on_evict ? "_Retract" : "_Keep";
  if (row.path == EvictionPath::kLive) {
    name += row.negative_signals ? "_Negative" : "_NoNegative";
  }
  return name;
}

class EvictionOrderMatrixTest : public ::testing::TestWithParam<EvictionOrderRow> {
 protected:
  static config::EventsConfig RowConfig(const EvictionOrderRow& row, uint32_t limit) {
    auto config = MakeStateConfig(limit);
    config.max_contexts = 0;
    config.retract_on_evict = row.retract_on_evict;
    config.negative_signals = row.negative_signals;
    config.negative_weight = kMatrixNegativeWeight;
    return config;
  }

  /// A full list receives the row's write; the states, the report and the index follow the rule.
  static void RunLiveRow(const EvictionOrderRow& row) {
    const auto config = RowConfig(row, kMatrixLimit);
    const auto options = MakeIngestOptions(config);
    test::EventFeed feed({}, options, config);
    const auto list = MatrixList(row.zero_in_list);
    uint64_t timestamp = 1001;
    for (const auto& [id, score] : list) {
      feed.Apply(kMatrixContext, id, score, EventType::SET, timestamp++);
    }
    ASSERT_EQ(feed.store.GetStates(kMatrixContext).size(), kMatrixLimit);
    const auto score_of = [&list](const std::string& id) {
      for (const auto& [item, score] : list) {
        if (item == id) {
          return score;
        }
      }
      return 0;
    };
    const bool has_zero = row.zero_in_list != ZeroInList::kNone;

    std::string item;
    int score = 0;
    EventType type = EventType::SET;
    switch (row.incoming) {
      case Incoming::kZeroNewItem:
        item = kMatrixNewItem;
        type = EventType::DEL;
        break;
      case Incoming::kPositiveNewItem:
        item = kMatrixNewItem;
        score = kMatrixNewScore;
        break;
      case Incoming::kExistingItem:
        item = kMatrixExistingItem;
        score = kMatrixRewrittenScore;
        break;
      case Incoming::kNone:
        FAIL() << "a live row needs a write";
    }
    const auto prepared = feed.store.PrepareEvent(kMatrixContext, item, score, type, timestamp);
    ASSERT_TRUE(prepared.has_value());
    const auto result = feed.Apply(kMatrixContext, item, score, type, timestamp);
    const auto stats = feed.store.GetStatistics();
    const auto states = ItemIds(feed.store.GetStates(kMatrixContext));

    if (row.incoming == Incoming::kZeroNewItem && !has_zero) {
      // The new score-0 state would be the one dropped, so the event changes nothing.
      EXPECT_TRUE(prepared->deduped);
      EXPECT_TRUE(result.deduped);
      EXPECT_FALSE(result.transition.has_value());
      EXPECT_EQ(states, Without(list, {}));
      EXPECT_EQ(stats.deduped_events, 1U);
      EXPECT_EQ(stats.total_events, kMatrixLimit);
      EXPECT_EQ(stats.states_evicted, 0U);
      for (const auto& [id, s] : list) {
        EXPECT_EQ(feed.index.GetScore(kMatrixNewItem, id), 0.0F) << id;
        for (const auto& [other, t] : list) {
          if (id != other) {
            EXPECT_FLOAT_EQ(feed.index.GetScore(id, other), static_cast<float>(s * t)) << id << " " << other;
          }
        }
      }
      EXPECT_FALSE(test::HasItemScore(feed.index, kMatrixNewItem));
      return;
    }

    EXPECT_FALSE(prepared->deduped);
    ASSERT_FALSE(result.deduped);
    ASSERT_TRUE(result.transition.has_value());
    EXPECT_EQ(stats.deduped_events, 0U);
    EXPECT_EQ(stats.total_events, kMatrixLimit + 1);

    if (row.incoming == Incoming::kExistingItem) {
      // A state the list holds needs no room, whatever its score-0 states.
      EXPECT_FALSE(result.transition->evicted.has_value());
      EXPECT_FALSE(result.transition->negative_signal);
      EXPECT_EQ(stats.states_evicted, 0U);
      std::vector<std::string> expected = Without(list, {kMatrixExistingItem});
      expected.emplace_back(kMatrixExistingItem);
      EXPECT_EQ(states, expected);
      for (const auto& [id, s] : list) {
        if (id != kMatrixExistingItem) {
          EXPECT_FLOAT_EQ(feed.index.GetScore(kMatrixExistingItem, id), static_cast<float>(kMatrixRewrittenScore * s))
              << id;
        }
      }
      return;
    }

    const std::string victim = MatrixVictim(row.zero_in_list);
    const int victim_score = score_of(victim);
    EXPECT_EQ(stats.states_evicted, 1U);
    std::vector<std::string> expected = Without(list, {victim});
    expected.emplace_back(kMatrixNewItem);
    EXPECT_EQ(states, expected);
    EXPECT_EQ(result.transition->evicted.has_value(), row.retract_on_evict);
    if (result.transition->evicted.has_value()) {
      EXPECT_EQ(result.transition->evicted->item_id, victim);
      EXPECT_EQ(result.transition->evicted->score, victim_score);
    }
    // Only a positive state is dropped when the list has no score-0 state.
    EXPECT_EQ(victim_score == 0, has_zero);

    const bool zero_incoming = row.incoming == Incoming::kZeroNewItem;
    EXPECT_EQ(result.transition->negative_signal, zero_incoming);
    for (const auto& [id, s] : list) {
      if (id == victim) {
        continue;
      }
      // The new state pairs with the kept ones; a DEL takes score * weight off each positive one when signals apply.
      float expected_new = static_cast<float>(kMatrixNewScore * s);
      if (zero_incoming) {
        expected_new = row.negative_signals ? static_cast<float>(-s * kMatrixNegativeWeight) : 0.0F;
      }
      EXPECT_FLOAT_EQ(feed.index.GetScore(kMatrixNewItem, id), expected_new) << id;
      // A dropped positive state keeps its pairs unless they are retracted.
      const float expected_victim = row.retract_on_evict ? 0.0F : static_cast<float>(victim_score * s);
      EXPECT_FLOAT_EQ(feed.index.GetScore(victim, id), expected_victim) << id;
      for (const auto& [other, t] : list) {
        if (other != victim && other != id) {
          EXPECT_FLOAT_EQ(feed.index.GetScore(id, other), static_cast<float>(s * t)) << id << " " << other;
        }
      }
    }
  }

  /// A restored full list is trimmed to two states; the report lists the drops in drop order, then the kept states.
  static void RunEnforceLimitsRow(const EvictionOrderRow& row) {
    EventStore store(RowConfig(row, 2));
    const auto list = MatrixList(row.zero_in_list);
    uint64_t timestamp = 1001;
    for (const auto& [id, score] : list) {
      ASSERT_TRUE(store.RestoreState(kMatrixContext, MakeState(id, score, timestamp++)).has_value());
    }

    const auto evicted = store.EnforceLimits();

    const auto victims = MatrixTrimVictims(row.zero_in_list);
    const auto kept = Without(list, victims);
    EXPECT_EQ(ItemIds(store.GetStates(kMatrixContext)), kept);
    EXPECT_EQ(store.GetStatistics().states_evicted, victims.size());
    if (!row.retract_on_evict) {
      EXPECT_TRUE(evicted.empty());
      return;
    }
    ASSERT_EQ(evicted.size(), 1U);
    EXPECT_EQ(evicted[0].dropped, victims.size());
    std::vector<std::string> reported = victims;
    reported.insert(reported.end(), kept.begin(), kept.end());
    EXPECT_EQ(ItemIds(evicted[0].states), reported);
  }
};

TEST_P(EvictionOrderMatrixTest, DroppedStateFollowsTheZeroFirstRule) {
  const EvictionOrderRow& row = GetParam();
  if (row.path == EvictionPath::kEnforceLimits) {
    RunEnforceLimitsRow(row);
  } else {
    RunLiveRow(row);
  }
}

INSTANTIATE_TEST_SUITE_P(Pairwise, EvictionOrderMatrixTest, ::testing::ValuesIn(kEvictionOrderRows),
                         EvictionOrderRowName);

// ============================================================================
// Context limit matrix: a score-0 event never makes the store drop a context. Pairwise over the verb,
// whether the event's context exists, the context limit and the path, three-wise over the first three
// (generated by a covering-array tool, 31 rows); every path meets a score-0 event for a new context at
// the limit.
// ============================================================================

enum class LimitVerb { kDel, kSet0, kAdd0, kSetPositive, kAddPositive };
enum class TargetContext { kAbsent, kPresent };
enum class ContextLimit { kBelow, kReached, kUnlimited };
enum class ApplyPath { kLive, kReplay, kLegacyRestore };

struct ContextLimitRow {
  LimitVerb verb;
  TargetContext target;
  ContextLimit limit;
  ApplyPath path;
};

constexpr ContextLimitRow kContextLimitRows[] = {
    {LimitVerb::kDel, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kReplay},
    {LimitVerb::kDel, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kLegacyRestore},
    {LimitVerb::kSet0, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kReplay},
    {LimitVerb::kAddPositive, TargetContext::kAbsent, ContextLimit::kBelow, ApplyPath::kLive},
    {LimitVerb::kSetPositive, TargetContext::kPresent, ContextLimit::kBelow, ApplyPath::kLegacyRestore},
    {LimitVerb::kAddPositive, TargetContext::kPresent, ContextLimit::kUnlimited, ApplyPath::kLegacyRestore},
    {LimitVerb::kAddPositive, TargetContext::kPresent, ContextLimit::kReached, ApplyPath::kReplay},
    {LimitVerb::kAdd0, TargetContext::kAbsent, ContextLimit::kBelow, ApplyPath::kReplay},
    {LimitVerb::kAdd0, TargetContext::kPresent, ContextLimit::kReached, ApplyPath::kLive},
    {LimitVerb::kSet0, TargetContext::kPresent, ContextLimit::kUnlimited, ApplyPath::kLive},
    {LimitVerb::kDel, TargetContext::kPresent, ContextLimit::kUnlimited, ApplyPath::kLive},
    {LimitVerb::kSetPositive, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kLive},
    {LimitVerb::kAddPositive, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kLegacyRestore},
    {LimitVerb::kSet0, TargetContext::kAbsent, ContextLimit::kBelow, ApplyPath::kLegacyRestore},
    {LimitVerb::kAdd0, TargetContext::kAbsent, ContextLimit::kReached, ApplyPath::kLive},
    {LimitVerb::kAdd0, TargetContext::kAbsent, ContextLimit::kUnlimited, ApplyPath::kLegacyRestore},
    {LimitVerb::kSetPositive, TargetContext::kPresent, ContextLimit::kReached, ApplyPath::kLive},
    {LimitVerb::kDel, TargetContext::kPresent, ContextLimit::kBelow, ApplyPath::kReplay},
    {LimitVerb::kDel, TargetContext::kAbsent, ContextLimit::kBelow, ApplyPath::kReplay},
    {LimitVerb::kSetPositive, TargetContext::kPresent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kDel, TargetContext::kAbsent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kSetPositive, TargetContext::kAbsent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kAdd0, TargetContext::kPresent, ContextLimit::kBelow, ApplyPath::kLegacyRestore},
    {LimitVerb::kAddPositive, TargetContext::kAbsent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kAdd0, TargetContext::kPresent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kSet0, TargetContext::kAbsent, ContextLimit::kUnlimited, ApplyPath::kReplay},
    {LimitVerb::kSet0, TargetContext::kPresent, ContextLimit::kBelow, ApplyPath::kLive},
    {LimitVerb::kSetPositive, TargetContext::kAbsent, ContextLimit::kBelow, ApplyPath::kLive},
    {LimitVerb::kAddPositive, TargetContext::kPresent, ContextLimit::kBelow, ApplyPath::kLive},
    {LimitVerb::kDel, TargetContext::kPresent, ContextLimit::kReached, ApplyPath::kReplay},
    {LimitVerb::kSet0, TargetContext::kPresent, ContextLimit::kReached, ApplyPath::kLegacyRestore},
};

constexpr const char* kLimitOldestContext = "oldest";
constexpr const char* kLimitNewestContext = "newest";
constexpr const char* kLimitNewContext = "fresh";
constexpr const char* kLimitItem = "x";
constexpr uint64_t kLimitEventTimestamp = 2000;

std::string ContextLimitRowName(const ::testing::TestParamInfo<ContextLimitRow>& info) {
  const ContextLimitRow& row = info.param;
  static constexpr const char* kVerbs[] = {"Del", "Set0", "Add0", "SetPositive", "AddPositive"};
  static constexpr const char* kTargets[] = {"AbsentContext", "PresentContext"};
  static constexpr const char* kLimits[] = {"BelowLimit", "AtLimit", "Unlimited"};
  static constexpr const char* kPaths[] = {"Live", "Replay", "LegacyRestore"};
  return std::to_string(info.index) + "_" + kVerbs[static_cast<int>(row.verb)] + "_" +
         kTargets[static_cast<int>(row.target)] + "_" + kLimits[static_cast<int>(row.limit)] + "_" +
         kPaths[static_cast<int>(row.path)];
}

class ContextLimitMatrixTest : public ::testing::TestWithParam<ContextLimitRow> {};

TEST_P(ContextLimitMatrixTest, ZeroScoreEventForANewContextAtTheContextLimitChangesNothing) {
  const ContextLimitRow& row = GetParam();
  auto config = MakeStateConfig();
  // Two contexts are written first: a limit of 3 leaves room, a limit of 2 is reached.
  config.max_contexts = row.limit == ContextLimit::kBelow ? 3U : (row.limit == ContextLimit::kReached ? 2U : 0U);
  EventStore store(config);
  ASSERT_TRUE(Apply(store, kLimitOldestContext, "a", 10, EventType::SET, 1000).has_value());
  ASSERT_TRUE(Apply(store, kLimitNewestContext, "b", 20, EventType::SET, 1001).has_value());

  int score = 0;
  EventType type = EventType::SET;
  switch (row.verb) {
    case LimitVerb::kDel:
      type = EventType::DEL;
      break;
    case LimitVerb::kSet0:
      break;
    case LimitVerb::kAdd0:
      type = EventType::ADD;
      break;
    case LimitVerb::kSetPositive:
      score = 40;
      break;
    case LimitVerb::kAddPositive:
      type = EventType::ADD;
      score = 30;
      break;
  }
  // The present target is the least recently written context, so a write to it moves it.
  const std::string ctx = row.target == TargetContext::kPresent ? kLimitOldestContext : kLimitNewContext;
  const bool new_context = row.target == TargetContext::kAbsent;
  const bool expect_noop = score == 0 && new_context && row.limit == ContextLimit::kReached;
  const bool expect_context_eviction = !expect_noop && new_context && row.limit == ContextLimit::kReached;

  const auto before = store.GetStatistics();
  const auto order_before = store.GetContextsByWriteRecency();

  switch (row.path) {
    case ApplyPath::kLive: {
      const auto prepared = store.PrepareEvent(ctx, kLimitItem, score, type, kLimitEventTimestamp);
      ASSERT_TRUE(prepared.has_value());
      EXPECT_EQ(prepared->deduped, expect_noop);
      const auto result = Apply(store, ctx, kLimitItem, score, type, kLimitEventTimestamp);
      ASSERT_TRUE(result.has_value());
      EXPECT_EQ(result->deduped, expect_noop);
      EXPECT_EQ(result->transition.has_value(), !expect_noop);
      EXPECT_TRUE(result->evicted_context.empty());
      break;
    }
    case ApplyPath::kReplay: {
      const auto result = store.ReplayEvent(ctx, Event(kLimitItem, score, kLimitEventTimestamp, type), 0.0);
      ASSERT_TRUE(result.has_value());
      EXPECT_EQ(result->deduped, expect_noop);
      EXPECT_EQ(result->transition.has_value(), !expect_noop);
      break;
    }
    case ApplyPath::kLegacyRestore:
      ASSERT_TRUE(store.RestoreLegacyEvent(ctx, Event(kLimitItem, score, kLimitEventTimestamp, type)).has_value());
      break;
  }

  const auto after = store.GetStatistics();
  if (expect_noop) {
    EXPECT_FALSE(store.HasContext(kLimitNewContext));
    EXPECT_EQ(store.GetContextsByWriteRecency(), order_before);
    EXPECT_EQ(after.active_contexts, before.active_contexts);
    EXPECT_EQ(after.contexts_evicted, before.contexts_evicted);
    EXPECT_EQ(after.total_events, before.total_events);
    EXPECT_EQ(after.deduped_events, before.deduped_events + 1);
    EXPECT_EQ(after.stored_states, before.stored_states);
    return;
  }

  const auto states = store.GetStates(ctx);
  ASSERT_FALSE(states.empty());
  EXPECT_EQ(states.back().item_id, kLimitItem);
  EXPECT_EQ(states.back().score, score);
  EXPECT_EQ(states.back().timestamp, kLimitEventTimestamp);
  EXPECT_EQ(store.GetContextsByWriteRecency().back(), ctx);
  EXPECT_EQ(after.total_events, before.total_events + 1);
  EXPECT_EQ(after.deduped_events, before.deduped_events);
  EXPECT_EQ(after.contexts_evicted, before.contexts_evicted + (expect_context_eviction ? 1U : 0U));
  // The oldest context makes room for a new one at the limit; anything else keeps both.
  EXPECT_EQ(store.HasContext(kLimitOldestContext), !expect_context_eviction);
  EXPECT_TRUE(store.HasContext(kLimitNewestContext));
  EXPECT_EQ(after.active_contexts, before.active_contexts + (new_context && !expect_context_eviction ? 1U : 0U));
}

INSTANTIATE_TEST_SUITE_P(Pairwise, ContextLimitMatrixTest, ::testing::ValuesIn(kContextLimitRows), ContextLimitRowName);

}  // namespace
}  // namespace nvecd::events
