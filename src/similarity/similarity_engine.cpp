/**
 * @file similarity_engine.cpp
 * @brief Similarity engine implementation
 */

#include "similarity/similarity_engine.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <random>
#include <unordered_map>

#include "utils/error.h"
#include "utils/random_sampling.h"
#include "utils/structured_log.h"
#include "vectors/ann_index_factory.h"
#include "vectors/distance.h"

namespace nvecd::similarity {

namespace {

/// Ranks a (score, row) candidate ahead of another: higher score first, then
/// ascending item id, the order SimilarityResult::operator< defines. Used as the
/// heap comparator, so the heap top is the worst candidate kept.
struct CandidateRanksBefore {
  const std::vector<std::string>* ids;

  bool operator()(const std::pair<float, size_t>& lhs, const std::pair<float, size_t>& rhs) const {
    if (lhs.first != rhs.first) {
      return lhs.first > rhs.first;
    }
    return (*ids)[lhs.second] < (*ids)[rhs.second];
  }
};

/// Candidates fetched per requested result when a metadata filter may discard most of them.
constexpr int64_t kOversamplingFactor = 3;

/// RRF rank constant k: each list's row at rank r contributes (k + 1) / (k + r).
constexpr int kRrfRankConstant = 60;

/// Rows prefetched ahead of the flat scan cursor.
constexpr size_t kPrefetchAhead = 4;

utils::Unexpected<utils::Error> QueryNotFound(const std::string& item_id) {
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kVectorNotFound, "Query vector not found: " + item_id));
}

}  // namespace

SimilarityEngine::SimilarityEngine(events::EventStore* event_store, events::CoOccurrenceIndex* co_index,
                                   vectors::VectorStore* vector_store, const config::SimilarityConfig& config,
                                   const config::VectorsConfig& vectors_config, vectors::MetadataStore* metadata_store)
    : event_store_(event_store),
      co_index_(co_index),
      vector_store_(vector_store),
      metadata_store_(metadata_store),
      config_(config),
      distance_func_(vectors::GetDistanceFunc(vectors_config.distance_metric)),
      use_prenorm_(vectors::MetricFromString(vectors_config.distance_metric) == vectors::DistanceMetric::kCosine) {
  // Config load rejects unknown names; the fallback only guards a hand-built config.
  index_type_ = vectors::AnnIndexTypeFromString(config_.index_type).value_or(vectors::AnnIndexType::kFlat);

  vectors::AnnIndexOptions ann_options;
  ann_options.dimension = static_cast<uint32_t>(vectors_config.default_dimension);
  ann_options.distance_metric = vectors_config.distance_metric;
  ann_options.hnsw.m = config_.hnsw_m;
  ann_options.hnsw.ef_construction = config_.hnsw_ef_construction;
  ann_options.hnsw.ef_search = config_.hnsw_ef_search;
  ann_options.hnsw.max_elements = config_.hnsw_max_elements;
  ann_options.ivf.nlist = config_.ivf_nlist;
  ann_options.ivf.nprobe = config_.ivf_nprobe;
  ann_options.ivf.train_threshold = config_.ivf_train_threshold;
  ann_options.ivf.seal_threshold = config_.ivf_seal_threshold;

  // Every ANN implementation is built here, through the single construction
  // point, so a new one cannot reach production without being routed through it.
  ann_options_ = ann_options;
  ann_index_ = vectors::MakeAnnIndex(index_type_, ann_options);

  switch (index_type_) {
    case vectors::AnnIndexType::kFlat:
      break;  // brute-force search; no index object exists
    case vectors::AnnIndexType::kHnsw:
      utils::StructuredLog()
          .Event("hnsw_index_created")
          .Field("m", static_cast<int64_t>(config_.hnsw_m))
          .Field("ef_construction", static_cast<int64_t>(config_.hnsw_ef_construction))
          .Field("ef_search", static_cast<int64_t>(config_.hnsw_ef_search))
          .Info();
      break;
    case vectors::AnnIndexType::kIvf:
      utils::StructuredLog()
          .Event("ivf_index_created")
          .Field("nlist", static_cast<int64_t>(config_.ivf_nlist))
          .Field("nprobe", static_cast<int64_t>(config_.ivf_nprobe))
          .Field("train_threshold", static_cast<int64_t>(config_.ivf_train_threshold))
          .Field("seal_threshold", static_cast<int64_t>(config_.ivf_seal_threshold))
          .Info();
      break;
    case vectors::AnnIndexType::kCount:
      break;
  }

  // The ANN index above is provisionally sized to the configured
  // default_dimension. Record it so EnsureAnnDimension() can detect and correct
  // a mismatch against the dimension the VectorStore actually learns.
  if (ann_index_) {
    ann_dimension_ = static_cast<uint32_t>(vectors_config.default_dimension);
  }

  if (index_type_ == vectors::AnnIndexType::kIvf && ann_index_) {
    ivf_maintenance_thread_ = std::make_unique<std::thread>([this] { IvfMaintenanceLoop(); });
  }

  if (ann_index_) {
    // Runs under the store's exclusive lock, which excludes every replacement
    // of ann_index_, so the publication lock is not taken.
    vector_store_->SetRowReplaceObserver(
        [this](size_t compact_index, const float* old_row) { ann_index_->OnRowReplace(compact_index, old_row); });
  }
}

