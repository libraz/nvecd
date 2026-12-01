/**
 * @file co_occurrence_temporal_test.cpp
 * @brief Tests for temporal co-occurrence weighting
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"

namespace nvecd::events {
namespace {

using test::EventFeed;

CoOccurrenceIndex::IngestOptions Temporal(double half_life_sec) {
  CoOccurrenceIndex::IngestOptions options;
  options.temporal_enabled = true;
  options.half_life_sec = half_life_sec;
  return options;
}

TEST(CoOccurrenceTemporalTest, TemporalDisabledByDefault) {
  EventFeed feed;
  feed.Apply("ctx", "a", 10, EventType::SET, 1000);
  feed.Apply("ctx", "b", 10, EventType::SET, 999999);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F);

  // A half-life alone does not enable the weighting.
  CoOccurrenceIndex::IngestOptions half_life_only;
  half_life_only.half_life_sec = 86400.0;
  EventFeed disabled({}, half_life_only);
  disabled.Apply("ctx", "a", 10, EventType::SET, 1000);
  disabled.Apply("ctx", "b", 10, EventType::SET, 999999);
  EXPECT_FLOAT_EQ(disabled.index.GetScore("a", "b"), 100.0F);
}

TEST(CoOccurrenceTemporalTest, NonPositiveHalfLifeDisablesTheWeighting) {
  for (const double half_life : {0.0, -100.0}) {
    EventFeed feed({}, Temporal(half_life));
    feed.Apply("ctx", "a", 10, EventType::SET, 1000);
    feed.Apply("ctx", "b", 10, EventType::SET, 999999);
    EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F) << half_life;
  }
}

TEST(CoOccurrenceTemporalTest, WeightHalvesPerHalfLifeOfTheGap) {
  EventFeed feed({}, Temporal(100.0));
  feed.Apply("one", "a", 10, EventType::SET, 1000);
  feed.Apply("one", "b", 10, EventType::SET, 1100);
  feed.Apply("three", "c", 10, EventType::SET, 1300);
  feed.Apply("three", "d", 10, EventType::SET, 1000);

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);
  // The gap is symmetric: which of the two states is the newer one does not matter.
  EXPECT_FLOAT_EQ(feed.index.GetScore("c", "d"), 12.5F);
}

TEST(CoOccurrenceTemporalTest, EachPairWeighsByItsOwnGap) {
  EventFeed feed({}, Temporal(3600.0));
  feed.Apply("ctx", "a", 10, EventType::SET, 1000);
  feed.Apply("ctx", "b", 10, EventType::SET, 4600);
  feed.Apply("ctx", "c", 10, EventType::SET, 9000);
  feed.Apply("ctx", "d", 10, EventType::SET, 9000);

  // The weight depends on the pair's gap alone, not on where the pair sits in time.
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("c", "d"), 100.0F);
  EXPECT_FLOAT_EQ(feed.index.GetScore("b", "c"), static_cast<float>(100.0 * std::exp2(-4400.0 / 3600.0)));
}

TEST(CoOccurrenceTemporalTest, WeightIsFlooredForDistantTimestamps) {
  EventFeed feed({}, Temporal(10.0));
  feed.Apply("ctx", "a", 10, EventType::SET, 1);
  feed.Apply("ctx", "b", 10, EventType::SET, 1001);  // 100 half-lives apart

  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F * 1e-6F);
}

TEST(CoOccurrenceTemporalTest, SameTimestampWeighsExactlyOne) {
  EventFeed temporal({}, Temporal(86400.0));
  EventFeed plain;
  for (EventFeed* feed : {&temporal, &plain}) {
    feed->Apply("ctx", "a", 10, EventType::SET, 5000);
    feed->Apply("ctx", "b", 10, EventType::SET, 5000);
  }

  EXPECT_EQ(temporal.index.GetScore("a", "b"), plain.index.GetScore("a", "b"));
  EXPECT_EQ(temporal.index.GetScore("a", "b"), 100.0F);
}

TEST(CoOccurrenceTemporalTest, TimestampAndHalfLifeExtremes) {
  const uint64_t largest_timestamp = std::numeric_limits<uint64_t>::max();
  const double shortest_half_life = std::numeric_limits<double>::denorm_min();
  const double longest_half_life = std::numeric_limits<double>::max();
  struct Case {
    const char* name;
    uint64_t first_timestamp;
    uint64_t second_timestamp;
    double half_life_sec;
    float expected_score;
  };
  const std::vector<Case> cases = {
      {"equal timestamps", 42, 42, 100.0, 200.0F},
      {"newer state second", 100, 200, 100.0, 100.0F},
      {"newer state first", 200, 100, 100.0, 100.0F},
      {"huge gap", 1, largest_timestamp, 100.0, 200.0F * 1e-6F},
      {"huge gap reversed", largest_timestamp, 1, 100.0, 200.0F * 1e-6F},
      {"equal timestamps with tiny half-life", 42, 42, shortest_half_life, 200.0F},
      {"different timestamps with tiny half-life", 1, 2, shortest_half_life, 200.0F * 1e-6F},
      {"huge half-life", 1, largest_timestamp, longest_half_life, 200.0F},
  };

  for (const auto& test_case : cases) {
    EventFeed feed({}, Temporal(test_case.half_life_sec));
    feed.Apply("ctx", "a", 10, EventType::SET, test_case.first_timestamp);
    feed.Apply("ctx", "b", 20, EventType::SET, test_case.second_timestamp);

    EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), test_case.expected_score) << test_case.name;
    EXPECT_EQ(feed.index.GetScore("b", "a"), feed.index.GetScore("a", "b")) << test_case.name;
  }
}

TEST(CoOccurrenceTemporalTest, TimestampOnlyChangeMovesTheWeightAlone) {
  EventFeed feed({}, Temporal(100.0));
  feed.Apply("ctx", "a", 10, EventType::SET, 1000);
  feed.Apply("ctx", "b", 10, EventType::SET, 1000);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F);

  // Same score, newer timestamp: the pair is now one half-life apart.
  const auto moved = feed.Apply("ctx", "b", 10, EventType::SET, 1100);
  ASSERT_TRUE(moved.transition.has_value());
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);
  // Popularity has no temporal weight, so it stays.
  EXPECT_EQ(feed.index.GetAllItemScores(), (test::ItemScores{{"a", 10.0}, {"b", 10.0}}));

  // An older timestamp changes nothing.
  const auto late = feed.Apply("ctx", "b", 10, EventType::SET, 1050);
  EXPECT_TRUE(late.deduped);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 50.0F);
}

TEST(CoOccurrenceTemporalTest, RetractionTakesBackTheWeightedContribution) {
  EventFeed feed({}, Temporal(100.0));
  feed.Apply("ctx", "a", 10, EventType::SET, 1000);
  feed.Apply("ctx", "b", 10, EventType::SET, 1100);
  feed.Apply("other", "a", 10, EventType::SET, 2000);
  feed.Apply("other", "b", 10, EventType::SET, 2000);
  ASSERT_FLOAT_EQ(feed.index.GetScore("a", "b"), 150.0F);

  feed.Apply("ctx", "a", 0, EventType::DEL, 1000);
  EXPECT_FLOAT_EQ(feed.index.GetScore("a", "b"), 100.0F);

  ASSERT_TRUE(feed.RemoveContext("other"));
  EXPECT_EQ(feed.index.GetScore("a", "b"), 0.0F);
  EXPECT_EQ(feed.index.GetItemCount(), 0U);
}

}  // namespace
}  // namespace nvecd::events
