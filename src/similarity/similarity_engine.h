/**
 * @file similarity_engine.h
 * @brief Similarity search engine with multiple search modes
 *
 * Provides unified interface for:
 * - Events-based similarity (co-occurrence patterns)
 * - Vectors-based similarity (vector distance)
 * - Fusion similarity (weighted combination)
 * - Vector query similarity (SIMV)
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "similarity/similarity_result.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/ann_index.h"
#include "vectors/ann_index_factory.h"
#include "vectors/distance.h"
#include "vectors/ivf_index.h"
#include "vectors/metadata_filter.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::similarity {

/// @brief How two candidate lists are put on one scale before their weighted sum
enum class FusionMethod : uint8_t {
  kLinear,  ///< Min-max normalization of each list's scores
  kRrf,     ///< (k + 1) / (k + rank), rank counted on the returned float scores
};

/**
 * @brief Options shared by every public search
 *
 * Candidates are admitted by exclusion first, then by the metadata filter,
 * while they are gathered, so excluded or filtered-out items never take a
 * result slot. @c diversify caps how many returned items share one value of a
 * metadata field; it changes which rows survive, never their scores.
 */
struct SearchOptions {
  vectors::MetadataFilter filter;                          ///< Metadata filter (empty = none)
  std::unordered_set<std::string> excluded_ids;            ///< Items never returned
  std::optional<vectors::FieldCap> diversify;              ///< Per-value cap on one metadata field
  bool explain = false;                                    ///< Fill SearchResults::breakdown
  events::EdgeNorm events_norm = events::EdgeNorm::kNone;  ///< Co-occurrence normalization of event scores
  FusionMethod fusion = FusionMethod::kLinear;             ///< Scale used when both sources contribute
};

/// @brief Signal used to generate context recommendations
enum class RecMode { kEvents, kVectors, kFusion };

/**
 * @brief Exploration slots of a context recommendation
 *
 * floor(top_k * ratio + 0.5) slots, capped at top_k, go to items near the
 * context's query vector whose popularity is at most @c max_popularity and
 * which the unexplored answer does not hold. The main rows are the prefix of
 * that answer.
 */
struct ExploreSpec {
  double ratio = 0.0;           ///< Share of top_k given to exploration rows, 0 to 1
  float max_popularity = 0.0F;  ///< Highest popularity an explored item may have
};

/**
 * @brief Options for a context recommendation search
 */
struct ContextQuery {
  RecMode mode = RecMode::kFusion;                                  ///< Recommendation source
  std::optional<bool> adaptive;                                     ///< Adaptive fusion weight override
  std::optional<int> max_seeds;                                     ///< Maximum seeds to use
  bool exclude_seen = true;                                         ///< Exclude every item in the context buffer
  double half_life_sec = 0.0;                                       ///< Seed event decay half-life
  double seed_recency_floor = config::defaults::kSeedRecencyFloor;  ///< Lower bound of a seed's recency factor
  std::optional<ExploreSpec> explore;                               ///< Exploration slots (none = no explored rows)
};

/**
 * @brief Similarity search engine
 *
 * Coordinates between EventStore, CoOccurrenceIndex, and VectorStore
 * to provide multiple similarity search modes.
 *
 * Search modes:
 * - Events: Based on co-occurrence patterns
 * - Vectors: Based on vector distance (dot product, cosine, L2)
 * - Fusion: Weighted combination of events and vectors
 * - Vector query (SIMV): Search by arbitrary vector
 *
 * Thread-safety:
 * - All methods are thread-safe (delegates to thread-safe components)
 *
 * Example:
 * @code
 * SimilarityEngine engine(&event_store, &co_index, &vector_store, config);
 * auto results = engine.SearchByIdFusion("item123", 10);
 * if (results) {
 *   for (const auto& result : results->results) {
 *     std::cout << result.item_id << ": " << result.score << std::endl;
 *   }
 * }
 * @endcode
 */
