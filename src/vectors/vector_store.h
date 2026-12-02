/**
 * @file vector_store.h
 * @brief Vector storage and retrieval with dimension validation
 *
 * Thread-safe storage for high-dimensional vectors with automatic
 * dimension validation and optional normalization.
 *
 * Uses compact contiguous storage as the single source of truth
 * for optimal search performance and reduced memory usage.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "config/config.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/ann_index.h"

namespace nvecd::vectors {

/**
 * @brief Vector data with metadata
 */
struct Vector {
  std::vector<float> data;  ///< Vector components
  bool normalized = false;  ///< Whether vector is L2-normalized

  Vector() = default;
  Vector(std::vector<float> data_, bool normalized_ = false) : data(std::move(data_)), normalized(normalized_) {}

  /**
   * @brief Get vector dimension
   * @return Number of components
   */
  size_t Dimension() const { return data.size(); }
};

/**
 * @brief Vector store statistics
 */
struct VectorStoreStatistics {
  size_t vector_count = 0;  ///< Number of stored vectors
  size_t dimension = 0;     ///< Vector dimension
  size_t memory_bytes = 0;  ///< Estimated memory usage in bytes
};

/**
 * @brief Thread-safe vector storage
 *
 * Stores vectors with string IDs and enforces consistent dimensions.
 * Supports concurrent reads and exclusive writes.
 *
 * Uses compact contiguous storage (matrix_ + norms_) as the single
 * source of truth. Deleted entries are tracked with tombstones and
 * defragmented when fragmentation exceeds 25%.
 *
 * Thread-safety:
 * - Multiple concurrent readers (GetVector, GetAllIds, etc.)
 * - Exclusive writer (SetVector, DeleteVector)
 *
 * Example:
 * @code
 * VectorStore store(config);
 * std::vector<float> vec = {0.1f, 0.2f, 0.3f};
 * auto result = store.SetVector("item1", vec);
 * if (result) {
 *   auto retrieved = store.GetVector("item1");
 * }
 * @endcode
 */
class VectorStore {
 public:
  /// Largest dimension the store accepts. Every entry point that admits a
  /// dimension checks against this one constant.
  static constexpr size_t kMaxDimension = 4096;

  /**
   * @brief Construct vector store with configuration
   * @param config Vector store configuration
   */
  explicit VectorStore(config::VectorsConfig config);

  /** Validate a vector mutation without changing store state. */
  utils::Expected<void, utils::Error> ValidateVector(const std::string& vector_id, const std::vector<float>& vec) const;

  /**
   * @brief Store a vector with ID
   *
   * If dimension is not yet set (first vector), uses the dimension of this vector.
   * Otherwise, validates that dimension matches existing vectors.
   *
   * @param vector_id Vector ID (e.g., item ID)
   * @param vec Vector data
   * @param normalize Whether to normalize the vector to unit length
   * @return Expected<void, Error> Success or error
   */
  utils::Expected<void, utils::Error> SetVector(const std::string& vector_id, const std::vector<float>& vec,
                                                bool normalize = false);

  /**
   * @brief Adopt a persisted dimension for a store that holds no vectors
   *
   * Restore paths (snapshot load, crash recovery) have to re-establish the
   * dimension even when the persisted corpus is empty, because a store whose
   * dimension is unset accepts the next vector at any size and silently stops
   * rejecting a mismatched embedding model. This is the only way to set the
   * dimension without a vector payload, and it applies the same range check
   * SetVector applies, so restoring cannot relax a rule the live path enforces.
   *
   * @param dimension Persisted vector dimension (1..kMaxDimension)
   * @return Success, or kVectorInvalidDimension for an out-of-range value, or
   *         kVectorDimensionMismatch when the store already holds vectors of a
   *         different dimension
   */
  utils::Expected<void, utils::Error> RestoreDimension(size_t dimension);

  /**
   * @brief Retrieve a vector by ID
   *
   * @param vector_id Vector ID
   * @return Optional vector (nullopt if not found)
   */
  std::optional<Vector> GetVector(const std::string& vector_id) const;

  /**
   * @brief Delete a vector by ID
   *
   * @param vector_id Vector ID
   * @return True if deleted, false if not found
   */
  bool DeleteVector(const std::string& vector_id);

