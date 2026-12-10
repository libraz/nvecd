/**
 * @file cache_key_generator_test.cpp
 * @brief Unit tests for SIM/SIMV cache key generation and HashVector
 */

#include "cache/cache_key_generator.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace nvecd::cache;

namespace {
/// SIM key parameters with only the request fields set; every generation stays 0.
SimCacheKeyParams SimKey(const std::string& id, int top_k, const std::string& mode) {
  SimCacheKeyParams params;
  params.id = id;
  params.top_k = top_k;
  params.mode = mode;
  return params;
}

/// SIMV key parameters with only the request fields set; every generation stays 0.
SimvCacheKeyParams SimvKey(std::vector<float> vector, int top_k) {
  SimvCacheKeyParams params;
  params.vector = std::move(vector);
  params.top_k = top_k;
  return params;
}
}  // namespace

// ========== GenerateSimCacheKey tests ==========

TEST(GenerateSimCacheKeyTest, Deterministic) {
  CacheKey a = GenerateSimCacheKey(SimKey("item1", 10, "vectors"));
  CacheKey b = GenerateSimCacheKey(SimKey("item1", 10, "vectors"));
  EXPECT_EQ(a, b);
}

TEST(GenerateSimCacheKeyTest, DifferentId) {
  CacheKey a = GenerateSimCacheKey(SimKey("item1", 10, "vectors"));
  CacheKey b = GenerateSimCacheKey(SimKey("item2", 10, "vectors"));
  EXPECT_NE(a, b);
}

TEST(GenerateSimCacheKeyTest, DifferentTopK) {
  CacheKey a = GenerateSimCacheKey(SimKey("item1", 10, "vectors"));
  CacheKey b = GenerateSimCacheKey(SimKey("item1", 20, "vectors"));
  EXPECT_NE(a, b);
}

TEST(GenerateSimCacheKeyTest, DifferentMode) {
  CacheKey a = GenerateSimCacheKey(SimKey("item1", 10, "vectors"));
  CacheKey b = GenerateSimCacheKey(SimKey("item1", 10, "events"));
  EXPECT_NE(a, b);
}

TEST(GenerateSimCacheKeyTest, AllModes) {
  CacheKey vectors = GenerateSimCacheKey(SimKey("id", 5, "vectors"));
  CacheKey events = GenerateSimCacheKey(SimKey("id", 5, "events"));
  CacheKey fusion = GenerateSimCacheKey(SimKey("id", 5, "fusion"));
  EXPECT_NE(vectors, events);
  EXPECT_NE(vectors, fusion);
  EXPECT_NE(events, fusion);
}

// Ids and filters are free-form text that may contain the field separator, so
// shifting a boundary between them must still produce a different key.
TEST(GenerateSimCacheKeyTest, FreeFormFieldsCannotCollideAcrossBoundaries) {
  SimCacheKeyParams with_filter{"p", 10, "fusion", std::nullopt, 0, 0, "c=1:10:fusion"};
  SimCacheKeyParams colon_id{"p:10:fusion", 10, "fusion", std::nullopt, 0, 0, "c=1"};
  EXPECT_NE(GenerateSimCacheKey(with_filter), GenerateSimCacheKey(colon_id));

  SimCacheKeyParams id_a{"a:b", 10, "vectors", std::nullopt, 0, 0, ""};
  SimCacheKeyParams id_b{"a", 10, "b:vectors", std::nullopt, 0, 0, ""};
  EXPECT_NE(GenerateSimCacheKey(id_a), GenerateSimCacheKey(id_b));
}

TEST(GenerateSimCacheKeyTest, CanonicalKeyIncludesAllCrossSurfaceInvalidationFields) {
  SimCacheKeyParams base{"item", 10, "fusion", true, 7, 11, "status:active"};

  // TCP and HTTP provide the same values to the shared builder, so equal values
  // built independently must resolve to the identical entry.
  const SimCacheKeyParams same{"item", 10, "fusion", true, 7, 11, "status:active"};
  EXPECT_EQ(GenerateSimCacheKey(base), GenerateSimCacheKey(same));

  auto changed_vector_generation = base;
  ++changed_vector_generation.vector_generation;
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_vector_generation));

  auto changed_cooccurrence_generation = base;
  ++changed_cooccurrence_generation.cooccurrence_generation;
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_cooccurrence_generation));

  auto changed_adaptive = base;
  changed_adaptive.adaptive = false;
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_adaptive));

  auto changed_filter = base;
  changed_filter.filter_expr = "status:draft";
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_filter));

  auto changed_metadata_generation = base;
  ++changed_metadata_generation.metadata_generation;
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_metadata_generation));

  auto changed_dataset_generation = base;
  ++changed_dataset_generation.dataset_generation;
  EXPECT_NE(GenerateSimCacheKey(base), GenerateSimCacheKey(changed_dataset_generation));
}

// ========== GenerateSimvCacheKey tests ==========