class SimilarityEngine {
 public:
  /**
   * @brief Construct similarity engine
   *
   * @param event_store Event store (not owned, must outlive this object)
   * @param co_index Co-occurrence index (not owned, must outlive this object)
   * @param vector_store Vector store (not owned, must outlive this object)
   * @param config Similarity configuration
   * @param vectors_config Vector configuration
   * @param metadata_store Metadata store (not owned, optional, null disables filtering)
   */
  SimilarityEngine(events::EventStore* event_store, events::CoOccurrenceIndex* co_index,
                   vectors::VectorStore* vector_store, const config::SimilarityConfig& config,
                   const config::VectorsConfig& vectors_config = config::VectorsConfig{},
                   vectors::MetadataStore* metadata_store = nullptr);

  /// @brief Destructor removes the store's row-replace observer and joins background threads
  ~SimilarityEngine();

  // Non-copyable, non-movable (owns a thread)
  SimilarityEngine(const SimilarityEngine&) = delete;
  SimilarityEngine& operator=(const SimilarityEngine&) = delete;
  SimilarityEngine(SimilarityEngine&&) = delete;
  SimilarityEngine& operator=(SimilarityEngine&&) = delete;

  /**
   * @brief Search similar items using events (co-occurrence)
   *
   * Uses co-occurrence index to find items that frequently appear
   * in the same contexts as the query item.
   *
   * @param item_id Query item ID
   * @param top_k Maximum number of results
   * @param options Exclusion, filter, diversification and explain options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByIdEvents(const std::string& item_id, int top_k,
                                                                const SearchOptions& options = {});

  /**
   * @brief Search similar items using vectors (distance)
   *
   * Uses vector store to find items with similar vector representations.
   * Distance metric is configured in VectorsConfig.
   *
   * @param item_id Query item ID
   * @param top_k Maximum number of results
   * @param options Exclusion, filter, diversification and explain options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByIdVectors(const std::string& item_id, int top_k,
                                                                 const SearchOptions& options = {});

  /**
   * @brief Search similar items using fusion (events + vectors)
   *
   * Combines events-based and vectors-based scores using weighted sum:
   * score = vector_weight * vector_score + event_weight * event_score
   *
   * Diversification draws from the fused candidates without widening the
   * fetch, since widening would move the normalization range and the scores.
   *
   * @param item_id Query item ID
   * @param top_k Maximum number of results
   * @param adaptive Per-query override of adaptive weighting
   * @param options Exclusion, filter, diversification and explain options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByIdFusion(const std::string& item_id, int top_k,
                                                                std::optional<bool> adaptive = std::nullopt,
                                                                const SearchOptions& options = {});

  /**
   * @brief Search similar items using vector query (SIMV)
   *
   * Finds items with vectors similar to the provided query vector.
   * Does not require the query vector to be stored.
   *
   * @param query_vector Query vector
   * @param top_k Maximum number of results
   * @param options Exclusion, filter, diversification and explain options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByVector(const std::vector<float>& query_vector, int top_k,
                                                              const SearchOptions& options = {});

  /**
   * @brief Recommend items from a context's event history
   *
   * @param ctx Context identifier
   * @param top_k Maximum number of results
   * @param query Recommendation mode, seed selection and exclusion options
   * @param options Exclusion, filter, diversification and explain options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByContext(const std::string& ctx, int top_k,
                                                               const ContextQuery& query,
                                                               const SearchOptions& options = {});

  /**
   * @brief Search items by accumulated popularity
   *
   * @param top_k Maximum number of results
   * @param options Exclusion, filter and diversification options
   * @return Results or error
   */
  utils::Expected<SearchResults, utils::Error> SearchByPopularity(int top_k, const SearchOptions& options = {});

  /**
   * @brief Notify the engine that a vector was added or updated
   *
   * Adds the vector to the ANN index, replacing the entry of an overwritten
   * compact index. If the index has missed another mutation it is rebuilt from
   * the store instead. If IVF is enabled but not yet trained, checks if the
   * training threshold has been reached and triggers training if so.
   *
   * @param compact_index Index in compact storage
   */
  void NotifyVectorAdded(size_t compact_index);

  /**
   * @brief Notify the engine that a vector was removed
   *
   * Retires the entry incrementally and advances the generation the index
   * mirrors, unless the index missed another mutation, in which case it is
   * rebuilt from the store.
   *
   * @param compact_index Index that was removed
   */
  void NotifyVectorRemoved(size_t compact_index);