  /**
   * @brief Check if a vector exists
   *
   * @param vector_id Vector ID
   * @return True if vector exists
   */
  bool HasVector(const std::string& vector_id) const;

  /**
   * @brief Get all vector IDs
   * @return Vector of all IDs
   */
  std::vector<std::string> GetAllIds() const;

  /**
   * @brief Get number of stored vectors
   * @return Vector count
   */
  size_t GetVectorCount() const;

  /**
   * @brief Get the dimension of stored vectors
   *
   * Returns 0 if no vectors have been stored yet, or the dimension
   * of the first vector stored.
   *
   * @return Vector dimension (0 if empty)
   */
  size_t GetDimension() const { return dimension_.load(std::memory_order_acquire); }

  /** @brief Get the current corpus layout/content generation. */
  uint64_t GetGeneration() const { return generation_.load(std::memory_order_acquire); }

  /**
   * @brief Clear all vectors
   */
  void Clear();

  /** Exchange snapshot-managed state with a staged vector store. The row-replace observer stays. */
  void SwapState(VectorStore& other);

  /// Called under the exclusive lock just before a row is overwritten in place:
  /// an update of an existing id, or a freed slot taken by a new id. Not called
  /// when every row moves (compaction, Clear, SwapState); those advance the
  /// generation instead. Must not call back into the store.
  using RowReplaceObserver = std::function<void(size_t compact_index, const float* old_row)>;

  /// Install the single observer; an empty function removes it.
  void SetRowReplaceObserver(RowReplaceObserver observer);

  /**
   * @brief Get vector store statistics
   * @return Statistics snapshot
   */
  VectorStoreStatistics GetStatistics() const;

  /**
   * @brief Get estimated memory usage in bytes
   * @return Estimated memory usage
   */
  size_t MemoryUsage() const;

  /**
   * @brief Get number of vectors in compact storage (including tombstones)
   * @return Total number of slots in compact matrix
   */
  size_t GetCompactCount() const;

  /**
   * @brief Get pointer to vector data at given index in compact storage
   *
   * Caller MUST hold read lock via AcquireReadLock().
   *
   * @param idx Row index in compact matrix
   * @return Pointer to first element of the vector
   */
  const float* GetMatrixRow(size_t idx) const;

  /**
   * @brief Get pre-computed L2 norm for vector at given index
   *
   * Caller MUST hold read lock via AcquireReadLock().
   *
   * @param idx Row index in compact matrix
   * @return L2 norm of the vector
   */
  float GetNorm(size_t idx) const;

  /**
   * @brief Acquire read lock for external batch operations
   * @return Shared lock guard
   */
  std::shared_lock<std::shared_mutex> AcquireReadLock() const;

  /**
   * @brief Acquire write lock for snapshot consistency
   * @return Unique lock guard
   */
  std::unique_lock<std::shared_mutex> AcquireWriteLock();

  /**
   * @brief Snapshot of compact storage for read access
   *
   * The snapshot OWNS a shared (read) lock on the store for its entire
   * lifetime. All pointers and map references remain valid as long as the
   * snapshot object is alive. This makes concurrent reallocation
   * (SetVector/DeleteVector) and defragmentation impossible while any thread
   * holds a snapshot, eliminating dangling-pointer / torn-read hazards.
   *
   * Because it holds a lock, the snapshot is move-only and must be kept
   * alive (not bound to a temporary) for the full duration the pointers and
   * maps are used.
   *
   * @warning A thread holding a snapshot must NOT call any method that takes
   *          the write lock (SetVector/DeleteVector/Defragment/Clear) on the
   *          same store, or it will self-deadlock. Read-only accessors that
   *          take a shared lock (GetCompactIndex/HasVector/...) are safe with
   *          C++17 std::shared_mutex recursive shared acquisition only if the
   *          implementation permits it; prefer reading the snapshot members or
   *          the *Locked variants below instead.
   */
  struct CompactSnapshot {
    const float* matrix = nullptr;  ///< Pointer to contiguous matrix
    const float* norms = nullptr;   ///< Pointer to norm array
    size_t count = 0;               ///< Number of vectors (including tombstones)
    size_t active_count = 0;        ///< Number of live vectors (excluding tombstones)
    size_t dim = 0;                 ///< Vector dimension
    uint64_t generation = 0;        ///< Corpus layout/content generation
    const std::unordered_map<std::string, size_t>* id_to_idx = nullptr;
    const std::vector<std::string>* idx_to_id = nullptr;
    const std::vector<bool>* deleted = nullptr;  ///< Tombstone flags per slot

