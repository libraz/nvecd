/**
 * @file stream_scale_benchmark.cpp
 * @brief Scale benchmarks for the state-based event path at production-sized workloads
 *
 * Library calls only. Workload: contexts whose event counts are geometric (mean 18, clipped to
 * 1..100) over Zipf(s = 1) item ids, each context sending its latest 50 events as SET 100.
 * The stream test scales context and item counts by NVECD_BENCH_SCALE (default 0.1).
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "similarity/seed_selection.h"
#include "storage/snapshot_format_v1.h"
#include "utils/memory_utils.h"
#include "vectors/vector_store.h"

namespace nvecd::benchmark {
namespace {

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

constexpr uint32_t kSeed = 20261201;
constexpr uint64_t kTimestamp = 1'700'000'000;
constexpr double kDecayAlpha = 0.99958;
constexpr uint32_t kMaxNeighbors = 100;
constexpr uint32_t kCtxBufferSize = 100;
constexpr size_t kFullContexts = 2'039'424;
constexpr size_t kFullItems = 1'778'064;
constexpr size_t kFullTotalEvents = 36'608'257;
constexpr size_t kFullMaxContexts = 1'000'000;
constexpr size_t kSentPerContext = 50;
constexpr double kMeanContextEvents = 18.0;
constexpr size_t kMaxContextEvents = 100;
constexpr size_t kSeedsPerRead = 50;
constexpr size_t kTopK = 200;
constexpr double kSeedHalfLifeSec = 86400.0;
constexpr size_t kMinReads = 2000;
constexpr int kDecayRounds = 20;
constexpr auto kDecayPeriod = std::chrono::milliseconds(200);
constexpr auto kSweepBudget = std::chrono::microseconds(2000);
constexpr size_t kCtxDelSample = 1000;

double ElapsedMs(Clock::time_point start) {
  return Milliseconds(Clock::now() - start).count();
}

double Scale() {
  const char* raw = std::getenv("NVECD_BENCH_SCALE");
  if (raw == nullptr) {
    return 0.1;
  }
  const double value = std::strtod(raw, nullptr);
  return value > 0.0 ? value : 0.1;
}

std::string ItemId(size_t rank) {
  return "item_" + std::to_string(rank);
}

/// Draws item ranks in 1..n with probability proportional to 1 / rank.
class ZipfSampler {
 public:
  explicit ZipfSampler(size_t n) : cdf_(n) {
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
      sum += 1.0 / static_cast<double>(i + 1);
      cdf_[i] = sum;
    }
  }

  size_t Draw(std::mt19937_64& rng) const {
    const double target = std::uniform_real_distribution<double>(0.0, cdf_.back())(rng);
    const auto it = std::lower_bound(cdf_.begin(), cdf_.end(), target);
    return static_cast<size_t>(it - cdf_.begin()) + 1;
  }

 private:
  std::vector<double> cdf_;
};

events::CoOccurrenceIndex::Config IndexConfig() {
  events::CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = kMaxNeighbors;
  return config;
}

config::EventsConfig StoreConfig(uint32_t ctx_buffer_size, uint32_t max_contexts) {
  config::EventsConfig config;
  config.ctx_buffer_size = ctx_buffer_size;
  config.max_contexts = max_contexts;
  config.max_neighbors_per_item = kMaxNeighbors;
  config.decay_alpha = kDecayAlpha;
  config.dedup_window_sec = 0;
  config.dedup_cache_size = 0;
  return config;
}

/// Applies one SET 100 the way the request dispatcher does.
void SetState(events::EventStore& store, events::CoOccurrenceIndex& index, const std::string& ctx,
              const std::string& item) {
  const auto result = store.ApplyEvent(ctx, item, 100, events::EventType::SET, kTimestamp, index.GetDecayLog());
  ASSERT_TRUE(static_cast<bool>(result)) << result.error().message();
  if (result->transition) {
    index.ApplyTransition(*result->transition, {});
  }
}

/// Time to remove a context holding @p states states and retract everything it contributed.
double TimeContextDeletion(size_t states) {
  events::EventStore store(StoreConfig(static_cast<uint32_t>(states), 0));
  events::CoOccurrenceIndex index(IndexConfig());
  for (size_t i = 0; i < states; ++i) {
    SetState(store, index, "synthetic", ItemId(i + 1));
  }
  const auto start = Clock::now();
  auto removed = store.RemoveContext("synthetic");
  if (removed) {
    index.RetractContext(std::move(*removed), {});
  }
  return ElapsedMs(start);
}

}  // namespace

TEST(StreamScaleBenchmark, DISABLED_DecayPassAtTwentyMillionEntries) {
  constexpr size_t kItems = 200'000;
  constexpr size_t kHalfDegree = kMaxNeighbors / 2;

  events::CoOccurrenceIndex index(IndexConfig());
  std::vector<std::string> ids;
  ids.reserve(kItems);
  for (size_t i = 0; i < kItems; ++i) {
    ids.push_back(ItemId(i));
  }
  // Each item links to the next 50 items on a ring: 100 neighbours per item, 20M directed entries.
  for (size_t i = 0; i < kItems; ++i) {
    for (size_t d = 1; d <= kHalfDegree; ++d) {
      const auto set = index.SetScore(ids[i], ids[(i + d) % kItems], 1.0);
      ASSERT_TRUE(static_cast<bool>(set)) << set.error().message();
    }
  }
  ASSERT_EQ(index.GetItemCount(), kItems);
  ASSERT_EQ(index.GetNeighborCount(ids[0]), kMaxNeighbors);

  const auto start = Clock::now();
  index.ApplyDecay(kDecayAlpha, kTimestamp);
  const double decay_ms = ElapsedMs(start);

  const bool pass = decay_ms < 1.0;
  std::cout << std::fixed << std::setprecision(4) << "decay_ms=" << decay_ms << '\n'
            << (pass ? "PASS" : "FAIL") << '\n';
  EXPECT_TRUE(pass);
}

TEST(StreamScaleBenchmark, DISABLED_StreamScale) {
  const double scale = Scale();
  const auto scaled = [scale](size_t full) { return std::max<size_t>(1, static_cast<size_t>(full * scale)); };
  const size_t contexts = scaled(kFullContexts);
  const size_t items = scaled(kFullItems);
  const size_t total_events = scaled(kFullTotalEvents);
  const size_t max_contexts = std::min(contexts, scaled(kFullMaxContexts));
  std::cout << "scale=" << scale << " contexts=" << contexts << " items=" << items << '\n';

  std::mt19937_64 rng(kSeed);
  const ZipfSampler zipf(items);
  std::geometric_distribution<size_t> geometric(1.0 / kMeanContextEvents);  // mean 17 before the +1

  events::EventStore store(StoreConfig(kCtxBufferSize, static_cast<uint32_t>(max_contexts)));
  events::CoOccurrenceIndex index(IndexConfig());

  // ---- Ingest
  size_t sent = 0;
  size_t counted = 0;
  size_t ctx_count = 0;
  const auto ingest_start = Clock::now();
  for (size_t c = 0; c < contexts && counted < total_events; ++c) {
    const size_t count = std::min(geometric(rng) + 1, kMaxContextEvents);
    counted += count;
    const std::string ctx = "ctx_" + std::to_string(c);
    for (size_t k = 0; k < std::min(count, kSentPerContext); ++k) {
      SetState(store, index, ctx, ItemId(zipf.Draw(rng)));
      ++sent;
    }
    ++ctx_count;
  }
  const double ingest_sec = ElapsedMs(ingest_start) / 1000.0;
  std::cout << std::fixed << std::setprecision(3);
  std::cout << "ingest_per_sec=" << static_cast<double>(sent) / ingest_sec << '\n';
  std::cout << "contexts_ingested=" << ctx_count << " contexts_resident=" << store.GetContextCount()
            << " items_indexed=" << index.GetItemCount() << '\n';

  const auto memory = utils::GetProcessMemoryInfo();
  std::cout << "rss_bytes=" << (memory ? memory->rss_bytes : 0) << '\n';

  // ---- Snapshot
  const std::filesystem::path snapshot_path = std::filesystem::temp_directory_path() / "nvecd_stream_scale.snapshot";
  config::Config full_config;
  full_config.events = StoreConfig(kCtxBufferSize, static_cast<uint32_t>(max_contexts));
  {
    vectors::VectorStore vector_store(full_config.vectors);
    const auto write_start = Clock::now();
    const auto written =
        storage::snapshot_v1::WriteSnapshotV1(snapshot_path.string(), full_config, store, index, vector_store);
    const double write_ms = ElapsedMs(write_start);
    ASSERT_TRUE(static_cast<bool>(written)) << written.error().message();
    std::cout << "snapshot_bytes=" << std::filesystem::file_size(snapshot_path) << '\n';
    std::cout << "snapshot_write_ms=" << write_ms << '\n';

    config::Config loaded_config;
    events::EventStore loaded_store(full_config.events);
    events::CoOccurrenceIndex loaded_index(IndexConfig());
    vectors::VectorStore loaded_vectors(loaded_config.vectors);
    const auto load_start = Clock::now();
    const auto loaded = storage::snapshot_v1::ReadSnapshotV1(snapshot_path.string(), loaded_config, loaded_store,
                                                             loaded_index, loaded_vectors);
    const double load_ms = ElapsedMs(load_start);
    ASSERT_TRUE(static_cast<bool>(loaded)) << loaded.error().message();
    std::cout << "snapshot_load_ms=" << load_ms << '\n';
  }
  std::filesystem::remove(snapshot_path);

  // ---- Recommendation reads against decay, sweep and context deletion
  const size_t first_resident = ctx_count - std::min(ctx_count, store.GetContextCount());
  std::vector<double> read_ms;
  std::vector<double> sums_ms;
  std::atomic<bool> done{false};
  std::thread reader([&] {
    std::mt19937_64 reader_rng(kSeed + 1);
    std::uniform_int_distribution<size_t> pick(first_resident, ctx_count - 1);
    while (read_ms.size() < kMinReads || !done.load(std::memory_order_acquire)) {
      const auto start = Clock::now();
      const auto states = store.GetStates("ctx_" + std::to_string(pick(reader_rng)));
      const auto seeds = similarity::SelectSeeds(states, kSeedHalfLifeSec, config::defaults::kSeedRecencyFloor,
                                                 static_cast<int>(kSeedsPerRead));
      const auto sums_start = Clock::now();
      const auto neighbours = index.GetWeightedNeighborSums(seeds, false);
      sums_ms.push_back(ElapsedMs(sums_start));
      std::vector<std::pair<std::string, double>> ranked(neighbours.sums.begin(), neighbours.sums.end());
      const size_t keep = std::min(kTopK, ranked.size());
      std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(keep), ranked.end(),
                        [](const auto& a, const auto& b) { return a.second > b.second; });
      read_ms.push_back(ElapsedMs(start));
    }
  });

  for (int round = 0; round < kDecayRounds; ++round) {
    index.ApplyDecay(kDecayAlpha, kTimestamp + static_cast<uint64_t>(round + 1) * 3600);
    index.SweepSlice(kSweepBudget);
    std::this_thread::sleep_for(kDecayPeriod);
  }
  std::uniform_int_distribution<size_t> victim(first_resident, ctx_count - 1);
  for (size_t i = 0; i < kCtxDelSample; ++i) {
    auto removed = store.RemoveContext("ctx_" + std::to_string(victim(rng)));
    if (removed) {
      index.RetractContext(std::move(*removed), {});
    }
  }
  done.store(true, std::memory_order_release);
  reader.join();

  std::sort(read_ms.begin(), read_ms.end());
  const double p99 =
      read_ms[std::min(read_ms.size() - 1, static_cast<size_t>(0.99 * static_cast<double>(read_ms.size())))];
  std::cout << "reads=" << read_ms.size() << '\n';
  std::cout << "rec_p99_ms=" << p99 << '\n';
  std::cout << "rec_max_wait_ms=" << *std::max_element(sums_ms.begin(), sums_ms.end()) << '\n';

  // ---- Single-context deletion cost
  std::cout << "ctxdel_100_ms=" << TimeContextDeletion(100) << '\n';
  std::cout << "ctxdel_1000_ms=" << TimeContextDeletion(1000) << '\n';
}

}  // namespace nvecd::benchmark
