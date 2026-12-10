/**
 * @file similarity_engine_test.cpp
 * @brief Unit tests for SimilarityEngine
 */

#include "similarity/similarity_engine.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <regex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../server/log_capture.h"
#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "utils/log_words.h"
#include "utils/random_sampling.h"
#include "vectors/metadata_filter.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::similarity {
namespace {

class CountingRandomEngine {
 public:
  using result_type = std::mt19937::result_type;

  static constexpr result_type min() { return std::mt19937::min(); }
  static constexpr result_type max() { return std::mt19937::max(); }

  result_type operator()() {
    if (calls == kDrawLimit) {
      throw std::runtime_error("sampling exceeded the bounded RNG draw budget");
    }
    ++calls;
    return engine();
  }

  static constexpr size_t kDrawLimit = 4096;
  std::mt19937 engine{42};
  size_t calls = 0;
};

TEST(RandomSamplingTest, NearFullSampleRemainsUniqueForSmallPopulation) {
  CountingRandomEngine rng;
  const auto indices = utils::SampleIndices(4, 3, rng);
  ASSERT_EQ(indices.size(), 3U);

  std::unordered_set<size_t> unique(indices.begin(), indices.end());
  EXPECT_EQ(unique.size(), indices.size());
  for (size_t index : indices) {
    EXPECT_LT(index, 4U);
  }
}

TEST(RandomSamplingTest, WidePopulationUsesBoundedRngDrawsAndHandlesEmptyOrFullSamples) {
  if constexpr (sizeof(size_t) <= sizeof(uint32_t)) {
    GTEST_SKIP() << "wide index test requires 64-bit size_t";
  }

  CountingRandomEngine rng;

  const auto empty = utils::SampleIndices(8, 0, rng);
  EXPECT_TRUE(empty.empty());

  const auto all = utils::SampleIndices(4, 7, rng);
  ASSERT_EQ(all.size(), 4U);
  EXPECT_EQ(all, (std::vector<size_t>{0, 1, 2, 3}));
  EXPECT_EQ(rng.calls, 0U);

  constexpr size_t kSampleSize = 128;
  constexpr uint64_t wide_total = uint64_t{1} << 40;
  const size_t total = static_cast<size_t>(wide_total);
  std::vector<size_t> indices;
  EXPECT_NO_THROW(indices = utils::SampleIndices(total, kSampleSize, rng));
  ASSERT_EQ(indices.size(), kSampleSize);

  std::unordered_set<size_t> unique(indices.begin(), indices.end());
  EXPECT_EQ(unique.size(), indices.size());
  for (size_t index : indices) {
    EXPECT_LT(index, total);
  }
  EXPECT_LT(rng.calls, CountingRandomEngine::kDrawLimit);
}

SearchOptions WithFilter(vectors::MetadataFilter filter) {
  SearchOptions options;
  options.filter = std::move(filter);
  return options;
}

SearchOptions Ranking(events::EdgeNorm events_norm, FusionMethod fusion) {
  SearchOptions options;
  options.events_norm = events_norm;
  options.fusion = fusion;
  return options;
}

const char* NormName(events::EdgeNorm norm) {
  return norm == events::EdgeNorm::kNone ? "none" : "popularity";
}

const char* FusionName(FusionMethod fusion) {
  return fusion == FusionMethod::kLinear ? "linear" : "rrf";
}

/// Same ids in the same order with bitwise-equal scores.
void ExpectSameRows(const SearchResults& actual, const SearchResults& expected) {
  ASSERT_EQ(actual.results.size(), expected.results.size());
  for (size_t row = 0; row < actual.results.size(); ++row) {
    EXPECT_EQ(actual.results[row].item_id, expected.results[row].item_id) << "row " << row;
    EXPECT_EQ(actual.results[row].score, expected.results[row].score) << "row " << row;
  }
}

/// Expected ids in order, each score within 1e-6 of its hand-computed value.
void ExpectRowsNear(const SearchResults& actual, const std::vector<std::pair<std::string, double>>& expected) {
  ASSERT_EQ(actual.results.size(), expected.size());
  for (size_t row = 0; row < expected.size(); ++row) {
    EXPECT_EQ(actual.results[row].item_id, expected[row].first) << "row " << row;
    EXPECT_NEAR(actual.results[row].score, expected[row].second, 1e-6) << expected[row].first;
  }
}

/// Events rank q's row A > B > C; only q, B and D have vectors, and B is closer to q than D.
void SetRrfInput(events::CoOccurrenceIndex& co_index, vectors::VectorStore& vector_store, double score_b) {
  ASSERT_TRUE(co_index.SetScore("q", "A", 3.0).has_value());
  ASSERT_TRUE(co_index.SetScore("q", "B", score_b).has_value());
  ASSERT_TRUE(co_index.SetScore("q", "C", 1.0).has_value());
  ASSERT_TRUE(vector_store.SetVector("q", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store.SetVector("B", {0.9F, 0.1F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store.SetVector("D", {0.5F, 0.5F, 0.0F}).has_value());
}

float ScoreOf(const SearchResults& searched, const std::string& item_id) {
  for (const auto& result : searched.results) {
    if (result.item_id == item_id) {
      return result.score;
    }
  }
  ADD_FAILURE() << item_id << " not returned";
  return 0.0F;
}

// Helper to create configs
config::EventsConfig MakeEventsConfig() {
  config::EventsConfig config;
  config.context_buffer_size = 50;
  config.decay_interval_sec = 3600;
  config.decay_factor = 0.99;
  return config;
}

config::VectorsConfig MakeVectorsConfig() {
  config::VectorsConfig config;
  config.index_presize_dimension = 3;
  config.distance_metric = "cosine";
  return config;
}

config::SimilarityConfig MakeSimilarityConfig() {
  config::SimilarityConfig config;
  config.default_top_k = 100;
  config.max_top_k = 1000;
  config.fusion_vector_weight = 0.6;
  config.fusion_event_weight = 0.4;
  return config;
}

// Test fixture
class SimilarityEngineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    events_config_ = MakeEventsConfig();
    vectors_config_ = MakeVectorsConfig();
    similarity_config_ = MakeSimilarityConfig();

    event_store_ = std::make_unique<events::EventStore>(events_config_);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);

    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config_, vectors_config_);
  }

  config::EventsConfig events_config_;
  config::VectorsConfig vectors_config_;
  config::SimilarityConfig similarity_config_;

  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

// ============================================================================
// Events-based Search Tests
// ============================================================================

TEST_F(SimilarityEngineTest, SearchByIdEvents_Empty) {
  auto results = engine_->SearchByIdEvents("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_TRUE(results->results.empty());
}

TEST_F(SimilarityEngineTest, SearchByIdEvents_WithCoOccurrence) {
  // Add events to create co-occurrences
  std::vector<events::Event> events = {{"item1", 10, 1000}, {"item2", 20, 1001}, {"item3", 15, 1002}};

  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  auto results = engine_->SearchByIdEvents("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // Should have item2 and item3 as similar items
  EXPECT_EQ(results->results.size(), 2);
}

TEST_F(SimilarityEngineTest, SearchByIdEvents_TopK) {
  // Create many co-occurrences
  std::vector<events::Event> events;
  for (int i = 1; i <= 20; ++i) {
    events.emplace_back("item" + std::to_string(i), i, 1000 + i);
  }

  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  auto results = engine_->SearchByIdEvents("item1", 5);
  ASSERT_TRUE(results.has_value());
  EXPECT_LE(results->results.size(), 5);
}

TEST_F(SimilarityEngineTest, SearchByIdEvents_InvalidTopK) {
  auto result1 = engine_->SearchByIdEvents("item1", 0);
  EXPECT_FALSE(result1.has_value());
  EXPECT_EQ(result1.error().code(), utils::ErrorCode::kCommandInvalidTopK);

  auto result2 = engine_->SearchByIdEvents("item1", -1);
  EXPECT_FALSE(result2.has_value());
  EXPECT_EQ(result2.error().code(), utils::ErrorCode::kCommandInvalidTopK);

  auto result3 = engine_->SearchByIdEvents("item1", 10000);
  EXPECT_FALSE(result3.has_value());
  EXPECT_EQ(result3.error().code(), utils::ErrorCode::kCommandInvalidTopK);
}

// ============================================================================
// Vectors-based Search Tests
// ============================================================================

TEST_F(SimilarityEngineTest, SearchByIdVectors_UnknownIdIsEmpty) {
  auto results = engine_->SearchByIdVectors("nonexistent", 10);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  EXPECT_TRUE(results->results.empty());
}

TEST_F(SimilarityEngineTest, SearchByIdVectors_WithVectors) {
  // Add vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());

  auto results = engine_->SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // item2 should be more similar than item3
  if (results->results.size() >= 2) {
    EXPECT_EQ(results->results[0].item_id, "item2");
  }
}

TEST_F(SimilarityEngineTest, SearchByIdVectors_SortedByScore) {
  // Add vectors with known similarities
  ASSERT_TRUE(vector_store_->SetVector("item1", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.9f, 0.1f, 0.0f}).has_value());   // Very similar
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.0f, 1.0f, 0.0f}).has_value());   // Orthogonal
  ASSERT_TRUE(vector_store_->SetVector("item4", {-1.0f, 0.0f, 0.0f}).has_value());  // Opposite

  auto results = engine_->SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_GE(results->results.size(), 3);

  // Results should be sorted by score descending
  for (size_t i = 1; i < results->results.size(); ++i) {
    EXPECT_GE(results->results[i - 1].score, results->results[i].score);
  }

  // item2 should be most similar
  EXPECT_EQ(results->results[0].item_id, "item2");
}

// ============================================================================
// Fusion Search Tests
// ============================================================================

TEST_F(SimilarityEngineTest, SearchByIdFusion_BothEmpty) {
  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  EXPECT_TRUE(results->results.empty());
}

TEST_F(SimilarityEngineTest, SearchByIdFusion_OnlyEvents) {
  // Add events
  std::vector<events::Event> events = {{"item1", 10, 1000}, {"item2", 20, 1001}, {"item3", 15, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);
}

TEST_F(SimilarityEngineTest, SearchByIdFusion_OnlyVectors) {
  // Add vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());

  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);
}

TEST_F(SimilarityEngineTest, SearchByIdFusion_BothSources) {
  // Add events
  std::vector<events::Event> events = {{"item1", 10, 1000}, {"item2", 20, 1001}, {"item3", 15, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  // Add vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());

  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // Should combine both sources
  EXPECT_GE(results->results.size(), 2);
}

// ============================================================================
// Vector Query Search (SIMV) Tests
// ============================================================================

TEST_F(SimilarityEngineTest, SearchByVector_EmptyQuery) {
  std::vector<float> empty_vec;
  auto results = engine_->SearchByVector(empty_vec, 10);
  ASSERT_FALSE(results.has_value());
  EXPECT_EQ(results.error().code(), utils::ErrorCode::kInvalidArgument);
}

TEST_F(SimilarityEngineTest, SearchByVector_DimensionMismatch) {
  // Add a 3D vector to establish dimension
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());

  // Try to search with 2D vector
  std::vector<float> query = {0.1f, 0.2f};
  auto results = engine_->SearchByVector(query, 10);
  ASSERT_FALSE(results.has_value());
  EXPECT_EQ(results.error().code(), utils::ErrorCode::kVectorDimensionMismatch);
}

TEST_F(SimilarityEngineTest, SearchByVectorRejectsNonFiniteComponentsAndNorm) {
  ASSERT_TRUE(vector_store_->SetVector("item1", {1.0F, 0.0F, 0.0F}).has_value());
  EXPECT_FALSE(engine_->SearchByVector({std::numeric_limits<float>::quiet_NaN(), 0.0F, 0.0F}, 10).has_value());
  EXPECT_FALSE(engine_->SearchByVector({std::numeric_limits<float>::infinity(), 0.0F, 0.0F}, 10).has_value());
  EXPECT_FALSE(engine_->SearchByVector({std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), 0.0F}, 10)
                   .has_value());
  EXPECT_FALSE(engine_->SearchByVector({0.0F, 0.0F, 0.0F}, 10).has_value());
}

