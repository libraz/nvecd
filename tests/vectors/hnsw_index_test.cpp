/**
 * @file hnsw_index_test.cpp
 * @brief Tests for HnswIndex
 */

#include "vectors/hnsw_index.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <unordered_set>
#include <vector>

#include "vectors/ann_index.h"
#include "vectors/distance.h"

namespace nvecd::vectors {
namespace {

/// Row-major matrix the index under test reads its vectors from.
struct RowMatrix {
  explicit RowMatrix(uint32_t d) : dim(d) {}

  uint32_t dim;
  std::vector<float> data;

  size_t Count() const { return data.size() / dim; }
  const float* Row(size_t i) const { return data.data() + i * dim; }
  RowView View() const { return RowView{data.data(), nullptr, dim, Count()}; }
  void Set(size_t i, const std::vector<float>& vec) {
    if (data.size() < (i + 1) * dim) {
      data.resize((i + 1) * dim, 0.0F);
    }
    std::copy(vec.begin(), vec.end(), data.begin() + static_cast<std::ptrdiff_t>(i * dim));
  }
};

/// Write row @p i and index it; an existing row is reported through OnRowReplace first.
void AddRow(HnswIndex& index, RowMatrix& rows, uint32_t i, const std::vector<float>& vec) {
  if (i < rows.Count()) {
    index.OnRowReplace(i, rows.Row(i));
  }
  rows.Set(i, vec);
  index.Add(i, rows.View());
}

class HnswIndexTest : public ::testing::Test {
 protected:
  static constexpr uint32_t kDim = 8;

  void SetUp() override {
    HnswIndex::Config config;
    config.m = 8;
    config.ef_construction = 50;
    config.ef_search = 20;
    index_ = std::make_unique<HnswIndex>(kDim, CosineDistanceRaw, config);
  }

  /// Generate a random unit vector
  std::vector<float> RandomVector(std::mt19937& rng) {
    std::normal_distribution<float> dist(0.0F, 1.0F);
    std::vector<float> vec(kDim);
    float norm = 0.0F;
    for (auto& v : vec) {
      v = dist(rng);
      norm += v * v;
    }
    norm = std::sqrt(norm);
    for (auto& v : vec) {
      v /= norm;
    }
    return vec;
  }

  std::unique_ptr<HnswIndex> index_;
  RowMatrix rows_{kDim};
};

// ============================================================================
// Basic operations
// ============================================================================

TEST_F(HnswIndexTest, EmptyIndex) {
  EXPECT_EQ(index_->Size(), 0U);
  auto results = index_->Search(std::vector<float>(kDim, 1.0F).data(), 10, rows_.View());
  EXPECT_TRUE(results.empty());
}

TEST_F(HnswIndexTest, SingleVector) {
  std::vector<float> vec(kDim, 0.0F);
  vec[0] = 1.0F;
  AddRow(*index_, rows_, 0, vec);

  EXPECT_EQ(index_->Size(), 1U);

  auto results = index_->Search(vec.data(), 5, rows_.View());
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].first, 0U);
  EXPECT_NEAR(results[0].second, 1.0F, 0.01F);
}

TEST_F(HnswIndexTest, AddMultipleVectors) {
  std::mt19937 rng(42);
  constexpr uint32_t kCount = 100;

  for (uint32_t i = 0; i < kCount; ++i) {
    AddRow(*index_, rows_, i, RandomVector(rng));
  }

  EXPECT_EQ(index_->Size(), kCount);
}

// Re-VECSET reuses a compact index. The old HNSW node must become deleted so
// queries see one result with the replacement embedding instead of two nodes.
TEST_F(HnswIndexTest, AddSameCompactIndexReplacesOldEmbeddingWithoutDuplicates) {
  std::vector<float> original(kDim, 0.0F);
  original[0] = 1.0F;
  std::vector<float> replacement(kDim, 0.0F);
  replacement[1] = 1.0F;

  AddRow(*index_, rows_, 0, original);
  AddRow(*index_, rows_, 0, replacement);

  EXPECT_EQ(index_->Size(), 1U);
  auto results = index_->Search(replacement.data(), 10, rows_.View());
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].first, 0U);
  EXPECT_NEAR(results[0].second, 1.0F, 0.01F);
}

