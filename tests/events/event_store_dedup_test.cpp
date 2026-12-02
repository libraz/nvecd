/**
 * @file event_store_dedup_test.cpp
 * @brief Unit tests for EventStore deduplication
 */

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "events/event_store.h"

namespace nvecd::events {

class EventStoreDeduplicationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.context_buffer_size = 50;
    config_.dedup_window_sec = 60;
    config_.dedup_cache_size = 1000;
  }

  /// Apply a live event at decay position 0; a rejected event fails the test.
  static EventStore::IngestResult Apply(EventStore& store, const std::string& ctx, const std::string& item_id,
                                        int score, EventType type, uint64_t timestamp) {
    auto result = store.ApplyEvent(ctx, item_id, score, type, timestamp, 0.0);
    if (!result) {
      ADD_FAILURE() << "event rejected: " << result.error().message();
      return {};
    }
    return *result;
  }

  /// The score of the only state @p ctx holds.
  static int SoleScore(const EventStore& store, const std::string& ctx) {
    const auto states = store.GetStates(ctx);
    EXPECT_EQ(states.size(), 1U);
    return states.empty() ? -1 : states.front().score;
  }

  config::EventsConfig config_;
};

TEST_F(EventStoreDeduplicationTest, InWindowAddRepeatIsIgnored) {
  EventStore store(config_);

  const auto first = Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  EXPECT_FALSE(first.deduped);
  ASSERT_TRUE(first.transition.has_value());

  const auto repeat = Apply(store, "user1", "item1", 40, EventType::ADD, 1010);
  EXPECT_TRUE(repeat.deduped);
  EXPECT_FALSE(repeat.transition.has_value());

  // The repeat neither accumulated nor moved the timestamp.
  const auto states = store.GetStates("user1");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].score, 40);
  EXPECT_EQ(states[0].timestamp, 1000U);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 1U);
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventStoreDeduplicationTest, AddWithADifferentScoreIsNotARepeat) {
  EventStore store(config_);

  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  const auto other_score = Apply(store, "user1", "item1", 30, EventType::ADD, 1010);
  EXPECT_FALSE(other_score.deduped);

  EXPECT_EQ(SoleScore(store, "user1"), 70);
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 2U);
  EXPECT_EQ(stats.deduped_events, 0U);
}

TEST_F(EventStoreDeduplicationTest, DifferentContextIsNotARepeat) {
  EventStore store(config_);

  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  const auto other_context = Apply(store, "user2", "item1", 40, EventType::ADD, 1000);
  EXPECT_FALSE(other_context.deduped);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 2U);
  EXPECT_EQ(stats.deduped_events, 0U);
  EXPECT_EQ(stats.stored_states, 2U);
  EXPECT_EQ(store.GetContextCount(), 2U);
}

TEST_F(EventStoreDeduplicationTest, WindowIsMeasuredInEventTime) {
  EventStore store(config_);
  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);

  // The window bound is inclusive.
  EXPECT_TRUE(Apply(store, "user1", "item1", 40, EventType::ADD, 1060).deduped);
  EXPECT_EQ(SoleScore(store, "user1"), 40);

  // One second past it the same ADD accumulates.
  EXPECT_FALSE(Apply(store, "user1", "item1", 40, EventType::ADD, 1061).deduped);
  EXPECT_EQ(SoleScore(store, "user1"), 80);
}

TEST_F(EventStoreDeduplicationTest, ManyRepeatsCountOnce) {
  EventStore store(config_);

  for (int i = 0; i < 100; ++i) {
    Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  }

  EXPECT_EQ(SoleScore(store, "user1"), 40);
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 99U);
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventStoreDeduplicationTest, WithoutAWindowEveryAddAccumulates) {
  config_.dedup_window_sec = 0;
  EventStore store(config_);

  EXPECT_FALSE(Apply(store, "user1", "item1", 40, EventType::ADD, 1000).deduped);
  EXPECT_FALSE(Apply(store, "user1", "item1", 40, EventType::ADD, 1000).deduped);

  EXPECT_EQ(SoleScore(store, "user1"), 80);
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 2U);
  EXPECT_EQ(stats.deduped_events, 0U);
}

TEST_F(EventStoreDeduplicationTest, ClearResetsStatsAndTheWindow) {
  EventStore store(config_);
  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);

  auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 1U);

  store.Clear();

  stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 0U);
  EXPECT_EQ(stats.deduped_events, 0U);
  EXPECT_EQ(stats.stored_states, 0U);
  EXPECT_EQ(store.GetContextCount(), 0U);

  // The window no longer remembers the ADD.
  EXPECT_FALSE(Apply(store, "user1", "item1", 40, EventType::ADD, 1000).deduped);
}

TEST_F(EventStoreDeduplicationTest, MixedRepeatsAndFirstEvents) {
  EventStore store(config_);

  Apply(store, "user1", "item1", 40, EventType::ADD, 1000);
  Apply(store, "user1", "item2", 30, EventType::ADD, 1000);
  EXPECT_TRUE(Apply(store, "user1", "item1", 40, EventType::ADD, 1000).deduped);
  Apply(store, "user1", "item3", 20, EventType::ADD, 1000);
  EXPECT_TRUE(Apply(store, "user1", "item2", 30, EventType::ADD, 1000).deduped);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 3U);
  EXPECT_EQ(stats.deduped_events, 2U);
  EXPECT_EQ(stats.stored_states, 3U);
}

