/**
 * @file similarity_benchmark.cpp
 * @brief Benchmark for similarity search pipeline components
 *
 * Profiles each stage of the similarity search pipeline directly
 * (no TCP overhead). All tests are DISABLED by default; run with
 * --gtest_also_run_disabled_tests to execute.
 *
 * Measures:
 * 1. VectorStore::Defragment() rebuild time
 * 2. Brute-force scan with CosineSimilarityPreNorm
 * 3. MergeAndSelectTopK (partial_sort overhead)
 * 4. Uniform index sampling (SampleIndices overhead)
 * 5. End-to-end SearchByIdVectors
 * 6. End-to-end SearchByVector (SIMV)
 * 7. Cache hit vs miss latency
 * 8. Cache mutation cost vs resident entry count (insert / invalidate)
 * 9. Context recommendation with exploration slots
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

#include "cache/cache_key.h"
#include "cache/similarity_cache.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "similarity/similarity_engine.h"
#include "utils/random_sampling.h"
#include "vectors/distance.h"
#include "vectors/vector_store.h"

namespace nvecd::benchmark {
namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// Fixed seed for reproducibility.
constexpr uint32_t kSeed = 42;

/// Benchmark dimension.
constexpr size_t kDim = 128;

/// Default top-k for queries.
constexpr int kTopK = 10;

/// Number of iterations per measurement.
constexpr int kIterations = 15;

/// Scales to measure.
constexpr size_t kScales[] = {1000, 10000, 50000, 100000};
constexpr size_t kNumScales = sizeof(kScales) / sizeof(kScales[0]);

/// Generate a random vector of given dimension.
std::vector<float> RandomVector(std::mt19937& rng, size_t dim) {
  std::normal_distribution<float> dist(0.0F, 1.0F);
  std::vector<float> v(dim);
  for (size_t i = 0; i < dim; ++i) {
    v[i] = dist(rng);
  }
  return v;
}

/// Return the median of a vector of durations (modifies input).
double MedianUs(std::vector<double>& samples) {
  std::sort(samples.begin(), samples.end());
  size_t n = samples.size();
  if (n % 2 == 0) {
    return (samples[n / 2 - 1] + samples[n / 2]) / 2.0;
  }
  return samples[n / 2];
}

/// Print a table header.
void PrintHeader(const std::string& title) {
  std::cout << "\n"
            << std::string(78, '=') << "\n"
            << "  " << title << "\n"
            << std::string(78, '=') << "\n"
            << std::left << std::setw(12) << "Scale" << std::setw(18) << "Median (us)" << std::setw(18) << "Median (ms)"
            << std::setw(18) << "Ops/sec"
            << "\n"
            << std::string(78, '-') << "\n";
}

/// Print a table row.
void PrintRow(size_t scale, double median_us) {
  double median_ms = median_us / 1000.0;
  double ops_sec = (median_us > 0.0) ? 1'000'000.0 / median_us : 0.0;
  std::cout << std::left << std::setw(12) << scale << std::fixed << std::setprecision(1) << std::setw(18) << median_us
            << std::setw(18) << median_ms << std::setprecision(0) << std::setw(18) << ops_sec << "\n";
}

/// Populate a VectorStore with `count` random vectors of dimension `dim`.
void PopulateStore(vectors::VectorStore& store, size_t count, size_t dim, std::mt19937& rng) {
  for (size_t i = 0; i < count; ++i) {
    auto vec = RandomVector(rng, dim);
    auto id = "item_" + std::to_string(i);
    auto result = store.SetVector(id, vec);
    if (!result) {
      FAIL() << "SetVector failed for " << id << ": " << result.error().message();
    }
  }
}

// ---------------------------------------------------------------------------
// Benchmark fixture
// ---------------------------------------------------------------------------

class SimilarityBenchmark : public ::testing::Test {
 protected:
  void SetUp() override {}
  void TearDown() override {}
};

// ---------------------------------------------------------------------------
// 1. Defragment() time
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_DefragmentTime) {
  PrintHeader("VectorStore::Defragment() rebuild time");

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    config::VectorsConfig vcfg;
    vcfg.index_presize_dimension = kDim;

    std::vector<double> samples;
    samples.reserve(kIterations);

    // A defragmented store has no tombstones left, so every timed call gets a freshly built one.
    for (int iter = 0; iter < kIterations; ++iter) {
      vectors::VectorStore store(vcfg);
      std::mt19937 rng(kSeed);
      PopulateStore(store, scale, kDim, rng);
      ASSERT_FALSE(::testing::Test::HasFatalFailure());
      for (size_t i = 0; i < scale / 4; ++i) {
        ASSERT_TRUE(store.DeleteVector("item_" + std::to_string(i * 4)));
      }
      ASSERT_EQ(store.GetCompactCount(), scale) << "a delete compacted the store before the timed call";

      auto start = std::chrono::high_resolution_clock::now();
      const bool rewritten = store.Defragment();
      auto end = std::chrono::high_resolution_clock::now();
      ASSERT_TRUE(rewritten);
      ASSERT_EQ(store.GetCompactCount(), scale - scale / 4);
      samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 2. Brute-force scan with CosineSimilarityPreNorm
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_BruteForceScan) {
  PrintHeader("Brute-force CosineSimilarityPreNorm scan (top_k=" + std::to_string(kTopK) + ")");

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    config::VectorsConfig vcfg;
    vcfg.index_presize_dimension = kDim;
    vectors::VectorStore store(vcfg);

    std::mt19937 rng(kSeed);
    PopulateStore(store, scale, kDim, rng);

    // Generate a query vector and pre-compute its norm.
    auto query = RandomVector(rng, kDim);
    float query_norm = vectors::L2Norm(query);

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      auto lock = store.AcquireReadLock();
      size_t n = store.GetCompactCount();

      auto start = std::chrono::high_resolution_clock::now();

      // Full scan computing cosine similarity with pre-computed norms.
      std::vector<std::pair<size_t, float>> scores;
      scores.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        float sim =
            vectors::CosineSimilarityPreNorm(query.data(), store.GetMatrixRow(i), kDim, query_norm, store.GetNorm(i));
        scores.emplace_back(i, sim);
      }

      // partial_sort to get top-k.
      size_t k = std::min(static_cast<size_t>(kTopK), n);
      std::partial_sort(scores.begin(), scores.begin() + static_cast<ptrdiff_t>(k), scores.end(),
                        [](const auto& a, const auto& b) { return a.second > b.second; });

      auto end = std::chrono::high_resolution_clock::now();
      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);

      // Prevent optimizer from eliding the work.
      ASSERT_GE(scores.size(), k);
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 3. MergeAndSelectTopK (partial_sort overhead)
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_MergeAndSelectTopK) {
  PrintHeader("MergeAndSelectTopK partial_sort overhead (top_k=" + std::to_string(kTopK) + ")");

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    std::mt19937 rng(kSeed);

    // Build a vector of SimilarityResult to sort.
    std::vector<similarity::SimilarityResult> results;
    results.reserve(scale);
    std::uniform_real_distribution<float> score_dist(0.0F, 1.0F);
    for (size_t i = 0; i < scale; ++i) {
      results.emplace_back("item_" + std::to_string(i), score_dist(rng));
    }

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      // Copy because partial_sort is destructive.
      auto copy = results;

      auto start = std::chrono::high_resolution_clock::now();

      size_t k = std::min(static_cast<size_t>(kTopK), copy.size());
      std::partial_sort(copy.begin(), copy.begin() + static_cast<ptrdiff_t>(k), copy.end());
      copy.resize(k);

      auto end = std::chrono::high_resolution_clock::now();
      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);

      ASSERT_EQ(copy.size(), k);
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 4. Uniform index sampling (SampleIndices overhead)
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_UniformIndexSampling) {
  PrintHeader("Uniform index sampling (sample_size=5000)");

  constexpr size_t kSampleSize = 5000;

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    if (scale < kSampleSize) {
      std::cout << std::left << std::setw(12) << scale << "  (skipped, scale < sample_size)\n";
      continue;
    }

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      std::mt19937 rng(kSeed + static_cast<uint32_t>(iter));

      auto start = std::chrono::high_resolution_clock::now();

      const auto indices = utils::SampleIndices(scale, kSampleSize, rng);

      auto end = std::chrono::high_resolution_clock::now();
      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);

      ASSERT_EQ(indices.size(), kSampleSize);
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 5. End-to-end SearchByIdVectors
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_SearchByIdVectors) {
  PrintHeader("End-to-end SearchByIdVectors (top_k=" + std::to_string(kTopK) + ")");

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    config::VectorsConfig vcfg;
    vcfg.index_presize_dimension = kDim;
    vcfg.distance_metric = "cosine";
    vectors::VectorStore store(vcfg);

    std::mt19937 rng(kSeed);
    PopulateStore(store, scale, kDim, rng);

    config::EventsConfig ecfg;
    events::EventStore event_store(ecfg);
    events::CoOccurrenceIndex co_index;

    config::SimilarityConfig scfg;
    similarity::SimilarityEngine engine(&event_store, &co_index, &store, scfg, vcfg);

    // Pick a query ID that exists.
    std::string query_id = "item_0";

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      auto start = std::chrono::high_resolution_clock::now();
      auto result = engine.SearchByIdVectors(query_id, kTopK);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_TRUE(result.has_value()) << result.error().message();
      ASSERT_LE(result->results.size(), static_cast<size_t>(kTopK));

      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 6. End-to-end SearchByVector (SIMV)
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_SearchByVector) {
  PrintHeader("End-to-end SearchByVector / SIMV (top_k=" + std::to_string(kTopK) + ")");

  for (size_t si = 0; si < kNumScales; ++si) {
    size_t scale = kScales[si];
    config::VectorsConfig vcfg;
    vcfg.index_presize_dimension = kDim;
    vcfg.distance_metric = "cosine";
    vectors::VectorStore store(vcfg);

    std::mt19937 rng(kSeed);
    PopulateStore(store, scale, kDim, rng);

    config::EventsConfig ecfg;
    events::EventStore event_store(ecfg);
    events::CoOccurrenceIndex co_index;

    config::SimilarityConfig scfg;
    similarity::SimilarityEngine engine(&event_store, &co_index, &store, scfg, vcfg);

    // Generate an external query vector.
    auto query = RandomVector(rng, kDim);

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      auto start = std::chrono::high_resolution_clock::now();
      auto result = engine.SearchByVector(query, kTopK);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_TRUE(result.has_value()) << result.error().message();
      ASSERT_LE(result->results.size(), static_cast<size_t>(kTopK));

      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);
    }

    PrintRow(scale, MedianUs(samples));
  }

  std::cout << std::string(78, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 7. Cache hit vs miss latency
// ---------------------------------------------------------------------------

TEST_F(SimilarityBenchmark, DISABLED_CacheHitVsMiss) {
  PrintHeader("SimilarityCache lookup latency (hit vs miss)");

  constexpr size_t kCacheMemory = 64 * 1024 * 1024;  // 64 MB
  constexpr double kMinQueryCost = 0.0;              // Cache everything
  constexpr int kTtlSeconds = 0;                     // No TTL

  // Build some results to cache.
  std::vector<similarity::SimilarityResult> dummy_results;
  dummy_results.reserve(kTopK);
  for (int i = 0; i < kTopK; ++i) {
    dummy_results.emplace_back("item_" + std::to_string(i), 1.0F - static_cast<float>(i) * 0.05F);
  }

  // Measure at different numbers of cached entries to test LRU overhead.
  constexpr size_t kEntryCounts[] = {100, 1000, 10000, 50000};

  std::cout << "\n--- Cache Miss (Lookup of non-existent key) ---\n";
  std::cout << std::left << std::setw(12) << "Entries" << std::setw(18) << "Median (us)" << std::setw(18)
            << "Median (ns)" << std::setw(18) << "Ops/sec"
            << "\n"
            << std::string(66, '-') << "\n";

  for (size_t entry_count : kEntryCounts) {
    cache::SimilarityCache cache(kCacheMemory, kMinQueryCost, kTtlSeconds);

    // Insert entries.
    for (size_t i = 0; i < entry_count; ++i) {
      auto key = cache::CacheKeyGenerator::Generate("SIM item_" + std::to_string(i) + " 10");
      cache.Insert(key, dummy_results, 50.0);
    }

    // Lookup a key that does not exist.
    auto miss_key = cache::CacheKeyGenerator::Generate("SIM nonexistent_item 10");

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      auto start = std::chrono::high_resolution_clock::now();
      auto result = cache.Lookup(miss_key);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_FALSE(result.has_value());
      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);
    }

    double median = MedianUs(samples);
    double median_ns = median * 1000.0;
    double ops_sec = (median > 0.0) ? 1'000'000.0 / median : 0.0;
    std::cout << std::left << std::setw(12) << entry_count << std::fixed << std::setprecision(3) << std::setw(18)
              << median << std::setprecision(0) << std::setw(18) << median_ns << std::setw(18) << ops_sec << "\n";
  }

  std::cout << "\n--- Cache Hit (Lookup of existing key) ---\n";
  std::cout << std::left << std::setw(12) << "Entries" << std::setw(18) << "Median (us)" << std::setw(18)
            << "Median (ns)" << std::setw(18) << "Ops/sec"
            << "\n"
            << std::string(66, '-') << "\n";

  for (size_t entry_count : kEntryCounts) {
    cache::SimilarityCache cache(kCacheMemory, kMinQueryCost, kTtlSeconds);

    // Insert entries.
    for (size_t i = 0; i < entry_count; ++i) {
      auto key = cache::CacheKeyGenerator::Generate("SIM item_" + std::to_string(i) + " 10");
      cache.Insert(key, dummy_results, 50.0);
    }

    // Lookup a key that exists (use last inserted to avoid LRU eviction).
    auto hit_key = cache::CacheKeyGenerator::Generate("SIM item_" + std::to_string(entry_count - 1) + " 10");

    std::vector<double> samples;
    samples.reserve(kIterations);

    for (int iter = 0; iter < kIterations; ++iter) {
      auto start = std::chrono::high_resolution_clock::now();
      auto result = cache.Lookup(hit_key);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_TRUE(result.has_value());
      double us = std::chrono::duration<double, std::micro>(end - start).count();
      samples.push_back(us);
    }

    double median = MedianUs(samples);
    double median_ns = median * 1000.0;
    double ops_sec = (median > 0.0) ? 1'000'000.0 / median : 0.0;
    std::cout << std::left << std::setw(12) << entry_count << std::fixed << std::setprecision(3) << std::setw(18)
              << median << std::setprecision(0) << std::setw(18) << median_ns << std::setw(18) << ops_sec << "\n";
  }

  std::cout << std::string(66, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 8. Cache mutation cost vs resident entry count
// ---------------------------------------------------------------------------

/// Entries sharing one reverse-index group id. InvalidateByItemId on a group id
/// erases exactly this many entries, independent of how many are resident.
constexpr size_t kCacheGroupSize = 5;

/// Resident entry counts used by the mutation benchmark.
constexpr size_t kMutationEntryCounts[] = {1000, 5000, 20000};

/// Cache budget large enough that the mutation benchmark never evicts.
constexpr size_t kMutationCacheMemory = 512UL * 1024 * 1024;

/// Item ids registered for the entry at index `i`: its own id plus a group id.
std::vector<std::string> CacheItemIdsFor(size_t index) {
  return {"item_" + std::to_string(index), "group_" + std::to_string(index / kCacheGroupSize)};
}

/// Cache key used for the entry at index `i`.
cache::CacheKey CacheKeyFor(size_t index) {
  return cache::CacheKeyGenerator::Generate("SIM item_" + std::to_string(index) + " 10");
}

/// Fill `cache` with `entry_count` entries and their reverse-index references.
void PopulateCache(cache::SimilarityCache& cache, size_t entry_count,
                   const std::vector<similarity::SimilarityResult>& results) {
  for (size_t i = 0; i < entry_count; ++i) {
    cache.InsertAndRegister(CacheKeyFor(i), results, CacheItemIdsFor(i), 50.0, cache::SearchType::kItemSearch);
  }
}

/// Print the header of a mutation-cost table.
void PrintMutationHeader(const std::string& title) {
  std::cout << "\n--- " << title << " ---\n";
  std::cout << std::left << std::setw(16) << "Resident" << std::setw(18) << "Median (us)" << std::setw(18) << "Ops/sec"
            << "\n"
            << std::string(52, '-') << "\n";
}

/// Print one row of a mutation-cost table.
void PrintMutationRow(size_t resident, double median_us) {
  double ops_sec = (median_us > 0.0) ? 1'000'000.0 / median_us : 0.0;
  std::cout << std::left << std::setw(16) << resident << std::fixed << std::setprecision(3) << std::setw(18)
            << median_us << std::setprecision(0) << std::setw(18) << ops_sec << "\n";
}

TEST_F(SimilarityBenchmark, DISABLED_CacheMutationCost) {
  PrintHeader("SimilarityCache mutation cost under the exclusive lock");

  std::vector<similarity::SimilarityResult> dummy_results;
  dummy_results.reserve(kTopK);
  for (int i = 0; i < kTopK; ++i) {
    dummy_results.emplace_back("item_" + std::to_string(i), 1.0F - static_cast<float>(i) * 0.05F);
  }

  PrintMutationHeader("InsertAndRegister (one new entry into an already-populated cache)");
  for (size_t entry_count : kMutationEntryCounts) {
    cache::SimilarityCache cache(kMutationCacheMemory, 0.0, 0);
    PopulateCache(cache, entry_count, dummy_results);
    ASSERT_EQ(cache.GetStatistics().current_entries, entry_count) << "cache evicted during population";

    std::vector<double> samples;
    samples.reserve(kIterations);
    for (int iter = 0; iter < kIterations; ++iter) {
      size_t index = entry_count + static_cast<size_t>(iter);
      auto key = CacheKeyFor(index);
      auto item_ids = CacheItemIdsFor(index);

      auto start = std::chrono::high_resolution_clock::now();
      bool inserted = cache.InsertAndRegister(key, dummy_results, item_ids, 50.0, cache::SearchType::kItemSearch);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_TRUE(inserted);
      samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
    }
    PrintMutationRow(entry_count, MedianUs(samples));
  }

  PrintMutationHeader("InvalidateByItemId (erases " + std::to_string(kCacheGroupSize) + " entries per call)");
  for (size_t entry_count : kMutationEntryCounts) {
    cache::SimilarityCache cache(kMutationCacheMemory, 0.0, 0);
    PopulateCache(cache, entry_count, dummy_results);
    ASSERT_EQ(cache.GetStatistics().current_entries, entry_count) << "cache evicted during population";

    std::vector<double> samples;
    samples.reserve(kIterations);
    for (int iter = 0; iter < kIterations; ++iter) {
      auto group_id = "group_" + std::to_string(iter);

      auto start = std::chrono::high_resolution_clock::now();
      size_t invalidated = cache.InvalidateByItemId(group_id);
      auto end = std::chrono::high_resolution_clock::now();

      ASSERT_EQ(invalidated, kCacheGroupSize);
      samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
    }
    PrintMutationRow(entry_count, MedianUs(samples));
  }

  std::cout << std::string(52, '-') << "\n";
}

// ---------------------------------------------------------------------------
// 9. Context recommendation with exploration slots
// ---------------------------------------------------------------------------

constexpr size_t kRecCorpusSize = 200'000;
constexpr uint32_t kRecMaxTopK = 1000;
constexpr int kRecTopK = 200;
constexpr size_t kRecSeedCount = 10;
constexpr size_t kRecNeighboursPerSeed = 100;
constexpr size_t kRecExclusionCount = 1000;
constexpr double kRecExploreRatio = 0.1;
/// floor(200 * 0.1 + 0.5)
constexpr size_t kRecExploreSlots = 20;
constexpr size_t kRecWarmupRuns = 20;
constexpr size_t kRecTimedRuns = 200;

/// Longest of kRecTimedRuns calls of @p run after kRecWarmupRuns untimed ones; stops at the first fatal failure.
template <typename Run>
double MaxMs(const Run& run) {
  for (size_t i = 0; i < kRecWarmupRuns && !::testing::Test::HasFatalFailure(); ++i) {
    run();
  }
  double max_ms = 0.0;
  for (size_t i = 0; i < kRecTimedRuns && !::testing::Test::HasFatalFailure(); ++i) {
    auto start = std::chrono::high_resolution_clock::now();
    run();
    auto end = std::chrono::high_resolution_clock::now();
    max_ms = std::max(max_ms, std::chrono::duration<double, std::milli>(end - start).count());
  }
  return max_ms;
}

/**
 * @brief A flat, exactly scanned corpus of 200,000 random vectors and one context of ten seeds
 *
 * Seeds item_0 to item_9 sit in context "reader", each with 100 co-occurrence
 * neighbours. Every item except each @c cold_stride-th one (none when 0) has
 * popularity 1, and item_1000 to item_1999 are excluded from every query.
 */