TEST_F(HnswIndexTest, RepeatedUpdatesCompactThroughRebuildAndBoundMemory) {
  std::vector<float> vector(kDim, 0.0F);
  for (uint32_t update = 0; update < 5000; ++update) {
    std::fill(vector.begin(), vector.end(), 0.0F);
    vector[update % kDim] = 1.0F;
    AddRow(*index_, rows_, 0, vector);
    if (index_->NeedsCompaction()) {
      index_->Rebuild(rows_.View(), nullptr);
    }
  }

  EXPECT_EQ(index_->Size(), 1U);
  EXPECT_LT(index_->GetNodeCount(), 64U);
  EXPECT_LT(index_->GetTombstoneCount(), 64U);
  EXPECT_LT(index_->MemoryUsage(), 1024U * 1024U);
  auto results = index_->Search(vector.data(), 10, rows_.View());
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results.front().first, 0U);
}

TEST(HnswIndexCompactionTest, ReplacementsOnlyTombstoneAndNeedsCompactionReportsTheNeed) {
  constexpr uint32_t kDim = 8;
  HnswIndex::Config config;
  config.m = 8;
  config.ef_construction = 50;
  HnswIndex index(kDim, CosineDistanceRaw, config);
  RowMatrix rows(kDim);

  std::vector<float> vector(kDim, 0.0F);
  for (uint32_t update = 0; update < 500; ++update) {
    std::fill(vector.begin(), vector.end(), 0.0F);
    vector[update % kDim] = 1.0F;
    AddRow(index, rows, 0, vector);
  }

  EXPECT_EQ(index.Size(), 1U);
  EXPECT_EQ(index.GetNodeCount(), 500U);
  EXPECT_TRUE(index.NeedsCompaction());
}

TEST_F(HnswIndexTest, DeletedCandidatesDoNotUnderfillRequestedLiveTopK) {
  HnswIndex::Config config;
  config.m = 8;
  config.ef_construction = 32;
  config.ef_search = 4;
  config.rebuild_min_nodes = 10000;  // Exercise search expansion, not compaction.
  HnswIndex index(kDim, CosineDistanceRaw, config);

  std::mt19937 rng(7);
  RowMatrix rows(kDim);
  for (uint32_t item = 0; item < 100; ++item) {
    AddRow(index, rows, item, RandomVector(rng));
  }
  for (uint32_t item = 0; item < 95; ++item) {
    index.MarkDeleted(item);
  }

  auto results = index.Search(rows.Row(99), 5, rows.View());
  ASSERT_EQ(results.size(), 5U);
  for (const auto& [compact_index, score] : results) {
    (void)score;
    EXPECT_GE(compact_index, 95U);
  }
}

TEST_F(HnswIndexTest, SearchReturnsTopK) {
  std::mt19937 rng(42);
  constexpr uint32_t kCount = 50;

  for (uint32_t i = 0; i < kCount; ++i) {
    AddRow(*index_, rows_, i, RandomVector(rng));
  }

  auto results = index_->Search(rows_.Row(0), 5, rows_.View());
  ASSERT_LE(results.size(), 5U);
  ASSERT_GE(results.size(), 1U);

  // First result should be the query itself (or very similar)
  EXPECT_EQ(results[0].first, 0U);

  // Results should be sorted by score descending
  for (size_t i = 1; i < results.size(); ++i) {
    EXPECT_GE(results[i - 1].second, results[i].second);
  }
}

TEST_F(HnswIndexTest, SearchExcludesDeleted) {
  std::vector<float> v1(kDim, 0.0F);
  v1[0] = 1.0F;
  std::vector<float> v2(kDim, 0.0F);
  v2[0] = 0.99F;
  v2[1] = 0.14F;

  AddRow(*index_, rows_, 0, v1);
  AddRow(*index_, rows_, 1, v2);

  // Delete the closest match
  index_->MarkDeleted(0);
  EXPECT_EQ(index_->Size(), 1U);

  auto results = index_->Search(v1.data(), 5, rows_.View());
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].first, 1U);
}