// The window records accepted events only: an ADD that could not change the
// state must not make a later, effective ADD look like its repeat.
TEST_F(EventStoreDeduplicationTest, AddThatChangesNothingNeverEntersTheWindow) {
  EventStore store(config_);
  Apply(store, "ctx", "item", 100, EventType::SET, 1000);

  // Saturated and not newer: nothing to change.
  EXPECT_TRUE(Apply(store, "ctx", "item", 40, EventType::ADD, 1000).deduped);

  Apply(store, "ctx", "item", 0, EventType::SET, 1000);
  const auto effective = Apply(store, "ctx", "item", 40, EventType::ADD, 1005);
  EXPECT_FALSE(effective.deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 40);
}

TEST_F(EventStoreDeduplicationTest, SetAndDelAreNeverJudgedAgainstTheWindow) {
  EventStore store(config_);

  // The same SET and DEL twice within the window: each one changes the state, so each is applied.
  EXPECT_FALSE(Apply(store, "ctx", "item", 40, EventType::SET, 1000).deduped);
  EXPECT_FALSE(Apply(store, "ctx", "item", 0, EventType::DEL, 1000).deduped);
  EXPECT_FALSE(Apply(store, "ctx", "item", 40, EventType::SET, 1000).deduped);
  EXPECT_FALSE(Apply(store, "ctx", "item", 0, EventType::DEL, 1000).deduped);

  EXPECT_EQ(SoleScore(store, "ctx"), 0);
  EXPECT_EQ(store.GetStatistics().deduped_events, 0U);
}

TEST_F(EventStoreDeduplicationTest, SecondDelAfterReAddIsApplied) {
  EventStore store(config_);
  Apply(store, "ctx", "item", 80, EventType::ADD, 1000);

  const auto first_del = Apply(store, "ctx", "item", 0, EventType::DEL, 1001);
  EXPECT_FALSE(first_del.deduped);
  ASSERT_TRUE(first_del.transition.has_value());
  EXPECT_TRUE(first_del.transition->negative_signal);

  // Same score, same timestamp: the repeat changes nothing.
  EXPECT_TRUE(Apply(store, "ctx", "item", 0, EventType::DEL, 1001).deduped);

  // Outside the window of the first ADD.
  EXPECT_FALSE(Apply(store, "ctx", "item", 80, EventType::ADD, 2000).deduped);

  const auto prepared = store.PrepareEvent("ctx", "item", 0, EventType::DEL, 2001);
  ASSERT_TRUE(prepared);
  EXPECT_FALSE(prepared->deduped);
  const auto second_del = Apply(store, "ctx", "item", 0, EventType::DEL, 2001);
  EXPECT_FALSE(second_del.deduped);
  ASSERT_TRUE(second_del.transition.has_value());
  EXPECT_TRUE(second_del.transition->negative_signal);
}

TEST_F(EventStoreDeduplicationTest, PrepareEventPreviewsWithoutRecording) {
  EventStore store(config_);

  // Previewing twice shows the preview itself left no trace in the window.
  for (int i = 0; i < 2; ++i) {
    const auto prepared = store.PrepareEvent("ctx", "item", 40, EventType::ADD, 1000);
    ASSERT_TRUE(prepared);
    EXPECT_FALSE(prepared->deduped);
  }
  EXPECT_EQ(store.GetContextCount(), 0U);

  Apply(store, "ctx", "item", 40, EventType::ADD, 1000);

  const auto repeat = store.PrepareEvent("ctx", "item", 40, EventType::ADD, 1010);
  ASSERT_TRUE(repeat);
  EXPECT_TRUE(repeat->deduped);
  const auto unchanged = store.PrepareEvent("ctx", "item", 40, EventType::SET, 1000);
  ASSERT_TRUE(unchanged);
  EXPECT_TRUE(unchanged->deduped);
  const auto changing = store.PrepareEvent("ctx", "item", 50, EventType::SET, 1000);
  ASSERT_TRUE(changing);
  EXPECT_FALSE(changing->deduped);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 0U);
}

// A logged ADD was accepted live, so replay seeds the window the way the live accept did.
TEST_F(EventStoreDeduplicationTest, ReplaySeedsTheAddWindow) {
  EventStore store(config_);
  const auto replayed = store.ReplayEvent("ctx", Event("item", 42, 1000, EventType::ADD), 0.0);
  ASSERT_TRUE(replayed);
  ASSERT_TRUE(replayed->transition.has_value());

  EXPECT_TRUE(Apply(store, "ctx", "item", 42, EventType::ADD, 1030).deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 42);

  EXPECT_FALSE(Apply(store, "ctx", "item", 42, EventType::ADD, 1100).deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 84);
}