SimilarityEngine::~SimilarityEngine() {
  if (ann_index_) {
    vector_store_->SetRowReplaceObserver({});
  }
  StopIvfMaintenance();
  JoinTrainThread();
}

// ============================================================================
// Candidate admission and diversification
// ============================================================================

bool SimilarityEngine::Admits(const std::string& item_id, const SearchOptions& options, bool metadata_locked) const {
  if (options.excluded_ids.count(item_id) != 0) {
    return false;
  }
  if (options.filter.Empty() || metadata_store_ == nullptr) {
    return true;
  }
  return metadata_locked ? metadata_store_->MatchesLocked(item_id, options.filter)
                         : metadata_store_->Matches(item_id, options.filter);
}

bool SimilarityEngine::Filtering(const SearchOptions& options) const {
  return (!options.filter.Empty() && metadata_store_ != nullptr) || !options.excluded_ids.empty();
}

std::vector<size_t> SimilarityEngine::SelectCapped(const std::vector<SimilarityResult>& candidates, int top_k,
                                                   const vectors::FieldCap& cap) const {
  std::vector<size_t> kept;
  // One group per distinct value; equality is the filter's kEq rule.
  std::vector<std::pair<vectors::FilterCondition, int>> groups;
  // One metadata read lock for the whole selection instead of one per row.
  std::shared_lock<std::shared_mutex> metadata_lock;
  if (metadata_store_ != nullptr) {
    metadata_lock = metadata_store_->AcquireReadLock();
  }
  for (size_t idx = 0; idx < candidates.size() && static_cast<int>(kept.size()) < top_k; ++idx) {
    std::optional<vectors::MetadataValue> value;
    if (metadata_lock.owns_lock()) {
      value = metadata_store_->GetFieldLocked(candidates[idx].item_id, cap.field);
    }
    if (!value.has_value()) {
      kept.push_back(idx);
      continue;
    }
    auto group =
        std::find_if(groups.begin(), groups.end(), [&value](const auto& entry) { return entry.first.Match(*value); });
    if (group == groups.end()) {
      groups.push_back({vectors::FilterCondition{cap.field, vectors::FilterOp::kEq, *value, {}}, 1});
      kept.push_back(idx);
    } else if (group->second < cap.limit) {
      ++group->second;
      kept.push_back(idx);
    }
  }
  return kept;
}

