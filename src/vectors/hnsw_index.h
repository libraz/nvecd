/**
 * @file hnsw_index.h
 * @brief HNSW (Hierarchical Navigable Small World) approximate nearest neighbor index
 *
 * Implements the HNSW algorithm for fast approximate nearest neighbor search.
 * Multi-layer graph structure where layer 0 is the densest (2*M connections)
 * and higher layers have M connections each.
 *
 * Key properties:
 * - O(log N) search complexity
 * - Recall@10 of 0.99 at ef_search=10 and 1.00 by ef_search=64, measured on
 *   50k clustered vectors; see tests/benchmark/ann_recall_benchmark.cpp
 * - Supports incremental insertion and logical deletion
 *
 * The index holds no copy of the vectors: a node reads its row of the RowView
 * each call is handed. Before a row is overwritten its owner calls
 * OnRowReplace, which copies the old row into the stash and tombstones the
 * node, so the graph keeps routing through it unchanged. Rebuild empties the
 * stash.
 *
 * Thread-safety:
 * - Search: concurrent reads allowed (shared_mutex)
 * - Add/MarkDeleted/Rebuild/OnRowReplace: exclusive lock taken internally
 *
 * Reference: "Efficient and robust approximate nearest neighbor search using
 * Hierarchical Navigable Small World graphs" (Malkov & Yashunin, 2018)
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "vectors/ann_index.h"

namespace nvecd::vectors {

/**
 * @brief HNSW index for approximate nearest neighbor search
 */
class HnswIndex : public AnnIndex {
 public:
  /**
   * @brief HNSW configuration parameters
   */
  struct Config {
    uint32_t m = 16;                        ///< Number of connections per node (upper layers)
    uint32_t ef_construction = 200;         ///< Search width during construction
    uint32_t ef_search = 50;                ///< Search width during query (higher = better recall)
    uint32_t max_elements = 0;              ///< Pre-allocate capacity (0 = grow dynamically)
    float rebuild_tombstone_ratio = 0.25F;  ///< Tombstone ratio at which NeedsCompaction() turns true
    uint32_t rebuild_min_nodes = 64;        ///< Minimum graph size before NeedsCompaction() can turn true
    uint32_t seed = 0;                      ///< Level-assignment RNG seed (0 = system entropy)
  };

  /**
   * @brief Times a search thread had to grow its reusable visited-marks buffer
   *
   * Process-wide. Stays flat across repeated searches on a warm thread; a
   * per-search allocation would advance it on every call.
   */
  static uint64_t VisitedBufferAllocations();

  /**
   * @brief Construct HNSW index
   * @param dimension Vector dimension
   * @param distance_func Distance function (higher = more similar)
   * @param config HNSW configuration
   */
  HnswIndex(uint32_t dimension, DistanceFunc distance_func, const Config& config);

  ~HnswIndex() override = default;

  // Non-copyable
  HnswIndex(const HnswIndex&) = delete;
  HnswIndex& operator=(const HnswIndex&) = delete;

  // Movable
  HnswIndex(HnswIndex&&) noexcept;
  HnswIndex& operator=(HnswIndex&&) noexcept;

  // =========================================================================
  // AnnIndex interface
  // =========================================================================

  /// Over a live @p compact_index, the replaced row must have been reported
  /// through OnRowReplace first, or the retired node reads the new row.
  void Add(uint32_t compact_index, const RowView& rows) override;
  /// Tombstones only; the graph changes only where rows are handed in.
  void MarkDeleted(uint32_t compact_index) override;
  std::vector<std::pair<uint32_t, float>> Search(const float* query, uint32_t top_k,
                                                 const RowView& rows) const override;
  void Rebuild(const RowView& rows, const std::vector<bool>* deleted) override;
  uint32_t Dimension() const override;
  uint32_t Size() const override;
  /** @brief Bytes owned by nodes, adjacency lists, norms and the stash. */
  size_t MemoryUsage() const override;
  /// Moves @p old_row into the stash for the node reading that row and tombstones the node.
  void OnRowReplace(size_t compact_index, const float* old_row) override;

  // =========================================================================
  // HNSW-specific methods
  // =========================================================================

  /**
   * @brief Set search width (ef) for queries
   * @param ef_search New ef_search value (clamped to >= top_k during search)
   */
  void SetEfSearch(uint32_t ef_search);

  /**
   * @brief Get current ef_search value
   */
  uint32_t GetEfSearch() const;

  /**
   * @brief Get the maximum layer in the graph
   */
  uint32_t GetMaxLevel() const;

  /**
   * @brief Get total number of nodes (including deleted)
   */
  uint32_t GetNodeCount() const;

  /** @brief Get the number of retired nodes. */
  uint32_t GetTombstoneCount() const;

  /**
   * @brief Whether the tombstone ratio has reached the compaction threshold
   *
   * The owner compacts by calling Rebuild over its rows.
   */
  bool NeedsCompaction() const;

  /** @brief Bytes held by vectors of replaced rows; zero after Rebuild. */
  size_t StashBytes() const;

