/**
 * @file event_type_test.cpp
 * @brief Unit tests for the ADD/SET/DEL verbs as seen through a context's states
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "events/event_store.h"

namespace nvecd::events {

class EventTypeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.context_buffer_size = 50;
    config_.dedup_window_sec = 60;
    config_.dedup_cache_size = 1000;
  }

  /// Apply a live event at a fixed timestamp; a rejected event fails the test.
  static EventStore::IngestResult Apply(EventStore& store, const std::string& item_id, int score, EventType type) {
    auto result = store.ApplyEvent("user1", item_id, score, type, kTimestamp, 0.0);
    if (!result) {
      ADD_FAILURE() << "event rejected: " << result.error().message();
      return {};
    }
    return *result;
  }

  /// (item, score) of every state of the context, oldest change first.
  static std::vector<std::pair<std::string, int>> Scores(const EventStore& store) {
    std::vector<std::pair<std::string, int>> scores;
    for (const auto& state : store.GetStates("user1")) {
      scores.emplace_back(state.item_id, state.score);
    }
    return scores;
  }

  using ScoreList = std::vector<std::pair<std::string, int>>;

  static constexpr uint64_t kTimestamp = 1000;
  config::EventsConfig config_;
};

// ============================================================================
// ADD
// ============================================================================

TEST_F(EventTypeTest, AddCreatesAState) {
  EventStore store(config_);

  const auto added = Apply(store, "item1", 100, EventType::ADD);
  ASSERT_TRUE(added.transition.has_value());
  EXPECT_FALSE(added.transition->before.has_value());
  EXPECT_FALSE(added.transition->negative_signal);

  const auto states = store.GetStates("user1");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].item_id, "item1");
  EXPECT_EQ(states[0].score, 100);
  EXPECT_EQ(states[0].timestamp, kTimestamp);
}

TEST_F(EventTypeTest, AddAccumulatesIntoOneState) {
  EventStore store(config_);

  Apply(store, "item1", 60, EventType::ADD);
  Apply(store, "item1", 30, EventType::ADD);
  EXPECT_EQ(Scores(store), (ScoreList{{"item1", 90}}));

  // The same ADD again inside the window is a repeat.
  EXPECT_TRUE(Apply(store, "item1", 30, EventType::ADD).deduped);
  EXPECT_EQ(Scores(store), (ScoreList{{"item1", 90}}));

  // 90 + 20 saturates at the maximum.
  Apply(store, "item1", 20, EventType::ADD);
  EXPECT_EQ(Scores(store), (ScoreList{{"item1", kMaxStateScore}}));

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 3U);
  EXPECT_EQ(stats.deduped_events, 1U);
  EXPECT_EQ(stats.stored_states, 1U);
}

// ============================================================================
// SET
// ============================================================================

TEST_F(EventTypeTest, SetCreatesAState) {
  EventStore store(config_);

  Apply(store, "like:item1", 100, EventType::SET);

  EXPECT_EQ(Scores(store), (ScoreList{{"like:item1", 100}}));
}

TEST_F(EventTypeTest, SetIsIdempotent) {
  EventStore store(config_);

  EXPECT_FALSE(Apply(store, "like:item1", 100, EventType::SET).deduped);
  EXPECT_TRUE(Apply(store, "like:item1", 100, EventType::SET).deduped);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 1U);
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventTypeTest, SetOverwritesTheState) {
  EventStore store(config_);

  Apply(store, "like:item1", 100, EventType::SET);
  const auto off = Apply(store, "like:item1", 0, EventType::SET);
  ASSERT_TRUE(off.transition.has_value());
  ASSERT_TRUE(off.transition->before.has_value());
  EXPECT_EQ(off.transition->before->score, 100);
  // SET 0 clears the signal without sending a negative one.
  EXPECT_FALSE(off.transition->negative_signal);

  // The state stays, scored zero.
  EXPECT_EQ(Scores(store), (ScoreList{{"like:item1", 0}}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 2U);
  EXPECT_EQ(stats.deduped_events, 0U);
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventTypeTest, SetFollowsEveryChangeOfAWeight) {
  EventStore store(config_);

  Apply(store, "bookmark:item1", 100, EventType::SET);
  Apply(store, "bookmark:item1", 50, EventType::SET);
  EXPECT_TRUE(Apply(store, "bookmark:item1", 50, EventType::SET).deduped);
  Apply(store, "bookmark:item1", 20, EventType::SET);

  EXPECT_EQ(Scores(store), (ScoreList{{"bookmark:item1", 20}}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 3U);
  EXPECT_EQ(stats.deduped_events, 1U);
}

TEST_F(EventTypeTest, SetAfterAddReplacesTheAccumulatedScore) {
  EventStore store(config_);

  Apply(store, "item1", 60, EventType::ADD);
  Apply(store, "item1", 30, EventType::ADD);
  Apply(store, "item1", 10, EventType::SET);

  EXPECT_EQ(Scores(store), (ScoreList{{"item1", 10}}));
}

// ============================================================================
// DEL
// ============================================================================

TEST_F(EventTypeTest, DelOfAnItemTheContextNeverHeldCreatesAZeroState) {
  EventStore store(config_);

  const auto deleted = Apply(store, "like:item1", 0, EventType::DEL);
  ASSERT_TRUE(deleted.transition.has_value());
  EXPECT_FALSE(deleted.transition->before.has_value());
  EXPECT_TRUE(deleted.transition->negative_signal);

  EXPECT_EQ(Scores(store), (ScoreList{{"like:item1", 0}}));
}

TEST_F(EventTypeTest, ZeroScoreEventForAnUnseenItemInAFullPositiveContextChangesNothing) {
  config_.context_buffer_size = 3;
  const std::vector<std::pair<const char*, EventType>> verbs = {
      {"DEL", EventType::DEL}, {"SET 0", EventType::SET}, {"ADD 0", EventType::ADD}};
  for (const auto& [name, type] : verbs) {
    SCOPED_TRACE(name);
    EventStore store(config_);
    Apply(store, "item1", 10, EventType::SET);
    Apply(store, "item2", 20, EventType::SET);
    Apply(store, "item3", 30, EventType::SET);
    const auto before = store.GetStatistics();

    // The list is full and has no score-0 state, so the new score-0 state would be the one dropped.
    const auto prepared = store.PrepareEvent("user1", "unseen", 0, type, kTimestamp);
    ASSERT_TRUE(prepared.has_value());
    EXPECT_TRUE(prepared->deduped);
    const auto result = Apply(store, "unseen", 0, type);
    EXPECT_TRUE(result.deduped);
    EXPECT_FALSE(result.transition.has_value());
    EXPECT_TRUE(result.evicted_context.empty());

    EXPECT_EQ(Scores(store), (ScoreList{{"item1", 10}, {"item2", 20}, {"item3", 30}}));
    const auto after = store.GetStatistics();
    EXPECT_EQ(after.total_events, before.total_events);
    EXPECT_EQ(after.deduped_events, before.deduped_events + 1);
    EXPECT_EQ(after.states_evicted, 0U);
    EXPECT_EQ(after.stored_states, 3U);
  }
}

TEST_F(EventTypeTest, DelIgnoresTheRequestScore) {
  EventStore store(config_);
  Apply(store, "like:item1", 80, EventType::SET);

  // Even a score outside the valid range: DEL carries no weight.
  Apply(store, "like:item1", 777, EventType::DEL);

  EXPECT_EQ(Scores(store), (ScoreList{{"like:item1", 0}}));
}

TEST_F(EventTypeTest, DelIsIdempotent) {
  EventStore store(config_);

  EXPECT_FALSE(Apply(store, "like:item1", 0, EventType::DEL).deduped);
  EXPECT_TRUE(Apply(store, "like:item1", 0, EventType::DEL).deduped);

  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 1U);
  EXPECT_EQ(stats.deduped_events, 1U);
  EXPECT_EQ(stats.stored_states, 1U);
}

TEST_F(EventTypeTest, DelAfterSetZeroChangesNothing) {
  EventStore store(config_);

  Apply(store, "like:item1", 100, EventType::SET);
  Apply(store, "like:item1", 0, EventType::SET);

  // The state is already zero at this timestamp, whichever verb put it there.
  const auto deleted = Apply(store, "like:item1", 0, EventType::DEL);
  EXPECT_TRUE(deleted.deduped);
  EXPECT_FALSE(deleted.transition.has_value());
}

// ============================================================================
// Mixed verbs
// ============================================================================

TEST_F(EventTypeTest, MixedVerbsOnDistinctItemsKeepOneStateEach) {
  EventStore store(config_);

  Apply(store, "view:item1", 100, EventType::ADD);
  Apply(store, "click:item2", 95, EventType::ADD);
  Apply(store, "like:item1", 100, EventType::SET);
  Apply(store, "bookmark:item2", 80, EventType::SET);
  Apply(store, "like:item3", 0, EventType::DEL);

  EXPECT_EQ(
      Scores(store),
      (ScoreList{
          {"view:item1", 100}, {"click:item2", 95}, {"like:item1", 100}, {"bookmark:item2", 80}, {"like:item3", 0}}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 5U);
  EXPECT_EQ(stats.deduped_events, 0U);
  EXPECT_EQ(stats.stored_states, 5U);
}

TEST_F(EventTypeTest, RealWorldScenario) {
  EventStore store(config_);

  Apply(store, "view:item1", 100, EventType::ADD);
  Apply(store, "like:item1", 100, EventType::SET);
  // A network retry of the like.
  EXPECT_TRUE(Apply(store, "like:item1", 100, EventType::SET).deduped);
  // A bookmark whose priority is lowered afterwards.
  Apply(store, "bookmark:item1", 100, EventType::SET);
  Apply(store, "bookmark:item1", 50, EventType::SET);
  // Unlike, then remove the bookmark and retry the removal.
  Apply(store, "like:item1", 0, EventType::SET);
  Apply(store, "bookmark:item1", 0, EventType::DEL);
  EXPECT_TRUE(Apply(store, "bookmark:item1", 0, EventType::DEL).deduped);

  // One state per item, ordered by its last change.
  EXPECT_EQ(Scores(store), (ScoreList{{"view:item1", 100}, {"like:item1", 0}, {"bookmark:item1", 0}}));
  const auto stats = store.GetStatistics();
  EXPECT_EQ(stats.total_events, 6U);
  EXPECT_EQ(stats.deduped_events, 2U);
  EXPECT_EQ(stats.stored_states, 3U);
}

}  // namespace nvecd::events
