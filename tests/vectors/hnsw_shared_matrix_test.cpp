/**
 * @file hnsw_shared_matrix_test.cpp
 * @brief HNSW reads the owner's rows instead of copying them
 *
 * Covers the resident footprint of the graph over a 768-dimensional corpus, the
 * stash that keeps replaced rows reachable, and the engine paths around it:
 * overwrite, delete and slot reuse; matrix moves that must fall back to brute
 * force; reallocation; concurrent writes; and the observer's lifetime.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../utils/heap_probe.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "similarity/similarity_engine.h"
#include "vectors/distance.h"
#include "vectors/hnsw_index.h"
#include "vectors/vector_store.h"

namespace nvecd::similarity {
namespace {

using vectors::CosineDistanceRaw;
using vectors::HnswIndex;
using vectors::RowView;

std::vector<float> RandomMatrix(size_t rows, size_t dim, uint32_t seed) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> dist(0.0F, 1.0F);
  std::vector<float> matrix(rows * dim);
  for (float& value : matrix) {
    value = dist(rng);
  }
  return matrix;
}

constexpr size_t kEngineDim = 8;

config::EventsConfig EventsConfig() {
  config::EventsConfig config;
  config.ctx_buffer_size = 50;
  config.decay_interval_sec = 3600;
  config.decay_alpha = 0.99;
  return config;
}

config::VectorsConfig VectorsConfig() {
  config::VectorsConfig config;
  config.default_dimension = kEngineDim;
  config.distance_metric = "cosine";
  return config;
}

config::SimilarityConfig SimilarityConfig(const std::string& index_type) {
  config::SimilarityConfig config;
  config.default_top_k = 100;
  config.max_top_k = 1000;
  config.sample_size = 0;  // The flat reference must be exact.
  config.index_type = index_type;
  config.hnsw_m = 16;
  config.hnsw_ef_construction = 100;
  config.hnsw_ef_search = 64;
  return config;
}

std::vector<float> RandomVector(std::mt19937& rng) {
  std::normal_distribution<float> dist(0.0F, 1.0F);
  std::vector<float> vec(kEngineDim);
  for (float& value : vec) {
    value = dist(rng);
  }
  return vec;
}

std::string Id(size_t i) {
  return "item" + std::to_string(i);
}

std::vector<std::string> Ids(const utils::Expected<SearchResults, utils::Error>& results) {
  std::vector<std::string> ids;
  if (results.has_value()) {
    for (const auto& result : results->results) {
      ids.push_back(result.item_id);
    }
  }
  return ids;
}

class HnswSharedMatrixTest : public ::testing::Test {
 protected:
  void SetUp() override {
    store_ = std::make_unique<vectors::VectorStore>(VectorsConfig());
    hnsw_ = MakeEngine("hnsw");
    // A flat engine registers no observer, so both share the store.
    flat_ = MakeEngine("flat");
  }

  std::unique_ptr<SimilarityEngine> MakeEngine(const std::string& index_type) {
    return std::make_unique<SimilarityEngine>(&event_store_, &co_index_, store_.get(), SimilarityConfig(index_type),
                                              VectorsConfig());
  }

  /// Writes the way the request path does: store first, then the engine.
  void Set(const std::string& id, const std::vector<float>& vec) {
    ASSERT_TRUE(store_->SetVector(id, vec).has_value());
    const auto compact_index = store_->GetCompactIndex(id);
    ASSERT_TRUE(compact_index.has_value());
    hnsw_->NotifyVectorAdded(*compact_index, vec.data());
  }

  void Delete(const std::string& id) {
    const auto compact_index = store_->GetCompactIndex(id);
    ASSERT_TRUE(compact_index.has_value());
    ASSERT_TRUE(store_->DeleteVector(id));
    hnsw_->NotifyVectorRemoved(*compact_index);
  }

  double RecallAt10(std::mt19937& rng, int queries) {
    size_t hits = 0;
    size_t expected = 0;
    for (int q = 0; q < queries; ++q) {
      const auto query = RandomVector(rng);
      const auto exact = Ids(flat_->SearchByVector(query, 10));
      const auto approx = Ids(hnsw_->SearchByVector(query, 10));
      for (const auto& id : exact) {
        hits += static_cast<size_t>(std::count(approx.begin(), approx.end(), id));
      }
      expected += exact.size();
    }
    return expected == 0 ? 1.0 : static_cast<double>(hits) / static_cast<double>(expected);
  }

  events::EventStore event_store_{EventsConfig()};
  events::CoOccurrenceIndex co_index_;
  std::unique_ptr<vectors::VectorStore> store_;
  std::unique_ptr<SimilarityEngine> hnsw_;
  std::unique_ptr<SimilarityEngine> flat_;
};

// ---------------------------------------------------------------------------
// Index footprint
// ---------------------------------------------------------------------------

TEST_F(HnswSharedMatrixTest, IndexHeapStaysWellBelowTheMatrixItReads) {
  if (!test::HeapProbeMeasuresThisBuild()) {
    GTEST_SKIP() << test::kHeapProbeSkipReason;
  }
  constexpr size_t kDim = 768;
  constexpr size_t kCount = 10'000;
  constexpr size_t kOverwrites = 2'000;
  const auto matrix_bytes = static_cast<double>(kCount * kDim * sizeof(float));
  const double index_budget = 0.25 * matrix_bytes;

  std::vector<float> matrix = RandomMatrix(kCount, kDim, 7);
  const std::vector<float> replacements = RandomMatrix(kOverwrites, kDim, 11);

  HnswIndex::Config config;
  config.m = 16;
  config.ef_construction = 32;

  const size_t before = test::HeapBytesInUse();
  auto index = std::make_unique<HnswIndex>(static_cast<uint32_t>(kDim), CosineDistanceRaw, config);
  RowView rows{matrix.data(), nullptr, kDim, kCount};
  for (uint32_t i = 0; i < kCount; ++i) {
    index->Add(i, rows);
  }
  const auto after_insert = static_cast<double>(test::HeapBytesInUse() - before);
  EXPECT_LE(after_insert, index_budget);

  // Each overwrite moves the old row into the stash before the row changes.
  for (uint32_t i = 0; i < kOverwrites; ++i) {
    float* row = matrix.data() + static_cast<size_t>(i) * kDim;
    index->OnRowReplace(i, row);
    std::copy_n(replacements.data() + static_cast<size_t>(i) * kDim, kDim, row);
    index->Add(i, rows);
  }
  const auto after_overwrite = static_cast<double>(test::HeapBytesInUse() - before);
  EXPECT_LE(after_overwrite, index_budget + static_cast<double>(kOverwrites * kDim * sizeof(float)) * 1.1);
  EXPECT_GT(index->StashBytes(), 0U);
  EXPECT_EQ(index->Size(), kCount);

  index->Rebuild(rows, nullptr);
  EXPECT_EQ(index->StashBytes(), 0U);
  EXPECT_EQ(index->Size(), kCount);
  EXPECT_EQ(index->GetTombstoneCount(), 0U);
}

TEST_F(HnswSharedMatrixTest, OverwriteReportedThroughOnRowReplaceIndexesTheNewRowOnce) {
  constexpr size_t kDim = 4;
  std::vector<float> matrix = {1, 0, 0, 0,  //
                               0, 1, 0, 0,  //
                               0, 0, 1, 0};
  HnswIndex index(kDim, CosineDistanceRaw, HnswIndex::Config{});
  const RowView rows{matrix.data(), nullptr, kDim, 3};
  for (uint32_t i = 0; i < 3; ++i) {
    index.Add(i, rows);
  }

  index.OnRowReplace(1, matrix.data() + kDim);
  EXPECT_EQ(index.StashBytes(), kDim * sizeof(float));
  EXPECT_EQ(index.Size(), 2U);
  // A second report for the same row before the re-Add stashes nothing new.
  index.OnRowReplace(1, matrix.data() + kDim);
  EXPECT_EQ(index.StashBytes(), kDim * sizeof(float));

  matrix[kDim + 1] = 0.0F;
  matrix[kDim + 3] = 1.0F;
  index.Add(1, rows);

  const std::vector<float> query = {0, 0, 0, 1};
  const auto results = index.Search(query.data(), 1, rows);
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].first, 1U);
  EXPECT_FLOAT_EQ(results[0].second, 1.0F);
  EXPECT_EQ(index.Size(), 3U);
}

TEST_F(HnswSharedMatrixTest, ReportedRowsOutsideTheGraphAreIgnored) {
  constexpr size_t kDim = 2;
  std::vector<float> matrix = {1, 0};
  HnswIndex index(kDim, CosineDistanceRaw, HnswIndex::Config{});
  index.Add(0, RowView{matrix.data(), nullptr, kDim, 1});

  const std::vector<float> row = {0, 1};
  index.OnRowReplace(5, row.data());
  EXPECT_EQ(index.StashBytes(), 0U);
  EXPECT_EQ(index.Size(), 1U);
}

TEST_F(HnswSharedMatrixTest, SearchRejectsRowsOfAnotherWidth) {
  constexpr size_t kDim = 2;
  std::vector<float> matrix = {1, 0, 0, 1};
  HnswIndex index(kDim, CosineDistanceRaw, HnswIndex::Config{});
  const RowView rows{matrix.data(), nullptr, kDim, 2};
  index.Add(0, rows);
  index.Add(1, rows);

  const std::vector<float> query = {1, 0};
  EXPECT_TRUE(index.Search(query.data(), 2, RowView{matrix.data(), nullptr, 1, 4}).empty());
  EXPECT_EQ(index.Search(query.data(), 2, rows).size(), 2U);
}

// ---------------------------------------------------------------------------
// Engine paths
// ---------------------------------------------------------------------------

TEST_F(HnswSharedMatrixTest, OverwriteDeleteAndSlotReuseKeepRecall) {
  std::mt19937 rng(3);
  for (size_t i = 0; i < 1000; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();
  const uint64_t rebuilds = hnsw_->GetAnnRebuildCount();

  for (size_t i = 0; i < 100; ++i) {
    Set(Id(i), RandomVector(rng));  // Overwrite in place
  }
  EXPECT_GT(hnsw_->AnnStashBytes(), 0U);
  for (size_t i = 100; i < 150; ++i) {
    Delete(Id(i));
  }
  const size_t stash_before_reuse = hnsw_->AnnStashBytes();
  for (size_t i = 1000; i < 1050; ++i) {
    Set(Id(i), RandomVector(rng));  // Takes a freed slot
  }
  EXPECT_GT(hnsw_->AnnStashBytes(), stash_before_reuse);
  // Every write above was published incrementally.
  EXPECT_EQ(hnsw_->GetAnnRebuildCount(), rebuilds);
  EXPECT_EQ(hnsw_->GetAnnGeneration(), store_->GetGeneration());

  EXPECT_GE(RecallAt10(rng, 50), 0.95);
  EXPECT_GT(hnsw_->AnnMemoryBytes(), hnsw_->AnnStashBytes());
}

TEST_F(HnswSharedMatrixTest, CompactionThroughRebuildEmptiesTheStash) {
  std::mt19937 rng(5);
  for (size_t i = 0; i < 200; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();
  const uint64_t rebuilds = hnsw_->GetAnnRebuildCount();
  // Enough overwrites to cross the tombstone ratio and trigger compaction.
  for (size_t i = 0; i < 100; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  EXPECT_GT(hnsw_->GetAnnRebuildCount(), rebuilds);
  EXPECT_LT(hnsw_->AnnStashBytes(), 100 * kEngineDim * sizeof(float));
  EXPECT_GE(RecallAt10(rng, 20), 0.95);
}

TEST_F(HnswSharedMatrixTest, DefragmentFallsBackToBruteForceUntilRebuilt) {
  std::mt19937 rng(9);
  for (size_t i = 0; i < 300; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();

  // Rows move without the engine hearing about it.
  for (size_t i = 0; i < 100; ++i) {
    ASSERT_TRUE(store_->DeleteVector(Id(i)));
  }
  store_->Defragment();
  ASSERT_NE(hnsw_->GetAnnGeneration(), store_->GetGeneration());

  for (int q = 0; q < 10; ++q) {
    const auto query = RandomVector(rng);
    EXPECT_EQ(Ids(hnsw_->SearchByVector(query, 10)), Ids(flat_->SearchByVector(query, 10)));
  }

  hnsw_->RebuildAnnFromStore();
  EXPECT_EQ(hnsw_->GetAnnGeneration(), store_->GetGeneration());
  EXPECT_GE(RecallAt10(rng, 20), 0.95);
}

TEST_F(HnswSharedMatrixTest, ClearFallsBackWithoutReadingTheOldRows) {
  std::mt19937 rng(13);
  for (size_t i = 0; i < 100; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();

  store_->Clear();
  const auto results = hnsw_->SearchByVector(RandomVector(rng), 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_TRUE(results->results.empty());
}

TEST_F(HnswSharedMatrixTest, SwapStateFallsBackAndKeepsTheObserver) {
  std::mt19937 rng(17);
  for (size_t i = 0; i < 300; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();

  // A smaller staged store: an index still reading the old layout would stride
  // past its rows.
  vectors::VectorStore staged(VectorsConfig());
  for (size_t i = 0; i < 20; ++i) {
    ASSERT_TRUE(staged.SetVector("staged" + std::to_string(i), RandomVector(rng)).has_value());
  }
  store_->SwapState(staged);

  for (int q = 0; q < 10; ++q) {
    const auto query = RandomVector(rng);
    EXPECT_EQ(Ids(hnsw_->SearchByVector(query, 5)), Ids(flat_->SearchByVector(query, 5)));
  }

  hnsw_->RebuildAnnFromStore();
  Set("staged0", RandomVector(rng));  // Overwrite after the swap reaches the index
  EXPECT_GT(hnsw_->AnnStashBytes(), 0U);
}

TEST_F(HnswSharedMatrixTest, SearchesAcrossMatrixReallocation) {
  std::mt19937 rng(19);
  for (size_t i = 0; i < 600; ++i) {
    const auto vec = RandomVector(rng);
    Set(Id(i), vec);
    if (i % 50 == 0) {
      const auto results = hnsw_->SearchByVector(vec, 1);
      ASSERT_TRUE(results.has_value());
      ASSERT_EQ(results->results.size(), 1U);
      EXPECT_EQ(results->results[0].item_id, Id(i));
    }
  }
}

TEST_F(HnswSharedMatrixTest, ConcurrentSearchesDuringWrites) {
  std::mt19937 rng(23);
  for (size_t i = 0; i < 300; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();

  std::atomic<bool> stop{false};
  std::atomic<int> failures{0};
  auto reader = [&](uint32_t seed) {
    std::mt19937 local(seed);
    while (!stop.load()) {
      const auto results = hnsw_->SearchByVector(RandomVector(local), 10);
      if (!results.has_value()) {
        failures.fetch_add(1);
        continue;
      }
      for (const auto& result : results->results) {
        if (!std::isfinite(result.score)) {
          failures.fetch_add(1);
        }
      }
    }
  };
  std::thread first(reader, 1);
  std::thread second(reader, 2);

  for (size_t round = 0; round < 300; ++round) {
    Set(Id(round % 300), RandomVector(rng));  // Overwrite
    if (round % 3 == 0) {
      Delete(Id((round * 7) % 300));
      Set(Id((round * 7) % 300), RandomVector(rng));  // Reuses the freed slot
    }
  }
  stop.store(true);
  first.join();
  second.join();
  EXPECT_EQ(failures.load(), 0);
}

TEST_F(HnswSharedMatrixTest, DestroyedEngineIsNoLongerObserved) {
  std::mt19937 rng(29);
  for (size_t i = 0; i < 50; ++i) {
    Set(Id(i), RandomVector(rng));
  }
  hnsw_->RebuildAnnFromStore();
  hnsw_.reset();

  // An observer left behind would call into the destroyed engine here.
  ASSERT_TRUE(store_->SetVector(Id(0), RandomVector(rng)).has_value());
  ASSERT_TRUE(store_->DeleteVector(Id(1)));
  ASSERT_TRUE(store_->SetVector("fresh", RandomVector(rng)).has_value());

  // A new engine takes the slot and is observed.
  hnsw_ = MakeEngine("hnsw");
  hnsw_->RebuildAnnFromStore();
  Set(Id(2), RandomVector(rng));
  EXPECT_GT(hnsw_->AnnStashBytes(), 0U);
}

}  // namespace
}  // namespace nvecd::similarity