utils::Expected<std::vector<SimilarityResult>, utils::Error> SimilarityEngine::RunSingleSource(
    int top_k, const SearchOptions& options, const CandidateFetch& fetch) const {
  if (!options.diversify.has_value()) {
    return fetch(top_k);
  }
  const auto max_fetch = static_cast<int64_t>(config_.max_top_k);
  int fetch_k = OversampledFetchCount(top_k);
  while (true) {
    auto candidates = fetch(fetch_k);
    if (!candidates) {
      return candidates;
    }
    const auto kept = SelectCapped(*candidates, top_k, *options.diversify);
    if (static_cast<int>(kept.size()) >= top_k || candidates->size() < static_cast<size_t>(fetch_k) ||
        fetch_k >= max_fetch) {
      std::vector<SimilarityResult> rows;
      rows.reserve(kept.size());
      for (size_t idx : kept) {
        rows.push_back(std::move((*candidates)[idx]));
      }
      return rows;
    }
    fetch_k = static_cast<int>(std::min<int64_t>(static_cast<int64_t>(fetch_k) * 2, max_fetch));
  }
}

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchSingleSource(int top_k,
                                                                                  const SearchOptions& options,
                                                                                  bool explain, ScoreSource source,
                                                                                  const CandidateFetch& fetch) const {
  auto rows = RunSingleSource(top_k, options, fetch);
  if (!rows) {
    return utils::MakeUnexpected(rows.error());
  }
  SearchResults out;
  if (explain) {
    // The lone source is taken at weight one, so its normalized score is the raw one.
    out.breakdown.resize(rows->size());
    for (size_t row_index = 0; row_index < rows->size(); ++row_index) {
      const float score = (*rows)[row_index].score;
      ScoreBreakdown& breakdown = out.breakdown[row_index];
      if (source == ScoreSource::kEvents) {
        breakdown.event_score = score;
        breakdown.event_norm = score;
        breakdown.event_weight = 1.0F;
      } else {
        breakdown.vector_score = score;
        breakdown.vector_norm = score;
        breakdown.vector_weight = 1.0F;
      }
    }
  }
  out.results = std::move(*rows);
  return out;
}

// ============================================================================
// Events-based Search
// ============================================================================

std::vector<SimilarityResult> SimilarityEngine::EventCandidates(const std::string& item_id, int top_k,
                                                                const SearchOptions& options) const {
  std::vector<SimilarityResult> results;
  const bool filtering = Filtering(options);
  const size_t neighbor_count = co_index_->GetPositiveNeighborCount(item_id);
  int fetch_k = top_k;
  while (true) {
    auto co_results = co_index_->GetSimilar(item_id, fetch_k, options.events_norm);
    results.clear();
    results.reserve(std::min(co_results.size(), static_cast<size_t>(top_k)));
    for (const auto& [candidate_id, score] : co_results) {
      if (!filtering || Admits(candidate_id, options)) {
        results.emplace_back(candidate_id, score);
        if (static_cast<int>(results.size()) >= top_k) {
          break;
        }
      }
    }
    if (!filtering || static_cast<int>(results.size()) >= top_k || co_results.size() < static_cast<size_t>(fetch_k) ||
        static_cast<size_t>(fetch_k) >= neighbor_count) {
      break;
    }
    const size_t doubled = static_cast<size_t>(fetch_k) * 2;
    fetch_k = static_cast<int>(
        std::min(neighbor_count, std::min(doubled, static_cast<size_t>(std::numeric_limits<int>::max()))));
  }

  return results;
}

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByIdEvents(const std::string& item_id, int top_k,
                                                                                const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }
  return SearchSingleSource(top_k, options, options.explain, ScoreSource::kEvents,
                            [&](int fetch_k) { return EventCandidates(item_id, fetch_k, options); });
}

// ============================================================================
// Vectors-based Search
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByIdVectors(const std::string& item_id, int top_k,
                                                                                 const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }

  auto snap = vector_store_->GetCompactSnapshot();
  if (snap.Empty()) {
    // Empty store: check if the query ID exists (it won't in an empty store)
    return QueryNotFound(item_id);
  }

  auto query_it = snap.id_to_idx->find(item_id);
  if (query_it == snap.id_to_idx->end()) {
    return QueryNotFound(item_id);
  }
  size_t query_idx = query_it->second;
  const float* query_ptr = snap.matrix + query_idx * snap.dim;
  float query_norm = snap.norms[query_idx];

  // Never acquire the ANN publication lock while holding a VectorStore
  // snapshot: writers publish in the opposite (ANN -> store) order.
  std::vector<float> query_copy(query_ptr, query_ptr + snap.dim);
  snap.lock.unlock();

  const QueryVector query{query_copy.data(), query_copy.size(), query_norm, &item_id};
  return SearchSingleSource(top_k, options, options.explain, ScoreSource::kVectors,
                            [&](int fetch_k) { return SearchByQuery(query, fetch_k, options); });
}