TEST_F(SimilarityEngineTest, SearchByVector_ValidQuery) {
  // Add vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());

  // Query with vector similar to item1
  std::vector<float> query = {0.12f, 0.22f, 0.32f};
  auto results = engine_->SearchByVector(query, 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // Should find all items
  EXPECT_EQ(results->results.size(), 3);

  // Results should be sorted
  for (size_t i = 1; i < results->results.size(); ++i) {
    EXPECT_GE(results->results[i - 1].score, results->results[i].score);
  }
}

TEST_F(SimilarityEngineTest, SearchByVector_TopK) {
  // Add many vectors
  for (int i = 0; i < 20; ++i) {
    float val = static_cast<float>(i) / 20.0f;
    ASSERT_TRUE(vector_store_->SetVector("item" + std::to_string(i), {val, val, val}).has_value());
  }

  std::vector<float> query = {0.5f, 0.5f, 0.5f};
  auto results = engine_->SearchByVector(query, 5);
  ASSERT_TRUE(results.has_value());
  EXPECT_LE(results->results.size(), 5);
}

// A public VECDEL compacts VectorStore then rebuilds ANN indexes because their
// labels are compact row indices.  This regression test proves a HNSW rebuild
// maps the remaining rows back to their current IDs after the deleted middle
// row shifts the final item's compact index.
TEST(SimilarityEngineAnnDeleteTest, HnswRebuildAfterDefragmentDoesNotReturnDeletedId) {
  auto events_config = MakeEventsConfig();
  auto vectors_config = MakeVectorsConfig();
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "hnsw";
  similarity_config.hnsw_m = 8;
  similarity_config.hnsw_ef_construction = 32;
  similarity_config.hnsw_ef_search = 16;

  events::EventStore event_store(events_config);
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_config);
  SimilarityEngine engine(&event_store, &co_index, &vector_store, similarity_config, vectors_config);

  ASSERT_TRUE(vector_store.SetVector("first", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store.SetVector("deleted", {0.9F, 0.1F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store.SetVector("shifted", {0.0F, 1.0F, 0.0F}).has_value());
  engine.RebuildAnnFromStore();

  const auto deleted_index = vector_store.GetCompactIndex("deleted");
  ASSERT_TRUE(deleted_index.has_value());
  engine.NotifyVectorRemoved(*deleted_index);
  ASSERT_TRUE(vector_store.DeleteVector("deleted"));
  vector_store.Defragment();
  engine.RebuildAnnFromStore();

  auto results = engine.SearchByVector({1.0F, 0.0F, 0.0F}, 10);
  ASSERT_TRUE(results.has_value());
  std::unordered_set<std::string> ids;
  for (const auto& result : results->results) {
    ids.insert(result.item_id);
  }
  EXPECT_NE(ids.find("first"), ids.end());
  EXPECT_NE(ids.find("shifted"), ids.end());
  EXPECT_EQ(ids.find("deleted"), ids.end());
}

TEST(SimilarityEngineAnnDeleteTest, StaleAnnGenerationFallsBackWithoutWrongIdScore) {
  auto vectors_config = MakeVectorsConfig();
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "hnsw";
  similarity_config.hnsw_m = 8;
  similarity_config.hnsw_ef_construction = 32;
  similarity_config.hnsw_ef_search = 16;

  events::EventStore event_store(MakeEventsConfig());
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_config);
  SimilarityEngine engine(&event_store, &co_index, &vector_store, similarity_config, vectors_config);

  ASSERT_TRUE(vector_store.SetVector("first", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store.SetVector("deleted", {0.0F, 1.0F, 0.0F}));
  ASSERT_TRUE(vector_store.SetVector("shifted", {0.0F, 0.0F, 1.0F}));
  engine.RebuildAnnFromStore();

  // Deliberately mutate/compact the store without rebuilding ANN. Old ANN
  // label 1 has score 1 for "deleted", but new store label 1 is "shifted".
  ASSERT_TRUE(vector_store.DeleteVector("deleted"));
  vector_store.Defragment();

  auto results = engine.SearchByVector({0.0F, 1.0F, 0.0F}, 2);
  ASSERT_TRUE(results.has_value());
  ASSERT_EQ(results->results.size(), 2U);
  for (const auto& result : results->results) {
    EXPECT_NEAR(result.score, 0.0F, 0.0001F) << result.item_id;
  }
}

// ============================================================================
// ANN index synchronisation
// ============================================================================

/// Drives an engine the way the dispatcher does: store write, then notification.
class SimilarityEngineAnnSyncTest : public ::testing::Test {
 protected:
  void BuildEngine(const std::string& index_type) {
    vectors_config_ = MakeVectorsConfig();
    auto similarity_config = MakeSimilarityConfig();
    similarity_config.index_type = index_type;
    similarity_config.hnsw_m = 8;
    similarity_config.hnsw_ef_construction = 32;
    similarity_config.hnsw_ef_search = 16;
    event_store_ = std::make_unique<events::EventStore>(MakeEventsConfig());
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config, vectors_config_);
  }

  void Put(const std::string& id, const std::vector<float>& vec) {
    ASSERT_TRUE(vector_store_->SetVector(id, vec).has_value());
    const auto compact_index = vector_store_->GetCompactIndex(id);
    ASSERT_TRUE(compact_index.has_value());
    engine_->NotifyVectorAdded(*compact_index);
  }

  void Remove(const std::string& id) {
    const auto compact_index = vector_store_->GetCompactIndex(id);
    ASSERT_TRUE(compact_index.has_value());
    ASSERT_TRUE(vector_store_->DeleteVector(id));
    engine_->NotifyVectorRemoved(*compact_index);
  }

  static std::vector<float> Row(size_t index) {
    const auto angle = static_cast<float>(index) * 0.37F;
    return {std::cos(angle), std::sin(angle), 0.25F + 0.01F * static_cast<float>(index % 7)};
  }

  std::unordered_set<std::string> SearchIds(int top_k) {
    auto results = engine_->SearchByVector({1.0F, 0.0F, 0.0F}, top_k);
    EXPECT_TRUE(results.has_value());
    std::unordered_set<std::string> ids;
    if (results.has_value()) {
      for (const auto& result : results->results) {
        ids.insert(result.item_id);
      }
    }
    return ids;
  }

  config::VectorsConfig vectors_config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

// A delete that leaves a tombstone in place moves no other row, so retiring the
// one entry is enough: the index keeps mirroring the store and the next write
// is incremental too.
TEST_F(SimilarityEngineAnnSyncTest, TombstoneDeleteKeepsAnnCurrentWithoutRebuild) {
  BuildEngine("hnsw");
  constexpr size_t kCount = 70;
  for (size_t i = 0; i < kCount; ++i) {
    Put("v" + std::to_string(i), Row(i));
  }
  const uint64_t rebuilds = engine_->GetAnnRebuildCount();
  ASSERT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());

  Remove("v10");
  EXPECT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  EXPECT_EQ(engine_->GetAnnRebuildCount(), rebuilds);

  const auto ids = SearchIds(static_cast<int>(kCount));
  EXPECT_EQ(ids.size(), kCount - 1);
  EXPECT_EQ(ids.count("v10"), 0U);

  Put("extra", Row(kCount));
  EXPECT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  EXPECT_EQ(engine_->GetAnnRebuildCount(), rebuilds);
  EXPECT_EQ(SearchIds(static_cast<int>(kCount) + 1).size(), kCount);
}

// A rebuild from a store that holds tombstones must not bring the deleted rows
// back as live entries, or they displace live results from an unfiltered query.
TEST_F(SimilarityEngineAnnSyncTest, RebuildLeavesTombstonedRowsOut) {
  BuildEngine("hnsw");
  constexpr size_t kCount = 12;
  for (size_t i = 0; i < kCount; ++i) {
    ASSERT_TRUE(vector_store_->SetVector("v" + std::to_string(i), Row(i)).has_value());
  }
  ASSERT_TRUE(vector_store_->DeleteVector("v0"));
  ASSERT_EQ(vector_store_->GetCompactCount(), kCount);  // tombstone, not compacted

  engine_->RebuildAnnFromStore();
  EXPECT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());

  const auto ids = SearchIds(static_cast<int>(kCount));
  EXPECT_EQ(ids.size(), kCount - 1);
  EXPECT_EQ(ids.count("v0"), 0U);
}

// Compaction builds the replacement graph aside from the store, so the index
// stays current and a query sees every live row whichever graph is published.
TEST_F(SimilarityEngineAnnSyncTest, HnswChurnCompactsAsideAndKeepsEveryLiveRow) {
  BuildEngine("hnsw");
  constexpr size_t kCount = 200;
  for (size_t i = 0; i < kCount; ++i) {
    Put("v" + std::to_string(i), Row(i));
  }
  const uint64_t rebuilds = engine_->GetAnnRebuildCount();
  for (size_t i = 0; i < kCount; i += 2) {
    Remove("v" + std::to_string(i));
  }

  EXPECT_GT(engine_->GetAnnRebuildCount(), rebuilds);
  EXPECT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  const auto ids = SearchIds(static_cast<int>(kCount));
  EXPECT_EQ(ids.size(), kCount / 2);
  for (size_t i = 0; i < kCount; i += 2) {
    EXPECT_EQ(ids.count("v" + std::to_string(i)), 0U);
  }
}

// Searches that overlap repeated rebuilds read either the previous index or the
// fresh one (or the flat path); none returns a partial or empty result.
TEST_F(SimilarityEngineAnnSyncTest, SearchesDuringRepeatedHnswRebuildsStayComplete) {
  BuildEngine("hnsw");
  constexpr size_t kCount = 300;
  for (size_t i = 0; i < kCount; ++i) {
    Put("v" + std::to_string(i), Row(i));
  }

  std::atomic<bool> done{false};
  std::thread rebuilder([&] {
    for (int round = 0; round < 10; ++round) {
      engine_->RebuildAnnFromStore();
    }
    done.store(true);
  });
  size_t incomplete = 0;
  while (!done.load()) {
    if (SearchIds(static_cast<int>(kCount)).size() != kCount) {
      ++incomplete;
    }
  }
  rebuilder.join();

  EXPECT_EQ(incomplete, 0U);
  EXPECT_EQ(engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  EXPECT_EQ(SearchIds(static_cast<int>(kCount)).size(), kCount);
}

// Sampling engages on the live row count: tombstones that push the slot count
// past twice sample_size must not make an exact-sized corpus approximate.
TEST(SimilarityEngineSamplingTest, TombstonesDoNotTriggerSampling) {
  auto vectors_config = MakeVectorsConfig();
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.sample_size = 10;
  events::EventStore event_store(MakeEventsConfig());
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_config);
  SimilarityEngine engine(&event_store, &co_index, &vector_store, similarity_config, vectors_config);

  constexpr size_t kSlots = 24;
  for (size_t i = 0; i < kSlots; ++i) {
    const auto angle = static_cast<float>(i) * 0.1F;
    ASSERT_TRUE(vector_store.SetVector("v" + std::to_string(i), {std::cos(angle), std::sin(angle), 0.5F}).has_value());
  }
  for (size_t i = 0; i < 4; ++i) {
    ASSERT_TRUE(vector_store.DeleteVector("v" + std::to_string(i)));
  }
  ASSERT_EQ(vector_store.GetCompactCount(), kSlots);  // tombstones, not compacted

  auto results = engine.SearchByVector({1.0F, 0.0F, 0.0F}, static_cast<int>(kSlots));
  ASSERT_TRUE(results.has_value());
  EXPECT_EQ(results->results.size(), 20U);  // 20 live rows == 2 * sample_size: exact scan
}

TEST_F(SimilarityEngineAnnSyncTest, RebuildFromStoreLineCountsTheVectors) {
  test::DefaultLoggerSwap log;
  BuildEngine("hnsw");
  for (size_t i = 0; i < 20; ++i) {
    Put("v" + std::to_string(i), Row(i));
  }
  engine_->RebuildAnnFromStore();

  const auto lines =
      log.LinesWith(std::string(R"("event":")") + std::string(utils::kLogAnnIndexRebuiltFromStore.text) + "\"");
  ASSERT_FALSE(lines.empty()) << log.Logged();
  EXPECT_NE(lines.back().find(R"("vectors":20,"dimension":3})"), std::string::npos) << lines.back();
}

// An IVF index trains only through the background trainer, and only once the
// corpus reaches ivf_train_threshold; below it every query stays exact.
TEST_F(SimilarityEngineAnnSyncTest, IvfRebuildBelowTrainThresholdStaysUntrained) {
  BuildEngine("ivf");
  for (size_t i = 0; i < 20; ++i) {
    ASSERT_TRUE(vector_store_->SetVector("v" + std::to_string(i), Row(i)).has_value());
  }
  engine_->RebuildAnnFromStore();

  EXPECT_FALSE(engine_->IsIvfTrained());
  EXPECT_EQ(engine_->GetIvfIndexedCount(), 0U);
  EXPECT_EQ(SearchIds(20).size(), 20U);
}

// Overwriting a sealed row replaces its inverted-list entry rather than adding
// a second one beside it.
TEST_F(SimilarityEngineAnnSyncTest, IvfOverwriteOfSealedVectorKeepsOneEntry) {
  vectors_config_ = MakeVectorsConfig();
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "ivf";
  similarity_config.ivf_nlist = 2;
  similarity_config.ivf_nprobe = 2;
  similarity_config.ivf_train_threshold = 8;
  similarity_config.ivf_seal_threshold = 100000;
  event_store_ = std::make_unique<events::EventStore>(MakeEventsConfig());
  co_index_ = std::make_unique<events::CoOccurrenceIndex>();
  vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
  engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                               similarity_config, vectors_config_);

  constexpr size_t kCount = 16;
  for (size_t i = 0; i < kCount; ++i) {
    Put("v" + std::to_string(i), Row(i));
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while ((!engine_->IsIvfTrained() || engine_->GetIvfUnsealedCount() > 0) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(engine_->IsIvfTrained());
  ASSERT_EQ(engine_->GetIvfIndexedCount(), kCount);

  for (int round = 0; round < 5; ++round) {
    Put("v3", Row(100 + static_cast<size_t>(round)));
  }
  while (engine_->GetIvfUnsealedCount() > 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(engine_->GetIvfIndexedCount(), kCount);
  EXPECT_EQ(SearchIds(static_cast<int>(kCount)).size(), kCount);
}

// ============================================================================
// Index Type Selection
// ============================================================================

// `similarity.index_type` is parsed once and the index is built through the
// single ANN construction point, so the configured name decides which
// implementation the engine drives. Asserted through the engine's own surface:
// a flat configuration has no index that can become ready, HNSW is ready as
// soon as it holds vectors, and only IVF reports itself trained.
class SimilarityEngineIndexSelectionTest : public ::testing::Test {
 protected:
  void BuildEngine(const config::SimilarityConfig& similarity_config) {
    vectors_config_ = MakeVectorsConfig();
    event_store_ = std::make_unique<events::EventStore>(MakeEventsConfig());
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config, vectors_config_);

    ASSERT_TRUE(vector_store_->SetVector("first", {1.0F, 0.0F, 0.0F}).has_value());
    ASSERT_TRUE(vector_store_->SetVector("second", {0.0F, 1.0F, 0.0F}).has_value());
    engine_->RebuildAnnFromStore();
  }

  /// Search must return both stored items whichever implementation was selected.
  void ExpectSearchCoversStore() {
    auto results = engine_->SearchByVector({1.0F, 0.0F, 0.0F}, 10);
    ASSERT_TRUE(results.has_value());
    EXPECT_EQ(results->results.size(), 2U);
  }

  config::VectorsConfig vectors_config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

TEST_F(SimilarityEngineIndexSelectionTest, FlatBuildsNoIndex) {
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "flat";
  BuildEngine(similarity_config);

  EXPECT_EQ(engine_->GetIndexType(), "flat");
  EXPECT_FALSE(engine_->IsAnnIndexReady());
  EXPECT_FALSE(engine_->IsIvfTrained());
  ExpectSearchCoversStore();
}

TEST_F(SimilarityEngineIndexSelectionTest, HnswBuildsReadyIndex) {
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "hnsw";
  similarity_config.hnsw_m = 8;
  similarity_config.hnsw_ef_construction = 32;
  similarity_config.hnsw_ef_search = 16;
  BuildEngine(similarity_config);

  EXPECT_EQ(engine_->GetIndexType(), "hnsw");
  EXPECT_TRUE(engine_->IsAnnIndexReady());
  EXPECT_FALSE(engine_->IsIvfTrained());
  ExpectSearchCoversStore();
}

TEST_F(SimilarityEngineIndexSelectionTest, IvfStaysUntrainedBelowTrainThreshold) {
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "ivf";
  BuildEngine(similarity_config);

  EXPECT_EQ(engine_->GetIndexType(), "ivf");
  // Two vectors are below the default train threshold, so the rebuild leaves
  // the index untrained and queries take the exact path.
  EXPECT_FALSE(engine_->IsIvfTrained());
  EXPECT_FALSE(engine_->IsAnnIndexReady());
  ExpectSearchCoversStore();
}

// An unrecognised name keeps its configured spelling and falls back to
// brute-force search rather than building an index of some other kind.
TEST_F(SimilarityEngineIndexSelectionTest, UnknownNameFallsBackToBruteForce) {
  auto similarity_config = MakeSimilarityConfig();
  similarity_config.index_type = "no-such-index";
  BuildEngine(similarity_config);

  EXPECT_EQ(engine_->GetIndexType(), "no-such-index");
  EXPECT_FALSE(engine_->IsAnnIndexReady());
  EXPECT_FALSE(engine_->IsIvfTrained());
  ExpectSearchCoversStore();
}

// ============================================================================
// IVF write-buffer drain
// ============================================================================

// A trained IVF index answers a query by probing nprobe clusters *and*
// scanning whatever is still in the write buffer. The buffer scan recomputes a
// norm per candidate, so per item it costs more than the brute-force path IVF
// is meant to replace: an index that leaves the corpus unsealed is slower than
// no index at all while still reporting itself ready. What follows asserts on
// the split between the two tiers rather than on latency, because the results
// are correct either way and only the tier state distinguishes them.
namespace {

/// Vectors spread over a ring so clustering has structure to find, and
/// deterministic so a failure reproduces.
std::vector<float> IvfRow(size_t index, size_t dim) {
  std::vector<float> row(dim, 0.0F);
  const auto angle = static_cast<float>(index) * 0.017F;
  for (size_t d = 0; d < dim; ++d) {
    row[d] = std::cos(angle + static_cast<float>(d));
  }
  return row;
}

/// Owns an IVF-configured engine and drives it the way the dispatcher does.
class IvfIngestHarness {
 public:
  static constexpr size_t kDim = 16;

  IvfIngestHarness(uint32_t train_threshold, uint32_t seal_threshold) {
    vectors_config_.index_presize_dimension = kDim;
    vectors_config_.distance_metric = "cosine";

    similarity_config_ = MakeSimilarityConfig();
    similarity_config_.index_type = "ivf";
    similarity_config_.ivf_nlist = 16;
    similarity_config_.ivf_train_threshold = train_threshold;
    similarity_config_.ivf_seal_threshold = seal_threshold;

    event_store_ = std::make_unique<events::EventStore>(MakeEventsConfig());
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config_, vectors_config_);
  }

  /// Store rows [first, first + count) and publish each to the index.
  /// @return The largest unsealed count seen while a trained index was ingesting
  size_t Ingest(size_t first, size_t count) {
    size_t peak_unsealed = 0;
    for (size_t i = first; i < first + count; ++i) {
      const std::string id = "v" + std::to_string(i);
      const std::vector<float> row = IvfRow(i, kDim);
      EXPECT_TRUE(vector_store_->SetVector(id, row).has_value());
      const auto compact_index = vector_store_->GetCompactIndex(id);
      EXPECT_TRUE(compact_index.has_value());
      engine_->NotifyVectorAdded(compact_index.value());
      if (engine_->IsIvfTrained()) {
        peak_unsealed = std::max(peak_unsealed, engine_->GetIvfUnsealedCount());
      }
    }
    return peak_unsealed;
  }

  /// Wait for the background trainer. False on timeout.
  bool WaitUntilTrained() {
    return WaitFor([this] { return engine_->IsIvfTrained(); });
  }

  /// Wait for the maintenance thread to publish everything. False on timeout.
  bool WaitUntilDrained() {
    return WaitFor([this] { return engine_->GetIvfUnsealedCount() == 0; });
  }

  SimilarityEngine& engine() { return *engine_; }

 private:
  template <typename Predicate>
  static bool WaitFor(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
  }

  config::VectorsConfig vectors_config_;
  config::SimilarityConfig similarity_config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

}  // namespace

// Whether anything is left unsealed is a condition that outlives the last
// write, so it cannot be decided on the write path: training finishes after
// ingestion has moved on, and no later write arrives to re-evaluate it. Here
// the seal threshold is far above the corpus deliberately, so only a drain that
// runs while the engine is idle can empty the buffer.
TEST(SimilarityEngineIvfDrainTest, WriteBufferDrainsAfterWritesStop) {
  constexpr size_t kVectors = 2000;
  IvfIngestHarness harness(/*train_threshold=*/200, /*seal_threshold=*/100000);

  harness.Ingest(0, kVectors);
  ASSERT_TRUE(harness.WaitUntilTrained());
  ASSERT_TRUE(harness.WaitUntilDrained()) << "unsealed=" << harness.engine().GetIvfUnsealedCount();

  EXPECT_EQ(harness.engine().GetIvfUnsealedCount(), 0U);
  EXPECT_EQ(harness.engine().GetIvfIndexedCount(), kVectors);
}

TEST(SimilarityEngineIvfDrainTest, TrainingLinesCountTheRowsTheyCover) {
  test::DefaultLoggerSwap log;  // declared before the engine, so it outlives the training thread
  IvfIngestHarness harness(/*train_threshold=*/200, /*seal_threshold=*/100000);
  harness.Ingest(0, 200);

  const std::string complete =
      std::string(R"("event":")") + std::string(utils::kLogIvfTrainingCompleteAsync.text) + "\"";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (log.LinesWith(complete).empty() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  const auto started =
      log.LinesWith(std::string(R"("event":")") + std::string(utils::kLogIvfTrainingStartAsync.text) + "\"");
  ASSERT_FALSE(started.empty()) << log.Logged();
  EXPECT_TRUE(std::regex_search(started[0], std::regex(R"("vectors":[0-9]+,"samples":[0-9]+\})"))) << started[0];
  const auto completed = log.LinesWith(complete);
  ASSERT_FALSE(completed.empty()) << log.Logged();
  EXPECT_TRUE(std::regex_search(completed[0], std::regex(R"("indexed":[0-9]+,"buffered":[0-9]+\})"))) << completed[0];
}

// Both threshold settings have to end with the corpus published, whether the
// buffer was sealed repeatedly on the way or only once the stream went quiet.
// A threshold far above the corpus is the case a threshold-only trigger gets
// wrong: nothing crosses it, so nothing publishes unless an idle pass runs.
//
// How much sits unsealed *during* ingestion is deliberately not asserted here.
// Seals run on a background thread, so any instantaneous figure is set by how
// many writes land while one is in flight -- a rate, which a loaded machine
// changes freely. A tolerance wide enough to absorb scheduling delay is also
// wide enough to absorb the defect. The threshold predicate itself is pinned
// deterministically one layer down, in IvfIndexTest.NeedsSealThreshold, and
// the maintenance pass consumes exactly that predicate. The peaks below are
// carried only as context for a failure.
TEST(SimilarityEngineIvfDrainTest, BothSealThresholdsEndFullyPublished) {
  constexpr size_t kWarmup = 500;
  constexpr size_t kMeasured = 4000;
  constexpr uint32_t kSmallThreshold = 128;

  IvfIngestHarness bounded(/*train_threshold=*/200, /*seal_threshold=*/kSmallThreshold);
  bounded.Ingest(0, kWarmup);
  ASSERT_TRUE(bounded.WaitUntilTrained());
  const size_t bounded_peak = bounded.Ingest(kWarmup, kMeasured);

  IvfIngestHarness unbounded(/*train_threshold=*/200, /*seal_threshold=*/100000);
  unbounded.Ingest(0, kWarmup);
  ASSERT_TRUE(unbounded.WaitUntilTrained());
  const size_t unbounded_peak = unbounded.Ingest(kWarmup, kMeasured);

  // The remainder below the threshold is what a threshold-only trigger leaves
  // behind for good: no further write arrives to re-evaluate it. The bound has
  // to hold without depending on more writes showing up.
  EXPECT_TRUE(bounded.WaitUntilDrained())
      << "unsealed=" << bounded.engine().GetIvfUnsealedCount() << " peak during ingestion=" << bounded_peak;
  EXPECT_TRUE(unbounded.WaitUntilDrained())
      << "unsealed=" << unbounded.engine().GetIvfUnsealedCount() << " peak during ingestion=" << unbounded_peak;

  // Publication happens by sealing, so a drain that reports an empty buffer
  // without a seal behind it would mean the vectors went somewhere else.
  EXPECT_GT(bounded.engine().GetIvfSealCount(), 0U);
  EXPECT_GT(unbounded.engine().GetIvfSealCount(), 0U);
  EXPECT_EQ(bounded.engine().GetIvfIndexedCount(), kWarmup + kMeasured);
  EXPECT_EQ(unbounded.engine().GetIvfIndexedCount(), kWarmup + kMeasured);
}

// Training rebuilds the partition and discards the inverted lists with it, so a
// retrain has to reassign the whole corpus. Reassigning only the write buffer
// leaves a trained index that reports readiness while holding nothing, and
// queries take the index branch and find an empty answer.
TEST(SimilarityEngineIvfDrainTest, RetrainKeepsEveryVectorReachable) {
  constexpr size_t kVectors = 1500;
  IvfIngestHarness harness(/*train_threshold=*/200, /*seal_threshold=*/100000);

  harness.Ingest(0, kVectors);
  ASSERT_TRUE(harness.WaitUntilTrained());
  ASSERT_TRUE(harness.WaitUntilDrained());
  ASSERT_EQ(harness.engine().GetIvfIndexedCount(), kVectors);

  harness.engine().ForceIvfTrain();
  ASSERT_TRUE(harness.WaitUntilTrained());
  ASSERT_TRUE(harness.WaitUntilDrained());

  EXPECT_TRUE(harness.engine().IsAnnIndexReady());
  EXPECT_EQ(harness.engine().GetIvfIndexedCount(), kVectors);
  EXPECT_EQ(harness.engine().GetIvfUnsealedCount(), 0U);

  auto results = harness.engine().SearchByVector(IvfRow(7, IvfIngestHarness::kDim), 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_FALSE(results->results.empty());
}

// ============================================================================
// Edge Cases
// ============================================================================

TEST_F(SimilarityEngineTest, TopKLargerThanResults) {
  // Add only 3 vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());

  // Request more than available
  auto results = engine_->SearchByIdVectors("item1", 100);
  ASSERT_TRUE(results.has_value());
  EXPECT_EQ(results->results.size(), 2);  // Excludes self
}

TEST_F(SimilarityEngineTest, ScoresAreDescending) {
  // Add vectors
  ASSERT_TRUE(vector_store_->SetVector("item1", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.9f, 0.1f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.8f, 0.2f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item4", {0.7f, 0.3f, 0.0f}).has_value());

  auto results = engine_->SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());

  // Verify descending order
  for (size_t i = 1; i < results->results.size(); ++i) {
    EXPECT_GE(results->results[i - 1].score, results->results[i].score)
        << "Results not in descending order at index " << i;
  }
}

TEST_F(SimilarityEngineTest, NoDuplicatesInFusion) {
  // Add events and vectors for same items
  std::vector<events::Event> events = {{"item1", 10, 1000}, {"item2", 20, 1001}, {"item3", 15, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());

  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());

  // Check for duplicates
  std::unordered_set<std::string> seen_ids;
  for (const auto& result : results->results) {
    EXPECT_EQ(seen_ids.count(result.item_id), 0) << "Duplicate ID: " << result.item_id;
    seen_ids.insert(result.item_id);
  }
}

// ============================================================================
// Fusion Search Parameter Tests
// ============================================================================

TEST_F(SimilarityEngineTest, FusionParameters_VectorWeightOnly) {
  // Test with vector weight=1.0, event weight=0.0 (vectors only)
  config::SimilarityConfig config;
  config.default_top_k = 10;
  config.fusion_vector_weight = 1.0f;
  config.fusion_event_weight = 0.0f;

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);

  // Add both events and vectors
  std::vector<events::Event> events = {{"item1", 100, 1000}, {"item2", 50, 1001}, {"item3", 25, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.9f, 0.8f, 0.7f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.15f, 0.25f, 0.35f}).has_value());  // Most similar vector

  auto results = engine.SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // With vector weight=1.0, event weight=0.0, results should match vectors-only search
  auto vector_results = engine.SearchByIdVectors("item1", 10);
  ASSERT_TRUE(vector_results.has_value());

  // First result should prioritize vector similarity (item3 is most similar)
  if (!vector_results->results.empty() && !results->results.empty()) {
    EXPECT_EQ(results->results[0].item_id, vector_results->results[0].item_id);
  }
}

TEST_F(SimilarityEngineTest, EventOnlyFallbackUsesUnitWeightWhenConfiguredEventWeightIsZero) {
  config::SimilarityConfig config;
  config.fusion_vector_weight = 1.0;
  config.fusion_event_weight = 0.0;
  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);
  co_index_->SetScore("query", "candidate", 42.0F);

  auto results = engine.SearchByIdFusion("query", 10);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  ASSERT_EQ(results->results.size(), 1U);
  // The lone source is taken at weight one and keeps its own score scale.
  EXPECT_FLOAT_EQ(results->results.front().score, 42.0F);
}

TEST_F(SimilarityEngineTest, FusionParameters_EventWeightOnly) {
  // Test with vector weight=0.0, event weight=1.0 (events only)
  config::SimilarityConfig config;
  config.default_top_k = 10;
  config.fusion_vector_weight = 0.0f;
  config.fusion_event_weight = 1.0f;

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);

  // Add both events and vectors
  std::vector<events::Event> events = {{"item1", 100, 1000}, {"item2", 50, 1001}, {"item3", 25, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.9f, 0.8f, 0.7f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.15f, 0.25f, 0.35f}).has_value());  // Most similar vector

  auto results = engine.SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // With vector weight=0.0, event weight=1.0, results should match events-only search
  auto event_results = engine.SearchByIdEvents("item1", 10);
  ASSERT_TRUE(event_results.has_value());

  // First result should prioritize event score (item2 has highest event score: 50)
  if (!event_results->results.empty() && !results->results.empty()) {
    EXPECT_EQ(results->results[0].item_id, event_results->results[0].item_id);
  }
}

TEST_F(SimilarityEngineTest, FusionParameters_Balanced) {
  // Test with vector weight=0.5, event weight=0.5 (balanced fusion)
  config::SimilarityConfig config;
  config.default_top_k = 10;
  config.fusion_vector_weight = 0.5f;
  config.fusion_event_weight = 0.5f;

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);

  // Add events and vectors
  std::vector<events::Event> events = {
      {"item1", 100, 1000}, {"item2", 80, 1001}, {"item3", 50, 1002}, {"item4", 20, 1003}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.5f, 0.6f, 0.7f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.15f, 0.25f, 0.35f}).has_value());  // Similar vector
  ASSERT_TRUE(vector_store_->SetVector("item4", {0.12f, 0.22f, 0.32f}).has_value());  // Very similar vector

  auto results = engine.SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // All results should have combined scores
  for (const auto& result : results->results) {
    EXPECT_GT(result.score, 0.0f);
  }
}

