/**
 * @file seed_selection_test.cpp
 * @brief Unit tests for seed selection
 */

#include "similarity/seed_selection.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "config/config.h"

using nvecd::config::defaults::kSeedRecencyFloor;
using nvecd::events::ItemState;
using nvecd::similarity::SelectSeeds;

namespace {

constexpr double kHalfLife = 100.0;

double Decay(uint64_t t_ref, uint64_t t) {
  return std::exp2(-static_cast<double>(t_ref - t) / kHalfLife);
}

ItemState State(const std::string& item_id, int score, uint64_t timestamp) {
  ItemState state;
  state.item_id = item_id;
  state.score = score;
  state.timestamp = timestamp;
  return state;
}

}  // namespace

TEST(SeedSelectionStateTest, WeightIsScoreTimesDecay) {
  const std::vector<ItemState> states = {State("a", 10, 1000), State("b", 4, 900), State("c", 6, 800)};
  const double wa = 10.0;
  const double wb = 4.0 * Decay(1000, 900);
  const double wc = 6.0 * Decay(1000, 800);
  const double total = wa + wb + wc;

  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 3U);
  EXPECT_EQ(seeds[0].item_id, "a");
  EXPECT_EQ(seeds[1].item_id, "b");
  EXPECT_EQ(seeds[2].item_id, "c");
  EXPECT_NEAR(seeds[0].weight, wa / total, 1e-12);
  EXPECT_NEAR(seeds[1].weight, wb / total, 1e-12);
  EXPECT_NEAR(seeds[2].weight, wc / total, 1e-12);
}

TEST(SeedSelectionStateTest, EqualTimestampsOrderByListPositionWithoutDecay) {
  const std::vector<ItemState> states = {State("a", 3, 500), State("b", 1, 500)};
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "b");
  EXPECT_EQ(seeds[1].item_id, "a");
  EXPECT_NEAR(seeds[0].weight, 0.25, 1e-12);
  EXPECT_NEAR(seeds[1].weight, 0.75, 1e-12);
}

TEST(SeedSelectionStateTest, ScoreZeroIsNotASeed) {
  const std::vector<ItemState> states = {State("zero", 0, 100), State("ok", 2, 100)};
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 1U);
  EXPECT_EQ(seeds[0].item_id, "ok");

  EXPECT_TRUE(SelectSeeds({State("zero", 0, 100)}, kHalfLife, kSeedRecencyFloor, std::nullopt).empty());
}

TEST(SeedSelectionStateTest, ScoreZeroStateStillSetsTheReferenceTime) {
  // The reference time is 400, taken from the score-0 state, so both seeds are discounted.
  const std::vector<ItemState> states = {State("a", 8, 300), State("b", 2, 200), State("seen", 0, 400)};
  const double wa = 8.0 * Decay(400, 300);
  const double wb = 2.0 * Decay(400, 200);

  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "a");
  EXPECT_NEAR(seeds[0].weight, wa / (wa + wb), 1e-12);
  EXPECT_NEAR(seeds[1].weight, wb / (wa + wb), 1e-12);
}

TEST(SeedSelectionStateTest, SeedCutKeepsTheNewestTimestamps) {
  // List order runs opposite to the timestamps, so a cut by list position would keep "c" and "b".
  const std::vector<ItemState> states = {State("a", 4, 300), State("b", 6, 200), State("c", 2, 100)};
  const double wa = 4.0;
  const double wb = 6.0 * Decay(300, 200);

  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, 2);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "a");
  EXPECT_EQ(seeds[1].item_id, "b");
  EXPECT_NEAR(seeds[0].weight, wa / (wa + wb), 1e-12);
  EXPECT_NEAR(seeds[1].weight, wb / (wa + wb), 1e-12);
}

TEST(SeedSelectionStateTest, SeedCutAmongEqualTimestampsKeepsTheLaterListPositions) {
  const std::vector<ItemState> states = {State("a", 5, 100), State("b", 5, 100), State("c", 5, 100)};
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, 2);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "c");
  EXPECT_EQ(seeds[1].item_id, "b");
  EXPECT_NEAR(seeds[0].weight, 0.5, 1e-12);
  EXPECT_NEAR(seeds[1].weight, 0.5, 1e-12);
}

TEST(SeedSelectionStateTest, SingleSeedWeightIsExactlyOne) {
  // The lone seed is older than the reference time, so its raw weight is not a round number.
  const std::vector<ItemState> states = {State("x", 7, 123), State("seen", 0, 1000)};
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 1U);
  EXPECT_EQ(seeds[0].item_id, "x");
  EXPECT_EQ(seeds[0].weight, 1.0);

  const auto cut = SelectSeeds({State("a", 3, 100), State("b", 9, 250)}, kHalfLife, kSeedRecencyFloor, 1);
  ASSERT_EQ(cut.size(), 1U);
  EXPECT_EQ(cut[0].item_id, "b");
  EXPECT_EQ(cut[0].weight, 1.0);
}