// ============================================================================
// Fusion Search
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByIdFusion(const std::string& item_id, int top_k,
                                                                                std::optional<bool> adaptive,
                                                                                const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }

  // Get results from both sources (request more to ensure good coverage).
  int fetch_k = OversampledFetchCount(top_k);

  auto event_results = EventCandidates(item_id, fetch_k, options);

  // Determine adaptive fusion weights. Maturity is derived from the
  // co-occurrence index directly (true neighbor count), NOT from the truncated
  // event_results list: a small top_k must not make a mature item look new and
  // suppress the vector weight. The neighbor count is independent of fetch_k.
  const auto [alpha, beta] =
      ResolveFusionWeights(adaptive, [&] { return co_index_->GetPositiveNeighborCount(item_id); });

  // Additive fusion: run the vector search over the FULL store (top-fetch_k) and
  // UNION it with the event/co-occurrence candidates. The two signals are
  // additive, not an intersection: restricting the vector search to event
  // neighbors (the old pre-filter) made it impossible for a content-similar
  // item that is not a co-occurrence neighbor to ever surface, silently
  // degrading results for popular items. Running the full vector search lets
  // each signal contribute its own candidates.
  SearchOptions source_options;
  source_options.filter = options.filter;
  source_options.excluded_ids = options.excluded_ids;
  auto vector_results = SearchByIdVectors(item_id, fetch_k, source_options);

  const bool has_event_candidates = !event_results.empty();
  const bool has_vector_candidates = vector_results && !vector_results->results.empty();

  // A typo / missing query ID has no candidates in the co-occurrence index and
  // fails the vector lookup. Report that typed not-found error rather than
  // silently returning an empty fusion response unlike vectors mode.
  if (!has_event_candidates && !has_vector_candidates && !vector_results) {
    return utils::MakeUnexpected(vector_results.error());
  }

  // A vectorless item is an expected cold-start case: event-only fusion is a
  // supported query mode, so logging it once per query would create a WARN
  // storm under normal traffic. Preserve warnings for genuine vector failures.
  if (!vector_results && vector_results.error().code() != utils::ErrorCode::kVectorNotFound) {
    utils::StructuredLog()
        .Event("fusion_source_failed")
        .Field("item_id", item_id)
        .Field("source", "vectors")
        .Field("error", vector_results.error().message())
        .Warn();
  }

  SearchResults fused =
      FuseCandidates(std::move(event_results),
                     has_vector_candidates ? std::move(vector_results->results) : std::vector<SimilarityResult>{},
                     alpha, beta, options.explain, options.fusion);

  return SelectFusionResults(std::move(fused), top_k, options);
}

int SimilarityEngine::OversampledFetchCount(int top_k) const {
  // Computed in int64_t and clamped to max_top_k so the product cannot overflow int.
  return static_cast<int>(std::min<int64_t>(static_cast<int64_t>(top_k) * kOversamplingFactor, config_.max_top_k));
}

SearchResults SimilarityEngine::SelectFusionResults(SearchResults fused, int top_k,
                                                    const SearchOptions& options) const {
  // Diversification picks from every fused candidate and never widens the
  // fetch: a wider fetch would move the normalization range and the scores.
  std::vector<size_t> kept;
  if (options.diversify.has_value()) {
    kept = SelectCapped(fused.results, top_k, *options.diversify);
  } else {
    const size_t count = std::min(fused.results.size(), static_cast<size_t>(top_k));
    kept.resize(count);
    std::iota(kept.begin(), kept.end(), size_t{0});
  }

  SearchResults out;
  out.results.reserve(kept.size());
  for (size_t idx : kept) {
    out.results.push_back(std::move(fused.results[idx]));
    if (options.explain) {
      out.breakdown.push_back(std::move(fused.breakdown[idx]));
    }
  }
  return out;
}

