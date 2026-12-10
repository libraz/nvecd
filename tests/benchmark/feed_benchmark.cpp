/**
 * @file feed_benchmark.cpp
 * @brief Benchmarks for item deletion, popularity and recommendation scans
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/seed_weight.h"

namespace nvecd::benchmark {
namespace {

using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::duration<double, std::micro>;

constexpr size_t kMillion = 1'000'000;
constexpr size_t kRuns = 20;
constexpr uint32_t kSeed = 42;

double MedianUs(std::vector<double>& samples) {
  std::sort(samples.begin(), samples.end());
  const size_t lower = (samples.size() - 1) / 2;
  const size_t upper = samples.size() / 2;
  return (samples[lower] + samples[upper]) / 2.0;
}

constexpr size_t kSeedCount = 50;
constexpr size_t kNeighboursPerSeed = 1'000;
constexpr size_t kSharedNeighbours = kNeighboursPerSeed / 2;
constexpr size_t kPrivateNeighbours = kNeighboursPerSeed - kSharedNeighbours;
constexpr double kSeedWeight = 1.0 / static_cast<double>(kSeedCount);

/// Fifty seeds of weight 1/50 whose rows share their first half and each carry a distinct tail.
void AddFiftySeedRows(events::CoOccurrenceIndex& index, std::vector<events::SeedWeight>& seeds) {
  seeds.reserve(kSeedCount);
  for (size_t i = 0; i < kSeedCount; ++i) {
    const std::string seed = "seed_" + std::to_string(i);
    seeds.push_back({seed, kSeedWeight});
    for (size_t j = 0; j < kNeighboursPerSeed; ++j) {
      // Share the first half of each row and give every seed a distinct tail.
      const size_t neighbour = j < kSharedNeighbours ? j : j + i * kPrivateNeighbours;
      const auto added = index.SetScore(seed, "neighbour_" + std::to_string(neighbour), 1.0F);
      ASSERT_TRUE(added) << added.error().message();
    }
  }
}

constexpr size_t kWarmupRuns = 20;
constexpr size_t kTimedRuns = 200;

/// Longest of kTimedRuns calls of @p run after kWarmupRuns untimed ones; stops at the first fatal failure.
template <typename Run>
double MaxUs(const Run& run) {
  for (size_t i = 0; i < kWarmupRuns && !::testing::Test::HasFatalFailure(); ++i) {
    run();
  }
  double max_us = 0.0;
  for (size_t i = 0; i < kTimedRuns && !::testing::Test::HasFatalFailure(); ++i) {
    const auto start = Clock::now();
    run();
    const auto end = Clock::now();
    max_us = std::max(max_us, Microseconds(end - start).count());
  }
  return max_us;
}

}  // namespace

TEST(FeedBenchmark, DISABLED_ItemdelScanAtOneMillionContexts) {
  constexpr uint32_t kEventsPerContext = 50;
  constexpr uint32_t kTargetFrequency = 100;
  constexpr uint64_t kTimestamp = 1;
  const std::string target = "target";

  config::EventsConfig config;
  config.context_buffer_size = kEventsPerContext;
  config.dedup_cache_size = 0;
  events::EventStore store(config);

  std::vector<std::string> items;
  items.reserve(kEventsPerContext);
  for (size_t i = 0; i < kEventsPerContext; ++i) {
    items.push_back("item_" + std::to_string(i));
  }

  std::mt19937 rng(kSeed);
  size_t expected_removed = 0;
  for (size_t i = 0; i < kMillion; ++i) {
    const std::string ctx = "ctx_" + std::to_string(i);
    const bool contains_target = rng() % kTargetFrequency == 0;
    expected_removed += static_cast<size_t>(contains_target);
    for (size_t j = 0; j < items.size(); ++j) {
      const std::string& item = contains_target && j == 0 ? target : items[j];
      const auto added = store.ApplyEvent(ctx, item, 1, events::EventType::ADD, kTimestamp, 0.0);
      if (!added) {
        FAIL() << added.error().message();
      }
    }
  }
  ASSERT_EQ(store.GetContextCount(), kMillion);
  ASSERT_EQ(store.GetTotalEventCount(), kMillion * kEventsPerContext);
  ASSERT_EQ(store.GetStates("ctx_0").size(), kEventsPerContext);
  ASSERT_GT(expected_removed, 0U);

  const auto start = Clock::now();
  const auto deletion = store.DeleteItem(target);
  const auto end = Clock::now();

  ASSERT_TRUE(deletion.newly_deleted);
  ASSERT_EQ(deletion.states_removed, expected_removed);
  ASSERT_EQ(deletion.contexts_removed, 0U);
  std::cout << "DISABLED_ItemdelScanAtOneMillionContexts: " << std::fixed << std::setprecision(3)
            << Microseconds(end - start).count() << " us states_removed=" << deletion.states_removed
            << " contexts_removed=" << deletion.contexts_removed << '\n';
}

TEST(FeedBenchmark, DISABLED_TopReadAtOneMillionItems) {
  constexpr size_t kTopK = 100;
  events::CoOccurrenceIndex index;
  for (size_t i = 0; i < kMillion; ++i) {
    index.RestoreItemScore("item_" + std::to_string(i), static_cast<double>(i + 1));
  }
  ASSERT_EQ(index.GetItemScoreCount(), kMillion);

  std::vector<double> samples;
  samples.reserve(kRuns);
  for (size_t run = 0; run < kRuns; ++run) {
    const auto start = Clock::now();
    const auto top = index.GetTopItems(kTopK);
    const auto end = Clock::now();
    samples.push_back(Microseconds(end - start).count());

    ASSERT_EQ(top.size(), kTopK);
    for (size_t rank = 0; rank < top.size(); ++rank) {
      const size_t score = kMillion - rank;
      ASSERT_EQ(top[rank].first, "item_" + std::to_string(score - 1));
      ASSERT_DOUBLE_EQ(top[rank].second, static_cast<double>(score));
    }
  }
  std::cout << "DISABLED_TopReadAtOneMillionItems: " << std::fixed << std::setprecision(3) << MedianUs(samples)
            << " us\n";
}

TEST(FeedBenchmark, DISABLED_RecWithFiftySeedsAndThousandNeighbours) {
  events::CoOccurrenceIndex index;
  std::vector<events::SeedWeight> seeds;
  AddFiftySeedRows(index, seeds);
  ASSERT_FALSE(::testing::Test::HasFatalFailure());

  std::vector<double> samples;
  samples.reserve(kRuns);
  size_t sums_size = 0;
  for (size_t run = 0; run < kRuns; ++run) {
    const auto start = Clock::now();
    const auto result = index.GetWeightedNeighborSums(seeds, false);
    const auto end = Clock::now();
    samples.push_back(Microseconds(end - start).count());

    sums_size = result.sums.size();
    ASSERT_EQ(sums_size, kSharedNeighbours + kSeedCount * kPrivateNeighbours);
    const auto shared = result.sums.find("neighbour_0");
    ASSERT_NE(shared, result.sums.end());
    // Fifty additions of 1/50 drift a few ulps from 1.0.
    ASSERT_NEAR(shared->second, 1.0, 1e-9);
    ASSERT_TRUE(result.contributions.empty());
  }
  std::cout << "DISABLED_RecWithFiftySeedsAndThousandNeighbours: " << std::fixed << std::setprecision(3)
            << MedianUs(samples) << " us sums_size=" << sums_size << '\n';
}

TEST(FeedBenchmark, DISABLED_NormalizedSumsWithFiftySeedsAndThousandNeighbours) {
  // Every seed and neighbour has popularity 4, so each normalized edge is 1 / sqrt(4 * 4).
  constexpr double kPopularity = 4.0;
  constexpr double kNormalizedEdge = 0.25;
  constexpr size_t kNeighbourCount = kSharedNeighbours + kSeedCount * kPrivateNeighbours;
  events::CoOccurrenceIndex index;
  std::vector<events::SeedWeight> seeds;
  AddFiftySeedRows(index, seeds);
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  for (const auto& seed : seeds) {
    index.RestoreItemScore(seed.item_id, kPopularity);
  }
  for (size_t i = 0; i < kNeighbourCount; ++i) {
    index.RestoreItemScore("neighbour_" + std::to_string(i), kPopularity);
  }
  ASSERT_EQ(index.GetItemScoreCount(), kSeedCount + kNeighbourCount);

  const std::string shared = "neighbour_0";
  const std::string first_private = "neighbour_" + std::to_string(kSharedNeighbours);
  const auto norm_us = MaxUs([&] {
    const auto result = index.GetWeightedNeighborSums(seeds, false, events::EdgeNorm::kPopularity);
    ASSERT_EQ(result.sums.size(), kNeighbourCount);
    // Fifty additions of 0.25/50 drift a few ulps from 0.25; a private neighbour has one seed.
    ASSERT_NEAR(result.sums.at(shared), kNormalizedEdge, 1e-9);
    ASSERT_NEAR(result.sums.at(first_private), kSeedWeight * kNormalizedEdge, 1e-12);
  });
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  const auto raw_us = MaxUs([&] {
    const auto result = index.GetWeightedNeighborSums(seeds, false);
    ASSERT_EQ(result.sums.size(), kNeighbourCount);
    ASSERT_NEAR(result.sums.at(shared), 1.0, 1e-9);
  });
  ASSERT_FALSE(::testing::Test::HasFatalFailure());

  std::cout << std::fixed << std::setprecision(3) << "norm_sums_max_us=" << norm_us << '\n'
            << "raw_sums_max_us=" << raw_us << '\n';
}

}  // namespace nvecd::benchmark