TEST_F(SimilarityEngineTest, FusionParameters_VectorWeightDominant) {
  // Test with vector weight=0.8, event weight=0.2 (vectors dominant)
  config::SimilarityConfig config;
  config.default_top_k = 10;
  config.fusion_vector_weight = 0.8f;
  config.fusion_event_weight = 0.2f;

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);

  // Item with high event score but low vector similarity
  std::vector<events::Event> events = {
      {"item1", 10, 1000}, {"item_high_event", 100, 1001}, {"item_high_vector", 5, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item_high_event", {0.9f, 0.8f, 0.7f}).has_value());      // Different vector
  ASSERT_TRUE(vector_store_->SetVector("item_high_vector", {0.11f, 0.21f, 0.31f}).has_value());  // Similar vector

  auto results = engine.SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_GE(results->results.size(), 2);

  // With vector weight 0.8, item_high_vector should rank higher despite poor event score
  bool high_event_found = false;
  bool high_vector_found = false;
  size_t high_event_pos = 0;
  size_t high_vector_pos = 0;

  for (size_t i = 0; i < results->results.size(); ++i) {
    if (results->results[i].item_id == "item_high_event") {
      high_event_found = true;
      high_event_pos = i;
    }
    if (results->results[i].item_id == "item_high_vector") {
      high_vector_found = true;
      high_vector_pos = i;
    }
  }

  if (high_event_found && high_vector_found) {
    EXPECT_LT(high_vector_pos, high_event_pos) << "With vector weight 0.8, vector similarity should dominate";
  }
}

TEST_F(SimilarityEngineTest, FusionParameters_EventWeightDominant) {
  // Test with vector weight=0.2, event weight=0.8 (events dominant)
  config::SimilarityConfig config;
  config.default_top_k = 10;
  config.fusion_vector_weight = 0.2f;
  config.fusion_event_weight = 0.8f;

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), config);

  // Item with high vector similarity but low event score
  std::vector<events::Event> events = {
      {"item1", 10, 1000}, {"item_high_event", 100, 1001}, {"item_high_vector", 5, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item_high_event", {0.9f, 0.8f, 0.7f}).has_value());      // Different vector
  ASSERT_TRUE(vector_store_->SetVector("item_high_vector", {0.11f, 0.21f, 0.31f}).has_value());  // Similar vector

  auto results = engine.SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_GE(results->results.size(), 2);

  // With event weight 0.8, item_high_event should rank higher despite poor vector similarity
  bool high_event_found = false;
  bool high_vector_found = false;
  size_t high_event_pos = 0;
  size_t high_vector_pos = 0;

  for (size_t i = 0; i < results->results.size(); ++i) {
    if (results->results[i].item_id == "item_high_event") {
      high_event_found = true;
      high_event_pos = i;
    }
    if (results->results[i].item_id == "item_high_vector") {
      high_vector_found = true;
      high_vector_pos = i;
    }
  }

  if (high_event_found && high_vector_found) {
    EXPECT_LT(high_event_pos, high_vector_pos) << "With event weight 0.8, event score should dominate";
  }
}

// ============================================================================
// Distance Metric Selection Tests
// ============================================================================

TEST_F(SimilarityEngineTest, DistanceMetric_Cosine) {
  // Default uses cosine
  ASSERT_TRUE(vector_store_->SetVector("item1", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {1.0f, 0.0f, 0.0f}).has_value());  // Identical direction

  auto results = engine_->SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_EQ(results->results.size(), 1);
  EXPECT_NEAR(results->results[0].score, 1.0f, 1e-5f);  // Cosine of identical = 1.0
}

TEST_F(SimilarityEngineTest, DistanceMetric_DotProduct) {
  config::VectorsConfig vec_cfg;
  vec_cfg.index_presize_dimension = 3;
  vec_cfg.distance_metric = "dot";

  auto vec_store = std::make_unique<vectors::VectorStore>(vec_cfg);
  ASSERT_TRUE(vec_store->SetVector("item1", {1.0f, 2.0f, 3.0f}).has_value());
  ASSERT_TRUE(vec_store->SetVector("item2", {4.0f, 5.0f, 6.0f}).has_value());

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vec_store.get(), similarity_config_, vec_cfg);

  auto results = engine.SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_EQ(results->results.size(), 1);
  // Dot product: 1*4 + 2*5 + 3*6 = 32
  EXPECT_NEAR(results->results[0].score, 32.0f, 1e-3f);
}