SearchResults SimilarityEngine::FuseCandidates(std::vector<SimilarityResult> event_results,
                                               std::vector<SimilarityResult> vector_results, float alpha, float beta,
                                               bool explain, FusionMethod method) {
  const bool has_event_candidates = !event_results.empty();
  const bool has_vector_candidates = !vector_results.empty();

  // Raw scores, captured before normalization rewrites them.
  std::unordered_map<std::string, ScoreBreakdown> parts;
  if (explain) {
    for (const auto& result : event_results) {
      parts[result.item_id].event_score = result.score;
    }
    for (const auto& result : vector_results) {
      parts[result.item_id].vector_score = result.score;
    }
  }

  // Min-max normalization or reciprocal ranks put the two sources on one scale
  // so they can be weighted against each other. A lone source has nothing to be
  // weighed against and keeps its own scale under either method, so min_score
  // cuts the same items in fusion as in the single-source query.
  const bool single_source = has_event_candidates != has_vector_candidates;
  if (!single_source) {
    const auto rescale = method == FusionMethod::kRrf ? ReciprocalRankScores : NormalizeScores;
    if (has_event_candidates) {
      rescale(event_results);
    }
    if (has_vector_candidates) {
      rescale(vector_results);
    }
  }

  // If one source has no candidates, its configured weight must not shrink the
  // surviving score, so the lone source is taken at weight one.
  float event_weight = has_event_candidates ? beta : 0.0F;
  float vector_weight = has_vector_candidates ? alpha : 0.0F;
  if (single_source) {
    event_weight = has_event_candidates ? 1.0F : 0.0F;
    vector_weight = has_vector_candidates ? 1.0F : 0.0F;
  } else if (const float contributing_weight = event_weight + vector_weight; contributing_weight > 0.0F) {
    event_weight /= contributing_weight;
    vector_weight /= contributing_weight;
  } else {
    return {};
  }

  // Merge scores with computed weights
  std::map<std::string, float> fusion_scores;
  for (const auto& result : event_results) {
    fusion_scores[result.item_id] += event_weight * result.score;
    if (explain) {
      parts[result.item_id].event_norm = result.score;
    }
  }
  for (const auto& result : vector_results) {
    fusion_scores[result.item_id] += vector_weight * result.score;
    if (explain) {
      parts[result.item_id].vector_norm = result.score;
    }
  }

  // Both sources already admitted every candidate, so every fused id is admitted.
  SearchResults out;
  out.results.reserve(fusion_scores.size());
  for (const auto& [fused_id, score] : fusion_scores) {
    out.results.emplace_back(fused_id, score);
  }
  std::sort(out.results.begin(), out.results.end());

  if (explain) {
    out.breakdown.reserve(out.results.size());
    for (const auto& result : out.results) {
      ScoreBreakdown& breakdown = parts[result.item_id];
      breakdown.event_weight = event_weight;
      breakdown.vector_weight = vector_weight;
      out.breakdown.push_back(std::move(breakdown));
    }
  }
  return out;
}

std::pair<float, float> SimilarityEngine::ResolveFusionWeights(std::optional<bool> adaptive,
                                                               const std::function<size_t()>& neighbor_count) const {
  if (adaptive.value_or(config_.adaptive_fusion)) {
    return ComputeAdaptiveWeights(neighbor_count());
  }
  return {static_cast<float>(config_.fusion_alpha), static_cast<float>(config_.fusion_beta)};
}

std::pair<float, float> SimilarityEngine::ComputeAdaptiveWeights(size_t neighbor_count) const {
  auto threshold = static_cast<double>(config_.adaptive_maturity_threshold);
  double ratio = std::min(1.0, static_cast<double>(neighbor_count) / threshold);

  // New items (ratio near 0) -> alpha near max (vectors weighted more)
  // Mature items (ratio near 1) -> alpha near min (events weighted more)
  auto alpha = static_cast<float>(config_.adaptive_max_alpha -
                                  ratio * (config_.adaptive_max_alpha - config_.adaptive_min_alpha));
  float beta = 1.0F - alpha;

  return {alpha, beta};
}