  /**
   * @brief Check if IVF index is trained
   * @return True if IVF is enabled and trained
   */
  bool IsIvfTrained() const;

  /**
   * @brief Number of vectors published into the IVF inverted lists
   *
   * These are the vectors a query reaches through the cluster probes. Reported
   * alongside GetIvfUnsealedCount() so the split between the two tiers is
   * observable: an index whose vectors sit in the write buffer answers queries
   * by scanning that buffer, which costs more per item than the brute-force
   * path it is meant to replace.
   *
   * @return Indexed count, or 0 when the index type is not IVF
   */
  size_t GetIvfIndexedCount() const;

  /**
   * @brief Number of vectors still in the IVF write buffer
   * @return Unsealed count, or 0 when the index type is not IVF
   */
  size_t GetIvfUnsealedCount() const;

  /**
   * @brief Number of write-buffer seals that have published successfully
   *
   * How often sealing happens is what ivf_seal_threshold governs, so this
   * counts threshold crossings rather than timing them: the count follows from
   * how many vectors were ingested, not from how quickly the maintenance
   * thread was scheduled. Deferred seals are not counted, since they publish
   * nothing.
   *
   * @return Completed seal count, or 0 when the index type is not IVF
   */
  uint64_t GetIvfSealCount() const;

  /**
   * @brief Force IVF index training/retraining now
   *
   * Retrains the partition and reassigns every vector the store currently
   * holds. Training discards the previous inverted lists, so the reassignment
   * has to cover the whole corpus and not just the write buffer: retraining
   * without it leaves a trained index that reports readiness while holding
   * nothing. Does nothing if IVF is disabled.
   */
  void ForceIvfTrain();

  /**
   * @brief Check if ANN index is available and ready
   * @return True if an ANN index exists (HNSW or IVF)
   */
  bool IsAnnIndexReady() const;

  /**
   * @brief Rebuild the ANN index from the current VectorStore contents
   *
   * Resets the ANN index and re-inserts every live vector currently held by the
   * VectorStore, adopting the store's actual dimension. Tombstoned rows are left
   * out. An IVF index comes back untrained with its rows buffered; training then
   * starts in the background once the corpus reaches ivf_train_threshold. Must be called after a
   * snapshot load or DUMP LOAD: those paths repopulate the VectorStore directly
   * without going through NotifyVectorAdded, so without this the ANN index would
   * silently omit the restored corpus (and, after the first post-load VECSET,
   * misattribute stale compact indices). No-op for the flat index.
   */
  void RebuildAnnFromStore();

  /// @brief VectorStore generation the ANN index currently mirrors
  uint64_t GetAnnGeneration() const { return ann_generation_.load(std::memory_order_acquire); }

  /// @brief Number of full ANN rebuilds from the store since construction
  uint64_t GetAnnRebuildCount() const { return ann_rebuild_count_.load(std::memory_order_relaxed); }

  /// @brief Bytes owned by the ANN index (0 for flat)
  size_t AnnMemoryBytes() const;

  /// @brief Bytes the HNSW index holds for replaced rows (0 for other index types)
  size_t AnnStashBytes() const;

  /**
   * @brief Get the configured index type
   * @return "hnsw", "ivf", or "flat"
   */
  const std::string& GetIndexType() const { return config_.index_type; }

 private:
  /**
   * @brief Bind the ANN index to the VectorStore's actual data dimension
   *
   * The ANN index is provisionally constructed for the configured
   * index_presize_dimension, which need not match the dimension the VectorStore
   * learns from the first stored vector. Because the index strides rows at its
   * own bound dimension, a mismatch would read past the end of every inserted
   * vector (heap-buffer-overflow). On the first real
   * vector this rebinds the still-empty index to the store's dimension.
   */
  void EnsureAnnDimension();

  /**
   * @brief Validate top_k parameter
   * @param top_k Requested number of results
   * @return Success, or error when top_k is out of range
   */
  utils::Expected<void, utils::Error> ValidateTopK(int top_k) const;

  /**
   * @brief Normalize scores to [0, 1] range
   *
   * Uses min-max normalization if there are multiple results.
   *
   * @param results Results to normalize (modified in-place)
   */
  static void NormalizeScores(std::vector<SimilarityResult>& results);