TEST_F(HnswIndexTest, MarkDeletedTwiceIsHarmless) {
  std::vector<float> vec(kDim, 1.0F);
  AddRow(*index_, rows_, 0, vec);
  EXPECT_EQ(index_->Size(), 1U);

  index_->MarkDeleted(0);
  EXPECT_EQ(index_->Size(), 0U);

  index_->MarkDeleted(0);  // No crash, no underflow
  EXPECT_EQ(index_->Size(), 0U);
}

TEST_F(HnswIndexTest, MarkDeletedNonExistent) {
  // Should not crash
  index_->MarkDeleted(999);
  EXPECT_EQ(index_->Size(), 0U);
}

// ============================================================================
// Recall quality
// ============================================================================

TEST_F(HnswIndexTest, RecallAtK10) {
  std::mt19937 rng(123);
  constexpr uint32_t kCount = 500;
  constexpr uint32_t kTopK = 10;
  constexpr uint32_t kQueries = 20;

  for (uint32_t i = 0; i < kCount; ++i) {
    AddRow(*index_, rows_, i, RandomVector(rng));
  }

  // Compute recall against brute-force
  float total_recall = 0.0F;
  for (uint32_t q = 0; q < kQueries; ++q) {
    auto query = RandomVector(rng);

    // Brute-force ground truth
    std::vector<std::pair<float, uint32_t>> bf_results;
    for (uint32_t i = 0; i < kCount; ++i) {
      float score = CosineDistanceRaw(query.data(), rows_.Row(i), kDim);
      bf_results.push_back({score, i});
    }
    std::sort(bf_results.begin(), bf_results.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    std::unordered_set<uint32_t> gt_set;
    for (uint32_t i = 0; i < kTopK && i < kCount; ++i) {
      gt_set.insert(bf_results[i].second);
    }

    // HNSW search
    auto hnsw_results = index_->Search(query.data(), kTopK, rows_.View());

    uint32_t hits = 0;
    for (const auto& [idx, score] : hnsw_results) {
      if (gt_set.count(idx) > 0) {
        hits++;
      }
    }

    total_recall += static_cast<float>(hits) / static_cast<float>(kTopK);
  }

  float avg_recall = total_recall / static_cast<float>(kQueries);
  EXPECT_GE(avg_recall, 0.80F) << "Average recall@" << kTopK << " = " << avg_recall << " (expected >= 0.80)";
}

// Recall on data that has structure.
//
// Uniformly random vectors are near-orthogonal, so every candidate looks
// equally good and a graph missing its long-range edges still scores well —
// which is why a uniform corpus cannot tell a healthy index from a broken
// one. Clustered vectors can: a graph whose links all point into the same
// local neighbourhood traps the search in one cluster, and recall then sits
// at a ceiling that raising ef_search does not lift.
TEST(HnswIndexClusteredRecallTest, RecallOnClusteredDataDoesNotPlateau) {
  constexpr uint32_t kDim = 64;
  constexpr uint32_t kCount = 5000;
  constexpr uint32_t kClusters = 100;
  constexpr uint32_t kTopK = 10;
  constexpr uint32_t kQueries = 50;
  constexpr float kSpread = 0.25F;

  std::mt19937 rng(4242);
  const float sigma = kSpread / std::sqrt(static_cast<float>(kDim));

  auto random_unit = [&rng](uint32_t dim) {
    std::normal_distribution<float> dist(0.0F, 1.0F);
    std::vector<float> vec(dim);
    float norm = 0.0F;
    for (auto& val : vec) {
      val = dist(rng);
      norm += val * val;
    }
    norm = std::sqrt(norm);
    for (auto& val : vec) {
      val /= norm;
    }
    return vec;
  };

  auto perturb = [&rng, sigma](const std::vector<float>& base) {
    std::normal_distribution<float> jitter(0.0F, sigma);
    std::vector<float> vec(base.size());
    float norm = 0.0F;
    for (size_t i = 0; i < base.size(); ++i) {
      vec[i] = base[i] + jitter(rng);
      norm += vec[i] * vec[i];
    }
    norm = std::sqrt(norm);
    for (auto& val : vec) {
      val /= norm;
    }
    return vec;
  };

  std::vector<std::vector<float>> centroids;
  centroids.reserve(kClusters);
  for (uint32_t c = 0; c < kClusters; ++c) {
    centroids.push_back(random_unit(kDim));
  }

  HnswIndex::Config config;
  config.m = 16;
  config.ef_construction = 200;
  config.ef_search = 32;
  HnswIndex index(kDim, CosineDistanceRaw, config);

  std::uniform_int_distribution<uint32_t> pick_cluster(0, kClusters - 1);
  RowMatrix rows(kDim);
  for (uint32_t i = 0; i < kCount; ++i) {
    AddRow(index, rows, i, perturb(centroids[pick_cluster(rng)]));
  }

  std::uniform_int_distribution<uint32_t> pick_vector(0, kCount - 1);
  float total_recall = 0.0F;
  for (uint32_t q = 0; q < kQueries; ++q) {
    const float* source = rows.Row(pick_vector(rng));
    const std::vector<float> query = perturb(std::vector<float>(source, source + kDim));

    std::vector<std::pair<float, uint32_t>> exact;
    exact.reserve(kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
      exact.push_back({CosineDistanceRaw(query.data(), rows.Row(i), kDim), i});
    }
    std::partial_sort(exact.begin(), exact.begin() + kTopK, exact.end(),
                      [](const auto& lhs, const auto& rhs) { return lhs.first > rhs.first; });

    std::unordered_set<uint32_t> truth;
    for (uint32_t i = 0; i < kTopK; ++i) {
      truth.insert(exact[i].second);
    }

    uint32_t hits = 0;
    for (const auto& [idx, score] : index.Search(query.data(), kTopK, rows.View())) {
      if (truth.count(idx) > 0) {
        ++hits;
      }
    }
    total_recall += static_cast<float>(hits) / static_cast<float>(kTopK);
  }

  const float avg_recall = total_recall / static_cast<float>(kQueries);
  EXPECT_GE(avg_recall, 0.95F) << "Average recall@" << kTopK << " on clustered data = " << avg_recall
                               << " (expected >= 0.95). A ceiling well below 1.0 that ef_search cannot lift "
                                  "means neighbour selection is discarding the graph's long-range edges.";
}

// ============================================================================
// Rebuild
// ============================================================================

TEST_F(HnswIndexTest, RebuildFromMatrix) {
  constexpr uint32_t kCount = 20;
  std::mt19937 rng(77);

  std::vector<float> matrix(kCount * kDim);
  for (auto& v : matrix) {
    v = std::uniform_real_distribution<float>(-1.0F, 1.0F)(rng);
  }

  const RowView view{matrix.data(), nullptr, kDim, kCount};
  index_->Rebuild(view, nullptr);
  EXPECT_EQ(index_->Size(), kCount);

  // Search should work
  auto results = index_->Search(matrix.data(), 5, view);
  ASSERT_FALSE(results.empty());
  // First result should be compact_index 0 (the query vector)
  EXPECT_EQ(results[0].first, 0U);
}

// ============================================================================
// Graph structure
// ============================================================================

TEST_F(HnswIndexTest, MaxLevelGrowsWithInsertions) {
  std::mt19937 rng(42);

  // With enough insertions, max_level should be > 0
  for (uint32_t i = 0; i < 200; ++i) {
    AddRow(*index_, rows_, i, RandomVector(rng));
  }

  EXPECT_GT(index_->GetMaxLevel(), 0U);
}

// Regression test for M-1: RandomLevel() must not produce +inf / overflow when
// the underlying uniform draw is near 0. Stress many insertions (each draws a
// random level) and assert the index stays healthy and the graph height stays
// bounded by the safe clamp.
TEST_F(HnswIndexTest, RandomLevelStressStaysBounded) {
  std::mt19937 rng(987654321);

  constexpr uint32_t kInserts = 5000;
  for (uint32_t i = 0; i < kInserts; ++i) {
    AddRow(*index_, rows_, i, RandomVector(rng));
  }

  EXPECT_EQ(index_->Size(), kInserts);
  // RandomLevel clamps to a safe maximum (64); the graph height must never
  // exceed it, which also proves no +inf level was ever cast.
  EXPECT_LE(index_->GetMaxLevel(), 64U);

  // The index must still answer queries correctly after the stress.
  auto query = RandomVector(rng);
  auto results = index_->Search(query.data(), 10, rows_.View());
  EXPECT_FALSE(results.empty());
}

TEST_F(HnswIndexTest, TopKExceedsCount) {
  std::vector<float> vec(kDim, 1.0F);
  AddRow(*index_, rows_, 0, vec);
  AddRow(*index_, rows_, 1, vec);

  auto results = index_->Search(vec.data(), 100, rows_.View());
  EXPECT_EQ(results.size(), 2U);
}

// ============================================================================
// Different distance metrics
// ============================================================================

TEST_F(HnswIndexTest, DotProductMetric) {
  HnswIndex::Config config;
  config.m = 8;
  config.ef_construction = 50;
  config.ef_search = 20;
  HnswIndex dot_index(kDim, DotProductRaw, config);

  std::vector<float> v1(kDim, 0.0F);
  v1[0] = 1.0F;
  std::vector<float> v2(kDim, 0.0F);
  v2[0] = 0.5F;
  v2[1] = 0.5F;

  RowMatrix rows(kDim);
  AddRow(dot_index, rows, 0, v1);
  AddRow(dot_index, rows, 1, v2);

  auto results = dot_index.Search(v1.data(), 2, rows.View());
  ASSERT_EQ(results.size(), 2U);
  EXPECT_EQ(results[0].first, 0U);  // Self is most similar
}

TEST_F(HnswIndexTest, L2SimilarityMetric) {
  HnswIndex::Config config;
  config.m = 8;
  config.ef_construction = 50;
  config.ef_search = 20;
  HnswIndex l2_index(kDim, L2SimilarityRaw, config);

  std::vector<float> v1(kDim, 0.0F);
  v1[0] = 1.0F;
  std::vector<float> v2(kDim, 0.0F);
  v2[0] = 0.9F;
  std::vector<float> v3(kDim, 0.0F);
  v3[0] = -1.0F;

  RowMatrix rows(kDim);
  AddRow(l2_index, rows, 0, v1);
  AddRow(l2_index, rows, 1, v2);
  AddRow(l2_index, rows, 2, v3);

  auto results = l2_index.Search(v1.data(), 3, rows.View());
  ASSERT_EQ(results.size(), 3U);
  EXPECT_EQ(results[0].first, 0U);  // Self
  EXPECT_EQ(results[1].first, 1U);  // Closest
  EXPECT_EQ(results[2].first, 2U);  // Farthest
}

// ============================================================================
// SetEfSearch
// ============================================================================

TEST_F(HnswIndexTest, SetEfSearch) {
  EXPECT_EQ(index_->GetEfSearch(), 20U);
  index_->SetEfSearch(100);
  EXPECT_EQ(index_->GetEfSearch(), 100U);
}

// ============================================================================
// Seed
// ============================================================================

TEST_F(HnswIndexTest, SameSeedAndInsertsBuildTheSameGraph) {
  constexpr uint32_t kCount = 300;
  constexpr uint32_t kQueries = 20;
  std::mt19937 data_rng(42);
  for (uint32_t i = 0; i < kCount; ++i) {
    rows_.Set(i, RandomVector(data_rng));
  }

  HnswIndex::Config config;
  config.m = 4;
  config.ef_construction = 16;
  config.ef_search = 4;
  config.seed = 7;
  HnswIndex first(kDim, CosineDistanceRaw, config);
  HnswIndex second(kDim, CosineDistanceRaw, config);
  for (uint32_t i = 0; i < kCount; ++i) {
    first.Add(i, rows_.View());
    second.Add(i, rows_.View());
  }

  EXPECT_EQ(first.GetMaxLevel(), second.GetMaxLevel());
  for (uint32_t q = 0; q < kQueries; ++q) {
    const std::vector<float> query = RandomVector(data_rng);
    EXPECT_EQ(first.Search(query.data(), 10, rows_.View()), second.Search(query.data(), 10, rows_.View()));
  }
}

TEST_F(HnswIndexTest, ZeroSeedStillBuildsASearchableGraph) {
  std::mt19937 data_rng(42);
  for (uint32_t i = 0; i < 50; ++i) {
    AddRow(*index_, rows_, i, RandomVector(data_rng));
  }

  const auto results = index_->Search(rows_.Row(0), 5, rows_.View());
  ASSERT_FALSE(results.empty());
  EXPECT_EQ(results[0].first, 0U);
}

}  // namespace
}  // namespace nvecd::vectors