// ============================================================================
// Vector Query Search (SIMV)
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByVector(const std::vector<float>& query_vector,
                                                                              int top_k, const SearchOptions& options) {
  if (auto valid = ValidateTopK(top_k); !valid) {
    return utils::MakeUnexpected(valid.error());
  }

  if (query_vector.empty()) {
    auto error = utils::MakeError(utils::ErrorCode::kInvalidArgument, "Query vector cannot be empty");
    return utils::MakeUnexpected(error);
  }
  if (!std::all_of(query_vector.begin(), query_vector.end(),
                   [](float component) { return std::isfinite(component); })) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInvalidArgument, "Query vector components must be finite"));
  }

  // Fast rejection for the common case. This reads the store's dimension
  // outside the consistency window of the scan that follows, so it is an error
  // message, not the guarantee: a store that is transiently empty reports 0 and
  // lets any length through here. Both scan paths below re-establish dimension
  // agreement against the data they actually dereference.
  size_t expected_dim = vector_store_->GetDimension();
  if (expected_dim > 0 && query_vector.size() != expected_dim) {
    auto error = utils::MakeError(utils::ErrorCode::kVectorDimensionMismatch,
                                  "Query vector dimension mismatch: expected " + std::to_string(expected_dim) +
                                      ", got " + std::to_string(query_vector.size()));
    return utils::MakeUnexpected(error);
  }

  // Compute query norm using SIMD
  float query_norm = vectors::simd::GetOptimalImpl().l2_norm(query_vector.data(), query_vector.size());
  if (!std::isfinite(query_norm) || (use_prenorm_ && query_norm <= 0.0F)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInvalidArgument, "Query vector norm must be finite and non-zero"));
  }

  const QueryVector query{query_vector.data(), query_vector.size(), query_norm, nullptr};
  return SearchSingleSource(top_k, options, options.explain, ScoreSource::kVectors,
                            [&](int fetch_k) { return SearchByQuery(query, fetch_k, options); });
}

