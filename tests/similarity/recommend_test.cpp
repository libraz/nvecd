/**
 * @file recommend_test.cpp
 * @brief Unit tests for context-driven recommendation and popularity search
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../utils/item_store_probes.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "similarity/similarity_engine.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::similarity {
namespace {

config::EventsConfig MakeEventsConfig() {
  config::EventsConfig config;
  config.context_buffer_size = 50;
  config.dedup_cache_size = 0;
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
  config.default_top_k = 10;
  config.max_top_k = 100;
  config.sample_size = 0;
  config.fusion_vector_weight = 0.7;
  config.fusion_event_weight = 0.3;
  return config;
}

void ExpectSameResults(const SearchResults& actual, const SearchResults& expected) {
  ASSERT_EQ(actual.results.size(), expected.results.size());
  for (std::size_t i = 0; i < actual.results.size(); ++i) {
    EXPECT_EQ(actual.results[i].item_id, expected.results[i].item_id) << "at index " << i;
    EXPECT_EQ(actual.results[i].score, expected.results[i].score) << "at index " << i;
  }
}

class RecommendTest : public ::testing::Test {
 protected:
  void SetUp() override {
    events_config_ = MakeEventsConfig();
    vectors_config_ = MakeVectorsConfig();
    similarity_config_ = MakeSimilarityConfig();

    event_store_ = std::make_unique<events::EventStore>(events_config_);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_config_);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    engine_ = std::make_unique<SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                 similarity_config_, vectors_config_, metadata_store_.get());
  }

  bool AddEvent(const std::string& ctx, const std::string& item_id, int score,
                events::EventType type = events::EventType::ADD, std::uint64_t timestamp = 1000) {
    return event_store_->ApplyEvent(ctx, item_id, score, type, timestamp, co_index_->GetDecayLog()).has_value();
  }

  /// Seed "seed" at (1, 0, 0) in context "reader"; "n01" to "n12" at (1, i / 10, 0), so similarity to the
  /// seed falls as i grows. Items in @p hot get popularity 5; every other item has none.
  void AddExploreCorpus(const std::vector<std::string>& hot = {}) {
    ASSERT_TRUE(AddEvent("reader", "seed", 10, events::EventType::ADD, 2000));
    ASSERT_TRUE(vector_store_->SetVector("seed", {1.0F, 0.0F, 0.0F}));
    for (int i = 1; i <= 12; ++i) {
      ASSERT_TRUE(vector_store_->SetVector(CorpusId(i), {1.0F, static_cast<float>(i) / 10.0F, 0.0F}));
    }
    for (const auto& item_id : hot) {
      co_index_->RestoreItemScore(item_id, 5.0);
    }
  }

  /// Co-occurrence rows for the events side: n12 > n11 > n10, all far from the seed's vector.
  void AddSeedEdges() {
    ASSERT_TRUE(co_index_->SetScore("seed", "n12", 9.0));
    ASSERT_TRUE(co_index_->SetScore("seed", "n11", 8.0));
    ASSERT_TRUE(co_index_->SetScore("seed", "n10", 7.0));
  }

  static std::string CorpusId(int i) { return (i < 10 ? "n0" : "n") + std::to_string(i); }

  SearchResults Recommend(int top_k, const ContextQuery& query, const SearchOptions& options = {}) {
    auto results = engine_->SearchByContext("reader", top_k, query, options);
    EXPECT_TRUE(results.has_value()) << results.error().message();
    return results.has_value() ? *results : SearchResults{};
  }

  /// The main rows are the leading rows of the unexplored answer, and both blocks fit in top_k.
  static void ExpectPrefixOfUnexplored(const SearchResults& explored, const SearchResults& unexplored, int top_k,
                                       std::size_t max_slots) {
    EXPECT_LE(explored.explored.size(), max_slots);
    const std::size_t room = static_cast<std::size_t>(top_k) - explored.explored.size();
    ASSERT_EQ(explored.results.size(), std::min(unexplored.results.size(), room));
    EXPECT_LE(explored.results.size() + explored.explored.size(), static_cast<std::size_t>(top_k));
    for (std::size_t i = 0; i < explored.results.size(); ++i) {
      EXPECT_EQ(explored.results[i].item_id, unexplored.results[i].item_id) << "at index " << i;
      EXPECT_EQ(explored.results[i].score, unexplored.results[i].score) << "at index " << i;
    }
    for (const auto& row : explored.explored) {
      for (const auto& main_row : unexplored.results) {
        EXPECT_NE(row.item_id, main_row.item_id);
      }
    }
  }

  static std::vector<std::string> Ids(const std::vector<SimilarityResult>& rows) {
    std::vector<std::string> ids;
    for (const auto& row : rows) {
      ids.push_back(row.item_id);
    }
    return ids;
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

TEST_F(RecommendTest, SingleSeedEqualsSimInEveryMode) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(co_index_->SetScore("seed", "event_a", 8.0F));
  ASSERT_TRUE(co_index_->SetScore("seed", "event_b", 3.0F));
  ASSERT_TRUE(vector_store_->SetVector("seed", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("event_a", {0.8F, 0.6F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("event_b", {0.0F, 1.0F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("vector_only", {0.9F, 0.1F, 0.0F}));

  ContextQuery events_query;
  events_query.mode = RecMode::kEvents;
  const auto events_rec = engine_->SearchByContext("reader", 10, events_query);
  ASSERT_TRUE(events_rec.has_value()) << events_rec.error().message();
  const auto events_sim = engine_->SearchByIdEvents("seed", 10);
  ASSERT_TRUE(events_sim.has_value()) << events_sim.error().message();
  ExpectSameResults(*events_rec, *events_sim);

  ContextQuery vectors_query;
  vectors_query.mode = RecMode::kVectors;
  const auto vectors_rec = engine_->SearchByContext("reader", 10, vectors_query);
  ASSERT_TRUE(vectors_rec.has_value()) << vectors_rec.error().message();
  const auto vectors_sim = engine_->SearchByIdVectors("seed", 10);
  ASSERT_TRUE(vectors_sim.has_value()) << vectors_sim.error().message();
  ExpectSameResults(*vectors_rec, *vectors_sim);

  ContextQuery fusion_query;
  fusion_query.mode = RecMode::kFusion;
  fusion_query.adaptive = false;
  const auto fusion_rec = engine_->SearchByContext("reader", 10, fusion_query);
  ASSERT_TRUE(fusion_rec.has_value()) << fusion_rec.error().message();
  const auto fusion_sim = engine_->SearchByIdFusion("seed", 10, false);
  ASSERT_TRUE(fusion_sim.has_value()) << fusion_sim.error().message();
  ExpectSameResults(*fusion_rec, *fusion_sim);

  fusion_query.adaptive = true;
  const auto adaptive_fusion_rec = engine_->SearchByContext("reader", 10, fusion_query);
  ASSERT_TRUE(adaptive_fusion_rec.has_value()) << adaptive_fusion_rec.error().message();
  const auto adaptive_fusion_sim = engine_->SearchByIdFusion("seed", 10, true);
  ASSERT_TRUE(adaptive_fusion_sim.has_value()) << adaptive_fusion_sim.error().message();
  ExpectSameResults(*adaptive_fusion_rec, *adaptive_fusion_sim);
}

// The co-occurrence input holds a float tie: under popularity normalization hub
// (P 9, C 3) and niche (P 1, C 1) both read 1 / sqrt(3) from seed s (P 3).
TEST_F(RecommendTest, SingleSeedEqualsSimInEveryRankingCombination) {
  test::EventFeed feed;
  feed.Apply("ctx1", "s", 1);
  feed.Apply("ctx1", "niche", 1);
  feed.Apply("ctx2", "s", 1);
  feed.Apply("ctx2", "hub", 3);
  feed.Apply("ctx3", "s", 1);
  feed.Apply("ctx4", "hub", 6);
  const auto tied = feed.index.GetSimilar("s", 10, events::EdgeNorm::kPopularity);
  ASSERT_EQ(tied.size(), 2U);
  ASSERT_EQ(tied[0].second, tied[1].second);

  ASSERT_TRUE(AddEvent("reader", "s", 10));
  ASSERT_TRUE(vector_store_->SetVector("s", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("niche", {0.8F, 0.6F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("hub", {0.6F, 0.8F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("vector_only", {0.9F, 0.1F, 0.0F}));
  SimilarityEngine engine(event_store_.get(), &feed.index, vector_store_.get(), similarity_config_, vectors_config_,
                          metadata_store_.get());

  for (const auto mode : {RecMode::kEvents, RecMode::kVectors, RecMode::kFusion}) {
    for (const auto norm : {events::EdgeNorm::kNone, events::EdgeNorm::kPopularity}) {
      for (const auto fusion : {FusionMethod::kLinear, FusionMethod::kRrf}) {
        SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)) + " events_norm " +
                     std::to_string(static_cast<int>(norm)) + " fusion " + std::to_string(static_cast<int>(fusion)));
        SearchOptions options;
        options.events_norm = norm;
        options.fusion = fusion;
        ContextQuery query;
        query.mode = mode;
        query.adaptive = false;
        const auto rec = engine.SearchByContext("reader", 10, query, options);
        ASSERT_TRUE(rec.has_value()) << rec.error().message();
        const auto sim = mode == RecMode::kEvents    ? engine.SearchByIdEvents("s", 10, options)
                         : mode == RecMode::kVectors ? engine.SearchByIdVectors("s", 10, options)
                                                     : engine.SearchByIdFusion("s", 10, false, options);
        ASSERT_TRUE(sim.has_value()) << sim.error().message();
        ASSERT_FALSE(sim->results.empty());
        ExpectSameResults(*rec, *sim);
      }
    }
  }
}

TEST_F(RecommendTest, UnknownContextIsEmpty) {
  ContextQuery query;
  query.mode = RecMode::kFusion;

  const auto results = engine_->SearchByContext("unknown", 10, query);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  EXPECT_TRUE(results->results.empty());
  EXPECT_TRUE(results->breakdown.empty());
}

TEST_F(RecommendTest, SeenItemsAreExcludedByDefault) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(AddEvent("reader", "seen", 10));
  ASSERT_TRUE(AddEvent("reader", "deleted", 10));
  ASSERT_TRUE(AddEvent("reader", "deleted", 0, events::EventType::DEL));
  ASSERT_TRUE(co_index_->SetScore("seed", "seen", 9.0F));
  ASSERT_TRUE(co_index_->SetScore("seed", "fresh", 5.0F));
  ASSERT_TRUE(co_index_->SetScore("seed", "deleted", 3.0F));

  ContextQuery query;
  query.mode = RecMode::kEvents;
  const auto results = engine_->SearchByContext("reader", 10, query);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  ASSERT_EQ(results->results.size(), 1U);
  EXPECT_EQ(results->results[0].item_id, "fresh");
}

TEST_F(RecommendTest, ExcludeSeenOffReturnsContextItems) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(AddEvent("reader", "seen", 10));
  ASSERT_TRUE(co_index_->SetScore("seed", "seen", 5.0F));
  ASSERT_TRUE(co_index_->SetScore("seen", "fresh", 4.0F));

  ContextQuery events_query;
  events_query.mode = RecMode::kEvents;
  events_query.exclude_seen = false;
  const auto events_results = engine_->SearchByContext("reader", 10, events_query);
  ASSERT_TRUE(events_results.has_value()) << events_results.error().message();
  bool found_seen = false;
  for (const auto& result : events_results->results) {
    found_seen |= result.item_id == "seen";
  }
  EXPECT_TRUE(found_seen);

  ASSERT_TRUE(AddEvent("vector_reader", "vector_seed", 10));
  ASSERT_TRUE(vector_store_->SetVector("vector_seed", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("vector_peer", {0.8F, 0.6F, 0.0F}));
  ContextQuery vectors_query;
  vectors_query.mode = RecMode::kVectors;
  vectors_query.exclude_seen = false;
  const auto vectors_results = engine_->SearchByContext("vector_reader", 10, vectors_query);
  ASSERT_TRUE(vectors_results.has_value()) << vectors_results.error().message();
  bool found_seed = false;
  for (const auto& result : vectors_results->results) {
    found_seed |= result.item_id == "vector_seed";
  }
  EXPECT_TRUE(found_seed);
}

TEST_F(RecommendTest, FusionWithVectorlessSeedsUsesEventsOnly) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(co_index_->SetScore("seed", "candidate", 42.0F));
  ASSERT_TRUE(vector_store_->SetVector("unrelated", {1.0F, 0.0F, 0.0F}));

  ContextQuery fusion_query;
  fusion_query.mode = RecMode::kFusion;
  const auto fusion = engine_->SearchByContext("reader", 10, fusion_query);
  ASSERT_TRUE(fusion.has_value()) << fusion.error().message();

  ContextQuery events_query;
  events_query.mode = RecMode::kEvents;
  const auto events = engine_->SearchByContext("reader", 10, events_query);
  ASSERT_TRUE(events.has_value()) << events.error().message();
  ExpectSameResults(*fusion, *events);
  ASSERT_EQ(fusion->results.size(), 1U);
  EXPECT_EQ(fusion->results[0].item_id, "candidate");
  EXPECT_FLOAT_EQ(fusion->results[0].score, 42.0F);
}

TEST_F(RecommendTest, VectorsModeWithVectorlessSeedsIsEmpty) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(co_index_->SetScore("seed", "candidate", 42.0F));
  ASSERT_TRUE(vector_store_->SetVector("candidate", {1.0F, 0.0F, 0.0F}));

  ContextQuery query;
  query.mode = RecMode::kVectors;
  const auto results = engine_->SearchByContext("reader", 10, query);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  EXPECT_TRUE(results->results.empty());
}

TEST_F(RecommendTest, EventScoreSumsEverySeedRegardlessOfTopK) {
  ASSERT_TRUE(AddEvent("reader", "seed_a", 10));
  ASSERT_TRUE(AddEvent("reader", "seed_b", 10));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "a_1", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "a_2", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "a_3", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "a_4", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "winner", 8.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "b_1", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "b_2", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "b_3", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "b_4", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "winner", 8.0F));

  ContextQuery query;
  query.mode = RecMode::kEvents;
  const auto top_one = engine_->SearchByContext("reader", 1, query);
  ASSERT_TRUE(top_one.has_value()) << top_one.error().message();
  const auto top_three = engine_->SearchByContext("reader", 3, query);
  ASSERT_TRUE(top_three.has_value()) << top_three.error().message();

  ASSERT_EQ(top_one->results.size(), 1U);
  EXPECT_EQ(top_one->results[0].item_id, "winner");
  EXPECT_FLOAT_EQ(top_one->results[0].score, 8.0F);
  ASSERT_EQ(top_three->results.size(), 3U);
  EXPECT_EQ(top_three->results[0].item_id, "winner");
  EXPECT_FLOAT_EQ(top_three->results[0].score, 8.0F);
}

TEST_F(RecommendTest, DelClearsTheSeedAndTimestampDecidesSeedCut) {
  ASSERT_TRUE(AddEvent("reader", "old_seed", 10, events::EventType::ADD, 100));
  ASSERT_TRUE(AddEvent("reader", "middle_seed", 10, events::EventType::ADD, 500));
  ASSERT_TRUE(AddEvent("reader", "old_seed", 0, events::EventType::DEL, 150));
  ASSERT_TRUE(AddEvent("reader", "later_seed", 10, events::EventType::ADD, 200));
  ASSERT_TRUE(AddEvent("reader", "last_seed", 10, events::EventType::ADD, 50));
  ASSERT_TRUE(co_index_->SetScore("old_seed", "old_candidate", 100.0F));
  ASSERT_TRUE(co_index_->SetScore("middle_seed", "middle_candidate", 20.0F));
  ASSERT_TRUE(co_index_->SetScore("later_seed", "later_candidate", 30.0F));
  ASSERT_TRUE(co_index_->SetScore("last_seed", "last_candidate", 40.0F));

  ContextQuery query;
  query.mode = RecMode::kEvents;
  const auto uncapped = engine_->SearchByContext("reader", 10, query);
  ASSERT_TRUE(uncapped.has_value()) << uncapped.error().message();
  bool found_middle = false;
  bool found_old = false;
  for (const auto& result : uncapped->results) {
    found_middle |= result.item_id == "middle_candidate";
    found_old |= result.item_id == "old_candidate";
  }
  EXPECT_TRUE(found_middle);
  EXPECT_FALSE(found_old);

  query.max_seeds = 2;
  const auto capped = engine_->SearchByContext("reader", 10, query);
  ASSERT_TRUE(capped.has_value()) << capped.error().message();
  // The two newest timestamps are middle_seed (500) and later_seed (200), weighing 0.5 each.
  ASSERT_EQ(capped->results.size(), 2U);
  EXPECT_EQ(capped->results[0].item_id, "later_candidate");
  EXPECT_FLOAT_EQ(capped->results[0].score, 15.0F);
  EXPECT_EQ(capped->results[1].item_id, "middle_candidate");
  EXPECT_FLOAT_EQ(capped->results[1].score, 10.0F);
}

TEST_F(RecommendTest, ExplainListsContributingSeeds) {
  ASSERT_TRUE(AddEvent("reader", "seed_a", 4));
  ASSERT_TRUE(AddEvent("reader", "seed_b", 2));
  ASSERT_TRUE(AddEvent("reader", "seed_c", 2));
  ASSERT_TRUE(AddEvent("reader", "seed_d", 2));
  ASSERT_TRUE(co_index_->SetScore("seed_a", "candidate", 10.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_b", "candidate", 12.0F));
  ASSERT_TRUE(co_index_->SetScore("seed_c", "candidate", 12.0F));

  ContextQuery query;
  query.mode = RecMode::kEvents;
  SearchOptions options;
  options.explain = true;
  const auto results = engine_->SearchByContext("reader", 10, query, options);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  ASSERT_EQ(results->results.size(), 1U);
  ASSERT_EQ(results->breakdown.size(), 1U);
  EXPECT_EQ(results->results[0].item_id, "candidate");
  EXPECT_FLOAT_EQ(results->results[0].score, 8.8F);
  EXPECT_EQ(results->breakdown[0].seeds, (std::vector<std::string>{"seed_a", "seed_b", "seed_c"}));
}

TEST_F(RecommendTest, PopularityHonoursFilterAndExclude) {
  co_index_->RestoreItemScore("a", 100.0);
  co_index_->RestoreItemScore("b", 90.0);
  co_index_->RestoreItemScore("c", 80.0);
  co_index_->RestoreItemScore("d", 70.0);
  co_index_->RestoreItemScore("e", 60.0);
  metadata_store_->Set("a", {{"visibility", std::string("keep")}});
  metadata_store_->Set("b", {{"visibility", std::string("hide")}});
  metadata_store_->Set("c", {{"visibility", std::string("keep")}});
  metadata_store_->Set("d", {{"visibility", std::string("keep")}});
  metadata_store_->Set("e", {{"visibility", std::string("keep")}});

  SearchOptions options;
  vectors::FilterCondition condition;
  condition.field = "visibility";
  condition.op = vectors::FilterOp::kEq;
  condition.value = std::string("keep");
  options.filter.conditions.push_back(condition);
  options.excluded_ids = {"a", "c"};
  const auto results = engine_->SearchByPopularity(2, options);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  ASSERT_EQ(results->results.size(), 2U);
  EXPECT_EQ(results->results[0].item_id, "d");
  EXPECT_DOUBLE_EQ(results->results[0].score, 70.0);
  EXPECT_EQ(results->results[1].item_id, "e");
  EXPECT_DOUBLE_EQ(results->results[1].score, 60.0);
}

TEST_F(RecommendTest, PopularityOrdersByScoreThenId) {
  co_index_->RestoreItemScore("same_b", 9.0);
  co_index_->RestoreItemScore("same_a", 9.0);
  co_index_->RestoreItemScore("lower", 5.0);
  co_index_->RestoreItemScore("last", 1.0);

  const auto results = engine_->SearchByPopularity(3);
  ASSERT_TRUE(results.has_value()) << results.error().message();
  ASSERT_EQ(results->results.size(), 3U);
  EXPECT_EQ(results->results[0].item_id, "same_a");
  EXPECT_DOUBLE_EQ(results->results[0].score, 9.0);
  EXPECT_EQ(results->results[1].item_id, "same_b");
  EXPECT_DOUBLE_EQ(results->results[1].score, 9.0);
  EXPECT_EQ(results->results[2].item_id, "lower");
  EXPECT_DOUBLE_EQ(results->results[2].score, 5.0);

  co_index_->RestoreItemScore("huge", 1e39);
  const auto saturated = engine_->SearchByPopularity(1);
  ASSERT_TRUE(saturated.has_value()) << saturated.error().message();
  ASSERT_EQ(saturated->results.size(), 1U);
  EXPECT_EQ(saturated->results[0].item_id, "huge");
  EXPECT_EQ(saturated->results[0].score, std::numeric_limits<float>::max());
}

ContextQuery ExploringQuery(RecMode mode, double ratio, float max_popularity) {
  ContextQuery query;
  query.mode = mode;
  query.adaptive = false;
  query.explore = ExploreSpec{ratio, max_popularity};
  return query;
}

ContextQuery Unexplored(ContextQuery query) {
  query.explore.reset();
  return query;
}

void ExpectSameBreakdown(const ScoreBreakdown& actual, const ScoreBreakdown& expected) {
  EXPECT_EQ(actual.event_score, expected.event_score);
  EXPECT_EQ(actual.event_score_normalized, expected.event_score_normalized);
  EXPECT_EQ(actual.vector_score, expected.vector_score);
  EXPECT_EQ(actual.vector_score_normalized, expected.vector_score_normalized);
  EXPECT_EQ(actual.event_weight, expected.event_weight);
  EXPECT_EQ(actual.vector_weight, expected.vector_weight);
  EXPECT_EQ(actual.seeds, expected.seeds);
}

TEST_F(RecommendTest, ExploreKeepsThePrefixOfTheUnexploredAnswer) {
  AddExploreCorpus({"n01", "n03"});
  AddSeedEdges();

  for (const auto mode : {RecMode::kEvents, RecMode::kVectors, RecMode::kFusion}) {
    SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)));
    // floor(4 * 0.5 + 0.5) = 2 slots.
    const ContextQuery query = ExploringQuery(mode, 0.5, 1.0F);
    const SearchResults unexplored = Recommend(4, Unexplored(query));
    const SearchResults explored = Recommend(4, query);
    ASSERT_EQ(explored.explored.size(), 2U);
    ExpectPrefixOfUnexplored(explored, unexplored, 4, 2);
    if (mode == RecMode::kEvents) {
      // Main rows n12, n11, n10; the nearest cold items outside them skip hot n01 and n03.
      EXPECT_EQ(Ids(explored.explored), (std::vector<std::string>{"n02", "n04"}));
    } else if (mode == RecMode::kVectors) {
      // Main rows n01 to n04.
      EXPECT_EQ(Ids(explored.explored), (std::vector<std::string>{"n05", "n06"}));
    }
  }
}

TEST_F(RecommendTest, ExploreKeepsTheExplainOfTheKeptRows) {
  AddExploreCorpus({"n01", "n03"});
  AddSeedEdges();
  SearchOptions options;
  options.explain = true;

  for (const auto mode : {RecMode::kEvents, RecMode::kVectors, RecMode::kFusion}) {
    SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)));
    const ContextQuery query = ExploringQuery(mode, 0.5, 1.0F);
    const SearchResults unexplored = Recommend(4, Unexplored(query), options);
    const SearchResults explored = Recommend(4, query, options);
    ASSERT_EQ(explored.explored.size(), 2U);
    ExpectPrefixOfUnexplored(explored, unexplored, 4, 2);
    ASSERT_GT(unexplored.results.size(), explored.results.size());
    ASSERT_EQ(explored.breakdown.size(), explored.results.size());
    for (std::size_t i = 0; i < explored.breakdown.size(); ++i) {
      SCOPED_TRACE("row " + std::to_string(i));
      ExpectSameBreakdown(explored.breakdown[i], unexplored.breakdown[i]);
    }
  }
}

TEST_F(RecommendTest, ExploredItemsAreColdAdmittedAndDisjoint) {
  AddExploreCorpus({"n10"});
  // "seen" is a context item but not a seed: only the newest state seeds the query.
  ASSERT_TRUE(AddEvent("reader", "seen", 10, events::EventType::ADD, 1000));
  ASSERT_TRUE(vector_store_->SetVector("seen", {1.0F, 0.05F, 0.0F}));
  metadata_store_->Set("seen", {{"kind", std::string("keep")}});
  for (int i = 1; i <= 12; ++i) {
    metadata_store_->Set(CorpusId(i), {{"kind", std::string(i == 4 ? "hide" : "keep")}});
  }

  SearchOptions options;
  vectors::FilterCondition condition;
  condition.field = "kind";
  condition.op = vectors::FilterOp::kEq;
  condition.value = std::string("keep");
  options.filter.conditions.push_back(condition);
  options.excluded_ids = {"n02"};
  // floor(6 * 0.5 + 0.5) = 3 slots.
  ContextQuery query = ExploringQuery(RecMode::kVectors, 0.5, 1.0F);
  query.max_seeds = 1;

  const SearchResults unexplored = Recommend(6, Unexplored(query), options);
  const SearchResults explored = Recommend(6, query, options);
  // Main answer n01, n03, n05, n06, n07, n08; of the rest n04 is filtered, n02 excluded, n10 hot.
  EXPECT_EQ(Ids(unexplored.results), (std::vector<std::string>{"n01", "n03", "n05", "n06", "n07", "n08"}));
  EXPECT_EQ(Ids(explored.explored), (std::vector<std::string>{"n09", "n11", "n12"}));
  ExpectPrefixOfUnexplored(explored, unexplored, 6, 3);

  const auto popularity = co_index_->GetItemScores(Ids(explored.explored));
  for (std::size_t i = 0; i < explored.explored.size(); ++i) {
    const std::string& item_id = explored.explored[i].item_id;
    EXPECT_LE(popularity[i], 1.0) << item_id;
    EXPECT_TRUE(metadata_store_->Matches(item_id, options.filter)) << item_id;
    EXPECT_NE(item_id, "seed");
    EXPECT_NE(item_id, "seen");
    EXPECT_NE(item_id, "n02");
    for (std::size_t j = i + 1; j < explored.explored.size(); ++j) {
      EXPECT_NE(item_id, explored.explored[j].item_id);
    }
  }
}

TEST_F(RecommendTest, ExploreNeverReturnsASeed) {
  AddExploreCorpus();
  ASSERT_TRUE(AddEvent("reader", "seed2", 10, events::EventType::ADD, 1500));
  ASSERT_TRUE(vector_store_->SetVector("seed2", {1.0F, 0.05F, 0.0F}));
  ASSERT_TRUE(AddEvent("reader", "touched", 10, events::EventType::ADD, 1000));
  ASSERT_TRUE(vector_store_->SetVector("touched", {1.0F, 0.02F, 0.0F}));

  // The two newest states, seed and seed2, are the seeds; touched is a context item only.
  ContextQuery query = ExploringQuery(RecMode::kEvents, 1.0, 1.0F);
  query.max_seeds = 2;
  query.exclude_seen = false;
  const SearchResults seen_allowed = Recommend(4, query);
  EXPECT_TRUE(seen_allowed.results.empty());
  ASSERT_EQ(seen_allowed.explored.size(), 4U);
  const auto allowed_ids = Ids(seen_allowed.explored);
  EXPECT_EQ(std::count(allowed_ids.begin(), allowed_ids.end(), "seed"), 0);
  EXPECT_EQ(std::count(allowed_ids.begin(), allowed_ids.end(), "seed2"), 0);
  EXPECT_EQ(std::count(allowed_ids.begin(), allowed_ids.end(), "touched"), 1);

  query.exclude_seen = true;
  const SearchResults seen_excluded = Recommend(4, query);
  ASSERT_EQ(seen_excluded.explored.size(), 4U);
  const auto excluded_ids = Ids(seen_excluded.explored);
  EXPECT_EQ(std::count(excluded_ids.begin(), excluded_ids.end(), "seed"), 0);
  EXPECT_EQ(std::count(excluded_ids.begin(), excluded_ids.end(), "seed2"), 0);
  EXPECT_EQ(std::count(excluded_ids.begin(), excluded_ids.end(), "touched"), 0);
}

TEST_F(RecommendTest, ExploreSlotCountRoundsHalfUp) {
  AddExploreCorpus();
  AddSeedEdges();

  struct SlotCase {
    double ratio;
    int top_k;
    std::size_t slots;
  };
  // floor(top_k * ratio + 0.5) on the double ratio.
  const std::vector<SlotCase> cases = {
      {0.25, 10, 3}, {0.5, 1, 1}, {0.125, 4, 1}, {0.15, 10, 2}, {0.35, 10, 4}, {0.45, 10, 5},
  };
  for (const auto& slot_case : cases) {
    SCOPED_TRACE("ratio " + std::to_string(slot_case.ratio) + " top_k " + std::to_string(slot_case.top_k));
    const ContextQuery query = ExploringQuery(RecMode::kEvents, slot_case.ratio, 1.0F);
    const SearchResults unexplored = Recommend(slot_case.top_k, Unexplored(query));
    const SearchResults explored = Recommend(slot_case.top_k, query);
    EXPECT_EQ(explored.explored.size(), slot_case.slots);
    ExpectPrefixOfUnexplored(explored, unexplored, slot_case.top_k, slot_case.slots);
  }
}

TEST_F(RecommendTest, ExploreOrdersBySimilarityToTheContext) {
  ASSERT_TRUE(AddEvent("reader", "seed", 10));
  ASSERT_TRUE(vector_store_->SetVector("seed", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("x_a", {1.0F, 0.6F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("x_b", {1.0F, 0.2F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("x_c", {1.0F, 0.4F, 0.0F}));
  ASSERT_TRUE(vector_store_->SetVector("x_d", {1.0F, -0.2F, 0.0F}));

  const SearchResults explored = Recommend(4, ExploringQuery(RecMode::kEvents, 1.0, 0.0F));
  EXPECT_TRUE(explored.results.empty());
  // Cosine to (1, 0, 0) is 1 / sqrt(1 + t^2); x_b and x_d tie and order by id.
  EXPECT_EQ(Ids(explored.explored), (std::vector<std::string>{"x_b", "x_d", "x_c", "x_a"}));
  ASSERT_EQ(explored.explored.size(), 4U);
  const auto cosine = [](float t) { return 1.0 / std::sqrt(1.0 + static_cast<double>(t) * static_cast<double>(t)); };
  EXPECT_NEAR(explored.explored[0].score, cosine(0.2F), 1e-6);
  EXPECT_EQ(explored.explored[1].score, explored.explored[0].score);
  EXPECT_NEAR(explored.explored[2].score, cosine(0.4F), 1e-6);
  EXPECT_NEAR(explored.explored[3].score, cosine(0.6F), 1e-6);
}

TEST_F(RecommendTest, ExploreWithoutACandidateChangesNothing) {
  std::vector<std::string> every_item;
  for (int i = 1; i <= 12; ++i) {
    every_item.push_back(CorpusId(i));
  }
  AddExploreCorpus(every_item);
  AddSeedEdges();
  ASSERT_TRUE(AddEvent("blind", "blind_seed", 10));
  ASSERT_TRUE(co_index_->SetScore("blind_seed", "n05", 4.0));
  SearchOptions options;
  options.explain = true;

  for (const auto mode : {RecMode::kEvents, RecMode::kVectors, RecMode::kFusion}) {
    SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)));
    // Every vector item is hot, so no candidate is cold.
    const ContextQuery query = ExploringQuery(mode, 0.5, 1.0F);
    const SearchResults unexplored = Recommend(4, Unexplored(query), options);
    const SearchResults explored = Recommend(4, query, options);
    EXPECT_TRUE(explored.explored.empty());
    ExpectSameResults(explored, unexplored);
    ASSERT_EQ(explored.breakdown.size(), unexplored.breakdown.size());
    for (std::size_t i = 0; i < explored.breakdown.size(); ++i) {
      ExpectSameBreakdown(explored.breakdown[i], unexplored.breakdown[i]);
    }

    // A seed without a vector gives no query vector.
    const auto blind_unexplored = engine_->SearchByContext("blind", 4, Unexplored(query), options);
    const auto blind = engine_->SearchByContext("blind", 4, ExploringQuery(mode, 1.0, 100.0F), options);
    ASSERT_TRUE(blind_unexplored.has_value()) << blind_unexplored.error().message();
    ASSERT_TRUE(blind.has_value()) << blind.error().message();
    EXPECT_TRUE(blind->explored.empty());
    ExpectSameResults(*blind, *blind_unexplored);
    EXPECT_EQ(blind->breakdown.size(), blind_unexplored->breakdown.size());
  }
}

TEST_F(RecommendTest, ExploreCountsTheDiversifyCapAcrossBothBlocks) {
  AddExploreCorpus();
  const std::vector<std::string> genres = {"g1", "g1", "g2", "g3", "g2", "g4", "g5", "g4", "g6", "g6", "g7", "g7"};
  std::map<std::string, std::string> genre_of;
  for (int i = 1; i <= 12; ++i) {
    genre_of[CorpusId(i)] = genres[i - 1];
    metadata_store_->Set(CorpusId(i), {{"genre", genres[i - 1]}});
  }
  SearchOptions options;
  options.diversify = vectors::FieldCap{"genre", 1};
  const ContextQuery query = ExploringQuery(RecMode::kVectors, 0.5, 1.0F);

  const SearchResults unexplored = Recommend(4, Unexplored(query), options);
  const SearchResults explored = Recommend(4, query, options);
  EXPECT_EQ(Ids(unexplored.results), (std::vector<std::string>{"n01", "n03", "n04", "n06"}));
  // n02, n05 and n08 repeat a genre of the unexplored answer.
  EXPECT_EQ(Ids(explored.explored), (std::vector<std::string>{"n07", "n09"}));
  ExpectPrefixOfUnexplored(explored, unexplored, 4, 2);

  std::map<std::string, int> per_genre;
  for (const auto& row : unexplored.results) {
    ++per_genre[genre_of[row.item_id]];
  }
  for (const auto& row : explored.explored) {
    ++per_genre[genre_of[row.item_id]];
  }
  for (const auto& [genre, count] : per_genre) {
    EXPECT_LE(count, 1) << genre;
  }
}

}  // namespace
}  // namespace nvecd::similarity
