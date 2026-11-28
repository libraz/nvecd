/**
 * @file seed_selection_test.cpp
 * @brief Unit tests for seed selection
 */

#include "similarity/seed_selection.h"

#include <gtest/gtest.h>

#include <cmath>

using nvecd::events::Event;
using nvecd::events::EventType;
using nvecd::similarity::SelectSeeds;

namespace {

constexpr double kHalfLife = 100.0;

double Decay(uint64_t t_ref, uint64_t t) {
  return std::exp2(-static_cast<double>(t_ref - t) / kHalfLife);
}

}  // namespace

class SeedSelectionTest : public ::testing::Test {};

TEST_F(SeedSelectionTest, WeightsSumScoreTimesDecay) {
  std::vector<Event> events = {
      {"a", 10, 1000, EventType::ADD},
      {"b", 4, 900, EventType::ADD},
      {"a", 6, 800, EventType::SET},
  };
  const double wa = 10 * 1.0 + 6 * Decay(1000, 800);
  const double wb = 4 * Decay(1000, 900);
  const double total = wa + wb;

  auto seeds = SelectSeeds(events, kHalfLife, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  // "a" arrived last (position 2), so it comes first.
  EXPECT_EQ(seeds[0].item_id, "a");
  EXPECT_EQ(seeds[1].item_id, "b");
  EXPECT_NEAR(seeds[0].weight, wa / total, 1e-12);
  EXPECT_NEAR(seeds[1].weight, wb / total, 1e-12);
}

TEST_F(SeedSelectionTest, EqualTimestampHasNoDecay) {
  std::vector<Event> events = {
      {"a", 3, 500, EventType::ADD},
      {"b", 1, 500, EventType::ADD},
  };
  auto seeds = SelectSeeds(events, kHalfLife, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "b");
  EXPECT_EQ(seeds[1].item_id, "a");
  EXPECT_NEAR(seeds[0].weight, 0.25, 1e-12);
  EXPECT_NEAR(seeds[1].weight, 0.75, 1e-12);
}

TEST_F(SeedSelectionTest, LastArrivedDelSuppressesTheSeed) {
  std::vector<Event> events = {
      {"gone", 5, 1000, EventType::ADD}, {"gone", 0, 10, EventType::DEL},  // arrives later with an older timestamp
      {"back", 5, 1000, EventType::ADD}, {"back", 0, 1000, EventType::DEL}, {"back", 2, 1000, EventType::ADD},
  };
  auto seeds = SelectSeeds(events, kHalfLife, std::nullopt);
  ASSERT_EQ(seeds.size(), 1U);
  EXPECT_EQ(seeds[0].item_id, "back");
  // The DEL contributes nothing; only the two ADDs count (renormalized to one seed).
  EXPECT_EQ(seeds[0].weight, 1.0);
}

TEST_F(SeedSelectionTest, ZeroWeightItemIsNotASeed) {
  std::vector<Event> events = {
      {"zero", 0, 100, EventType::ADD},
      {"net", 5, 100, EventType::ADD},
      {"net", -5, 100, EventType::ADD},
      {"ok", 2, 100, EventType::ADD},
  };
  auto seeds = SelectSeeds(events, kHalfLife, std::nullopt);
  ASSERT_EQ(seeds.size(), 1U);
  EXPECT_EQ(seeds[0].item_id, "ok");
}

TEST_F(SeedSelectionTest, SeedCutKeepsLatestArrivals) {
  // Timestamps run opposite to arrival order, so a timestamp-based cut would pick differently.
  std::vector<Event> events = {
      {"a", 4, 300, EventType::ADD},
      {"b", 6, 200, EventType::ADD},
      {"c", 2, 100, EventType::ADD},
  };
  const double wb = 6 * Decay(300, 200);
  const double wc = 2 * Decay(300, 100);

  auto seeds = SelectSeeds(events, kHalfLife, 2);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "c");
  EXPECT_EQ(seeds[1].item_id, "b");
  EXPECT_NEAR(seeds[0].weight, wc / (wb + wc), 1e-12);
  EXPECT_NEAR(seeds[1].weight, wb / (wb + wc), 1e-12);
}

TEST_F(SeedSelectionTest, SingleSeedWeightIsExactlyOne) {
  std::vector<Event> events = {
      {"x", 7, 1000, EventType::ADD},
      {"x", 3, 123, EventType::ADD},
  };
  auto seeds = SelectSeeds(events, kHalfLife, std::nullopt);
  ASSERT_EQ(seeds.size(), 1U);
  EXPECT_EQ(seeds[0].item_id, "x");
  EXPECT_EQ(seeds[0].weight, 1.0);
}

TEST_F(SeedSelectionTest, EmptyBufferYieldsNoSeeds) {
  EXPECT_TRUE(SelectSeeds({}, kHalfLife, std::nullopt).empty());
  EXPECT_TRUE(SelectSeeds({}, kHalfLife, 3).empty());
}
