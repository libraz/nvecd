/**
 * @file ivf_index.h
 * @brief IVF (Inverted File) Approximate Nearest Neighbor index
 *
 * Provides an IVF index for accelerating vector similarity search.
 * Vectors are partitioned into Voronoi cells using K-means clustering,
 * and queries search only the nearest nprobe cells instead of all vectors.
 *
 * Uses a two-tier architecture:
 * - Write buffer: flat, append-only buffer for recent vectors (brute-force searched)
 * - Sealed IVF index: trained clusters with inverted lists (IVF searched)
 * Search merges results from both tiers and returns top-k.
 *
 * Thread-safety:
 * - AppendToBuffer: exclusive lock on buffer_mutex_ only (fast path)
 * - SealBuffer: briefly locks buffer_mutex_ to swap entries out, then takes a
 *   shared snapshot of IVF state while assigning clusters off-lock; it takes
 *   mutex_ exclusively only to commit the precomputed assignments.
 * - Train/AddVector/RemoveVector/BulkAddVectors: exclusive lock on mutex_
 * - Search/IsTrained/GetNprobe: shared lock on mutex_ + shared lock on buffer_mutex_
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nvecd::vectors {

/**
 * @brief Distance metric used by the IVF index
 *
 * Mirrors the metric selected for flat/HNSW search (see GetDistanceFunc in
 * distance.h). All metrics are evaluated as "higher score = more similar" so
 * that centroid assignment and top-k selection share a single max-heap
 * convention:
 * - kCosine: dot(a,b) / (||a|| * ||b||)
 * - kDot:    dot(a,b)
 * - kL2:     1 / (1 + L2_distance(a,b))  (monotonic decreasing in distance)
 */
enum class IvfMetric { kCosine, kDot, kL2 };

/**
 * @brief Map a metric name ("cosine", "dot", "l2") to an IvfMetric
 * @param metric Metric name (defaults to cosine for unknown/empty values)
 * @return Corresponding IvfMetric
 */
IvfMetric IvfMetricFromString(const std::string& metric);

/**
 * @brief IVF (Inverted File) index for approximate nearest neighbor search
 *
 * Partitions the vector space into Voronoi cells using K-means clustering.
 * At query time, only the nearest nprobe cells are searched, reducing the
 * number of distance computations from O(n) to O(n * nprobe / nlist).
 *
 * Recent vectors are buffered in a flat write buffer and brute-force
 * searched. When the buffer reaches seal_threshold, it is sealed: buffer
 * entries are assigned to existing IVF clusters (or held until training).
 *
 * Example:
 * @code
 * IvfIndex::Config cfg;
 * cfg.nlist = 256;
 * cfg.nprobe = 8;
 * cfg.seal_threshold = 100000;
 * IvfIndex index(128, cfg);
 *
 * // Train on existing vectors
 * index.Train(matrix_ptr, valid_indices, num_valid, 128);
 *
 * // Append new vectors to write buffer (fast)
 * index.AppendToBuffer(compact_idx, vec_ptr);
 *
 * // Search merges IVF + buffer results automatically
 * auto results = index.Search(query, query_norm, matrix, norms,
 *                             total_count, 128, 10);
 *
 * // Seal buffer when ready
 * if (index.NeedsSeal()) {
 *   index.SealBuffer();
 * }
 * @endcode
 */
class IvfIndex {
 public:
  /// Maximum auto-nlist to cap training cost for large datasets
  static constexpr uint32_t kMaxAutoNlist = 1024;

  /// Upper bound on the sample K-means trains from. The effective nlist is
  /// clamped to the sample count, since seeding takes one sample per cluster.
  static constexpr size_t kMaxTrainingSamples = 10000;

  /**
   * @brief IVF index configuration
   */
  struct Config {
    uint32_t nlist = 256;                   ///< Number of Voronoi cells/clusters
    uint32_t nprobe = 8;                    ///< Clusters to search at query time
    uint32_t train_threshold = 10000;       ///< Min vectors before training
    uint32_t max_iterations = 10;           ///< K-means max iterations
    float convergence_threshold = 0.001F;   ///< K-means convergence threshold
    uint32_t seal_threshold = 100000;       ///< Seal write buffer at this size
    IvfMetric metric = IvfMetric::kCosine;  ///< Distance metric (must match engine)
    uint32_t seed = 0;                      ///< Training RNG seed (0 = system entropy)
  };