  /**
   * @brief Replace each score with (k + 1) / (k + rank), k = 60
   *
   * The rank is one plus the number of rows with a strictly greater score, so
   * equal scores share a rank. @p results must be ordered by non-increasing
   * score; the order among equal scores does not matter and is not changed.
   */
  static void ReciprocalRankScores(std::vector<SimilarityResult>& results);

  /// Candidate fetch of a single-source search: score-ordered, already admitted.
  using CandidateFetch = std::function<utils::Expected<std::vector<SimilarityResult>, utils::Error>(int fetch_k)>;

  /// @brief Exclusion first, then the metadata filter
  /// @param metadata_locked True when the caller holds MetadataStore::AcquireReadLock()
  bool Admits(const std::string& item_id, const SearchOptions& options, bool metadata_locked = false) const;

  /// @brief True when candidates can be rejected, so a short fetch must be widened
  bool Filtering(const SearchOptions& options) const;

  /// @brief Co-occurrence candidates for @p item_id, admitted, at most @p top_k (1 to max_top_k)
  std::vector<SimilarityResult> EventCandidates(const std::string& item_id, int top_k,
                                                const SearchOptions& options) const;

  /**
   * @brief Run a single-source search, diversified when requested
   *
   * Without diversify this is fetch(top_k). With it, fetches
   * min(top_k * 3, max_top_k) candidates and keeps the capped rows, doubling the
   * fetch until top_k rows survive, the source runs dry, or max_top_k is reached.
   */
  utils::Expected<std::vector<SimilarityResult>, utils::Error> RunSingleSource(int top_k, const SearchOptions& options,
                                                                               const CandidateFetch& fetch) const;

  /// Source a single-source search's scores come from, as its explanation reports them.
  enum class ScoreSource { kEvents, kVectors };

  /**
   * @brief RunSingleSource() and the result rows, with a weight-one breakdown when @p explain
   */
  utils::Expected<SearchResults, utils::Error> SearchSingleSource(int top_k, const SearchOptions& options, bool explain,
                                                                  ScoreSource source,
                                                                  const CandidateFetch& fetch) const;

  /**
   * @brief Indices of the score-ordered candidates that survive the cap, at most top_k
   *
   * Items lacking the field are never counted or skipped. Values are grouped by
   * the filter's equality rule.
   */
  std::vector<size_t> SelectCapped(const std::vector<SimilarityResult>& candidates, int top_k,
                                   const vectors::FieldCap& cap) const;

  /**
   * @brief Normalize, weight and sum two candidate lists
   *
   * @param event_results Event candidates (raw scores, non-increasing)
   * @param vector_results Vector candidates (raw scores, non-increasing)
   * @param configured_vector_weight Configured vector weight
   * @param configured_event_weight Configured event weight
   * @param explain Record a breakdown for every fused candidate
   * @param method Scale applied to each list when both contribute; a lone list keeps its raw scores
   * @return Every fused candidate, sorted, with the aligned breakdown when explain
   */
  static SearchResults FuseCandidates(std::vector<SimilarityResult> event_results,
                                      std::vector<SimilarityResult> vector_results, float configured_vector_weight,
                                      float configured_event_weight, bool explain, FusionMethod method);

  /// @brief Keep the top-k fused rows and their aligned explanations
  SearchResults SelectFusionResults(SearchResults fused, int top_k, const SearchOptions& options) const;

  /// @brief Oversampled candidate count, min(top_k * 3, max_top_k), for fusion and diversified fetches
  int OversampledFetchCount(int top_k) const;

  /// Query handed to SearchByQuery. @p data must outlive the call.
  struct QueryVector {
    const float* data;               ///< Query components
    size_t dim;                      ///< Number of components
    float norm;                      ///< L2 norm of the query
    const std::string* excluded_id;  ///< Item left out of the results; non-null for a by-ID query
  };

  /**
   * @brief Top-k nearest vectors for a query, via ANN when ready, else a flat scan
   *
   * Must be called with no VectorStore snapshot held. For a by-ID query
   * (@p query.excluded_id set) the flat path re-resolves the query row by ID in
   * the snapshot it scans and returns no rows if it is gone.
   *
   * @param query Query vector
   * @param top_k Result count, at most max_top_k
   * @param options Exclusion and filter applied while gathering
   * @return Results sorted by score descending, or an error
   */
  utils::Expected<std::vector<SimilarityResult>, utils::Error> SearchByQuery(const QueryVector& query, int top_k,
                                                                             const SearchOptions& options);