TEST(GenerateSimvCacheKeyTest, Deterministic) {
  std::vector<float> vec = {1.0f, 2.0f, 3.0f};
  CacheKey a = GenerateSimvCacheKey(SimvKey(vec, 10));
  CacheKey b = GenerateSimvCacheKey(SimvKey(vec, 10));
  EXPECT_EQ(a, b);
}

TEST(GenerateSimvCacheKeyTest, DifferentVector) {
  std::vector<float> vec1 = {1.0f, 2.0f, 3.0f};
  std::vector<float> vec2 = {4.0f, 5.0f, 6.0f};
  CacheKey a = GenerateSimvCacheKey(SimvKey(vec1, 10));
  CacheKey b = GenerateSimvCacheKey(SimvKey(vec2, 10));
  EXPECT_NE(a, b);
}

TEST(GenerateSimvCacheKeyTest, DifferentTopK) {
  std::vector<float> vec = {1.0f, 2.0f, 3.0f};
  CacheKey a = GenerateSimvCacheKey(SimvKey(vec, 10));
  CacheKey b = GenerateSimvCacheKey(SimvKey(vec, 20));
  EXPECT_NE(a, b);
}

TEST(GenerateSimvCacheKeyTest, EmptyVector) {
  std::vector<float> empty_vec;
  CacheKey a = GenerateSimvCacheKey(SimvKey(empty_vec, 10));
  CacheKey b = GenerateSimvCacheKey(SimvKey(empty_vec, 10));
  EXPECT_EQ(a, b);
}

TEST(GenerateSimvCacheKeyTest, CanonicalKeyIncludesVectorGenerationAndFilter) {
  SimvCacheKeyParams base{{1.0F, 2.0F, 3.0F}, 10, 1, "tenant:alpha"};
  auto next_generation = base;
  ++next_generation.vector_generation;
  EXPECT_NE(GenerateSimvCacheKey(base), GenerateSimvCacheKey(next_generation));

  auto different_filter = base;
  different_filter.filter_expr = "tenant:beta";
  EXPECT_NE(GenerateSimvCacheKey(base), GenerateSimvCacheKey(different_filter));

  auto changed_metadata_generation = base;
  ++changed_metadata_generation.metadata_generation;
  EXPECT_NE(GenerateSimvCacheKey(base), GenerateSimvCacheKey(changed_metadata_generation));

  auto changed_dataset_generation = base;
  ++changed_dataset_generation.dataset_generation;
  EXPECT_NE(GenerateSimvCacheKey(base), GenerateSimvCacheKey(changed_dataset_generation));
}

// ========== HashVector tests ==========

TEST(HashVectorTest, EmptyVector) {
  std::vector<float> empty_vec;
  std::string hash = HashVector(empty_vec);
  // Empty vector should return zero hash (32 zeros)
  EXPECT_EQ(hash, std::string(32, '0'));
}

TEST(HashVectorTest, NormalVector) {
  std::vector<float> vec = {1.0f, 2.0f, 3.0f};
  std::string hash = HashVector(vec);
  // Should be 32-character hex string
  EXPECT_EQ(hash.size(), 32u);
  for (char c : hash) {
    EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
  }
}

TEST(HashVectorTest, Deterministic) {
  std::vector<float> vec = {0.5f, -1.5f, 3.14f};
  std::string hash1 = HashVector(vec);
  std::string hash2 = HashVector(vec);
  EXPECT_EQ(hash1, hash2);
}

TEST(HashVectorTest, DifferentVectors) {
  std::vector<float> vec1 = {1.0f, 2.0f, 3.0f};
  std::vector<float> vec2 = {1.0f, 2.0f, 3.1f};
  EXPECT_NE(HashVector(vec1), HashVector(vec2));
}

TEST(HashVectorTest, SingleElement) {
  std::vector<float> vec = {42.0f};
  std::string hash = HashVector(vec);
  EXPECT_EQ(hash.size(), 32u);
  // Should not be all zeros
  EXPECT_NE(hash, std::string(32, '0'));
}

TEST(HashVectorTest, OrderMatters) {
  std::vector<float> vec1 = {1.0f, 2.0f};
  std::vector<float> vec2 = {2.0f, 1.0f};
  EXPECT_NE(HashVector(vec1), HashVector(vec2));
}

// ========== Diversify key field ==========

namespace {
SimCacheKeyParams SimParams(std::optional<nvecd::vectors::FieldCap> diversify, const std::string& filter_expr = "") {
  SimCacheKeyParams params;
  params.id = "item";
  params.top_k = 10;
  params.mode = "fusion";
  params.filter_expr = filter_expr;
  params.diversify = std::move(diversify);
  return params;
}

SimvCacheKeyParams SimvParams(std::optional<nvecd::vectors::FieldCap> diversify) {
  SimvCacheKeyParams params;
  params.vector = {1.0F, 2.0F};
  params.top_k = 10;
  params.diversify = std::move(diversify);
  return params;
}

nvecd::vectors::FieldCap Cap(const std::string& field, int limit) {
  nvecd::vectors::FieldCap cap;
  cap.field = field;
  cap.limit = limit;
  return cap;
}
}  // namespace

