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
using Milliseconds = std::chrono::duration<double, std::milli>;

constexpr size_t kMillion = 1'000'000;
constexpr size_t kRuns = 20;
constexpr uint32_t kSeed = 42;

double MedianMs(std::vector<double>& samples) {
  std::sort(samples.begin(), samples.end());
  const size_t lower = (samples.size() - 1) / 2;
  const size_t upper = samples.size() / 2;
  return (samples[lower] + samples[upper]) / 2.0;
}

}  // namespace

TEST(FeedBenchmark, DISABLED_ItemdelScanAtOneMillionContexts) {
  constexpr uint32_t kEventsPerContext = 50;
  constexpr uint32_t kTargetFrequency = 100;
  constexpr uint64_t kTimestamp = 1;
  const std::string target = "target";

  config::EventsConfig config;
  config.ctx_buffer_size = kEventsPerContext;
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
            << Milliseconds(end - start).count() << " ms states_removed=" << deletion.states_removed
            << " contexts_removed=" << deletion.contexts_removed << '\n';
}

TEST(FeedBenchmark, DISABLED_TopScanAtOneMillionItems) {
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
    samples.push_back(Milliseconds(end - start).count());

    ASSERT_EQ(top.size(), kTopK);
    for (size_t rank = 0; rank < top.size(); ++rank) {
      const size_t score = kMillion - rank;
      ASSERT_EQ(top[rank].first, "item_" + std::to_string(score - 1));
      ASSERT_DOUBLE_EQ(top[rank].second, static_cast<double>(score));
    }
  }
  std::cout << "DISABLED_TopScanAtOneMillionItems: " << std::fixed << std::setprecision(3) << MedianMs(samples)
            << " ms\n";
}

TEST(FeedBenchmark, DISABLED_RecWithFiftySeedsAndThousandNeighbours) {
  constexpr size_t kSeedCount = 50;
  constexpr size_t kNeighboursPerSeed = 1'000;
  constexpr size_t kSharedNeighbours = kNeighboursPerSeed / 2;
  constexpr size_t kPrivateNeighbours = kNeighboursPerSeed - kSharedNeighbours;
  constexpr double kWeight = 1.0 / static_cast<double>(kSeedCount);
  events::CoOccurrenceIndex index;
  std::vector<events::SeedWeight> seeds;
  seeds.reserve(kSeedCount);
  for (size_t i = 0; i < kSeedCount; ++i) {
    const std::string seed = "seed_" + std::to_string(i);
    seeds.push_back({seed, kWeight});
    for (size_t j = 0; j < kNeighboursPerSeed; ++j) {
      // Share the first half of each row and give every seed a distinct tail.
      const size_t neighbour = j < kSharedNeighbours ? j : j + i * kPrivateNeighbours;
      const auto added = index.SetScore(seed, "neighbour_" + std::to_string(neighbour), 1.0F);
      ASSERT_TRUE(added) << added.error().message();
    }
  }

  std::vector<double> samples;
  samples.reserve(kRuns);
  size_t sums_size = 0;
  for (size_t run = 0; run < kRuns; ++run) {
    const auto start = Clock::now();
    const auto result = index.GetWeightedNeighborSums(seeds, false);
    const auto end = Clock::now();
    samples.push_back(Milliseconds(end - start).count());

    sums_size = result.sums.size();
    ASSERT_EQ(sums_size, kSharedNeighbours + kSeedCount * kPrivateNeighbours);
    const auto shared = result.sums.find("neighbour_0");
    ASSERT_NE(shared, result.sums.end());
    // Fifty additions of 1/50 drift a few ulps from 1.0.
    ASSERT_NEAR(shared->second, 1.0, 1e-9);
    ASSERT_TRUE(result.contributions.empty());
  }
  std::cout << "DISABLED_RecWithFiftySeedsAndThousandNeighbours: " << std::fixed << std::setprecision(3)
            << MedianMs(samples) << " ms sums_size=" << sums_size << '\n';
}

}  // namespace nvecd::benchmark