  /**
   * @brief Construct IVF index with default configuration
   * @param dimension Vector dimension
   */
  explicit IvfIndex(uint32_t dimension);

  /**
   * @brief Construct IVF index with custom configuration
   * @param dimension Vector dimension
   * @param config Index configuration
   */
  IvfIndex(uint32_t dimension, const Config& config);

  /**
   * @brief Train the index using K-means clustering
   *
   * Builds Voronoi cells from the provided vectors. K-means runs without the
   * index lock, so searches and writes proceed meanwhile; the new layout is
   * installed under a brief exclusive lock, after which vectors added or removed
   * during the run are replayed against it. A reset or reconfiguration during the
   * run discards the result.
   *
   * @param matrix Pointer to contiguous [n x dim] float matrix
   * @param valid_indices Array of indices into the matrix that are not deleted
   * @param num_valid Number of valid indices
   * @param dimension Vector dimension
   * @param assign_vectors If true, assign all valid vectors to clusters after training.
   *        Set to false when caller will use AddVector() to assign separately.
   * @param corpus_size Live vector count an auto-scaled nlist is derived from, for
   *        a caller that trains on a sample of the corpus. 0 means @p num_valid.
   */
  void Train(const float* matrix, const size_t* valid_indices, size_t num_valid, uint32_t dimension,
             bool assign_vectors = true, size_t corpus_size = 0);

  /**
   * @brief Install a callback run during Train() after k-means, before the new
   *        layout is published. No lock is held while it runs. Test seam; set it
   *        before training starts.
   */
  void SetTrainHook(std::function<void()> hook) { train_hook_ = std::move(hook); }

  /**
   * @brief Add a single vector directly to the IVF inverted lists
   *
   * Requires the index to be trained. Prefer AppendToBuffer() for the
   * two-tier write path.
   *
   * @param compact_index Index into the compact matrix
   * @param vector Pointer to vector data
   */
  void AddVector(size_t compact_index, const float* vector);

  /**
   * @brief Bulk-add vectors to the index (single lock acquisition)
   * @param compact_indices Array of compact indices to register
   * @param vectors Contiguous array of vectors: row i is the vector for compact_indices[i]
   * @param count Number of vectors to add
   * @param dimension Vector dimension
   */
  void BulkAddVectors(const size_t* compact_indices, const float* vectors, size_t count, uint32_t dimension);

  /**
   * @brief Remove a vector from the index
   *
   * Removes it from the write buffer, the sealing tier and its inverted list.
   *
   * @param compact_index Index to remove
   */
  void RemoveVector(size_t compact_index);

  /**
   * @brief Search for nearest neighbors using two-tier IVF + buffer
   *
   * Searches the sealed IVF index (nprobe clusters) and the write buffer
   * (brute-force), then merges and deduplicates results by compact_index.
   *
   * @param query_vec Query vector pointer
   * @param query_norm Pre-computed L2 norm of query vector
   * @param matrix Pointer to compact storage matrix
   * @param norms Per-row L2 norms, or nullptr to take a candidate's norm from its row
   * @param total_count Total number of slots in compact storage
   * @param dimension Vector dimension
   * @param top_k Number of results to return
   * @return Vector of (score, compact_index) pairs sorted by score descending
   */
  std::vector<std::pair<float, size_t>> Search(const float* query_vec, float query_norm, const float* matrix,
                                               const float* norms, size_t total_count, uint32_t dimension,
                                               size_t top_k) const;

  /**
   * @brief Check if the index has been trained
   * @return True if trained
   */
  bool IsTrained() const;

  /**
   * @brief Get number of indexed vectors (IVF inverted lists only)
   * @return Count of vectors in inverted lists
   */
  size_t GetIndexedCount() const;

