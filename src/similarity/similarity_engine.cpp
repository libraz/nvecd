/**
 * @file similarity_engine.cpp
 * @brief Similarity engine implementation
 */

#include "similarity/similarity_engine.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <random>
#include <unordered_map>

#include "similarity/seed_selection.h"
#include "utils/error.h"
#include "utils/random_sampling.h"
#include "utils/structured_log.h"
#include "vectors/ann_index_factory.h"
#include "vectors/distance.h"
#include "vectors/ivf_ann_adapter.h"
#include "vectors/ivf_index.h"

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

/// Rows prefetched ahead of the flat scan cursor.
constexpr size_t kPrefetchAhead = 4;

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
  for (size_t seed_index = 0; seed_index < seeds.size(); ++seed_index) {
    const auto found = snap.id_to_idx->find(seeds[seed_index].item_id);
    if (found == snap.id_to_idx->end() || snap.IsDeleted(found->second)) {
      continue;
    }
    stored_seeds.push_back({seed_index, found->second});
    available_weight += seeds[seed_index].weight;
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
  if (stored_seeds.empty() || !std::isfinite(available_weight) || available_weight <= 0.0) {
    return query;
  }

  std::vector<double> centroid(snap.dim, 0.0);
  for (const auto& stored : stored_seeds) {
    const auto& seed = seeds[stored.seed_index];
    const double weight = seed.weight / available_weight;
    const float* row = snap.matrix + stored.vector_index * snap.dim;
    const float row_norm = snap.norms[stored.vector_index];
    if (normalize_rows && (!std::isfinite(row_norm) || row_norm <= 0.0F)) {
      return query;
    }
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

/// Converts a double result score to the row's float; order is decided on the double, so a score
/// beyond float range reports float max.
float SaturatedRowScore(double score) {
  constexpr double kMaxRowScore = std::numeric_limits<float>::max();
  return score > kMaxRowScore ? std::numeric_limits<float>::max() : static_cast<float>(score);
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
      use_prenorm_(vectors_config.distance_metric.empty() || vectors_config.distance_metric == "cosine") {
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
  ann_options.vector_store = vector_store;

  // Every ANN implementation is built here, through the single construction
  // point, so a new one cannot reach production without being routed through it.
  // The engine compacts HNSW aside (MaybeCompactHnsw) so a search never waits
  // on an in-index compaction while the publication lock is held.
  ann_options.hnsw.auto_compact = false;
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
}

void SimilarityEngine::EnsureAnnDimension() {
  if (ann_dimension_bound_ || !ann_index_) {
    return;
  }
  auto real_dim = static_cast<uint32_t>(vector_store_->GetDimension());
  if (real_dim == 0) {
    return;  // No vector stored yet; nothing to bind to.
  }
  if (real_dim != ann_dimension_) {
    // Rebind the still-empty index to the real dimension: an empty replacement
    // resets the index and adopts the new dimension without inserting.
    ReplaceAnnContents(nullptr, 0, real_dim, nullptr);
    ann_dimension_ = real_dim;
  }
  ann_dimension_bound_ = true;
}

void SimilarityEngine::ReplaceAnnContents(const float* matrix, uint32_t count, uint32_t dimension,
                                          const std::vector<bool>* deleted) {
  // The one place ANN contents are replaced wholesale. The adapters hold no
  // train-threshold or tombstone policy of their own: rows flagged in @p deleted
  // are left out, and an IVF index comes back untrained for the background
  // trainer to gate on ivf_train_threshold.
  ann_index_->Rebuild(matrix, count, dimension, deleted);
}

void SimilarityEngine::RebuildAnnFromStore() {
  if (!ann_index_) {
    return;  // flat: nothing to rebuild
  }
  JoinTrainThread();
  if (index_type_ == vectors::AnnIndexType::kHnsw && RebuildHnswAside()) {
    return;
  }
  {
    std::unique_lock publication_lock(ann_publication_mutex_);
    // A rebuild drops the trained layout and both write tiers. Excluding a seal
    // in flight keeps it from committing assignments made against the layout this
    // call is about to replace.
    std::lock_guard seal_lock(ivf_seal_mutex_);
    // Hold one store snapshot for both the index build and the generation
    // publication. A search can therefore observe either the old pair or the
    // complete new pair, never old ANN labels mapped through a new ID layout.
    auto snap = vector_store_->GetCompactSnapshot();
    const auto dim = static_cast<uint32_t>(snap.dim);
    const auto count = static_cast<uint32_t>(snap.count);
    ReplaceAnnContents(snap.matrix, count, dim == 0 ? ann_dimension_ : dim, snap.deleted);
    ann_rebuild_count_.fetch_add(1, std::memory_order_relaxed);
    ann_generation_.store(snap.generation, std::memory_order_release);
    if (dim == 0) {
      ann_dimension_bound_ = false;
      return;
    }
    ann_dimension_ = dim;
    ann_dimension_bound_ = true;

    utils::StructuredLog()
        .Event("ann_index_rebuilt_from_store")
        .Field("index_type", config_.index_type)
        .Field("count", static_cast<uint64_t>(count))
        .Field("dimension", static_cast<uint64_t>(dim))
        .Info();
  }

  // The rebuild leaves an IVF index untrained with its live rows buffered.
  // Training takes its own store snapshot, so it starts only once the locks
  // above are released.
  MaybeTrainIvfIndex();
}

bool SimilarityEngine::RebuildHnswAside() {
  constexpr int kAsideRebuildAttempts = 3;
  for (int attempt = 0; attempt < kAsideRebuildAttempts; ++attempt) {
    std::vector<float> matrix;
    std::vector<bool> deleted;
    uint64_t generation = 0;
    uint32_t count = 0;
    uint32_t dim = 0;
    {
      auto snap = vector_store_->GetCompactSnapshot();
      if (snap.Empty()) {
        return false;
      }
      generation = snap.generation;
      count = static_cast<uint32_t>(snap.count);
      dim = static_cast<uint32_t>(snap.dim);
      matrix.assign(snap.matrix, snap.matrix + static_cast<size_t>(count) * dim);
      if (snap.deleted != nullptr) {
        deleted = *snap.deleted;
      }
    }

    auto replacement = vectors::MakeAnnIndex(index_type_, ann_options_);
    replacement->Rebuild(matrix.data(), count, dim, &deleted);

    std::unique_lock publication_lock(ann_publication_mutex_);
    auto snap = vector_store_->GetCompactSnapshot();
    if (snap.generation != generation) {
      continue;  // the store moved during the build; the copy is stale
    }
    ann_index_ = std::move(replacement);
    ann_rebuild_count_.fetch_add(1, std::memory_order_relaxed);
    ann_generation_.store(generation, std::memory_order_release);
    ann_dimension_ = dim;
    ann_dimension_bound_ = true;

    utils::StructuredLog()
        .Event("ann_index_rebuilt_from_store")
        .Field("index_type", config_.index_type)
        .Field("count", static_cast<uint64_t>(count))
        .Field("dimension", static_cast<uint64_t>(dim))
        .Info();
    return true;
  }
  return false;
}

void SimilarityEngine::MaybeCompactHnsw() {
  if (index_type_ != vectors::AnnIndexType::kHnsw || !ann_index_) {
    return;
  }
  {
    std::shared_lock publication_lock(ann_publication_mutex_);
    if (!static_cast<const vectors::HnswIndex*>(ann_index_.get())->NeedsCompaction()) {
      return;
    }
  }
  RebuildAnnFromStore();
}

SimilarityEngine::~SimilarityEngine() {
  StopIvfMaintenance();
  JoinTrainThread();
}

void SimilarityEngine::JoinTrainThread() {
  // Take the handle out under the lock so concurrent callers (rebuilds from
  // several writers, the destructor) never join the same thread twice.
  std::unique_ptr<std::thread> thread;
  {
    std::lock_guard lock(ivf_train_thread_mutex_);
    thread = std::move(ivf_train_thread_);
  }
  if (thread && thread->joinable()) {
    thread->join();
  }
}

// ============================================================================
// Candidate admission and diversification
// ============================================================================

namespace {

/// Breakdown of a row whose score came from one source taken at weight one.
ScoreBreakdown SingleSourceBreakdown(float score, bool from_events) {
  ScoreBreakdown breakdown;
  if (from_events) {
    breakdown.event_score = score;
    breakdown.event_norm = score;
    breakdown.event_weight = 1.0F;
  } else {
    breakdown.vector_score = score;
    breakdown.vector_norm = score;
    breakdown.vector_weight = 1.0F;
  }
  return breakdown;
}

SearchResults FinishSingleSource(std::vector<SimilarityResult> rows, bool explain, bool from_events) {
  SearchResults out;
  if (explain) {
    out.breakdown.reserve(rows.size());
    for (const auto& row : rows) {
      out.breakdown.push_back(SingleSourceBreakdown(row.score, from_events));
    }
  }
  out.results = std::move(rows);
  return out;
}

}  // namespace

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
  for (size_t idx = 0; idx < candidates.size() && static_cast<int>(kept.size()) < top_k; ++idx) {
    std::optional<vectors::MetadataValue> value;
    if (metadata_store_ != nullptr) {
      value = metadata_store_->GetField(candidates[idx].item_id, cap.field);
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
  auto fetch_k = static_cast<int>(std::min<int64_t>(static_cast<int64_t>(top_k) * kOversamplingFactor, max_fetch));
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

// ============================================================================
// Events-based Search
// ============================================================================

utils::Expected<std::vector<SimilarityResult>, utils::Error> SimilarityEngine::EventCandidates(
    const std::string& item_id, int top_k, const SearchOptions& options) const {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }

  std::vector<SimilarityResult> results;
  const bool filtering = Filtering(options);
  const size_t neighbor_count = co_index_->GetPositiveNeighborCount(item_id);
  int fetch_k = validated_top_k.value();
  while (true) {
    auto co_results = co_index_->GetSimilar(item_id, fetch_k);
    results.clear();
    results.reserve(std::min(co_results.size(), static_cast<size_t>(validated_top_k.value())));
    for (const auto& [candidate_id, score] : co_results) {
      if (!filtering || Admits(candidate_id, options)) {
        results.emplace_back(candidate_id, score);
        if (static_cast<int>(results.size()) >= validated_top_k.value()) {
          break;
        }
      }
    }
    if (!filtering || static_cast<int>(results.size()) >= validated_top_k.value() ||
        co_results.size() < static_cast<size_t>(fetch_k) || static_cast<size_t>(fetch_k) >= neighbor_count) {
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
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }
  auto rows = RunSingleSource(validated_top_k.value(), options,
                              [&](int fetch_k) { return EventCandidates(item_id, fetch_k, options); });
  if (!rows) {
    return utils::MakeUnexpected(rows.error());
  }
  return FinishSingleSource(std::move(*rows), options.explain, true);
}

// ============================================================================
// Vectors-based Search
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByIdVectors(const std::string& item_id, int top_k,
                                                                                 const SearchOptions& options) {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }

  auto snap = vector_store_->GetCompactSnapshot();
  if (snap.Empty()) {
    // Empty store: check if the query ID exists (it won't in an empty store)
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kVectorNotFound, "Query vector not found: " + item_id));
  }

  auto query_it = snap.id_to_idx->find(item_id);
  if (query_it == snap.id_to_idx->end()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kVectorNotFound, "Query vector not found: " + item_id));
  }
  size_t query_idx = query_it->second;
  const float* query_ptr = snap.matrix + query_idx * snap.dim;
  float query_norm = snap.norms[query_idx];

  // Never acquire the ANN publication lock while holding a VectorStore
  // snapshot: writers publish in the opposite (ANN -> store) order.
  std::vector<float> query_copy(query_ptr, query_ptr + snap.dim);
  snap.lock.unlock();

  const QueryVector query{query_copy.data(), query_copy.size(), query_norm, &item_id};
  auto rows = RunSingleSource(validated_top_k.value(), options,
                              [&](int fetch_k) { return SearchByQuery(query, fetch_k, options); });
  if (!rows) {
    return utils::MakeUnexpected(rows.error());
  }
  return FinishSingleSource(std::move(*rows), options.explain, false);
}