 private:
  static constexpr uint32_t kNotStashed = UINT32_MAX;
  /// Internal id meaning "no node": an empty graph's entry point, an unmapped compact index.
  static constexpr uint32_t kNoNode = UINT32_MAX;

  /// Node in the HNSW graph
  struct Node {
    uint32_t compact_index = 0;         ///< Row the node reads while not stashed
    uint32_t stash_slot = kNotStashed;  ///< Row of stash_ holding the vector of a replaced row
    uint32_t level = 0;                 ///< Maximum layer this node exists in
    bool deleted = false;               ///< Logical deletion flag
    /// Neighbors per level: neighbors[l] = list of internal node IDs
    std::vector<std::vector<uint32_t>> neighbors;
  };

  /**
   * @brief Select a random level for a new node
   *
   * Level is drawn from geometric distribution: P(level=l) = (1/m_l)^l
   * where m_l = 1/ln(M). This ensures exponentially fewer nodes at higher levels.
   */
  uint32_t RandomLevel();

  /// Insert row @p compact_index of @p rows while mutex_ is already held exclusively.
  void AddLocked(uint32_t compact_index, const RowView& rows);

  /// Node mapped to @p compact_index, if any and inside nodes_ (mutex_ held).
  std::optional<uint32_t> InternalIdLocked(size_t compact_index) const;

  /// Tombstone @p internal_id unless it already is (mutex_ held exclusively).
  void RetireNodeLocked(uint32_t internal_id);

  /**
   * @brief Greedy search from entry point at a single layer
   *
   * Returns the ef closest nodes to the query at the given layer.
   *
   * @param query Query vector
   * @param entry_node Starting node (internal ID)
   * @param layer Layer to search
   * @param ef Number of candidates to track
   * @return Vector of (distance, internal_node_id) pairs, sorted ascending by distance
   */
  std::vector<std::pair<float, uint32_t>> SearchLayer(const RowView& rows, const float* query, float query_norm,
                                                      uint32_t entry_node, uint32_t layer, uint32_t ef) const;

  /**
   * @brief Greedily walk the upper layers toward the query
   *
   * At each layer from @p top_level down to @p stop_level + 1, hops to the
   * best-scoring neighbor until no neighbor improves.
   *
   * @param entry_node Starting node (internal ID)
   * @param top_level First layer to descend
   * @param stop_level Layer to stop above (not searched)
   * @return Internal ID of the closest node found
   */
  uint32_t GreedyDescend(const RowView& rows, const float* query, float query_norm, uint32_t entry_node, int top_level,
                         int stop_level) const;

  /**
   * @brief Select neighbors using the diversity heuristic
   *
   * From a candidate set, select up to max_count neighbors, keeping a
   * candidate only when it lies closer to the inserted point than to any
   * neighbor already selected (Malkov & Yashunin, Algorithm 4). This
   * preserves the long-range edges a nearest-M selection would discard.
   *
   * @param candidates (similarity, node_id) pairs, best first
   * @param max_count Maximum number of neighbors to select
   * @return Selected neighbor node IDs
   */
  std::vector<uint32_t> SelectNeighbors(const RowView& rows, const std::vector<std::pair<float, uint32_t>>& candidates,
                                        uint32_t max_count) const;

  /**
   * @brief Similarity between two indexed nodes
   */
  float NodeToNodeSimilarity(const RowView& rows, uint32_t lhs, uint32_t rhs) const;

  /**
   * @brief Re-select a node's links on one layer when they exceed max_conn
   */
  void PruneLinksLocked(const RowView& rows, uint32_t node_id, uint32_t layer, uint32_t max_conn);

  /**
   * @brief Get the vector data for an internal node: its stash slot, else its row
   */
  const float* GetNodeVector(const RowView& rows, uint32_t internal_id) const;

  /**
   * @brief Compute distance between query and an internal node
   */
  float ComputeDistance(const RowView& rows, const float* query, float query_norm, uint32_t internal_id) const;

  /**
   * @brief Maximum number of neighbors at a given level
   */
  uint32_t MaxNeighbors(uint32_t level) const;

  Config config_;
  uint32_t dimension_;
  DistanceFunc distance_func_;

  /// All nodes in the graph (indexed by internal ID)
  std::vector<Node> nodes_;

  /// Vectors of replaced rows, [slot x dimension]; only tombstoned nodes read them.
  std::vector<float> stash_;

  /// L2 norms aligned with nodes_; used to avoid repeated cosine norms.
  std::vector<float> vector_norms_;

  /// True only for the cosine raw-pointer metric.
  bool use_cosine_prenorm_ = false;

  /// Map from compact_index to internal node ID
  std::vector<uint32_t> compact_to_internal_;

  /// Entry point node (internal ID), kNoNode if empty
  uint32_t entry_point_ = kNoNode;

  /// Maximum level in the current graph
  uint32_t max_level_ = 0;

  /// Number of active (non-deleted) nodes
  uint32_t active_count_ = 0;

  /// Level multiplier: 1/ln(M)
  double level_mult_ = 0.0;

  /// Random number generator for level selection
  mutable std::mt19937 rng_;

  /// Reader-writer lock
  mutable std::shared_mutex mutex_;
};

}  // namespace nvecd::vectors