  /**
   * @brief Get number of clusters
   * @return Number of Voronoi cells
   */
  size_t GetClusterCount() const;

  /**
   * @brief Reset trained state to allow re-training with more data
   *
   * Keeps the operator-configured nlist. Clearing it here would silently
   * replace an explicit `similarity.ivf_nlist` with auto-scaling, because the
   * restore path only fires for the auto sentinel.
   */
  void ResetTrained();

  /**
   * @brief Empty the index and bind it to a vector dimension
   *
   * Drops the trained layout and both transient tiers, then adopts
   * @p dimension. This is the state a rebuild starts from: buffered entries are
   * keyed by compact index and laid out at the previous stride, so carrying
   * them across a rebuild would score stale rows at the wrong offset once the
   * store renumbers or resizes. Binding the dimension here is also what keeps a
   * provisionally-constructed index from writing at the configured default
   * stride while the store holds vectors of another size.
   *
   * @param dimension New vector dimension
   */
  void Reset(uint32_t dimension);

  /**
   * @brief Get the vector dimension the index is bound to
   * @return Current dimension
   */
  uint32_t GetDimension() const;

  /**
   * @brief Set the number of probes at query time
   * @param nprobe Number of clusters to search (clamped to nlist)
   */
  void SetNprobe(uint32_t nprobe);

  /**
   * @brief Set the operator-configured number of clusters
   * @param nlist Number of Voronoi cells (0 restores auto-scaling)
   */
  void SetNlist(uint32_t nlist);

  /**
   * @brief Get the current nprobe value
   * @return Number of clusters searched per query
   */
  uint32_t GetNprobe() const;

  // =========================================================================
  // Write buffer operations (two-tier architecture)
  // =========================================================================

  /**
   * @brief Append a vector to the write buffer (fast path)
   *
   * Takes only buffer_mutex_ (does not block IVF search or training).
   * The vector data is copied into the buffer's contiguous storage.
   *
   * @param compact_index Index in compact storage
   * @param vector Pointer to vector data (dimension_ floats)
   */
  void AppendToBuffer(size_t compact_index, const float* vector);

  /**
   * @brief Get the number of vectors in the write buffer
   * @return Buffer size
   */
  size_t GetBufferSize() const;

  /** @brief Get entries currently in the searchable sealing tier. */
  size_t GetSealingSize() const;

  /** @brief Bytes held by centroids, inverted lists and both write tiers. */
  size_t MemoryUsage() const;

  /**
   * @brief Check if the write buffer has reached the seal threshold
   * @return True if buffer size >= seal_threshold
   */
  bool NeedsSeal() const;

  /**
   * @brief Seal the write buffer by merging entries into the IVF index
   *
   * If the IVF index is trained, assigns each buffer entry to its nearest
   * centroid and appends to the corresponding inverted list. If not trained,
   * the buffer is left as-is (entries will be included in the next Train call).
   *
   * Briefly takes buffer_mutex_ to detach pending entries. Cluster assignment
   * runs without mutex_ held, so concurrent IVF searches continue; mutex_ is
   * acquired exclusively only to append the precomputed assignments.
   *
   * @return True when nothing is left unsealed on return. False means the
   *         entries are still in the write buffer: the index is not trained
   *         yet, a concurrent training/reset replaced the layout they were
   *         assigned against, or another seal is already in flight. A caller
   *         that treats false as "drained" leaves the buffer to be rescanned by
   *         every subsequent query, so it must seal again instead.
   */
  bool SealBuffer();

  /**
   * @brief Search the write buffer with brute-force scan
   *
   * Takes shared lock on buffer_mutex_. Uses SIMD distance functions
   * with prefetching for optimal throughput.
   *
   * @param query_vec Query vector pointer
   * @param query_norm Pre-computed L2 norm of query vector
   * @param dimension Vector dimension
   * @param top_k Number of results to return
   * @return Vector of (score, compact_index) pairs sorted by score descending
   */
  std::vector<std::pair<float, size_t>> SearchBuffer(const float* query_vec, float query_norm, uint32_t dimension,
                                                     size_t top_k) const;