  /**
   * @brief Fill @p results.explored and cut the main rows to make room for them
   *
   * Candidates are the items nearest @p query_vector that pass the request's
   * filter and exclusions and are neither a seed nor a main row; the cold ones
   * (popularity at most the ceiling, read in bulk after the vector search) are
   * taken in similarity order, under the diversify cap counted over the main
   * rows and the explored rows together. A vector-side failure yields no
   * explored row. Does nothing without @p query.explore.
   *
   * @param results Unexplored answer; its rows and breakdown keep their first min(size, top_k - explored) entries
   * @param query Recommendation query carrying the explore spec
   * @param options Request options after the context exclusions were added
   * @param seeds Selected seeds, never explored
   * @param query_vector Context query vector, or nullptr when none could be built
   * @param top_k Requested result count
   * @param ctx Context identifier, for the failure log
   */
  void ApplyExploration(SearchResults& results, const ContextQuery& query, const SearchOptions& options,
                        const std::vector<events::SeedWeight>& seeds, const QueryVector* query_vector, int top_k,
                        const std::string& ctx);

  /// @brief Sample unique indices uniformly from [0, total).
  std::vector<size_t> SampleIndices(size_t total, size_t sample_size) const;

  /**
   * @brief Compute adaptive fusion weights based on item maturity
   * @param neighbor_count Number of co-occurrence neighbors
   * @return Pair of (vector_weight, event_weight) weights
   */
  std::pair<float, float> ComputeAdaptiveWeights(size_t neighbor_count) const;

  /**
   * @brief Fusion (vector_weight, event_weight): adaptive when @p adaptive (or the configured default) says so, else
   * configured
   * @param neighbor_count Maturity input, evaluated only for adaptive weighting
   */
  std::pair<float, float> ResolveFusionWeights(std::optional<bool> adaptive,
                                               const std::function<size_t()>& neighbor_count) const;

  [[maybe_unused]] events::EventStore* event_store_;  ///< Event store (not owned)
  events::CoOccurrenceIndex* co_index_;               ///< Co-occurrence index (not owned)
  vectors::VectorStore* vector_store_;                ///< Vector store (not owned)
  vectors::MetadataStore* metadata_store_;            ///< Metadata store (not owned, may be null)
  config::SimilarityConfig config_;                   ///< Configuration
  vectors::DistanceFunc distance_func_;               ///< Raw-pointer distance function for similarity
  bool use_prenorm_ = false;                          ///< Whether to use pre-computed norm optimization (cosine only)

  /// Selected implementation, parsed once from config_.index_type. Dispatch on
  /// it is written as a `default:`-less switch so a new implementation cannot be
  /// added without every engine path that branches on the index kind being
  /// taught about it.
  vectors::AnnIndexType index_type_ = vectors::AnnIndexType::kFlat;

  /// ANN index (HNSW or IVF adapter; null for flat/brute-force). Replaced only
  /// under ann_publication_mutex_ held exclusively plus a store snapshot, so the
  /// row-replace observer, which runs under the store's exclusive lock, may read it.
  std::unique_ptr<vectors::AnnIndex> ann_index_;

  /// Construction options, kept so a replacement index can be built aside.
  vectors::AnnIndexOptions ann_options_;

  /// Publishes ANN labels and the VectorStore generation as one mapping.
  mutable std::shared_mutex ann_publication_mutex_;
  std::atomic<uint64_t> ann_generation_{0};

  /// Full rebuilds from the store since construction.
  std::atomic<uint64_t> ann_rebuild_count_{0};

  /// Dimension the ANN index is currently bound to (0 = flat/no index).
  uint32_t ann_dimension_ = 0;

  /**
   * @brief Rebuild an HNSW index from the store without blocking searches
   *
   * Copies the live rows, builds a replacement graph holding no lock, then swaps
   * it in under the publication lock only if the store generation is unchanged.
   * Searches keep using the previous index (or the flat path) meanwhile.
   *
   * @return false when the store is empty or kAsideRebuildAttempts builds were
   *         each overtaken by a mutation; the caller rebuilds in place
   */
  bool RebuildHnswAside();