TEST(SeedSelectionStateTest, DecayIsFlooredForVeryOldStates) {
  // 2^(-10000/100) is far below the 1e-6 floor.
  const std::vector<ItemState> states = {State("old", 50, 0), State("new", 1, 10000)};
  const double w_old = 50.0 * 1e-6;
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(seeds[0].item_id, "new");
  EXPECT_NEAR(seeds[0].weight, 1.0 / (1.0 + w_old), 1e-12);
  EXPECT_NEAR(seeds[1].weight, w_old / (1.0 + w_old), 1e-12);
}

TEST(SeedSelectionStateTest, NonPositiveHalfLifeDisablesDecay) {
  const std::vector<ItemState> states = {State("a", 1, 10), State("b", 3, 100000)};
  for (const double half_life : {0.0, -5.0}) {
    const auto seeds = SelectSeeds(states, half_life, kSeedRecencyFloor, std::nullopt);
    ASSERT_EQ(seeds.size(), 2U);
    EXPECT_EQ(seeds[0].item_id, "b");
    EXPECT_NEAR(seeds[0].weight, 0.75, 1e-12);
    EXPECT_NEAR(seeds[1].weight, 0.25, 1e-12);
  }
}

TEST(SeedSelectionStateTest, UniformImportTimestampFadesOnFirstLiveEvent) {
  constexpr uint64_t kImportTime = 5000;
  constexpr uint64_t kLiveTime = kImportTime + 300;  // three half-lives later
  std::vector<ItemState> states = {State("import_a", 60, kImportTime), State("import_b", 20, kImportTime)};

  // Before any live event the imported states are equally fresh: weights follow the scores alone.
  const auto imported = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(imported.size(), 2U);
  EXPECT_EQ(imported[0].item_id, "import_b");
  EXPECT_EQ(imported[1].item_id, "import_a");
  EXPECT_NEAR(imported[0].weight, 0.25, 1e-12);
  EXPECT_NEAR(imported[1].weight, 0.75, 1e-12);

  // The first live event moves the reference time and discounts every imported state by the same factor.
  states.push_back(State("live", 10, kLiveTime));
  const double fade = Decay(kLiveTime, kImportTime);
  EXPECT_DOUBLE_EQ(fade, 0.125);
  const double total = 10.0 + (60.0 + 20.0) * fade;

  const auto live = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(live.size(), 3U);
  EXPECT_EQ(live[0].item_id, "live");
  EXPECT_EQ(live[1].item_id, "import_b");
  EXPECT_EQ(live[2].item_id, "import_a");
  EXPECT_NEAR(live[0].weight, 10.0 / total, 1e-12);
  EXPECT_NEAR(live[1].weight, 20.0 * fade / total, 1e-12);
  EXPECT_NEAR(live[2].weight, 60.0 * fade / total, 1e-12);
  // The imported states keep their ratio to each other.
  EXPECT_NEAR(live[2].weight / live[1].weight, 3.0, 1e-12);
}

TEST(SeedSelectionStateTest, EmptyContextYieldsNoSeeds) {
  EXPECT_TRUE(SelectSeeds({}, kHalfLife, kSeedRecencyFloor, std::nullopt).empty());
  EXPECT_TRUE(SelectSeeds({}, kHalfLife, kSeedRecencyFloor, 3).empty());
}

TEST(SeedSelectionStateTest, RecencyFloorFixesTheWeightOfOldStates) {
  constexpr double kDay = 86400.0;
  constexpr uint64_t kT0 = 1000000;
  // 13 and 60 days are far past the point where 2^-age drops below 0.25.
  for (const uint64_t days : {13U, 60U}) {
    const uint64_t t_action = kT0 + days * 86400U;
    const std::vector<ItemState> states = {State("a", 100, kT0), State("b", 100, kT0), State("c", 100, kT0),
                                           State("action", 100, t_action)};
    const auto seeds = SelectSeeds(states, kDay, 0.25, std::nullopt);
    ASSERT_EQ(seeds.size(), 4U) << days;
    EXPECT_EQ(seeds[0].item_id, "action");
    // 25 + 25 + 25 + 100 = 175
    EXPECT_NEAR(seeds[0].weight, 4.0 / 7.0, 1e-9) << days;
    for (size_t i = 1; i < seeds.size(); ++i) {
      EXPECT_NEAR(seeds[i].weight, 1.0 / 7.0, 1e-9) << days << " " << seeds[i].item_id;
    }
  }
}

TEST(SeedSelectionStateTest, DefaultFloorKeepsTheWeightsOfTheUnsetKey) {
  // 2^(-10000/100) is far below 1e-6, so the floor binds for "old"; the weights are 50e-6 and 1.
  const std::vector<ItemState> states = {State("old", 50, 0), State("new", 1, 10000)};
  const auto seeds = SelectSeeds(states, kHalfLife, kSeedRecencyFloor, std::nullopt);
  ASSERT_EQ(seeds.size(), 2U);
  EXPECT_EQ(kSeedRecencyFloor, 1e-6);
  EXPECT_EQ(seeds[0].item_id, "new");
  EXPECT_NEAR(seeds[0].weight, 1.0 / 1.00005, 1e-12);
  EXPECT_NEAR(seeds[1].weight, 0.00005 / 1.00005, 1e-12);
}