 private:
  /**
   * @brief Run K-means (Lloyd's algorithm) on a sample of vectors
   *
   * Touches no index state, so it runs without any lock held.
   *
   * @param matrix Full matrix pointer
   * @param sample_indices Indices of vectors to use for training
   * @param sample_size Number of training samples
   * @param dim Vector dimension
   * @param nlist Number of clusters (<= sample_size)
   * @param metric Similarity metric for assignment
   * @param max_iterations Iteration cap
   * @param convergence_threshold Stop when the largest centroid move falls below this
   * @param rng Generator for seeding and empty-cluster reseeding
   * @param centroids Output: nlist x dim centroid matrix
   * @param centroid_norms Output: L2 norm of each centroid
   */
  static void KMeansTrain(const float* matrix, const size_t* sample_indices, size_t sample_size, uint32_t dim,
                          uint32_t nlist, IvfMetric metric, uint32_t max_iterations, float convergence_threshold,
                          std::mt19937& rng, std::vector<float>& centroids, std::vector<float>& centroid_norms);

  /**
   * @brief Append a compact index to an inverted list
   *
   * Retires any entry the index already holds in another list, so an index is
   * never in two lists. Requires mutex_ held exclusively.
   */
  void AppendToListLocked(size_t cluster, size_t compact_index);

  /// Assign @p vec to its cluster and append @p compact_index there. Requires mutex_ held exclusively.
  void AssignAndAppendLocked(size_t compact_index, const float* vec, uint32_t dimension);

  /// Remove a compact index from its inverted list. Requires mutex_ held exclusively.
  void EraseIndexedLocked(size_t compact_index);

  /**
   * @brief Move the sealing tier back into the write buffer
   *
   * Entries superseded by a newer buffered embedding are dropped. Requires
   * buffer_mutex_ held exclusively.
   */
  void RestoreSealingToBufferLocked();

  /**
   * @brief Pick the inverted list a vector belongs to
   *
   * Nearest centroid under @p metric; a vector with no meaningful nearest
   * centroid (zero norm under cosine) is spread by @p compact_index % nlist.
   *
   * @param metric Similarity metric
   * @param centroids nlist x dim contiguous centroid matrix
   * @param centroid_norms Norm of each centroid
   * @param nlist Number of centroids (> 0)
   * @param vec Vector to assign
   * @param vec_norm L2 norm of @p vec (cosine only)
   * @param compact_index Compact index of @p vec
   * @param dim Vector dimension
   * @return Cluster id
   */
  static size_t AssignCluster(IvfMetric metric, const float* centroids, const float* centroid_norms, uint32_t nlist,
                              const float* vec, float vec_norm, size_t compact_index, uint32_t dim);

  /// Similarity under an explicit metric; see Similarity() for the contract.
  static float SimilarityFor(IvfMetric metric, const float* a, float norm_a, const float* b, float norm_b,
                             uint32_t dim);

  /**
   * @brief Find the nearest centroid for a vector
   * @param vec Pointer to vector data
   * @return Index of nearest centroid
   */
  size_t FindNearestCentroid(const float* vec) const;

  /**
   * @brief Find the nprobe nearest centroids for a vector
   * @param vec Pointer to vector data
   * @param nprobe Number of centroids to return
   * @return Vector of centroid indices sorted by distance (nearest first)
   */
  std::vector<size_t> FindNearestCentroids(const float* vec, uint32_t nprobe) const;

  /**
   * @brief Compute the configured-metric similarity between two vectors
   *
   * Returns a "higher = more similar" score for the index's metric, so that
   * the same max-selection logic works for cosine, dot, and L2.
   *
   * @param a First vector
   * @param norm_a Pre-computed L2 norm of @p a (used by cosine only)
   * @param b Second vector
   * @param norm_b Pre-computed L2 norm of @p b (used by cosine only)
   * @param dim Vector dimension
   * @return Similarity score, or -infinity when cosine is undefined (zero norm)
   */
  float Similarity(const float* a, float norm_a, const float* b, float norm_b, uint32_t dim) const;