// ============================================================================
// Fusion Search
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByIdFusion(const std::string& item_id, int top_k,
                                                                                std::optional<bool> adaptive,
                                                                                const SearchOptions& options) {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }

  // Get results from both sources (request more to ensure good coverage).
  // The oversampling product is computed in int64_t and clamped to max_top_k so
  // it cannot overflow int even if a large top_k slips through.
  int fetch_k = FusionFetchCount(validated_top_k.value());

  auto event_results = EventCandidates(item_id, fetch_k, options);

  // Determine adaptive fusion weights. Maturity is derived from the
  // co-occurrence index directly (true neighbor count), NOT from the truncated
  // event_results list: a small top_k must not make a mature item look new and
  // suppress the vector weight. The neighbor count is independent of fetch_k.
  bool use_adaptive = adaptive.value_or(config_.adaptive_fusion);
  float alpha;
  float beta;
  if (use_adaptive) {
    size_t neighbor_count = co_index_->GetPositiveNeighborCount(item_id);
    std::tie(alpha, beta) = ComputeAdaptiveWeights(neighbor_count);
  } else {
    alpha = static_cast<float>(config_.fusion_alpha);
    beta = static_cast<float>(config_.fusion_beta);
  }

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

  const bool has_event_candidates = event_results && !event_results->empty();
  const bool has_vector_candidates = vector_results && !vector_results->results.empty();

  // A typo / missing query ID has no candidates in the co-occurrence index and
  // fails the vector lookup. Report that typed not-found error rather than
  // silently returning an empty fusion response unlike vectors mode.
  if (!has_event_candidates && !has_vector_candidates && !vector_results) {
    return utils::MakeUnexpected(vector_results.error());
  }

  // If both sources actually failed for another reason, preserve the aggregate
  // failure. Empty-but-valid sources remain a valid empty fusion response.
  if (!event_results && !vector_results) {
    auto error = utils::MakeError(utils::ErrorCode::kSimilaritySearchFailed,
                                  "Both event and vector searches failed for ID: " + item_id);
    return utils::MakeUnexpected(error);
  }

  // Only one source failed: the fusion can still proceed on the surviving
  // signal, but the failure must not be swallowed silently. Emit a warning so
  // operators can see that the result is single-source (and thus weighted only
  // by one side) rather than a true fusion.
  if (!event_results) {
    utils::StructuredLog()
        .Event("fusion_source_failed")
        .Field("item_id", item_id)
        .Field("source", "events")
        .Field("error", event_results.error().message())
        .Warn();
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
      FuseCandidates(has_event_candidates ? std::move(*event_results) : std::vector<SimilarityResult>{},
                     has_vector_candidates ? std::move(vector_results->results) : std::vector<SimilarityResult>{},
                     alpha, beta, options.explain);

  return SelectFusionResults(std::move(fused), validated_top_k.value(), options);
}

