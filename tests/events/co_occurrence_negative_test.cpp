/**
 * @file co_occurrence_negative_test.cpp
 * @brief Tests for negative signal handling on DEL events
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../utils/item_store_probes.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"

namespace nvecd::events {
namespace {

using test::EventFeed;

CoOccurrenceIndex::IngestOptions Negative(double weight) {
  CoOccurrenceIndex::IngestOptions options;
  options.negative_signals = true;
  options.negative_weight = weight;
  return options;
}

TEST(CoOccurrenceNegativeTest, NegativeDisabledByDefault) {
  EventFeed feed;
  feed.Apply("ctx", "a", 10);
  feed.Apply("ctx", "b", 10);
  feed.Apply("ctx", "c", 10);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F);

  const auto deleted = feed.Apply("ctx", "a", 0, EventType::DEL);
  ASSERT_TRUE(deleted.transition.has_value());
  ASSERT_TRUE(deleted.transition->negative_signal);

  // The DEL takes back what the state contributed and nothing more.
  EXPECT_EQ(feed.index.GetScore("a", "b"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("a", "c"), 0.0F);
  EXPECT_TRUE(feed.index.GetAllNeighbors("a").empty());
  EXPECT_FLOAT_EQ(feed.index.GetScore("b", "c"), 100.0F);
}

TEST(CoOccurrenceNegativeTest, DelRetractsThenReducesByOtherScoreTimesWeight) {
  EventFeed feed({}, Negative(0.5));
  feed.Apply("ctx", "a", 10);
  feed.Apply("ctx", "b", 10);
  feed.Apply("ctx", "c", 20);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "c"), 200.0F);

  feed.Apply("ctx", "a", 0, EventType::DEL);

  // The contribution is gone, then each positive neighbour takes score * weight off.
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), -5.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "c"), -10.0F);
  // Both directions are reduced equally.
  EXPECT_EQ(feed.index.GetScore("b", "a"), feed.index.GetScore("a", "b"));
  EXPECT_EQ(feed.index.GetScore("c", "a"), feed.index.GetScore("a", "c"));
  // Edges that do not involve the deleted item are untouched.
  EXPECT_FLOAT_EQ(feed.index.GetScore("b", "c"), 200.0F);
}

TEST(CoOccurrenceNegativeTest, ReductionSurvivesWhileOtherContextsStillContribute) {
  EventFeed feed({}, Negative(0.5));
  for (const char* ctx : {"u", "v"}) {
    feed.Apply(ctx, "a", 10);
    feed.Apply(ctx, "b", 10);
  }
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 200.0F);

  feed.Apply("u", "a", 0, EventType::DEL);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 95.0F);
}

TEST(CoOccurrenceNegativeTest, SuppressedItemsNotReturned) {
  EventFeed feed({}, Negative(10.0));
  feed.Apply("ctx", "a", 5);
  feed.Apply("ctx", "b", 5);
  feed.Apply("ctx", "c", 5);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 25.0F);

  feed.Apply("ctx", "a", 0, EventType::DEL);

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), -50.0F);
  EXPECT_TRUE(feed.index.GetSimilar("a", 10).empty());
  const auto similar_to_b = feed.index.GetSimilar("b", 10);
  ASSERT_EQ(similar_to_b.size(), 1U);
  EXPECT_EQ(similar_to_b[0].first, "c");
}

TEST(CoOccurrenceNegativeTest, RetractionFromANonPositiveEdgeKeepsSubtracting) {
  EventFeed feed({}, Negative(20.0));
  for (const char* ctx : {"u", "v"}) {
    feed.Apply(ctx, "a", 10);
    feed.Apply(ctx, "b", 10);
  }
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 200.0F);

  // 200 - 100 retracted, then 10 * 20 off: the reduction outweighs what is left.
  feed.Apply("u", "a", 0, EventType::DEL);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), -100.0F);

  // The edge is no longer positive, so the retraction does not stop at zero.
  feed.Apply("v", "a", 0, EventType::DEL);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), -400.0F);
}

TEST(CoOccurrenceNegativeTest, DelOfAnItemTheContextNeverHeldStillSignals) {
  EventFeed feed({}, Negative(0.5));
  feed.Apply("ctx", "b", 0);
  feed.Apply("ctx", "c", 10);

  const auto deleted = feed.Apply("ctx", "a", 0, EventType::DEL);
  ASSERT_TRUE(deleted.transition.has_value());
  ASSERT_TRUE(deleted.transition->negative_signal);

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "c"), -5.0F);
  // A state scored zero reduces nothing, so it leaves no stored zero-score edge behind.
  EXPECT_EQ(feed.index.GetNeighborCount("b"), 0U);
  EXPECT_EQ(feed.index.GetNeighborCount("a"), 1U);
  EXPECT_EQ(feed.index.GetStatistics().directed_pairs, 2U);
}

/// Events config whose lists hold three states.
config::EventsConfig ThreeStateLists() {
  config::EventsConfig config = test::FeedEventsConfig();
  config.context_buffer_size = 3;
  return config;
}

TEST(CoOccurrenceNegativeTest, DelOfAnUnseenItemInAFullPositiveContextDoesNotSignal) {
  EventFeed feed({}, Negative(0.5), ThreeStateLists());
  feed.Apply("ctx", "b", 10);
  feed.Apply("ctx", "c", 20);
  feed.Apply("ctx", "d", 30);
  const uint64_t generation = feed.index.GetGeneration();

  // The list is full of positive states, so the DEL would store a state that is dropped on arrival.
  const auto deleted = feed.Apply("ctx", "a", 0, EventType::DEL);
  EXPECT_TRUE(deleted.deduped);
  EXPECT_FALSE(deleted.transition.has_value());

  EXPECT_EQ(feed.index.GetScore("a", "b"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("a", "c"), 0.0F);
  EXPECT_EQ(feed.index.GetNeighborCount("a"), 0U);
  EXPECT_FLOAT_EQ(feed.index.GetScore("b", "c"), 200.0F);
  EXPECT_EQ(feed.index.GetGeneration(), generation);
  EXPECT_EQ(feed.store.GetStatistics().deduped_events, 1U);
}

TEST(CoOccurrenceNegativeTest, RepeatedDelOfAnUnseenItemInAFullPositiveContextLeavesEveryEdge) {
  EventFeed feed({}, Negative(0.5), ThreeStateLists());
  // "a" is liked elsewhere, so a reduction would show on its edges with "b" and "c".
  feed.Apply("other", "a", 40);
  feed.Apply("other", "b", 10);
  feed.Apply("ctx", "b", 10);
  feed.Apply("ctx", "c", 20);
  feed.Apply("ctx", "d", 30);
  const float ab = feed.index.GetScore("a", "b");
  ASSERT_FLOAT_EQ(ab, 400.0F);

  // Resent with the same and with newer timestamps: each one changes nothing.
  for (const uint64_t timestamp : {1000U, 1000U, 2000U, 3000U}) {
    const auto deleted = feed.Apply("ctx", "a", 0, EventType::DEL, timestamp);
    EXPECT_TRUE(deleted.deduped) << timestamp;
    EXPECT_FALSE(deleted.transition.has_value()) << timestamp;
  }

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), ab);
  EXPECT_EQ(feed.index.GetScore("a", "c"), 0.0F);
  EXPECT_EQ(feed.index.GetScore("a", "d"), 0.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("b", "c"), 200.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("c", "d"), 600.0F);
  EXPECT_EQ(feed.store.GetStates("ctx").size(), 3U);
  EXPECT_EQ(feed.store.GetStatistics().deduped_events, 4U);
}

TEST(CoOccurrenceNegativeTest, DelOfAScoreZeroStateSendsNoSignal) {
  EventFeed feed({}, Negative(0.5));
  feed.Apply("ctx", "a", 0, EventType::SET, 1000);
  feed.Apply("ctx", "c", 10, EventType::SET, 1000);
  const uint64_t generation = feed.index.GetGeneration();

  // The newer timestamp makes the DEL a change, but there was no signal to take back.
  const auto deleted = feed.Apply("ctx", "a", 0, EventType::DEL, 2000);
  ASSERT_TRUE(deleted.transition.has_value());
  EXPECT_FALSE(deleted.transition->negative_signal);

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_EQ(feed.index.GetGeneration(), generation);
}

TEST(CoOccurrenceNegativeTest, ZeroWeightReducesNothing) {
  EventFeed feed({}, Negative(0.0));
  feed.Apply("ctx", "b", 10);
  const uint64_t generation = feed.index.GetGeneration();

  feed.Apply("ctx", "a", 0, EventType::DEL);

  EXPECT_EQ(feed.index.GetGeneration(), generation);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
}

TEST(CoOccurrenceNegativeTest, ZeroPropagationDisablesTheReduction) {
  CoOccurrenceIndex::Config config;
  config.negative_max_propagation = 0;
  EventFeed feed(config, Negative(0.5));
  feed.Apply("ctx", "a", 10);
  feed.Apply("ctx", "b", 20);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 200.0F);

  feed.Apply("ctx", "a", 0, EventType::DEL);

  // Only the retraction happened.
  EXPECT_EQ(feed.index.GetScore("a", "b"), 0.0F);
  EXPECT_TRUE(feed.index.GetAllNeighbors("a").empty());
}

TEST(CoOccurrenceNegativeTest, ContextRemovalSendsNoSignal) {
  EventFeed feed({}, Negative(0.5));
  feed.Apply("ctx", "a", 10);
  feed.Apply("ctx", "b", 10);

  ASSERT_TRUE(feed.RemoveContext("ctx"));

  EXPECT_EQ(feed.index.GetItemCount(), 0U);
  EXPECT_TRUE(feed.index.GetAllNeighbors("a").empty());
}

// Edges a negative signal creates are subject to the retention bounds of the
// write that created them.
TEST(CoOccurrenceNegativeTest, NegativeEdgesRespectNeighborCap) {
  CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = 2;
  EventFeed feed(config, Negative(0.5));
  feed.Apply("ctx", "b", 10);
  feed.Apply("ctx", "c", 20);
  feed.Apply("ctx", "d", 30);
  feed.Apply("ctx", "e", 40);

  feed.Apply("ctx", "a", 0, EventType::DEL);

  for (const char* item : {"a", "b", "c", "d", "e"}) {
    EXPECT_LE(feed.index.GetNeighborCount(item), 2U) << item;
  }
  // The weakest reduction never fits under the cap.
  EXPECT_EQ(feed.index.GetScore("a", "b"), 0.0F);
}

// GetSimilar returns only positive edges, so the neighbor count that sizes it
// (and fusion maturity) must not count negative ones.
TEST(CoOccurrenceNegativeTest, PositiveNeighborCountIgnoresNegativeEdges) {
  EventFeed feed({}, Negative(0.5));
  feed.Apply("ctx", "b", 10);
  feed.Apply("other", "c", 10);
  feed.Apply("ctx", "a", 0, EventType::DEL);
  feed.Apply("other", "a", 0, EventType::DEL);

  EXPECT_EQ(feed.index.GetNeighborCount("a"), 2U);
  EXPECT_EQ(feed.index.GetPositiveNeighborCount("a"), 0U);
  EXPECT_TRUE(feed.index.GetSimilar("a", 10).empty());
  EXPECT_EQ(feed.index.GetPositiveNeighborCount("missing"), 0U);

  // A positive edge on top of the negative ones is the only one counted.
  ASSERT_TRUE(feed.index.SetScore("a", "d", 2.0).has_value());
  EXPECT_EQ(feed.index.GetNeighborCount("a"), 3U);
  EXPECT_EQ(feed.index.GetPositiveNeighborCount("a"), 1U);
}

}  // namespace
}  // namespace nvecd::events