TEST_F(SimilarityEngineTest, DistanceMetric_L2) {
  config::VectorsConfig vec_cfg;
  vec_cfg.index_presize_dimension = 3;
  vec_cfg.distance_metric = "l2";

  auto vec_store = std::make_unique<vectors::VectorStore>(vec_cfg);
  ASSERT_TRUE(vec_store->SetVector("item1", {0.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vec_store->SetVector("item2", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vec_store->SetVector("item3", {10.0f, 0.0f, 0.0f}).has_value());

  SimilarityEngine engine(event_store_.get(), co_index_.get(), vec_store.get(), similarity_config_, vec_cfg);

  auto results = engine.SearchByIdVectors("item1", 10);
  ASSERT_TRUE(results.has_value());
  ASSERT_EQ(results->results.size(), 2);

  // L2 metric: score = 1/(1+distance), closer items have higher scores
  // item2 is closer to item1 than item3
  EXPECT_EQ(results->results[0].item_id, "item2");
  EXPECT_GT(results->results[0].score, results->results[1].score);

  // item2: 1/(1+1.0) = 0.5
  EXPECT_NEAR(results->results[0].score, 0.5f, 1e-5f);
}

TEST_F(SimilarityEngineTest, DotAndL2RawSearchesRespectMetadataFilter) {
  for (const std::string metric : {"dot", "l2"}) {
    config::VectorsConfig vec_cfg;
    vec_cfg.index_presize_dimension = 3;
    vec_cfg.distance_metric = metric;

    config::SimilarityConfig sim_cfg = MakeSimilarityConfig();
    sim_cfg.sample_size = 0;

    auto vec_store = std::make_unique<vectors::VectorStore>(vec_cfg);
    auto metadata_store = std::make_unique<vectors::MetadataStore>();
    ASSERT_TRUE(vec_store->SetVector("query", {1.0f, 0.0f, 0.0f}).has_value());
    ASSERT_TRUE(vec_store->SetVector("kept", {2.0f, 0.0f, 0.0f}).has_value());
    ASSERT_TRUE(vec_store->SetVector("filtered", {1.5f, 0.0f, 0.0f}).has_value());
    metadata_store->Set("kept", {{"owner", std::string("keep")}});
    metadata_store->Set("filtered", {{"owner", std::string("drop")}});

    SimilarityEngine engine(event_store_.get(), co_index_.get(), vec_store.get(), sim_cfg, vec_cfg,
                            metadata_store.get());
    vectors::MetadataFilter filter;
    vectors::FilterCondition condition;
    condition.field = "owner";
    condition.op = vectors::FilterOp::kEq;
    condition.value = std::string("keep");
    filter.conditions.push_back(condition);

    auto by_id = engine.SearchByIdVectors("query", 10, WithFilter(filter));
    ASSERT_TRUE(by_id.has_value());
    ASSERT_EQ(by_id->results.size(), 1U) << metric;
    EXPECT_EQ(by_id->results[0].item_id, "kept") << metric;

    auto by_vector = engine.SearchByVector({1.0f, 0.0f, 0.0f}, 10, WithFilter(filter));
    ASSERT_TRUE(by_vector.has_value());
    ASSERT_EQ(by_vector->results.size(), 1U) << metric;
    EXPECT_EQ(by_vector->results[0].item_id, "kept") << metric;

    const float expected_score = metric == "dot" ? 2.0f : 0.5f;
    EXPECT_NEAR(by_id->results[0].score, expected_score, 1e-5f) << metric;
    EXPECT_NEAR(by_vector->results[0].score, expected_score, 1e-5f) << metric;
  }
}

TEST_F(SimilarityEngineTest, FusionNormalization_SingleResult) {
  // When one source has a single result, NormalizeScores preserves its real
  // similarity clamped to [0, 1] (not a fixed 0.5), so absolute confidence is
  // retained. Fusion scores must stay non-negative and well-formed.

  // Only one co-occurrence pair
  std::vector<events::Event> events = {{"item1", 10, 1000}, {"item2", 20, 1001}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  // Multiple vectors for contrast
  ASSERT_TRUE(vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item2", {0.15f, 0.25f, 0.35f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item3", {0.9f, 0.8f, 0.7f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("item4", {0.12f, 0.22f, 0.32f}).has_value());

  auto results = engine_->SearchByIdFusion("item1", 10);
  ASSERT_TRUE(results.has_value());
  EXPECT_GT(results->results.size(), 0);

  // All fusion scores should be non-negative
  for (const auto& r : results->results) {
    EXPECT_GE(r.score, 0.0f);
  }
}

// ============================================================================
// Metadata Filter Desync Regression (C-1)
// ============================================================================

// Regression test for the MetadataStore desync bug: metadata used to be keyed
// by the VectorStore compact_index, which is unstable across tombstone-slot
// reuse and defragmentation. After re-keying by the stable item ID, deleting a
// vector and reusing its slot must NOT leak the deleted item's metadata onto a
// different item, and the deleted item's metadata must be gone.
class MetadataDesyncTest : public ::testing::Test {
 protected:
  void SetUp() override {
    events_config_ = MakeEventsConfig();
    vectors_config_ = MakeVectorsConfig();
    similarity_config_ = MakeSimilarityConfig();
    // Disable sampling so the brute-force scan visits every candidate.
    similarity_config_.sample_size = 0;

    event_store_ = std::make_unique<events::EventStore>(events_config_);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();

    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config_, vectors_config_, metadata_store_.get());
  }

  // Build a filter that matches items whose "owner" field equals the given value.
  static vectors::MetadataFilter OwnerFilter(const std::string& owner) {
    vectors::MetadataFilter filter;
    vectors::FilterCondition cond;
    cond.field = "owner";
    cond.op = vectors::FilterOp::kEq;
    cond.value = owner;
    filter.conditions.push_back(cond);
    return filter;
  }

  config::EventsConfig events_config_;
  config::VectorsConfig vectors_config_;
  config::SimilarityConfig similarity_config_;

  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

TEST_F(MetadataDesyncTest, SlotReuseDoesNotLeakDeletedMetadata) {
  // Insert several vectors. "alice_item" carries owner=alice metadata.
  ASSERT_TRUE(vector_store_->SetVector("alice_item", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("bob_item", {0.0f, 1.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("carol_item", {0.0f, 0.0f, 1.0f}).has_value());

  metadata_store_->Set("alice_item", {{"owner", std::string("alice")}});
  metadata_store_->Set("bob_item", {{"owner", std::string("bob")}});

  // Sanity: querying owner=alice returns only alice_item.
  {
    auto results = engine_->SearchByVector({1.0f, 1.0f, 1.0f}, 10, WithFilter(OwnerFilter("alice")));
    ASSERT_TRUE(results.has_value());
    ASSERT_EQ(results->results.size(), 1U);
    EXPECT_EQ(results->results[0].item_id, "alice_item");
  }

  // Delete alice_item from the vector store and, as a delete handler must,
  // delete its metadata too. With auto-defrag (>25% tombstones) the underlying
  // slot index is recycled; a newly inserted vector reuses alice's old index.
  ASSERT_TRUE(vector_store_->DeleteVector("alice_item"));
  metadata_store_->Delete("alice_item");
  // Force a defragment to guarantee index churn regardless of the auto-defrag
  // threshold heuristic.
  vector_store_->Defragment();

  // Insert a new vector that has NO metadata. Under the old compact-index
  // keying it would inherit alice's metadata from the recycled slot.
  ASSERT_TRUE(vector_store_->SetVector("dave_item", {0.5f, 0.5f, 0.5f}).has_value());

  // The deleted item's metadata must be gone.
  EXPECT_FALSE(metadata_store_->Get("alice_item").has_value());
  // The new item must not have inherited any metadata.
  EXPECT_FALSE(metadata_store_->Get("dave_item").has_value());

  // A filter for owner=alice must now return nothing: alice_item is deleted and
  // no live item should match. This property holds purely from id-keying even
  // if metadata Delete were skipped, because the leaked entry is keyed by a
  // now-dead id that no live vector references.
  {
    auto results = engine_->SearchByVector({1.0f, 1.0f, 1.0f}, 10, WithFilter(OwnerFilter("alice")));
    ASSERT_TRUE(results.has_value());
    for (const auto& r : results->results) {
      EXPECT_NE(r.item_id, "alice_item");
      EXPECT_NE(r.item_id, "dave_item");
    }
    EXPECT_TRUE(results->results.empty());
  }

  // bob_item's metadata must still be intact and correctly associated.
  {
    auto results = engine_->SearchByVector({1.0f, 1.0f, 1.0f}, 10, WithFilter(OwnerFilter("bob")));
    ASSERT_TRUE(results.has_value());
    ASSERT_EQ(results->results.size(), 1U);
    EXPECT_EQ(results->results[0].item_id, "bob_item");
  }
}

// A filter is applied per row, so a sampled scan would leave a sparse filter
// with too few survivors. A filtered query covers the whole corpus instead.
TEST_F(MetadataDesyncTest, SparseFilterFillsTopKWhenCorpusExceedsSampleSize) {
  similarity_config_.sample_size = 5;
  engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                               similarity_config_, vectors_config_, metadata_store_.get());

  constexpr size_t kCorpus = 60;
  constexpr size_t kMatching = 6;
  for (size_t i = 0; i < kCorpus; ++i) {
    const std::string id = "item" + std::to_string(i);
    const auto angle = static_cast<float>(i) * 0.1F;
    ASSERT_TRUE(vector_store_->SetVector(id, {std::cos(angle), std::sin(angle), 0.5F}).has_value());
    if (i % (kCorpus / kMatching) == 0) {
      metadata_store_->Set(id, {{"owner", std::string("alice")}});
    }
  }

  auto by_vector =
      engine_->SearchByVector({1.0F, 0.0F, 0.5F}, static_cast<int>(kMatching), WithFilter(OwnerFilter("alice")));
  ASSERT_TRUE(by_vector.has_value());
  EXPECT_EQ(by_vector->results.size(), kMatching);

  auto by_id = engine_->SearchByIdVectors("item1", static_cast<int>(kMatching), WithFilter(OwnerFilter("alice")));
  ASSERT_TRUE(by_id.has_value());
  EXPECT_EQ(by_id->results.size(), kMatching);
}

// Equal scores are ordered by ascending item id, and so is the set kept at the
// top-k boundary, whatever order the rows were stored in.
TEST_F(SimilarityEngineTest, TiedScoresSelectLowestIdsAtTopKBoundary) {
  const std::vector<std::string> ids = {"d", "h", "b", "f", "a", "g", "c", "e"};
  for (const auto& id : ids) {
    ASSERT_TRUE(vector_store_->SetVector(id, {0.6F, 0.8F, 0.0F}).has_value());
  }

  auto results = engine_->SearchByVector({0.6F, 0.8F, 0.0F}, 3);
  ASSERT_TRUE(results.has_value());
  ASSERT_EQ(results->results.size(), 3U);
  EXPECT_EQ(results->results[0].item_id, "a");
  EXPECT_EQ(results->results[1].item_id, "b");
  EXPECT_EQ(results->results[2].item_id, "c");
}

// With no event neighbours the vector source is alone, and fusion reports its
// scores unchanged, so a min_score cutoff keeps the same items in both modes.
TEST_F(SimilarityEngineTest, FusionWithoutEventsKeepsVectorScoreScale) {
  ASSERT_TRUE(vector_store_->SetVector("q", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("near", {0.9F, 0.4F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("mid", {0.6F, 0.8F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("far", {0.2F, 0.9F, 0.3F}).has_value());

  auto vectors_only = engine_->SearchByIdVectors("q", 10);
  auto fusion = engine_->SearchByIdFusion("q", 10);
  ASSERT_TRUE(vectors_only.has_value());
  ASSERT_TRUE(fusion.has_value());
  ASSERT_EQ(fusion->results.size(), vectors_only->results.size());
  for (size_t i = 0; i < fusion->results.size(); ++i) {
    EXPECT_EQ(fusion->results[i].item_id, vectors_only->results[i].item_id);
    EXPECT_FLOAT_EQ(fusion->results[i].score, vectors_only->results[i].score);
  }
}

// ============================================================================
// Additive Fusion Union (H-4)
// ============================================================================

// Regression test for H-4: fusion must treat the vector and co-occurrence
// signals as additive (a UNION of candidates), not an intersection. A
// content-similar item that is NOT a co-occurrence neighbor of the query must
// still be able to surface via the vector signal.
TEST_F(SimilarityEngineTest, FusionSurfacesContentSimilarNonNeighbor) {
  // The query "q" co-occurs only with "co_a" and "co_b" (its event neighbors).
  std::vector<events::Event> events = {{"q", 10, 1000}, {"co_a", 20, 1001}, {"co_b", 15, 1002}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));

  // Vectors: "content" is nearly identical to "q" but has NO co-occurrence with
  // it. The co-occurrence neighbors point in a different direction.
  ASSERT_TRUE(vector_store_->SetVector("q", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("content", {0.99f, 0.01f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("co_a", {0.0f, 1.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("co_b", {0.0f, 0.9f, 0.1f}).has_value());

  // Sanity: "content" is NOT an event neighbor of "q".
  auto event_results = engine_->SearchByIdEvents("q", 10);
  ASSERT_TRUE(event_results.has_value());
  for (const auto& r : event_results->results) {
    EXPECT_NE(r.item_id, "content") << "content must not be a co-occurrence neighbor";
  }

  // Fusion must surface "content" purely from the vector signal.
  auto results = engine_->SearchByIdFusion("q", 10);
  ASSERT_TRUE(results.has_value());
  bool found_content = false;
  for (const auto& r : results->results) {
    if (r.item_id == "content") {
      found_content = true;
    }
  }
  EXPECT_TRUE(found_content) << "fusion must union the vector signal, surfacing a content-similar non-neighbor";
}

// ============================================================================
// Score Normalization (M-14)
// ============================================================================

// M-14: NormalizeScores must NOT collapse a single candidate to a fixed 0.5.
// A single strong match and a single weak match must end up with different
// (absolute-confidence-preserving) scores.
TEST_F(SimilarityEngineTest, NormalizeSingleResultPreservesAbsoluteConfidence) {
  // One strong vector neighbor (cosine ~1.0).
  ASSERT_TRUE(vector_store_->SetVector("query_strong", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("near", {1.0f, 0.0f, 0.0f}).has_value());
  auto strong = engine_->SearchByIdVectors("query_strong", 1);
  ASSERT_TRUE(strong.has_value());
  ASSERT_EQ(strong->results.size(), 1U);
  // The raw cosine here is ~1.0; the single-result fusion path would later
  // normalize it. Verify the engine reports a high absolute score rather than
  // a flattened mid value.
  EXPECT_GT(strong->results[0].score, 0.9f);

  // One weak query: orthogonal to every vector already in the store, so its
  // best single neighbor has cosine ~0.0. (Using a {1,0,0} query here would
  // match the existing {1,0,0} vectors perfectly, defeating the check.)
  ASSERT_TRUE(vector_store_->SetVector("query_weak", {0.0f, 0.0f, 1.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("far", {0.0f, 1.0f, 0.0f}).has_value());
  auto weak = engine_->SearchByIdVectors("query_weak", 1);
  ASSERT_TRUE(weak.has_value());

  // A strong single match (cosine ~1.0) and a weak single match (cosine ~0.0)
  // must report their true absolute confidence, not both collapse to the same
  // value the way a fixed 0.5 or min-max single-result fallback would.
  if (!weak->results.empty()) {
    EXPECT_LT(weak->results[0].score, strong->results[0].score);
  }
}

// M-14: when all candidate scores are equal, fusion must preserve the shared
// absolute confidence (clamped) instead of forcing every score to 0.5. A
// cluster of strong matches keeps high fusion weight.
TEST_F(SimilarityEngineTest, FusionAllEqualScoresStayHigh) {
  // All vectors identical -> all cosine similarities are ~1.0 (degenerate range).
  ASSERT_TRUE(vector_store_->SetVector("q", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("a", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("b", {1.0f, 0.0f, 0.0f}).has_value());

  // No co-occurrence: fusion uses only the (all-equal) vector signal.
  // the vector weight default applies to the vector source; with preserved absolute confidence
  // (clamped ~1.0) the fused scores must stay clearly above the old 0.5 floor.
  auto results = engine_->SearchByIdFusion("q", 10, /*adaptive=*/false);
  ASSERT_TRUE(results.has_value());
  ASSERT_FALSE(results->results.empty());
  for (const auto& r : results->results) {
    // fusion_vector_weight (0.6) * clamped(~1.0) == ~0.6 > the 0.5 collapse value.
    EXPECT_GT(r.score, 0.5f) << "all-equal high-similarity cluster must retain confidence";
  }
}

// ============================================================================
// Deterministic Tie-Break (#19)
// ============================================================================

// #19: identical scores must produce a deterministic, id-ordered result that is
// stable across repeated runs (no reliance on insertion or hash order).
TEST_F(SimilarityEngineTest, IdenticalScoresAreDeterministicallyOrdered) {
  // All vectors identical -> identical cosine scores for every candidate.
  ASSERT_TRUE(vector_store_->SetVector("query", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("d", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("a", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("c", {1.0f, 0.0f, 0.0f}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("b", {1.0f, 0.0f, 0.0f}).has_value());

  std::vector<std::string> first_order;
  {
    auto results = engine_->SearchByIdVectors("query", 10);
    ASSERT_TRUE(results.has_value());
    for (const auto& r : results->results) {
      first_order.push_back(r.item_id);
    }
  }
  ASSERT_FALSE(first_order.empty());

  // The tie-break is item_id ascending, so the order must be sorted by id.
  EXPECT_TRUE(std::is_sorted(first_order.begin(), first_order.end()))
      << "tied scores must be ordered by ascending item_id";

  // Repeated runs must yield the identical ordering.
  for (int run = 0; run < 5; ++run) {
    auto results = engine_->SearchByIdVectors("query", 10);
    ASSERT_TRUE(results.has_value());
    std::vector<std::string> order;
    for (const auto& r : results->results) {
      order.push_back(r.item_id);
    }
    EXPECT_EQ(order, first_order) << "ordering must be deterministic across runs";
  }
}

// ============================================================================
// Reciprocal rank fusion
// ============================================================================

// Fixture weights normalize to events 0.4 and vectors 0.6. Events list [A, B, C],
// vectors list [B, D]; each row adds w * 61 / (60 + rank) per list it appears in.
TEST_F(SimilarityEngineTest, RrfScoreIsTheWeightedReciprocalRankSum) {
  SetRrfInput(*co_index_, *vector_store_, 2.0);
  auto fused = engine_->SearchByIdFusion("q", 10, false, Ranking(events::EdgeNorm::kNone, FusionMethod::kRrf));
  ASSERT_TRUE(fused.has_value()) << fused.error().message();
  ExpectRowsNear(*fused, {
                             {"B", 0.4 * 61.0 / 62.0 + 0.6 * 61.0 / 61.0},  // 0.99355
                             {"D", 0.6 * 61.0 / 62.0},                      // 0.59032
                             {"A", 0.4 * 61.0 / 61.0},                      // 0.4
                             {"C", 0.4 * 61.0 / 63.0},                      // 0.38730
                         });
}

// A and B share the top co-occurrence, so both take events rank 1 and C takes rank 3.
TEST_F(SimilarityEngineTest, RrfGivesEqualScoresTheSameRank) {
  SetRrfInput(*co_index_, *vector_store_, 3.0);
  auto fused = engine_->SearchByIdFusion("q", 10, false, Ranking(events::EdgeNorm::kNone, FusionMethod::kRrf));
  ASSERT_TRUE(fused.has_value()) << fused.error().message();
  ExpectRowsNear(*fused, {
                             {"B", 0.4 * 61.0 / 61.0 + 0.6 * 61.0 / 61.0},  // 1.0
                             {"D", 0.6 * 61.0 / 62.0},                      // 0.59032
                             {"A", 0.4 * 61.0 / 61.0},                      // 0.4
                             {"C", 0.4 * 61.0 / 63.0},                      // 0.38730
                         });
}

TEST_F(SimilarityEngineTest, RrfIgnoresScoreMagnitude) {
  SetRrfInput(*co_index_, *vector_store_, 2.0);
  const SearchOptions rrf = Ranking(events::EdgeNorm::kNone, FusionMethod::kRrf);
  const SearchOptions linear = Ranking(events::EdgeNorm::kNone, FusionMethod::kLinear);
  auto rrf_before = engine_->SearchByIdFusion("q", 10, false, rrf);
  auto linear_before = engine_->SearchByIdFusion("q", 10, false, linear);
  ASSERT_TRUE(rrf_before.has_value() && linear_before.has_value());

  // A stays first on q's row at a thousand times its score.
  ASSERT_TRUE(co_index_->SetScore("q", "A", 3000.0).has_value());
  auto rrf_after = engine_->SearchByIdFusion("q", 10, false, rrf);
  auto linear_after = engine_->SearchByIdFusion("q", 10, false, linear);
  ASSERT_TRUE(rrf_after.has_value() && linear_after.has_value());

  ExpectSameRows(*rrf_after, *rrf_before);
  // Min-max moves B's events value from (2 - 1) / (3 - 1) to (2 - 1) / (3000 - 1).
  EXPECT_NE(ScoreOf(*linear_after, "B"), ScoreOf(*linear_before, "B"));
}

TEST_F(SimilarityEngineTest, RrfWithOneSourceEqualsThatSourceAlone) {
  // q has co-occurrence and no vector (c and d tie on q's row); v has a vector and no co-occurrence.
  std::vector<events::Event> events = {{"q", 1, 1000}, {"a", 5, 1001}, {"b", 3, 1002}, {"c", 2, 1003}, {"d", 2, 1004}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));
  ASSERT_TRUE(vector_store_->SetVector("v", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("w", {0.8F, 0.6F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("x", {0.6F, 0.8F, 0.0F}).has_value());

  for (const auto norm : {events::EdgeNorm::kNone, events::EdgeNorm::kPopularity}) {
    SCOPED_TRACE(NormName(norm));
    const SearchOptions rrf = Ranking(norm, FusionMethod::kRrf);

    auto fused_events = engine_->SearchByIdFusion("q", 10, false, rrf);
    auto events_alone = engine_->SearchByIdEvents("q", 10, rrf);
    ASSERT_TRUE(fused_events.has_value() && events_alone.has_value());
    ASSERT_EQ(events_alone->results.size(), 4U);
    ExpectSameRows(*fused_events, *events_alone);

    auto fused_vectors = engine_->SearchByIdFusion("v", 10, false, rrf);
    auto vectors_alone = engine_->SearchByIdVectors("v", 10, rrf);
    ASSERT_TRUE(fused_vectors.has_value() && vectors_alone.has_value());
    ASSERT_EQ(vectors_alone->results.size(), 2U);
    ExpectSameRows(*fused_vectors, *vectors_alone);
  }

  // With diversify the row sets may differ: fusion never widens its fetch, a single source does.
  vectors::MetadataStore metadata;
  metadata.Set("a", {{"group", std::string("x")}});
  metadata.Set("b", {{"group", std::string("x")}});
  metadata.Set("c", {{"group", std::string("y")}});
  metadata.Set("d", {{"group", std::string("y")}});
  engine_.reset();
  SimilarityEngine engine(event_store_.get(), co_index_.get(), vector_store_.get(), similarity_config_, vectors_config_,
                          &metadata);
  for (const auto norm : {events::EdgeNorm::kNone, events::EdgeNorm::kPopularity}) {
    SCOPED_TRACE(NormName(norm));
    SearchOptions options = Ranking(norm, FusionMethod::kRrf);
    options.diversify = vectors::FieldCap{"group", 1};
    auto fused = engine.SearchByIdFusion("q", 2, false, options);
    auto alone = engine.SearchByIdEvents("q", 2, options);
    ASSERT_TRUE(fused.has_value() && alone.has_value());
    size_t shared = 0;
    for (const auto& row : fused->results) {
      auto match = std::find_if(alone->results.begin(), alone->results.end(),
                                [&row](const SimilarityResult& other) { return other.item_id == row.item_id; });
      if (match != alone->results.end()) {
        ++shared;
        EXPECT_EQ(row.score, match->score) << row.item_id;
      }
    }
    EXPECT_GT(shared, 0U);
  }
}

TEST_F(SimilarityEngineTest, ExplainReconstructsEveryRankingCombination) {
  // a and b have both sources, c events only, v_only a vector only.
  std::vector<events::Event> events = {{"q", 1, 1000}, {"a", 5, 1001}, {"b", 3, 1002}, {"c", 2, 1003}};
  ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));
  ASSERT_TRUE(vector_store_->SetVector("q", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("a", {0.6F, 0.8F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("b", {0.9F, 0.4F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("v_only", {0.99F, 0.1F, 0.0F}).has_value());

  for (const auto norm : {events::EdgeNorm::kNone, events::EdgeNorm::kPopularity}) {
    const auto normalized_events = co_index_->GetSimilar("q", 10, norm);
    for (const auto fusion : {FusionMethod::kLinear, FusionMethod::kRrf}) {
      SCOPED_TRACE(std::string(NormName(norm)) + " " + FusionName(fusion));
      SearchOptions options = Ranking(norm, fusion);
      options.explain = true;
      auto explained = engine_->SearchByIdFusion("q", 10, false, options);
      ASSERT_TRUE(explained.has_value()) << explained.error().message();
      ASSERT_EQ(explained->results.size(), 4U);
      ASSERT_EQ(explained->breakdown.size(), explained->results.size());

      for (size_t row = 0; row < explained->results.size(); ++row) {
        const auto& result = explained->results[row];
        const auto& parts = explained->breakdown[row];
        EXPECT_FLOAT_EQ(parts.event_weight, 0.4F);
        EXPECT_FLOAT_EQ(parts.vector_weight, 0.6F);
        ASSERT_EQ(parts.event_score.has_value(), parts.event_score_normalized.has_value());
        ASSERT_EQ(parts.vector_score.has_value(), parts.vector_score_normalized.has_value());
        EXPECT_EQ(parts.event_score.has_value(), result.item_id != "v_only") << result.item_id;
        EXPECT_EQ(parts.vector_score.has_value(), result.item_id != "c") << result.item_id;
        double rebuilt = 0.0;
        if (parts.event_score_normalized.has_value()) {
          rebuilt += static_cast<double>(parts.event_weight) * *parts.event_score_normalized;
          // event_score is the value after events_norm, before fusion rescales it.
          auto source = std::find_if(normalized_events.begin(), normalized_events.end(),
                                     [&result](const auto& entry) { return entry.first == result.item_id; });
          ASSERT_NE(source, normalized_events.end()) << result.item_id;
          EXPECT_EQ(*parts.event_score, source->second) << result.item_id;
        }
        if (parts.vector_score_normalized.has_value()) {
          rebuilt += static_cast<double>(parts.vector_weight) * *parts.vector_score_normalized;
        }
        EXPECT_NEAR(rebuilt, result.score, 1e-4) << result.item_id;
      }
    }
  }
}

// ============================================================================
// Search options: exclusion, diversification, explain
// ============================================================================

// Twenty items i00..i19 ranked identically by both sources: i00 is the
// strongest co-occurrence neighbor of "q" and the closest vector.
class SearchOptionsTest : public ::testing::Test {
 protected:
  static constexpr int kItems = 20;

  static std::string Id(int index) { return (index < 10 ? "i0" : "i") + std::to_string(index); }

  void SetUp() override { Build("flat"); }

  void Build(const std::string& index_type) {
    events_config_ = MakeEventsConfig();
    vectors_config_ = MakeVectorsConfig();
    similarity_config_ = MakeSimilarityConfig();
    similarity_config_.sample_size = 0;
    similarity_config_.index_type = index_type;
    similarity_config_.hnsw_m = 8;
    similarity_config_.hnsw_ef_construction = 64;
    similarity_config_.hnsw_ef_search = 64;

    event_store_ = std::make_unique<events::EventStore>(events_config_);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config_, vectors_config_, metadata_store_.get());

    std::vector<events::Event> events = {{"q", 1, 1000}};
    ASSERT_TRUE(vector_store_->SetVector("q", {1.0F, 0.0F, 0.0F}).has_value());
    for (int index = 0; index < kItems; ++index) {
      events.push_back({Id(index), 100 - index, static_cast<uint64_t>(1001 + index)});
      const float angle = 0.05F * static_cast<float>(index + 1);
      ASSERT_TRUE(vector_store_->SetVector(Id(index), {std::cos(angle), std::sin(angle), 0.0F}).has_value());
    }
    ASSERT_TRUE(test::ApplyContextEvents(*co_index_, events));
    engine_->RebuildAnnFromStore();
  }

  enum class Mode { kEvents, kVectors, kSimv, kFusion };
  static constexpr Mode kModes[] = {Mode::kEvents, Mode::kVectors, Mode::kSimv, Mode::kFusion};

  static const char* Name(Mode mode) {
    switch (mode) {
      case Mode::kEvents:
        return "events";
      case Mode::kVectors:
        return "vectors";
      case Mode::kSimv:
        return "simv";
      case Mode::kFusion:
        return "fusion";
    }
    return "";
  }

  utils::Expected<SearchResults, utils::Error> Search(Mode mode, int top_k, const SearchOptions& options = {}) {
    switch (mode) {
      case Mode::kEvents:
        return engine_->SearchByIdEvents("q", top_k, options);
      case Mode::kVectors:
        return engine_->SearchByIdVectors("q", top_k, options);
      case Mode::kSimv: {
        // The query vector is q's own, so q is excluded as a by-id search excludes it.
        SearchOptions simv_options = options;
        simv_options.excluded_ids.insert("q");
        return engine_->SearchByVector({1.0F, 0.0F, 0.0F}, top_k, simv_options);
      }
      case Mode::kFusion:
        break;
    }
    return engine_->SearchByIdFusion("q", top_k, false, options);
  }

  static std::vector<std::string> Ids(const SearchResults& searched) {
    std::vector<std::string> ids;
    for (const auto& result : searched.results) {
      ids.push_back(result.item_id);
    }
    return ids;
  }

  void SetGroup(int index, vectors::MetadataValue value) { metadata_store_->Set(Id(index), {{"group", value}}); }

  /// Groups in blocks of five: i00-i04 "a", i05-i09 "b", i10-i14 "c", i15-i19 "d".
  void SetBlockGroups() {
    for (int index = 0; index < kItems; ++index) {
      SetGroup(index, std::string(1, static_cast<char>('a' + index / 5)));
    }
  }

  static SearchOptions Diversify(int limit) {
    SearchOptions options;
    options.diversify = vectors::FieldCap{"group", limit};
    return options;
  }

  config::EventsConfig events_config_;
  config::VectorsConfig vectors_config_;
  config::SimilarityConfig similarity_config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<SimilarityEngine> engine_;
};

TEST_F(SearchOptionsTest, ExcludedIdsNeverReturnedAndTopKStillFilled) {
  SearchOptions options;
  options.excluded_ids = {Id(0), Id(1), Id(2), "unknown"};
  const std::vector<std::string> expected = {Id(3), Id(4), Id(5), Id(6), Id(7)};

  for (const std::string index_type : {"flat", "hnsw"}) {
    Build(index_type);
    for (Mode mode : kModes) {
      auto searched = Search(mode, 5, options);
      ASSERT_TRUE(searched.has_value()) << index_type << " " << Name(mode);
      EXPECT_EQ(Ids(*searched), expected) << index_type << " " << Name(mode);
    }
  }
  EXPECT_TRUE(engine_->IsAnnIndexReady());
}

TEST_F(SearchOptionsTest, DiversifyCapsEachValue) {
  SetBlockGroups();
  const std::vector<std::string> expected = {Id(0), Id(1), Id(5), Id(6), Id(10), Id(11)};
  for (Mode mode : kModes) {
    auto searched = Search(mode, 6, Diversify(2));
    ASSERT_TRUE(searched.has_value()) << Name(mode);
    EXPECT_EQ(Ids(*searched), expected) << Name(mode);
  }
}

TEST_F(SearchOptionsTest, DiversifyLeavesFieldlessItemsUncapped) {
  for (int index = 5; index < kItems; ++index) {
    SetGroup(index, std::string("a"));
  }
  const std::vector<std::string> expected = {Id(0), Id(1), Id(2), Id(3), Id(4), Id(5)};
  for (Mode mode : kModes) {
    auto searched = Search(mode, 6, Diversify(1));
    ASSERT_TRUE(searched.has_value()) << Name(mode);
    EXPECT_EQ(Ids(*searched), expected) << Name(mode);
  }
}

// The first fetch of min(top_k * 3, max_top_k) holds only group "a"; a
// single-source search doubles it to reach "b", then runs dry short of top_k.
// Fusion never widens, so it stays inside its first candidates.
TEST_F(SearchOptionsTest, DiversifyWidensThenReturnsShort) {
  for (int index = 0; index < kItems; ++index) {
    SetGroup(index, std::string(index < 10 ? "a" : "b"));
  }
  for (Mode mode : {Mode::kEvents, Mode::kVectors, Mode::kSimv}) {
    auto widened = Search(mode, 2, Diversify(1));
    ASSERT_TRUE(widened.has_value()) << Name(mode);
    EXPECT_EQ(Ids(*widened), (std::vector<std::string>{Id(0), Id(10)})) << Name(mode);

    auto short_result = Search(mode, 3, Diversify(1));
    ASSERT_TRUE(short_result.has_value()) << Name(mode);
    EXPECT_EQ(Ids(*short_result), (std::vector<std::string>{Id(0), Id(10)})) << Name(mode);
  }

  auto fused = Search(Mode::kFusion, 2, Diversify(1));
  ASSERT_TRUE(fused.has_value());
  EXPECT_EQ(Ids(*fused), (std::vector<std::string>{Id(0)}));
}

TEST_F(SearchOptionsTest, DiversifyGroupsValuesByFilterEquality) {
  SetGroup(0, int64_t{1});
  SetGroup(1, 1.0);  // equals int64 1
  SetGroup(2, std::string("1"));
  SetGroup(3, true);
  SetGroup(4, int64_t{2});
  SetGroup(5, true);  // equals the earlier bool
  const std::vector<std::string> expected = {Id(0), Id(2), Id(3), Id(4), Id(6), Id(7)};
  for (Mode mode : kModes) {
    auto searched = Search(mode, 6, Diversify(1));
    ASSERT_TRUE(searched.has_value()) << Name(mode);
    EXPECT_EQ(Ids(*searched), expected) << Name(mode);
  }
}

// top_k 7 already fetches every candidate (7 * 3 >= 20), so the undiversified
// top_k 20 search ranks the same candidate pool and must agree on every score.
TEST_F(SearchOptionsTest, DiversifyNeverChangesScores) {
  SetBlockGroups();
  for (Mode mode : kModes) {
    auto diversified = Search(mode, 7, Diversify(2));
    auto plain = Search(mode, kItems);
    auto plain_top = Search(mode, 7);
    ASSERT_TRUE(diversified.has_value() && plain.has_value() && plain_top.has_value()) << Name(mode);
    EXPECT_NE(Ids(*diversified), Ids(*plain_top)) << Name(mode);
    ASSERT_EQ(diversified->results.size(), 7U) << Name(mode);
    for (const auto& row : diversified->results) {
      auto match = std::find_if(plain->results.begin(), plain->results.end(),
                                [&row](const SimilarityResult& other) { return other.item_id == row.item_id; });
      ASSERT_NE(match, plain->results.end()) << Name(mode) << " " << row.item_id;
      EXPECT_EQ(row.score, match->score) << Name(mode) << " " << row.item_id;
    }
  }
}

TEST_F(SearchOptionsTest, ExplainReconstructsFusionScore) {
  // A vector neighbor with no co-occurrence contributes the vector side only.
  ASSERT_TRUE(vector_store_->SetVector("v_only", {0.999F, 0.01F, 0.0F}).has_value());
  engine_->RebuildAnnFromStore();

  auto plain = Search(Mode::kFusion, kItems + 1);
  ASSERT_TRUE(plain.has_value());
  EXPECT_TRUE(plain->breakdown.empty());

  SearchOptions options;
  options.explain = true;
  auto explained = Search(Mode::kFusion, kItems + 1, options);
  ASSERT_TRUE(explained.has_value());
  EXPECT_EQ(Ids(*explained), Ids(*plain));
  ASSERT_EQ(explained->breakdown.size(), explained->results.size());

  const auto raw_events = co_index_->GetSimilar("q", kItems);
  bool saw_vector_only = false;
  for (size_t row = 0; row < explained->results.size(); ++row) {
    const auto& result = explained->results[row];
    const auto& parts = explained->breakdown[row];
    EXPECT_FLOAT_EQ(parts.event_weight, 0.4F);
    EXPECT_FLOAT_EQ(parts.vector_weight, 0.6F);
    EXPECT_TRUE(parts.seeds.empty());
    ASSERT_EQ(parts.event_score.has_value(), parts.event_score_normalized.has_value());
    ASSERT_EQ(parts.vector_score.has_value(), parts.vector_score_normalized.has_value());
    float rebuilt = 0.0F;
    if (parts.event_score_normalized.has_value()) {
      rebuilt += parts.event_weight * *parts.event_score_normalized;
      auto raw = std::find_if(raw_events.begin(), raw_events.end(),
                              [&result](const auto& entry) { return entry.first == result.item_id; });
      ASSERT_NE(raw, raw_events.end());
      EXPECT_FLOAT_EQ(*parts.event_score, raw->second);
    }
    if (parts.vector_score_normalized.has_value()) {
      rebuilt += parts.vector_weight * *parts.vector_score_normalized;
    }
    EXPECT_FLOAT_EQ(rebuilt, result.score) << result.item_id;
    if (result.item_id == "v_only") {
      saw_vector_only = true;
      EXPECT_FALSE(parts.event_score.has_value());
      ASSERT_TRUE(parts.vector_score.has_value());
    }
  }
  EXPECT_TRUE(saw_vector_only);

  // A lone source keeps its raw scale at weight one.
  ASSERT_TRUE(vector_store_->DeleteVector("q"));
  auto events_only = Search(Mode::kFusion, 3, options);
  ASSERT_TRUE(events_only.has_value());
  ASSERT_EQ(events_only->breakdown.size(), 3U);
  for (size_t row = 0; row < 3; ++row) {
    const auto& parts = events_only->breakdown[row];
    EXPECT_EQ(parts.event_weight, 1.0F);
    EXPECT_EQ(parts.vector_weight, 0.0F);
    EXPECT_EQ(parts.event_score_normalized, parts.event_score);
    EXPECT_EQ(*parts.event_score_normalized, events_only->results[row].score);
    EXPECT_FALSE(parts.vector_score.has_value());
  }
}

// Every score is 1. Seed S sits in c1-c5; hub H shares c1-c3 with it and fills 47
// contexts of its own (popularity 50); niche N shares only c4 and c5 (popularity 2).
TEST_F(SearchOptionsTest, EventsNormRanksNicheAboveHub) {
  test::EventFeed feed;
  for (int index = 1; index <= 5; ++index) {
    const std::string ctx = "c" + std::to_string(index);
    feed.Apply(ctx, "S", 1);
    feed.Apply(ctx, index <= 3 ? "H" : "N", 1);
  }
  for (int index = 0; index < 47; ++index) {
    feed.Apply("hub" + std::to_string(index), "H", 1);
  }
  SimilarityEngine engine(&feed.store, &feed.index, vector_store_.get(), similarity_config_, vectors_config_);

  auto raw = engine.SearchByIdEvents("S", 10);
  ASSERT_TRUE(raw.has_value()) << raw.error().message();
  ASSERT_EQ(Ids(*raw), (std::vector<std::string>{"H", "N"}));
  EXPECT_FLOAT_EQ(raw->results[0].score, 3.0F);
  EXPECT_FLOAT_EQ(raw->results[1].score, 2.0F);

  SearchOptions options;
  options.events_norm = events::EdgeNorm::kPopularity;
  auto normalized = engine.SearchByIdEvents("S", 10, options);
  ASSERT_TRUE(normalized.has_value()) << normalized.error().message();
  ASSERT_EQ(Ids(*normalized), (std::vector<std::string>{"N", "H"}));
  EXPECT_NEAR(normalized->results[0].score, 2.0 / std::sqrt(5.0 * 2.0), 1e-6);   // 0.6325
  EXPECT_NEAR(normalized->results[1].score, 3.0 / std::sqrt(5.0 * 50.0), 1e-6);  // 0.1897
}

// As DiversifyNeverChangesScores, with both sources rescaled: normalized events and reciprocal ranks.
TEST_F(SearchOptionsTest, DiversifyNeverChangesScoresUnderNormAndRrf) {
  SetBlockGroups();
  const SearchOptions ranking = Ranking(events::EdgeNorm::kPopularity, FusionMethod::kRrf);
  SearchOptions diversify = Diversify(2);
  diversify.events_norm = ranking.events_norm;
  diversify.fusion = ranking.fusion;
  for (Mode mode : kModes) {
    auto diversified = Search(mode, 7, diversify);
    auto plain = Search(mode, kItems, ranking);
    auto plain_top = Search(mode, 7, ranking);
    ASSERT_TRUE(diversified.has_value() && plain.has_value() && plain_top.has_value()) << Name(mode);
    EXPECT_NE(Ids(*diversified), Ids(*plain_top)) << Name(mode);
    ASSERT_EQ(diversified->results.size(), 7U) << Name(mode);
    for (const auto& row : diversified->results) {
      auto match = std::find_if(plain->results.begin(), plain->results.end(),
                                [&row](const SimilarityResult& other) { return other.item_id == row.item_id; });
      ASSERT_NE(match, plain->results.end()) << Name(mode) << " " << row.item_id;
      EXPECT_EQ(row.score, match->score) << Name(mode) << " " << row.item_id;
    }
  }
}

}  // namespace
}  // namespace nvecd::similarity