  /**
   * @brief Score a search candidate against the query
   *
   * Same as Similarity except that a cosine-undefined (zero-norm) pair scores
   * 0.0 instead of -infinity, which is what the brute-force and HNSW kernels
   * return. Ranking a zero-norm vector rather than dropping it keeps the set of
   * items a query can return independent of the configured index type. Cluster
   * assignment keeps the -infinity sentinel because it has to recognise "no
   * meaningful centroid" and spread such vectors deliberately.
   *
   * @param a First vector
   * @param norm_a Pre-computed L2 norm of @p a (used by cosine only)
   * @param b Second vector
   * @param norm_b Pre-computed L2 norm of @p b (used by cosine only)
   * @param dim Vector dimension
   * @return Similarity score usable for top-k selection
   */
  float ScoreCandidate(const float* a, float norm_a, const float* b, float norm_b, uint32_t dim) const;

  Config config_;
  /// Operator-configured nlist (0 = auto-scale). config_.nlist holds the
  /// effective value derived from it for the current training run.
  uint32_t configured_nlist_;
  /// Vector dimension. Atomic because AppendToBuffer (buffer_mutex_ only) reads
  /// it concurrently with Train (mutex_ only) writing it.
  std::atomic<uint32_t> dimension_;
  bool trained_ = false;

  /// Centroids: nlist x dimension contiguous matrix
  std::vector<float> centroids_;
  /// Pre-computed L2 norms of centroids
  std::vector<float> centroid_norms_;

  /// Inverted lists: cluster_id -> list of compact indices
  std::vector<std::vector<size_t>> inverted_lists_;

  /// compact_index -> cluster whose list holds it (kNoCluster when unsealed).
  /// Lets an overwrite or removal retire the sealed entry without scanning every
  /// list.
  std::vector<uint32_t> cluster_of_;

  /// Bumped whenever the trained IVF layout changes. SealBuffer uses this to
  /// discard an off-lock assignment if training/reset changed the centroids
  /// before it could be committed.
  uint64_t layout_generation_ = 0;

  /// Reader-writer lock for IVF structures (centroids, inverted lists)
  mutable std::shared_mutex mutex_;

  /// True while Train() is executing (prevents concurrent training attempts)
  std::atomic<bool> training_in_progress_{false};

  /// A vector added or removed while Train() runs without mutex_. Replayed after
  /// the new layout is installed.
  struct PendingChange {
    size_t compact_index;
    bool removed;
    std::vector<float> vector;  ///< Empty for a removal
  };

  /// Guarded by mutex_. True from the start of a training run until install.
  bool recording_changes_ = false;
  std::vector<PendingChange> change_log_;

  /// Invoked by Train() after k-means and before install, with no lock held.
  std::function<void()> train_hook_;

  // =========================================================================
  // Write buffer state
  // =========================================================================

  /// Compact indices of vectors in the write buffer
  std::vector<size_t> buffer_indices_;

  /// Contiguous vector data for buffer entries [n x dimension_]
  std::vector<float> buffer_vectors_;

  /// L2 norm of each tier entry; maintained for cosine only (0 otherwise).
  std::vector<float> buffer_norms_;
  std::vector<float> sealing_norms_;

  /// Entries currently being assigned to clusters. They remain searchable
  /// until the IVF commit publishes them, so sealing never creates a gap.
  std::vector<size_t> sealing_indices_;
  std::vector<float> sealing_vectors_;

  /// compact_index -> slot in the tier beside it. Every tier lookup (the
  /// upsert-dedup on append, the removal, and the two membership tests a seal
  /// performs) goes through these, so no operation costs more as the buffer
  /// fills: a linear scan made one append proportional to the entries already
  /// pending, which is work done under an exclusive lock. Each tier's map holds
  /// exactly one entry per index in the tier, and its indices are unique.
  std::unordered_map<size_t, size_t> buffer_slots_;
  std::unordered_map<size_t, size_t> sealing_slots_;

  /// Separate reader-writer lock for write buffer (independent of mutex_)
  mutable std::shared_mutex buffer_mutex_;
};

}  // namespace nvecd::vectors