utils::Expected<std::vector<SimilarityResult>, utils::Error> SimilarityEngine::SearchByQuery(
    const QueryVector& query, int top_k, const SearchOptions& options) {
  // The initial fetch is computed in int64_t and clamped to max_top_k so it
  // cannot overflow int even if a large top_k slips through. Exclusions alone
  // can displace at most |excluded_ids| candidates.
  const bool has_filter = !options.filter.Empty() && metadata_store_ != nullptr;
  const bool filtering = Filtering(options);
  int64_t initial_fetch = top_k;
  if (has_filter) {
    initial_fetch = static_cast<int64_t>(top_k) * kOversamplingFactor;
  } else if (filtering) {
    initial_fetch = static_cast<int64_t>(top_k) + static_cast<int64_t>(options.excluded_ids.size());
  }
  const int fetch_k = static_cast<int>(std::min<int64_t>(initial_fetch, config_.max_top_k));

  // ANN accelerated path (HNSW or IVF). One store snapshot serves the search and
  // the label->ID mapping. The index reads rows through it, so the index is used
  // only when it mirrors exactly this generation; checked before searching, since
  // a moved matrix may not even hold the rows the index refers to.
  // Lock order: publication mutex, then store snapshot, then the index's own lock.
  std::shared_lock publication_lock(ann_publication_mutex_);
  // query.dim is the width the ANN kernels would read the query at, and
  // ann_dimension_ is published under this same lock, so the comparison holds
  // for the whole Search below. A disagreeing query falls through to the flat
  // path, which decides against the corpus it scans (the ANN index may simply
  // be stale relative to the store).
  if (ann_index_ && IsAnnIndexReady() && query.dim == ann_dimension_) {
    auto ann_snap = vector_store_->GetCompactSnapshot();
    if (ann_snap.Empty()) {
      return std::vector<SimilarityResult>{};
    }
    if (ann_snap.generation == ann_generation_.load(std::memory_order_acquire)) {
      const vectors::RowView rows = ann_snap.Rows();
      // A filter or exclusion set can discard ANN candidates, so grow fetch_k
      // until top_k admitted results are gathered or the index is exhausted.
      // Otherwise a single fetch suffices and re-fetching would only multiply
      // ANN cost.
      std::vector<SimilarityResult> results;
      // An excluded item can occupy one of the fetched slots.
      uint32_t current_fetch = static_cast<uint32_t>(fetch_k) + (query.excluded_id != nullptr ? 1U : 0U);
      while (true) {
        auto ann_results = ann_index_->Search(query.data, current_fetch, rows);
        results.clear();
        results.reserve(ann_results.size());
        for (const auto& [compact_idx, score] : ann_results) {
          if (compact_idx >= ann_snap.count || ann_snap.IsDeleted(compact_idx)) {
            continue;
          }
          const std::string& cand_id = (*ann_snap.idx_to_id)[compact_idx];
          if (query.excluded_id != nullptr && cand_id == *query.excluded_id) {
            continue;
          }
          if (!Admits(cand_id, options)) {
            continue;
          }
          results.emplace_back(cand_id, score);
          if (static_cast<int>(results.size()) >= top_k) {
            break;
          }
        }
        const bool grow = filtering && static_cast<int>(results.size()) < top_k && current_fetch < ann_snap.count &&
                          ann_results.size() >= current_fetch;
        if (!grow) {
          break;
        }
        current_fetch *= 2;
      }
      std::sort(results.begin(), results.end());
      return results;
    }
  }
  publication_lock.unlock();

  // Flat scan: hold one snapshot (read lock) for the whole scan.
  auto snap = vector_store_->GetCompactSnapshot();
  const float* query_ptr = query.data;
  float query_norm = query.norm;
  size_t excluded_idx = std::numeric_limits<size_t>::max();
  if (query.excluded_id != nullptr) {
    // The caller's snapshot was released before publication, so re-resolve the
    // query by ID inside the snapshot being scanned.
    if (snap.Empty()) {
      return QueryNotFound(*query.excluded_id);
    }
    const auto query_it = snap.id_to_idx->find(*query.excluded_id);
    if (query_it == snap.id_to_idx->end()) {
      return QueryNotFound(*query.excluded_id);
    }
    excluded_idx = query_it->second;
    query_ptr = snap.matrix + excluded_idx * snap.dim;
    query_norm = snap.norms[excluded_idx];
  } else {
    if (snap.Empty()) {
      return std::vector<SimilarityResult>{};
    }
    // The scan strides the matrix at snap.dim and reads the query at the same
    // width, so agreement is established here, from the snapshot being scanned
    // and under the read lock it holds. A concurrent Clear/SetVector cannot move
    // the dimension between this check and the dereferences below.
    if (query.dim != snap.dim) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kVectorDimensionMismatch, "Query vector dimension mismatch: expected " +
                                                                           std::to_string(snap.dim) + ", got " +
                                                                           std::to_string(query.dim)));
    }
  }

  // Bounded min-heap: track top-k (score, index) pairs without string allocation
  using ScoreIdx = std::pair<float, size_t>;
  const CandidateRanksBefore cmp{snap.idx_to_id};
  std::priority_queue<ScoreIdx, std::vector<ScoreIdx>, CandidateRanksBefore> min_heap(cmp);

  // One metadata read lock for the whole scan instead of one per row.
  std::shared_lock<std::shared_mutex> metadata_lock;
  if (has_filter) {
    metadata_lock = metadata_store_->AcquireReadLock();
  }

  auto push_candidate = [&](size_t idx) {
    if (idx == excluded_idx || snap.IsDeleted(idx)) {
      return;
    }
    if (filtering && !Admits((*snap.idx_to_id)[idx], options, has_filter)) {
      return;
    }
    float score;
    if (use_prenorm_) {
      score = vectors::CosineSimilarityPreNorm(query_ptr, snap.matrix + idx * snap.dim, snap.dim, query_norm,
                                               snap.norms[idx]);
    } else {
      score = distance_func_(query_ptr, snap.matrix + idx * snap.dim, static_cast<uint32_t>(snap.dim));
    }
    if (static_cast<int>(min_heap.size()) < top_k) {
      min_heap.push({score, idx});
    } else if (cmp(ScoreIdx{score, idx}, min_heap.top())) {
      min_heap.pop();
      min_heap.push({score, idx});
    }
  };

  // A filter is applied per row, so sampling first would leave a sparse filter
  // too few survivors to fill top_k; a filtered query scans every row instead.
  // The threshold counts live rows: tombstoned slots must not tip an
  // otherwise exact corpus into sampling.
  const bool use_sampling = !has_filter && config_.sample_size > 0 && snap.active_count > config_.sample_size * 2;
  if (use_sampling) {
    // Draw slots in proportion to the tombstone share so the sample holds about
    // sample_size live rows.
    const size_t draw =
        std::min(snap.count, (config_.sample_size * snap.count + snap.active_count - 1) / snap.active_count);
    for (size_t idx : SampleIndices(snap.count, draw)) {
      push_candidate(idx);
    }
  } else {
    for (size_t idx = 0; idx < snap.count; ++idx) {
      // Prefetch upcoming vector data to hide memory latency
      if (idx + kPrefetchAhead < snap.count) {
        __builtin_prefetch(snap.matrix + (idx + kPrefetchAhead) * snap.dim, 0, 0);
      }
      push_candidate(idx);
    }
  }

  // Convert heap to sorted results (only top-k strings allocated)
  std::vector<SimilarityResult> results;
  results.reserve(min_heap.size());
  while (!min_heap.empty()) {
    auto [s, i] = min_heap.top();
    min_heap.pop();
    results.emplace_back((*snap.idx_to_id)[i], s);
  }
  std::sort(results.begin(), results.end());  // SimilarityResult sorts by score desc
  return results;
}