    /// Read lock held for the lifetime of this snapshot (move-only).
    std::shared_lock<std::shared_mutex> lock;

    /**
     * @brief Check whether the store had no data when snapshotted
     * @return True if there are no vectors (matrix is null / count is zero)
     */
    bool Empty() const { return matrix == nullptr || count == 0; }

    /**
     * @brief Check if slot at given index is a tombstone (no extra locking)
     * @param idx Row index in compact matrix
     * @return True if the slot is deleted
     */
    bool IsDeleted(size_t idx) const { return deleted != nullptr && idx < deleted->size() && (*deleted)[idx]; }

    /// The rows and norms as an ANN index reads them; valid while the snapshot lives.
    RowView Rows() const { return RowView{matrix, norms, dim, count}; }
  };

  /**
   * @brief Get a snapshot of compact storage that holds a read lock
   *
   * Acquires a shared (read) lock and moves it into the returned snapshot so
   * the lock is held until the snapshot is destroyed. All returned pointers
   * and map references stay valid for the snapshot's lifetime.
   *
   * @return CompactSnapshot owning a read lock; Empty() is true if no data
   */
  CompactSnapshot GetCompactSnapshot() const;

  /**
   * @brief Get index for a given ID in compact storage
   * @param id Vector ID to look up
   * @return Index in compact matrix, or nullopt if not found
   */
  std::optional<size_t> GetCompactIndex(const std::string& id) const;

  /**
   * @brief Remove tombstones when fragmentation exceeds threshold
   *
   * Rebuilds compact storage by copying only non-deleted entries.
   * Called automatically when tombstone ratio exceeds 25%.
   * Thread-safe: acquires exclusive lock internally.
   *
   * @return true if rows were rewritten, in which case the generation advanced
   *         and every compact index is invalid. A delete that triggers the
   *         automatic compaction advances the generation by two.
   */
  bool Defragment();

 private:
  /// Validate vector input and return its already-computed L2 norm.
  utils::Expected<float, utils::Error> ValidateVectorAndGetNorm(const std::string& vector_id,
                                                                const std::vector<float>& vec) const;

  /// @brief Replace existing row @p idx with @p data (its size is the store's dimension); caller holds unique_lock
  void OverwriteRowLocked(size_t idx, const std::vector<float>& data, float norm, bool normalize);

  /// @brief Internal defragment that assumes caller holds unique_lock
  /// @return true if rows were rewritten (compact indices changed)
  bool DefragmentLocked();

  /// @brief Internal memory usage calculation that assumes caller holds lock
  size_t MemoryUsageLocked() const;
  config::VectorsConfig config_;  ///< Configuration

  mutable std::shared_mutex mutex_;      ///< Reader-writer lock
  std::atomic<size_t> dimension_{0};     ///< Fixed dimension (0 = not set)
  std::atomic<uint64_t> generation_{0};  ///< Bumped after every published corpus mutation

  // Compact storage (single source of truth)
  std::vector<float> matrix_;                          ///< [n x dim] contiguous float array
  std::vector<float> norms_;                           ///< [n] pre-computed L2 norms
  std::vector<bool> normalized_;                       ///< [n] whether input was normalized on write
  std::unordered_map<std::string, size_t> id_to_idx_;  ///< ID -> row index
  std::vector<std::string> idx_to_id_;                 ///< row index -> ID

  // Tombstone tracking
  std::vector<bool> deleted_;       ///< Tombstone flags per slot
  std::vector<size_t> free_slots_;  ///< Reusable tombstone slots (LIFO)
  size_t active_count_ = 0;         ///< Number of non-deleted vectors
  size_t tombstone_count_ = 0;      ///< Number of deleted slots

  RowReplaceObserver row_replace_observer_;  ///< Guarded by mutex_
};

}  // namespace nvecd::vectors