  /// Rebuild aside once the HNSW tombstone ratio calls for compaction.
  void MaybeCompactHnsw();

  /// The IVF adapter behind ann_index_, or nullptr when the index is absent or not IVF.
  vectors::IvfAnnAdapter* IvfAdapter() const;

  /// The HNSW graph behind ann_index_, or nullptr when the index is absent or not HNSW.
  const vectors::HnswIndex* HnswGraph() const;

  /// True when ann_generation_ is not the store generation just before @p store_generation.
  bool AnnMissedMutation(uint64_t store_generation) const;

  /// Log ann_index_rebuilt_from_store for a rebuild over @p count rows of @p dim.
  void LogAnnRebuilt(uint32_t count, uint32_t dim) const;

  /// True once the ANN index has been bound to the real data dimension
  /// (via the first vector add or a rebuild-from-store).
  bool ann_dimension_bound_ = false;

  /// Background thread for asynchronous IVF training
  std::unique_ptr<std::thread> ivf_train_thread_;
  std::mutex ivf_train_thread_mutex_;  ///< Guards the handle above

  /// True while IVF training is in progress (search falls back to brute-force)
  std::atomic<bool> ivf_training_{false};

  /**
   * @brief Attempt to train the IVF index if threshold is met
   *
   * Launches training asynchronously in a background thread.
   * While training is in progress, search falls back to brute-force.
   * Called internally after vector additions.
   */
  void MaybeTrainIvfIndex();

  /**
   * @brief Join the background training thread if it is joinable
   */
  void JoinTrainThread();

  // =========================================================================
  // IVF write-buffer maintenance
  // =========================================================================

  /// How long the maintenance thread waits for another write before treating
  /// the write stream as quiet. A seal only becomes cheap relative to the
  /// queries it saves once writes have stopped arriving, and the condition it
  /// answers ("is anything still unsealed?") outlives the last write, so it
  /// cannot be decided on the write path alone.
  static constexpr std::chrono::milliseconds kIvfMaintenanceInterval{100};

  /**
   * @brief Publish buffered vectors into the IVF inverted lists
   *
   * Serialised against every other seal in the engine, so a seal in flight can
   * never be silently skipped by a second caller. Takes no publication or
   * store lock, so queries run throughout.
   *
   * @param only_when_over_threshold When true, seal only if the write buffer
   *        has reached ivf_seal_threshold. When false, publish whatever is
   *        buffered: this is the quiet-stream drain that bounds what a query
   *        has to scan once ingestion stops.
   */
  void DrainIvfBuffer(bool only_when_over_threshold);

  /// @brief Report that a write reached the IVF buffer
  void RequestIvfSeal();

  /// @brief Maintenance loop body; runs for the engine's lifetime when IVF
  void IvfMaintenanceLoop();

  /// @brief Stop and join the maintenance thread (idempotent)
  void StopIvfMaintenance();

  /// Serialises seals so only one publishes into the inverted lists at a time.
  std::mutex ivf_seal_mutex_;

  /// Maintenance thread (IVF only; never started for flat or HNSW)
  std::unique_ptr<std::thread> ivf_maintenance_thread_;
  std::mutex ivf_maintenance_mutex_;
  std::condition_variable ivf_maintenance_cv_;
  bool ivf_maintenance_stop_ = false;

  /// Set when the buffer has reached the seal threshold and the maintenance
  /// thread should not wait out the rest of its tick.
  bool ivf_seal_now_ = false;

  /// Set by every write that reaches the IVF buffer and cleared by each
  /// maintenance pass, so a pass can tell an active write stream from a quiet
  /// one. Deliberately outside ivf_maintenance_mutex_: taking a second lock per
  /// write would serialise ingestion across connection threads, and losing a
  /// flag costs one tick, never a missed drain.
  std::atomic<bool> ivf_write_pending_{false};

  /// Incremented once per seal that publishes. A seal that defers because the
  /// layout was replaced under it publishes nothing and is not counted.
  std::atomic<uint64_t> ivf_seal_count_{0};
};

}  // namespace nvecd::similarity