class RecCorpus {
 public:
  RecCorpus() {
    vcfg_.index_presize_dimension = kDim;
    vcfg_.distance_metric = "cosine";
    scfg_.max_top_k = kRecMaxTopK;
    scfg_.sample_size = 0;
    scfg_.index_type = "flat";
    vector_store_ = std::make_unique<vectors::VectorStore>(vcfg_);
    event_store_ = std::make_unique<events::EventStore>(ecfg_);
    engine_ = std::make_unique<similarity::SimilarityEngine>(event_store_.get(), &co_index_, vector_store_.get(), scfg_,
                                                             vcfg_);
    for (size_t i = 0; i < kRecExclusionCount; ++i) {
      options_.excluded_ids.insert("item_" + std::to_string(kRecExclusionCount + i));
    }
  }

  void Populate(size_t cold_stride) {
    std::mt19937 rng(kSeed);
    PopulateStore(*vector_store_, kRecCorpusSize, kDim, rng);
    for (size_t i = 0; i < kRecCorpusSize; ++i) {
      if (cold_stride == 0 || i % cold_stride != 0) {
        co_index_.RestoreItemScore("item_" + std::to_string(i), 1.0);
      }
    }
    for (size_t seed = 0; seed < kRecSeedCount; ++seed) {
      const std::string seed_id = "item_" + std::to_string(seed);
      const auto added =
          event_store_->ApplyEvent("reader", seed_id, 10, events::EventType::ADD, 1000 + seed, co_index_.GetDecayLog());
      ASSERT_TRUE(added.has_value()) << added.error().message();
      for (size_t j = 0; j < kRecNeighboursPerSeed; ++j) {
        const size_t neighbour = kRecCorpusSize / 2 + seed * kRecNeighboursPerSeed + j;
        const auto edge =
            co_index_.SetScore(seed_id, "item_" + std::to_string(neighbour), 1.0 + static_cast<double>(j));
        ASSERT_TRUE(edge.has_value()) << edge.error().message();
      }
    }
  }