// Replay does not judge the window: the record passed it once already.
TEST_F(EventStoreDeduplicationTest, ReplayAppliesAnAddTheWindowAlreadyHolds) {
  EventStore store(config_);
  Apply(store, "ctx", "item", 42, EventType::ADD, 1000);

  const auto replayed = store.ReplayEvent("ctx", Event("item", 42, 1010, EventType::ADD), 0.0);
  ASSERT_TRUE(replayed);
  EXPECT_FALSE(replayed->deduped);
  ASSERT_TRUE(replayed->transition.has_value());
  ASSERT_TRUE(replayed->transition->before.has_value());
  EXPECT_EQ(replayed->transition->before->score, 42);
  EXPECT_EQ(replayed->transition->after.score, 84);
  EXPECT_EQ(replayed->transition->after.timestamp, 1010U);

  EXPECT_TRUE(Apply(store, "ctx", "item", 42, EventType::ADD, 1020).deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 84);
}

TEST_F(EventStoreDeduplicationTest, ReplayOfARecordThatChangesNothingIsDeduped) {
  EventStore store(config_);
  Apply(store, "ctx", "item", 42, EventType::SET, 1000);

  const auto replayed = store.ReplayEvent("ctx", Event("item", 42, 1000, EventType::SET), 0.0);
  ASSERT_TRUE(replayed);
  EXPECT_TRUE(replayed->deduped);
  EXPECT_FALSE(replayed->transition.has_value());
}

TEST_F(EventStoreDeduplicationTest, ReplayRejectsInvalidEvents) {
  EventStore store(config_);
  EXPECT_FALSE(store.ReplayEvent("ctx", Event("item", 101, 1000, EventType::ADD), 0.0));
  // A logged DEL carries score 0; replay does not rewrite the record.
  EXPECT_FALSE(store.ReplayEvent("ctx", Event("item", 5, 1000, EventType::DEL), 0.0));
  EXPECT_TRUE(store.GetStates("ctx").empty());
  EXPECT_EQ(store.GetContextCount(), 0U);
}

// A state does not carry the score of the event that set it, so restoring one seeds nothing.
TEST_F(EventStoreDeduplicationTest, RestoredStateDoesNotSeedTheWindow) {
  EventStore store(config_);
  ASSERT_TRUE(store.RestoreState("ctx", ItemState{"item", 42, 1000, 0.0}));

  EXPECT_FALSE(Apply(store, "ctx", "item", 42, EventType::ADD, 1030).deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 84);
}

TEST_F(EventStoreDeduplicationTest, RestoredLegacyEventDoesNotSeedTheWindow) {
  EventStore store(config_);
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("item", 42, 1000, EventType::ADD)));
  // Restoring the same event again is not judged either.
  ASSERT_TRUE(store.RestoreLegacyEvent("ctx", Event("item", 42, 1000, EventType::ADD)));
  EXPECT_EQ(SoleScore(store, "ctx"), 84);

  EXPECT_FALSE(Apply(store, "ctx", "item", 10, EventType::ADD, 1030).deduped);
  EXPECT_FALSE(Apply(store, "ctx", "item", 42, EventType::ADD, 1030).deduped);
  EXPECT_EQ(SoleScore(store, "ctx"), 100);
}

// The window check, its update and the state change are one transaction, so
// concurrent identical ADDs cannot all pass the check.
TEST_F(EventStoreDeduplicationTest, ConcurrentDuplicateAddsAreAppliedExactlyOnce) {
  EventStore store(config_);
  constexpr int kThreads = 64;
  std::atomic<int> accepted{0};
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&]() {
      const auto result = store.ApplyEvent("ctx", "item", 42, EventType::ADD, 1000, 0.0);
      if (!result) {
        failures.fetch_add(1, std::memory_order_relaxed);
      } else if (!result->deduped) {
        accepted.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(accepted.load(), 1);
  EXPECT_EQ(SoleScore(store, "ctx"), 42);
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, static_cast<uint64_t>(kThreads - 1));
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventStoreDeduplicationTest, ConcurrentSetsLeaveOneStateThatARepeatCannotChange) {
  EventStore store(config_);
  constexpr int kThreads = 8;
  constexpr int kRounds = 8;

  std::atomic<int> ready{0};
  std::atomic<bool> start{false};
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&, i]() {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int round = 0; round < kRounds; ++round) {
        const int score = 1 + ((i * 17 + round * 31) % 100);
        const auto result = store.ApplyEvent("ctx", "shared-state", score, EventType::SET,
                                             100000 + static_cast<uint64_t>(i * kRounds + round), 0.0);
        if (!result) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != kThreads) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (auto& worker : workers) {
    worker.join();
  }
  ASSERT_EQ(failures.load(), 0);

  const auto states = store.GetStates("ctx");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].item_id, "shared-state");
  // The timestamp is the newest one any thread sent, whatever order they ran in.
  EXPECT_EQ(states[0].timestamp, 100000U + kThreads * kRounds - 1);

  const auto repeat = Apply(store, "ctx", "shared-state", states[0].score, EventType::SET, states[0].timestamp);
  EXPECT_TRUE(repeat.deduped);
  EXPECT_EQ(store.GetStates("ctx").size(), 1U);
}

}  // namespace nvecd::events