int SimilarityEngine::FusionFetchCount(int top_k) const {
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
                                               bool explain) {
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

  // Min-max normalization puts the two sources on one scale so they can be
  // weighted against each other. A lone source has nothing to be weighed
  // against and keeps its own scale, so min_score cuts the same items in fusion
  // as in the single-source query.
  const bool single_source = has_event_candidates != has_vector_candidates;
  if (!single_source) {
    if (has_event_candidates) {
      NormalizeScores(event_results);
    }
    if (has_vector_candidates) {
      NormalizeScores(vector_results);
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

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByContext(const std::string& ctx, int top_k,
                                                                               const ContextQuery& query,
                                                                               const SearchOptions& options) {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }

  const auto context_events = event_store_->GetEvents(ctx);
  const auto seeds = SelectSeeds(context_events, query.half_life_sec, query.max_seeds);
  if (seeds.empty()) {
    return SearchResults{};
  }

  SearchOptions rec_options = options;
  if (query.exclude_seen) {
    for (const auto& event : context_events) {
      rec_options.excluded_ids.insert(event.item_id);
    }
  }

  const bool use_events = query.mode != RecMode::kVectors;
  const bool use_vectors = query.mode != RecMode::kEvents;
  events::WeightedNeighborSums weighted_events;
  std::vector<SimilarityResult> event_rows;
  if (use_events) {
    weighted_events = co_index_->GetWeightedNeighborSums(seeds, options.explain);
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
  }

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
    auto rows = RunSingleSource(validated_top_k.value(), rec_options, [&](int fetch_k) {
      const size_t count = std::min(event_rows.size(), static_cast<size_t>(fetch_k));
      return std::vector<SimilarityResult>(event_rows.begin(), event_rows.begin() + count);
    });
    if (!rows) {
      return utils::MakeUnexpected(rows.error());
    }
    auto results = FinishSingleSource(std::move(*rows), options.explain, true);
    add_seed_explanations(results);
    return results;
  }

  if (query.mode == RecMode::kVectors) {
    if (!context_vector.available) {
      return SearchResults{};
    }
    const QueryVector vector_query{context_vector.data.data(), context_vector.dim, context_vector.norm,
                                   query_excluded_id};
    auto rows = RunSingleSource(validated_top_k.value(), rec_options,
                                [&](int fetch_k) { return SearchByQuery(vector_query, fetch_k, vector_options); });
    if (!rows) {
      if (rows.error().code() == utils::ErrorCode::kVectorNotFound) {
        return SearchResults{};
      }
      return utils::MakeUnexpected(rows.error());
    }
    return FinishSingleSource(std::move(*rows), options.explain, false);
  }

  std::vector<SimilarityResult> vector_rows;
  const int fusion_fetch_count = FusionFetchCount(validated_top_k.value());
  if (context_vector.available) {
    const QueryVector vector_query{context_vector.data.data(), context_vector.dim, context_vector.norm,
                                   query_excluded_id};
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

  float alpha = static_cast<float>(config_.fusion_alpha);
  float beta = static_cast<float>(config_.fusion_beta);
  if (query.adaptive.value_or(config_.adaptive_fusion)) {
    double weighted_neighbor_count = 0.0;
    for (const auto& seed : seeds) {
      weighted_neighbor_count += seed.weight * static_cast<double>(co_index_->GetPositiveNeighborCount(seed.item_id));
    }
    const double rounded_count = std::round(weighted_neighbor_count);
    const size_t neighbor_count = rounded_count >= static_cast<double>(std::numeric_limits<size_t>::max())
                                      ? std::numeric_limits<size_t>::max()
                                      : static_cast<size_t>(rounded_count);
    std::tie(alpha, beta) = ComputeAdaptiveWeights(neighbor_count);
  }

  auto fused = FuseCandidates(std::move(event_candidates), std::move(vector_rows), alpha, beta, options.explain);
  auto results = SelectFusionResults(std::move(fused), validated_top_k.value(), options);
  add_seed_explanations(results);
  return results;
}

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByPopularity(int top_k,
                                                                                  const SearchOptions& options) {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
  }

  const size_t item_count = co_index_->GetItemScoreCount();
  auto rows = RunSingleSource(validated_top_k.value(), options, [&](int fetch_k) {
    std::vector<SimilarityResult> admitted;
    if (item_count == 0) {
      return admitted;
    }

    size_t current_fetch = std::min(static_cast<size_t>(fetch_k), item_count);
    while (current_fetch > 0) {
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
  if (!rows) {
    return utils::MakeUnexpected(rows.error());
  }
  return FinishSingleSource(std::move(*rows), false, false);
}

// ============================================================================
// Vector Query Search (SIMV)
// ============================================================================

utils::Expected<SearchResults, utils::Error> SimilarityEngine::SearchByVector(const std::vector<float>& query_vector,
                                                                              int top_k, const SearchOptions& options) {
  auto validated_top_k = ValidateTopK(top_k);
  if (!validated_top_k) {
    return utils::MakeUnexpected(validated_top_k.error());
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
  auto rows = RunSingleSource(validated_top_k.value(), options,
                              [&](int fetch_k) { return SearchByQuery(query, fetch_k, options); });
  if (!rows) {
    return utils::MakeUnexpected(rows.error());
  }
  return FinishSingleSource(std::move(*rows), options.explain, false);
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

  // ANN accelerated path (HNSW or IVF). Keep the ANN generation stable while
  // searching, then compare it with the store snapshot used for label->ID
  // mapping. Direct VectorStore mutations can still advance the store while
  // this shared lock is held; a mismatch falls back to a fresh flat snapshot.
  bool ann_mapping_stale = false;
  std::shared_lock publication_lock(ann_publication_mutex_);
  // query.dim is the width the ANN kernels would read the query at, and
  // ann_dimension_ is published under this same lock, so the comparison holds
  // for the whole Search below. A disagreeing query falls through to the flat
  // path, which decides against the corpus it scans (the ANN index may simply
  // be stale relative to the store).
  if (ann_index_ && IsAnnIndexReady() && query.dim == ann_dimension_) {
    // A filter or exclusion set can discard ANN candidates, so grow fetch_k
    // until top_k admitted results are gathered or the index is exhausted.
    // Otherwise a single fetch suffices and re-fetching would only multiply ANN
    // cost.
    //
    // IMPORTANT: ann_index_->Search() acquires its own CompactSnapshot
    // internally, so it must run with NO snapshot held here, otherwise the
    // second shared_lock deadlocks against a waiting writer (e.g. IVF training).
    // We therefore call Search without a lock, then take a short-lived snapshot
    // purely to map result indices to IDs, releasing it before the next Search.
    std::vector<SimilarityResult> results;
    // An excluded item can occupy one of the fetched slots.
    uint32_t current_fetch = static_cast<uint32_t>(fetch_k) + (query.excluded_id != nullptr ? 1U : 0U);
    while (true) {
      auto ann_results = ann_index_->Search(query.data, current_fetch);

      bool grow = false;
      {
        auto map_snap = vector_store_->GetCompactSnapshot();
        if (map_snap.Empty()) {
          return std::vector<SimilarityResult>{};
        }
        if (map_snap.generation != ann_generation_.load(std::memory_order_acquire)) {
          ann_mapping_stale = true;
          break;
        }
        results.clear();
        results.reserve(ann_results.size());
        for (const auto& [compact_idx, score] : ann_results) {
          if (compact_idx >= map_snap.count || map_snap.IsDeleted(compact_idx)) {
            continue;
          }
          const std::string& cand_id = (*map_snap.idx_to_id)[compact_idx];
          // A compact index captured before a concurrent compaction can be stale.
          // Identity is stable, so exclude by ID rather than by index.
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
        grow = filtering && static_cast<int>(results.size()) < top_k && current_fetch < map_snap.count &&
               ann_results.size() >= current_fetch;
      }
      if (!grow) {
        break;
      }
      current_fetch *= 2;
    }
    if (!ann_mapping_stale) {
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
    const auto not_found =
        utils::MakeError(utils::ErrorCode::kVectorNotFound, "Query vector not found: " + *query.excluded_id);
    if (snap.Empty()) {
      return utils::MakeUnexpected(not_found);
    }
    const auto query_it = snap.id_to_idx->find(*query.excluded_id);
    if (query_it == snap.id_to_idx->end()) {
      return utils::MakeUnexpected(not_found);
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

utils::Expected<int, utils::Error> SimilarityEngine::ValidateTopK(int top_k) const {
  if (top_k <= 0) {
    auto error = utils::MakeError(utils::ErrorCode::kCommandInvalidTopK, "top_k must be positive");
    return utils::MakeUnexpected(error);
  }

  if (top_k > static_cast<int>(config_.max_top_k)) {
    auto error = utils::MakeError(utils::ErrorCode::kCommandInvalidTopK,
                                  "top_k exceeds maximum allowed: " + std::to_string(config_.max_top_k));
    return utils::MakeUnexpected(error);
  }

  return top_k;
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

// ============================================================================
// IVF Index Integration
// ============================================================================

void SimilarityEngine::NotifyVectorAdded(size_t compact_index, const float* vector) {
  if (!ann_index_) {
    return;
  }

  (void)vector;
  std::unique_lock publication_lock(ann_publication_mutex_);
  auto snap = vector_store_->GetCompactSnapshot();
  if (snap.Empty() || compact_index >= snap.count || snap.IsDeleted(compact_index)) {
    return;
  }

  // Bind the index to the real data dimension before the first insert so Add()
  // never reads past the vector buffer.
  EnsureAnnDimension();

  const uint64_t published_generation = ann_generation_.load(std::memory_order_relaxed);
  if (published_generation == std::numeric_limits<uint64_t>::max() || published_generation + 1 != snap.generation) {
    // The index missed a mutation, so it is rebuilt from the store.
    snap.lock.unlock();
    publication_lock.unlock();
    RebuildAnnFromStore();
    return;
  }

  const float* published_vector = snap.matrix + compact_index * snap.dim;
  bool start_ivf_training = false;
  bool buffered_for_ivf = false;
  switch (index_type_) {
    case vectors::AnnIndexType::kFlat:
      break;
    case vectors::AnnIndexType::kHnsw:
      // HNSW: direct incremental insertion
      ann_index_->Add(static_cast<uint32_t>(compact_index), published_vector);
      break;
    case vectors::AnnIndexType::kIvf: {
      // IVF: append to write buffer (fast path)
      auto* adapter = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get());
      adapter->Add(static_cast<uint32_t>(compact_index), published_vector);

      start_ivf_training = !adapter->IsTrained();
      buffered_for_ivf = true;
      break;
    }
    case vectors::AnnIndexType::kCount:
      break;
  }
  ann_generation_.store(snap.generation, std::memory_order_release);
  snap.lock.unlock();
  publication_lock.unlock();

  // Training takes its own VectorStore snapshot. Do not recursively acquire
  // the store/shared publication locks held by the incremental publish above.
  if (start_ivf_training) {
    MaybeTrainIvfIndex();
  }
  MaybeCompactHnsw();
  // The write path only reports that the buffer moved. Whether that leaves
  // anything to seal is decided by the maintenance thread, which also runs
  // after the last write and so can drain a buffer that a write-path test
  // would leave sitting there for the rest of the process's life.
  if (buffered_for_ivf) {
    RequestIvfSeal();
  }
}

void SimilarityEngine::NotifyVectorRemoved(size_t compact_index) {
  if (!ann_index_) {
    return;
  }
  std::unique_lock publication_lock(ann_publication_mutex_);
  auto snap = vector_store_->GetCompactSnapshot();
  const uint64_t published_generation = ann_generation_.load(std::memory_order_relaxed);
  if (published_generation == std::numeric_limits<uint64_t>::max() || published_generation + 1 != snap.generation) {
    // The index missed a mutation besides this removal, so it is rebuilt from
    // the store, whose tombstones the rebuild leaves out.
    snap.lock.unlock();
    publication_lock.unlock();
    RebuildAnnFromStore();
    return;
  }
  ann_index_->MarkDeleted(static_cast<uint32_t>(compact_index));
  ann_generation_.store(snap.generation, std::memory_order_release);
  snap.lock.unlock();
  publication_lock.unlock();
  MaybeCompactHnsw();
}

bool SimilarityEngine::IsIvfTrained() const {
  if (index_type_ == vectors::AnnIndexType::kIvf && ann_index_) {
    auto* adapter = static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get());
    return adapter->IsTrained();
  }
  return false;
}

size_t SimilarityEngine::GetIvfIndexedCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex()->GetIndexedCount();
}

size_t SimilarityEngine::GetIvfUnsealedCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex()->GetBufferSize();
}

uint64_t SimilarityEngine::GetIvfSealCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return ivf_seal_count_.load(std::memory_order_relaxed);
}

bool SimilarityEngine::IsAnnIndexReady() const {
  if (!ann_index_) {
    return false;
  }
  switch (index_type_) {
    case vectors::AnnIndexType::kFlat:
      return false;
    case vectors::AnnIndexType::kHnsw:
      return ann_index_->Size() > 0;
    case vectors::AnnIndexType::kIvf:
      return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->IsTrained();
    case vectors::AnnIndexType::kCount:
      break;
  }
  return false;
}

void SimilarityEngine::ForceIvfTrain() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  // Training rebuilds the partition and drops the inverted lists with it, so
  // everything the store holds has to be assigned against the new centroids.
  // The rebuild buffers every live row and then trains, so the seal that
  // follows training publishes the whole corpus.
  RebuildAnnFromStore();
}

void SimilarityEngine::MaybeTrainIvfIndex() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }

  auto* adapter = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get());
  auto* ivf_index = adapter->GetIvfIndex();

  if (ivf_index->IsTrained()) {
    return;
  }

  // Prevent concurrent training launches
  bool expected = false;
  if (!ivf_training_.compare_exchange_strong(expected, true)) {
    return;  // Training already in progress
  }

  size_t vec_count = vector_store_->GetVectorCount();
  if (vec_count < config_.ivf_train_threshold) {
    ivf_training_.store(false);
    return;
  }

  // Take a snapshot and copy only a sample of vectors for k-means training.
  // The snapshot holds a read lock; we COPY the sampled rows into a private
  // heap buffer (sample_matrix) while the lock is held, then RELEASE the
  // snapshot before launching the CPU-bound k-means thread. This prevents a
  // heap-use-after-free if a concurrent SetVector/DeleteVector reallocates the
  // matrix, while avoiding holding the read lock during the long k-means
  // compute (which would starve writers).
  uint32_t dim = 0;
  std::shared_ptr<std::vector<float>> sample_matrix;
  std::vector<size_t> sample_indices;
  size_t valid_count = 0;
  {
    auto snap = vector_store_->GetCompactSnapshot();
    if (snap.Empty()) {
      ivf_training_.store(false);
      return;
    }

    dim = static_cast<uint32_t>(snap.dim);

    // Build valid indices array (non-deleted entries)
    std::vector<size_t> valid_indices;
    valid_indices.reserve(snap.count);
    for (size_t i = 0; i < snap.count; ++i) {
      if (!snap.IsDeleted(i)) {
        valid_indices.push_back(i);
      }
    }

    if (valid_indices.empty()) {
      ivf_training_.store(false);
      return;
    }
    valid_count = valid_indices.size();

    // Copy only what the index trains on; it caps its own sample at the same size.
    constexpr size_t kMaxCopyForTrain = vectors::IvfIndex::kMaxTrainingSamples;
    std::vector<size_t> train_indices;
    if (valid_indices.size() <= kMaxCopyForTrain) {
      train_indices = valid_indices;
    } else {
      // Sample positions from the live-row index list so tombstones stay excluded.
      std::mt19937 rng(42);
      const auto sample_positions = utils::SampleIndices(valid_indices.size(), kMaxCopyForTrain, rng);
      train_indices.reserve(kMaxCopyForTrain);
      for (size_t position : sample_positions) {
        train_indices.push_back(valid_indices[position]);
      }
    }

    // Copy sample vectors into a compact matrix (contiguous, re-indexed 0..N-1).
    // This read of snap.matrix happens entirely under the snapshot's read lock.
    sample_matrix = std::make_shared<std::vector<float>>(train_indices.size() * dim);
    sample_indices.resize(train_indices.size());
    for (size_t i = 0; i < train_indices.size(); ++i) {
      size_t src_idx = train_indices[i];
      std::copy(snap.matrix + src_idx * dim, snap.matrix + (src_idx + 1) * dim, sample_matrix->data() + i * dim);
      sample_indices[i] = i;  // Re-index to [0, N)
    }
    // snap (and its read lock) is released here, before k-means launch.
  }

  utils::StructuredLog()
      .Event("ivf_training_start_async")
      .Field("vector_count", static_cast<int64_t>(valid_count))
      .Field("sample_size", static_cast<int64_t>(sample_indices.size()))
      .Info();

  // Join any previous training thread before launching a new one
  JoinTrainThread();

  // Launch training in a background thread.
  // After training, seal the write buffer to move buffered entries into IVF.
  auto train_thread = std::make_unique<std::thread>(
      [this, adapter, ivf_index, sample_matrix, sample_indices = std::move(sample_indices), dim, valid_count]() {
        // Phase 1: Train centroids on the sample (no vector assignment
        // since all data is already in the write buffer). An auto nlist scales
        // with the whole corpus, not with the sample.
        adapter->Train(sample_matrix->data(), sample_indices.data(), sample_indices.size(), dim, valid_count);

        // Phase 2: Seal the write buffer to assign buffered entries to
        // the newly-trained IVF clusters. Routed through the engine's single
        // seal path so it cannot overlap a maintenance seal and be dropped.
        DrainIvfBuffer(/*only_when_over_threshold=*/false);

        utils::StructuredLog()
            .Event("ivf_training_complete_async")
            .Field("trained", ivf_index->IsTrained())
            .Field("indexed_count", static_cast<int64_t>(ivf_index->GetIndexedCount()))
            .Field("buffer_size", static_cast<int64_t>(ivf_index->GetBufferSize()))
            .Info();

        ivf_training_.store(false);
      });
  std::lock_guard thread_lock(ivf_train_thread_mutex_);
  ivf_train_thread_ = std::move(train_thread);
}

// ============================================================================
// IVF write-buffer maintenance
// ============================================================================

void SimilarityEngine::DrainIvfBuffer(bool only_when_over_threshold) {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  auto* ivf_index = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex();

  // Decide whether there is work before taking the seal lock. A rebuild waits
  // on that lock while holding the publication lock exclusively, so an idle
  // tick must not acquire it and then block behind a training run.
  //
  // Sealing assigns to existing centroids, so there is nothing to publish into
  // until training has produced them. The buffered entries stay searchable
  // meanwhile and are picked up by the seal that follows training.
  if (!ivf_index->IsTrained()) {
    return;
  }
  if (only_when_over_threshold && !ivf_index->NeedsSeal()) {
    return;
  }
  if (ivf_index->GetBufferSize() == 0) {
    return;
  }

  std::lock_guard seal_lock(ivf_seal_mutex_);
  if (ivf_index->SealBuffer()) {
    ivf_seal_count_.fetch_add(1, std::memory_order_relaxed);
  } else {
    // The entries are back in the write buffer because the layout they were
    // assigned against was replaced. Leave them; the next maintenance pass
    // reassigns them against the current centroids. Nothing else re-evaluates
    // this, so dropping the retry would strand them for good.
    utils::StructuredLog()
        .Event("ivf_seal_deferred")
        .Field("buffered", static_cast<int64_t>(ivf_index->GetBufferSize()))
        .Debug();
  }
}

void SimilarityEngine::RequestIvfSeal() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  ivf_write_pending_.store(true, std::memory_order_relaxed);

  // Below the threshold a pass would find nothing to do, so let the maintenance
  // thread reach it on its own tick instead of waking it once per write.
  if (!static_cast<vectors::IvfAnnAdapter*>(ann_index_.get())->NeedsSeal()) {
    return;
  }
  {
    std::lock_guard lock(ivf_maintenance_mutex_);
    ivf_seal_now_ = true;
  }
  ivf_maintenance_cv_.notify_one();
}

void SimilarityEngine::IvfMaintenanceLoop() {
  std::unique_lock lock(ivf_maintenance_mutex_);
  while (!ivf_maintenance_stop_) {
    ivf_maintenance_cv_.wait_for(lock, kIvfMaintenanceInterval,
                                 [this] { return ivf_maintenance_stop_ || ivf_seal_now_; });
    if (ivf_maintenance_stop_) {
      break;
    }
    ivf_seal_now_ = false;
    lock.unlock();

    // A write since the previous pass means ingestion is still running, so seal
    // only once the buffer reaches the configured bound: that way ingestion
    // pays for one assignment pass per ivf_seal_threshold vectors instead of
    // one per vector. A pass with no write behind it means the stream went
    // quiet, and from then on every query would rescan whatever is left, so it
    // all gets published.
    const bool stream_active = ivf_write_pending_.exchange(false, std::memory_order_relaxed);
    DrainIvfBuffer(stream_active);
    lock.lock();
  }
}

void SimilarityEngine::StopIvfMaintenance() {
  if (!ivf_maintenance_thread_) {
    return;
  }
  {
    std::lock_guard lock(ivf_maintenance_mutex_);
    ivf_maintenance_stop_ = true;
  }
  ivf_maintenance_cv_.notify_all();
  if (ivf_maintenance_thread_->joinable()) {
    ivf_maintenance_thread_->join();
  }
  ivf_maintenance_thread_.reset();
}

}  // namespace nvecd::similarity
