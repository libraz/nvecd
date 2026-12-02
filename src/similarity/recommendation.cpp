/**
 * @file recommendation.cpp
 * @brief SimilarityEngine context and popularity recommendation: REC seed queries and TOP ranking
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "similarity/seed_selection.h"
#include "similarity/similarity_engine.h"
#include "utils/structured_log.h"
#include "vectors/distance.h"

namespace nvecd::similarity {

namespace {

struct ContextQueryVector {
  std::vector<float> data;
  float norm = 0.0F;
  size_t dim = 0;
  std::optional<std::string> sole_seed_id;
  bool available = false;
};

ContextQueryVector BuildContextQueryVector(vectors::VectorStore* vector_store,
                                           const std::vector<events::SeedWeight>& seeds, bool normalize_rows) {
  ContextQueryVector query;
  auto snap = vector_store->GetCompactSnapshot();
  if (snap.Empty() || snap.dim == 0) {
    return query;
  }

  struct StoredSeed {
    size_t seed_index;
    size_t vector_index;
  };
  std::vector<StoredSeed> stored_seeds;
  stored_seeds.reserve(seeds.size());
  double available_weight = 0.0;
  bool unusable_row_norm = false;
  for (size_t seed_index = 0; seed_index < seeds.size(); ++seed_index) {
    const auto found = snap.id_to_idx->find(seeds[seed_index].item_id);
    if (found == snap.id_to_idx->end() || snap.IsDeleted(found->second)) {
      continue;
    }
    stored_seeds.push_back({seed_index, found->second});
    available_weight += seeds[seed_index].weight;
    const float row_norm = snap.norms[found->second];
    unusable_row_norm = unusable_row_norm || (normalize_rows && (!std::isfinite(row_norm) || row_norm <= 0.0F));
  }

  if (stored_seeds.size() == 1) {
    const auto& stored = stored_seeds.front();
    const float* row = snap.matrix + stored.vector_index * snap.dim;
    query.data.assign(row, row + snap.dim);
    query.norm = snap.norms[stored.vector_index];
    query.dim = snap.dim;
    query.sole_seed_id = seeds[stored.seed_index].item_id;
    query.available = true;
    return query;
  }
  // A lone seed is used as stored; a centroid needs every row normalizable.
  if (stored_seeds.empty() || unusable_row_norm || !std::isfinite(available_weight) || available_weight <= 0.0) {
    return query;
  }

  std::vector<double> centroid(snap.dim, 0.0);
  for (const auto& stored : stored_seeds) {
    const auto& seed = seeds[stored.seed_index];
    const double weight = seed.weight / available_weight;
    const float* row = snap.matrix + stored.vector_index * snap.dim;
    const float row_norm = snap.norms[stored.vector_index];
    for (size_t component = 0; component < snap.dim; ++component) {
      const double value = normalize_rows ? static_cast<double>(row[component]) / row_norm : row[component];
      centroid[component] += weight * value;
    }
  }

  query.data.reserve(snap.dim);
  for (double component : centroid) {
    query.data.push_back(static_cast<float>(component));
  }
  query.norm = vectors::L2Norm(query.data);
  query.dim = snap.dim;
  query.available = std::isfinite(query.norm) && query.norm > 0.0F;
  if (!query.available) {
    query.data.clear();
  }
  return query;
}

/// Factor an exploration fetch grows by when too few cold candidates survived.
constexpr int64_t kExploreFetchGrowth = 4;

/// Converts a double result score to the row's float; order is decided on the double, so a score
/// beyond float range reports float max.
float SaturatedRowScore(double score) {
  constexpr double kMaxRowScore = std::numeric_limits<float>::max();
  return score > kMaxRowScore ? std::numeric_limits<float>::max() : static_cast<float>(score);
}

}  // namespace

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByContext(const std::string& ctx, int top_k,
                                                                               const ContextQuery& query,
                                                                               const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }

  const auto context_states = event_store_->GetStates(ctx);
  const auto seeds = SelectSeeds(context_states, query.half_life_sec, query.seed_recency_floor, query.max_seeds);
  if (seeds.empty()) {
    return SearchResults{};
  }

  // Seen covers every state, score 0 included.
  SearchOptions rec_options = options;
  if (query.exclude_seen) {
    for (const auto& state : context_states) {
      rec_options.excluded_ids.insert(state.item_id);
    }
  }

  const bool use_events = query.mode != RecMode::kVectors;
  const bool use_vectors = query.mode != RecMode::kEvents;
  events::WeightedNeighborSums weighted_events;
  std::vector<SimilarityResult> event_rows;
  if (use_events) {
    weighted_events = co_index_->GetWeightedNeighborSums(seeds, options.explain, options.events_norm);
    event_rows.reserve(weighted_events.sums.size());
    for (const auto& [item_id, score] : weighted_events.sums) {
      if (Admits(item_id, rec_options)) {
        event_rows.emplace_back(item_id, SaturatedRowScore(score));
      }
    }
    std::sort(event_rows.begin(), event_rows.end());
  }

  ContextQueryVector context_vector;
  const std::string* query_excluded_id = nullptr;
  SearchOptions vector_options;
  if (use_vectors) {
    vector_options = rec_options;
    vector_options.diversify.reset();
    context_vector = BuildContextQueryVector(vector_store_, seeds, use_prenorm_);
    if (context_vector.sole_seed_id.has_value()) {
      const std::string& seed_id = *context_vector.sole_seed_id;
      const bool caller_excluded = options.excluded_ids.count(seed_id) != 0;
      if (query.exclude_seen || caller_excluded) {
        query_excluded_id = &seed_id;
        if (query.exclude_seen && !caller_excluded) {
          vector_options.excluded_ids.erase(seed_id);
        }
      }
    }
  } else if (query.explore.has_value()) {
    context_vector = BuildContextQueryVector(vector_store_, seeds, use_prenorm_);
  }

  // Exploration excludes every seed by ID, so its query carries no excluded row.
  const QueryVector explore_query{context_vector.data.data(), context_vector.dim, context_vector.norm, nullptr};
  const QueryVector* explore_vector = context_vector.available ? &explore_query : nullptr;

  auto make_context_query = [&]() {
    return QueryVector{context_vector.data.data(), context_vector.dim, context_vector.norm, query_excluded_id};
  };

  auto add_seed_explanations = [&](SearchResults& results) {
    if (!options.explain || !use_events) {
      return;
    }
    for (size_t row_index = 0; row_index < results.results.size(); ++row_index) {
      if (!results.breakdown[row_index].event_score.has_value()) {
        continue;
      }
      const auto found = weighted_events.contributions.find(results.results[row_index].item_id);
      if (found == weighted_events.contributions.end()) {
        continue;
      }
      auto& contributions = found->second;
      std::sort(contributions.begin(), contributions.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.value != rhs.value) {
          return lhs.value > rhs.value;
        }
        return lhs.seed_id < rhs.seed_id;
      });
      auto& contributing_seeds = results.breakdown[row_index].seeds;
      contributing_seeds.reserve(contributions.size());
      for (const auto& contribution : contributions) {
        contributing_seeds.push_back(contribution.seed_id);
      }
    }
  };

  if (query.mode == RecMode::kEvents) {
    auto results = SearchSingleSource(top_k, rec_options, options.explain, ScoreSource::kEvents, [&](int fetch_k) {
      const size_t count = std::min(event_rows.size(), static_cast<size_t>(fetch_k));
      return std::vector<SimilarityResult>(event_rows.begin(), event_rows.begin() + count);
    });
    if (results) {
      add_seed_explanations(*results);
      ApplyExploration(*results, query, rec_options, seeds, explore_vector, top_k, ctx);
    }
    return results;
  }

  if (query.mode == RecMode::kVectors) {
    if (!context_vector.available) {
      return SearchResults{};
    }
    const QueryVector vector_query = make_context_query();
    auto results = SearchSingleSource(top_k, rec_options, options.explain, ScoreSource::kVectors, [&](int fetch_k) {
      return SearchByQuery(vector_query, fetch_k, vector_options);
    });
    if (!results && results.error().code() == utils::ErrorCode::kVectorNotFound) {
      return SearchResults{};
    }
    if (results) {
      ApplyExploration(*results, query, rec_options, seeds, explore_vector, top_k, ctx);
    }
    return results;
  }

  std::vector<SimilarityResult> vector_rows;
  const int fusion_fetch_count = OversampledFetchCount(top_k);
  if (context_vector.available) {
    const QueryVector vector_query = make_context_query();
    auto rows = SearchByQuery(vector_query, fusion_fetch_count, vector_options);
    if (rows) {
      vector_rows = std::move(*rows);
    } else if (rows.error().code() != utils::ErrorCode::kVectorNotFound) {
      if (event_rows.empty()) {
        return utils::MakeUnexpected(rows.error());
      }
      utils::StructuredLog()
          .Event("fusion_source_failed")
          .Field("context_id", ctx)
          .Field("source", "vectors")
          .Field("error", rows.error().message())
          .Warn();
    }
  }

  if (event_rows.size() > static_cast<size_t>(fusion_fetch_count)) {
    event_rows.resize(static_cast<size_t>(fusion_fetch_count));
  }
  std::vector<SimilarityResult> event_candidates = std::move(event_rows);

  const auto [alpha, beta] = ResolveFusionWeights(query.adaptive, [&] {
    double weighted_neighbor_count = 0.0;
    for (const auto& seed : seeds) {
      weighted_neighbor_count += seed.weight * static_cast<double>(co_index_->GetPositiveNeighborCount(seed.item_id));
    }
    const double rounded_count = std::round(weighted_neighbor_count);
    return rounded_count >= static_cast<double>(std::numeric_limits<size_t>::max())
               ? std::numeric_limits<size_t>::max()
               : static_cast<size_t>(rounded_count);
  });

  auto fused =
      FuseCandidates(std::move(event_candidates), std::move(vector_rows), alpha, beta, options.explain, options.fusion);
  auto results = SelectFusionResults(std::move(fused), top_k, options);
  add_seed_explanations(results);
  ApplyExploration(results, query, rec_options, seeds, explore_vector, top_k, ctx);
  return results;
}

void SimilarityEngine::ApplyExploration(SearchResults& results, const ContextQuery& query, const SearchOptions& options,
                                        const std::vector<events::SeedWeight>& seeds, const QueryVector* query_vector,
                                        int top_k, const std::string& ctx) {
  if (!query.explore.has_value()) {
    return;
  }
  const ExploreSpec& explore = *query.explore;
  const auto slots = static_cast<size_t>(
      std::min(static_cast<double>(top_k), std::floor(static_cast<double>(top_k) * explore.ratio + 0.5)));
  if (slots == 0 || query_vector == nullptr) {
    return;
  }

  SearchOptions explore_options;
  explore_options.filter = options.filter;
  explore_options.excluded_ids = options.excluded_ids;
  for (const auto& seed : seeds) {
    explore_options.excluded_ids.insert(seed.item_id);
  }
  for (const auto& row : results.results) {
    explore_options.excluded_ids.insert(row.item_id);
  }

  const size_t main_count = results.results.size();
  const auto max_fetch = static_cast<int64_t>(config_.max_top_k);
  int fetch_k = OversampledFetchCount(static_cast<int>(slots));
  std::vector<SimilarityResult> explored;
  while (true) {
    auto candidates = SearchByQuery(*query_vector, fetch_k, explore_options);
    if (!candidates) {
      if (candidates.error().code() != utils::ErrorCode::kVectorNotFound) {
        utils::StructuredLog()
            .Event("explore_source_failed")
            .Field("context_id", ctx)
            .Field("source", "vectors")
            .Field("error", candidates.error().message())
            .Warn();
      }
      explored.clear();
      break;
    }

    // Popularity is read after the vector search so no index lock nests inside it.
    std::vector<std::string> candidate_ids;
    candidate_ids.reserve(candidates->size());
    for (const auto& candidate : *candidates) {
      candidate_ids.push_back(candidate.item_id);
    }
    const auto popularity = co_index_->GetItemScores(candidate_ids);
    std::vector<SimilarityResult> cold;
    for (size_t idx = 0; idx < candidates->size(); ++idx) {
      if (popularity[idx] <= static_cast<double>(explore.max_popularity)) {
        cold.push_back((*candidates)[idx]);
      }
    }

    explored.clear();
    if (options.diversify.has_value()) {
      // The cap counts the unexplored answer and the explored rows together.
      std::vector<SimilarityResult> capped = results.results;
      capped.insert(capped.end(), cold.begin(), cold.end());
      for (size_t idx : SelectCapped(capped, static_cast<int>(main_count + slots), *options.diversify)) {
        if (idx >= main_count && explored.size() < slots) {
          explored.push_back(std::move(capped[idx]));
        }
      }
    } else {
      const size_t count = std::min(cold.size(), slots);
      explored.assign(cold.begin(), cold.begin() + static_cast<std::ptrdiff_t>(count));
    }

    if (explored.size() >= slots || candidates->size() < static_cast<size_t>(fetch_k) || fetch_k >= max_fetch) {
      break;
    }
    fetch_k = static_cast<int>(std::min<int64_t>(static_cast<int64_t>(fetch_k) * kExploreFetchGrowth, max_fetch));
  }

  const size_t kept = std::min(main_count, static_cast<size_t>(top_k) - explored.size());
  results.results.resize(kept);
  if (!results.breakdown.empty()) {
    results.breakdown.resize(kept);
  }
  results.explored = std::move(explored);
}

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByPopularity(int top_k,
                                                                                  const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }

  const size_t item_count = co_index_->GetItemScoreCount();
  return SearchSingleSource(top_k, options, false, ScoreSource::kEvents, [&](int fetch_k) {
    std::vector<SimilarityResult> admitted;
    if (item_count == 0) {
      return admitted;
    }

    size_t current_fetch = std::min(static_cast<size_t>(fetch_k), item_count);
    while (true) {
      const auto top_items = co_index_->GetTopItems(current_fetch);
      admitted.clear();
      admitted.reserve(std::min(top_items.size(), static_cast<size_t>(fetch_k)));
      for (const auto& [item_id, score] : top_items) {
        if (Admits(item_id, options)) {
          admitted.emplace_back(item_id, SaturatedRowScore(score));
          if (static_cast<int>(admitted.size()) >= fetch_k) {
            break;
          }
        }
      }
      if (!Filtering(options) || static_cast<int>(admitted.size()) >= fetch_k || top_items.size() < current_fetch ||
          current_fetch >= item_count) {
        break;
      }
      current_fetch = current_fetch > item_count / 2 ? item_count : current_fetch * 2;
    }
    return admitted;
  });
}

}  // namespace nvecd::similarity