  utils::Expected<similarity::SearchResults, utils::Error> Recommend(bool explore) {
    similarity::ContextQuery query;
    query.mode = similarity::RecMode::kFusion;
    if (explore) {
      query.explore = similarity::ExploreSpec{kRecExploreRatio, 0.0F};
    }
    return engine_->SearchByContext("reader", kRecTopK, query, options_);
  }

 private:
  config::VectorsConfig vcfg_;
  config::SimilarityConfig scfg_;
  config::EventsConfig ecfg_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<events::EventStore> event_store_;
  events::CoOccurrenceIndex co_index_;
  std::unique_ptr<similarity::SimilarityEngine> engine_;
  similarity::SearchOptions options_;
};

/// Recommend once with or without exploration and check the shape of the answer.
void RecommendOnce(RecCorpus& corpus, bool explore, size_t expected_explored) {
  const auto result = corpus.Recommend(explore);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  ASSERT_EQ(result->explored.size(), expected_explored);
  ASSERT_EQ(result->results.size() + result->explored.size(), static_cast<size_t>(kRecTopK));
}

TEST_F(SimilarityBenchmark, DISABLED_RecWithExploreAtTwoHundredThousandVectors) {
  // One item in ten has no popularity, so the slots fill from the nearest neighbours.
  constexpr size_t kColdStride = 10;
  RecCorpus corpus;
  corpus.Populate(kColdStride);
  ASSERT_FALSE(HasFatalFailure());

  const double explore_ms = MaxMs([&] { RecommendOnce(corpus, true, kRecExploreSlots); });
  ASSERT_FALSE(HasFatalFailure());
  const double no_explore_ms = MaxMs([&] { RecommendOnce(corpus, false, 0); });
  ASSERT_FALSE(HasFatalFailure());

  std::cout << std::fixed << std::setprecision(3) << "rec_explore_max_ms=" << explore_ms << "\n"
            << "rec_no_explore_max_ms=" << no_explore_ms << "\n";
}

TEST_F(SimilarityBenchmark, DISABLED_RecWithExploreAndNoColdItem) {
  // Every item is popular, so each request widens the exploration fetch up to max_top_k and finds nothing.
  RecCorpus corpus;
  corpus.Populate(/*cold_stride=*/0);
  ASSERT_FALSE(HasFatalFailure());

  const double explore_ms = MaxMs([&] { RecommendOnce(corpus, true, 0); });
  ASSERT_FALSE(HasFatalFailure());

  std::cout << std::fixed << std::setprecision(3) << "rec_explore_no_cold_max_ms=" << explore_ms << "\n";
}

}  // namespace
}  // namespace nvecd::benchmark