// ============================================================================
// Sampling
// ============================================================================

std::vector<size_t> SimilarityEngine::SampleIndices(size_t total, size_t sample_size) const {
  thread_local std::mt19937 rng(std::random_device{}());
  return utils::SampleIndices(total, sample_size, rng);
}

// ============================================================================
// Helper Methods
// ============================================================================

utils::Expected<void, utils::Error> SimilarityEngine::ValidateTopK(int top_k) const {
  if (top_k <= 0) {
    auto error = utils::MakeError(utils::ErrorCode::kCommandInvalidTopK, "top_k must be positive");
    return utils::MakeUnexpected(error);
  }

  if (top_k > static_cast<int>(config_.max_top_k)) {
    auto error = utils::MakeError(utils::ErrorCode::kCommandInvalidTopK,
                                  "top_k exceeds maximum allowed: " + std::to_string(config_.max_top_k));
    return utils::MakeUnexpected(error);
  }

  return {};
}

void SimilarityEngine::NormalizeScores(std::vector<SimilarityResult>& results) {
  // Clamp a raw similarity score into the [0, 1] fusion range. Cosine/dot/L2
  // scores produced upstream are already similarity-like (higher = closer) and
  // typically land in [0, 1], so clamping preserves absolute confidence: a
  // strongly-similar candidate (0.99) and a weak one (0.3) are NOT flattened to
  // the same value the way a fixed 0.5 fallback would do.
  auto clamp01 = [](float v) { return std::max(0.0F, std::min(1.0F, v)); };

  if (results.size() <= 1) {
    // Single result (or empty): there is nothing to spread, so preserve the
    // real similarity clamped to [0, 1] instead of discarding it as 0.5.
    for (auto& result : results) {
      result.score = clamp01(result.score);
    }
    return;
  }

  // Find min and max scores
  float min_score = results[0].score;
  float max_score = results[0].score;

  for (const auto& result : results) {
    min_score = std::min(min_score, result.score);
    max_score = std::max(max_score, result.score);
  }

  // Min-max normalization spreads the relative ranking across [0, 1]. It is
  // intentionally relative: it reflects how each candidate compares to the
  // others in this source, which is what the weighted fusion sum consumes.
  float range = max_score - min_score;
  constexpr float kMinRange = 1e-4F;
  if (range < kMinRange) {
    // All scores are effectively equal: min-max is undefined (range ~ 0).
    // Preserve the shared absolute confidence (clamped) rather than collapsing
    // every candidate to 0.5, so a cluster of high-similarity items keeps its
    // weight in fusion and a cluster of weak matches stays weak.
    for (auto& result : results) {
      result.score = clamp01(result.score);
    }
    return;
  }

  for (auto& result : results) {
    result.score = (result.score - min_score) / range;
  }
}

void SimilarityEngine::ReciprocalRankScores(std::vector<SimilarityResult>& results) {
  assert(std::is_sorted(results.begin(), results.end(), [](const SimilarityResult& lhs, const SimilarityResult& rhs) {
    return lhs.score > rhs.score;
  }));
  size_t rank = 1;
  float previous_score = 0.0F;
  for (size_t index = 0; index < results.size(); ++index) {
    // A row below the previous score ranks after every row above it; an equal score keeps the shared rank.
    if (index > 0 && results[index].score < previous_score) {
      rank = index + 1;
    }
    previous_score = results[index].score;
    results[index].score = static_cast<float>(static_cast<double>(kRrfRankConstant + 1) /
                                              (static_cast<double>(kRrfRankConstant) + static_cast<double>(rank)));
  }
}

}  // namespace nvecd::similarity