TEST(DiversifyKeyTest, DiversifyIsALengthPrefixedKeyField) {
  // Absent diversify leaves the key exactly as it was.
  EXPECT_EQ(GenerateSimCacheKey(SimParams(std::nullopt)), GenerateSimCacheKey(SimKey("item", 10, "fusion")));
  EXPECT_EQ(GenerateSimvCacheKey(SimvParams(std::nullopt)), GenerateSimvCacheKey(SimvKey({1.0F, 2.0F}, 10)));

  // A cap changes the key, and so does either of its parts.
  EXPECT_NE(GenerateSimCacheKey(SimParams(Cap("brand", 2))), GenerateSimCacheKey(SimParams(std::nullopt)));
  EXPECT_NE(GenerateSimCacheKey(SimParams(Cap("brand", 2))), GenerateSimCacheKey(SimParams(Cap("brand", 3))));
  EXPECT_NE(GenerateSimCacheKey(SimParams(Cap("brand", 2))), GenerateSimCacheKey(SimParams(Cap("color", 2))));
  EXPECT_NE(GenerateSimvCacheKey(SimvParams(Cap("brand", 2))), GenerateSimvCacheKey(SimvParams(std::nullopt)));
  EXPECT_NE(GenerateSimvCacheKey(SimvParams(Cap("brand", 2))), GenerateSimvCacheKey(SimvParams(Cap("brand", 3))));

  // Field text that imitates the key syntax cannot be read as another field and limit.
  EXPECT_NE(GenerateSimCacheKey(SimParams(Cap("a:1", 2))), GenerateSimCacheKey(SimParams(Cap("a", 1))));
  EXPECT_NE(GenerateSimvCacheKey(SimvParams(Cap("a:1", 2))), GenerateSimvCacheKey(SimvParams(Cap("a", 1))));

  // The filter text cannot absorb the diversify field either.
  EXPECT_NE(GenerateSimCacheKey(SimParams(std::nullopt, "q:x1:a:1")), GenerateSimCacheKey(SimParams(Cap("a", 1), "q")));
}

TEST(GenerateSimCacheKeyTest, RankingOptionsAreKeyFields) {
  const auto base_params = SimParams(std::nullopt);
  const auto base = GenerateSimCacheKey(base_params);

  // Defaults are one stable key, and spelling them out changes nothing.
  EXPECT_EQ(GenerateSimCacheKey(SimParams(std::nullopt)), base);
  auto explicit_defaults = SimParams(std::nullopt);
  explicit_defaults.events_norm = "none";
  explicit_defaults.fusion = "linear";
  explicit_defaults.popularity_generation = 0;
  EXPECT_EQ(GenerateSimCacheKey(explicit_defaults), base);

  auto normalized = SimParams(std::nullopt);
  normalized.events_norm = "popularity";
  EXPECT_NE(GenerateSimCacheKey(normalized), base);

  auto rrf = SimParams(std::nullopt);
  rrf.fusion = "rrf";
  EXPECT_NE(GenerateSimCacheKey(rrf), base);

  auto generation = SimParams(std::nullopt);
  generation.popularity_generation = 1;
  EXPECT_NE(GenerateSimCacheKey(generation), base);
  generation.popularity_generation = 2;
  EXPECT_NE(GenerateSimCacheKey(generation), GenerateSimCacheKey([] {
              auto params = SimParams(std::nullopt);
              params.popularity_generation = 1;
              return params;
            }()));

  EXPECT_NE(GenerateSimCacheKey(normalized), GenerateSimCacheKey(rrf));

  // Text that imitates the key syntax cannot move into the neighbouring field.
  auto norm_text = SimParams(std::nullopt);
  norm_text.events_norm = "a:u4:rrf";
  norm_text.fusion = "";
  auto split = SimParams(std::nullopt);
  split.events_norm = "a";
  split.fusion = "rrf";
  EXPECT_NE(GenerateSimCacheKey(norm_text), GenerateSimCacheKey(split));

  auto fusion_text = SimParams(std::nullopt);
  fusion_text.fusion = "x:p1";
  auto fusion_plain = SimParams(std::nullopt);
  fusion_plain.fusion = "x";
  fusion_plain.popularity_generation = 1;
  EXPECT_NE(GenerateSimCacheKey(fusion_text), GenerateSimCacheKey(fusion_plain));

  // The filter text cannot absorb the ranking fields either.
  auto filtered = SimParams(std::nullopt, "q");
  EXPECT_NE(GenerateSimCacheKey(filtered), GenerateSimCacheKey(SimParams(std::nullopt, "q:n4:none")));
}
