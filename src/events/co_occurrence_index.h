/**
 * @file co_occurrence_index.h
 * @brief Co-occurrence scoring index for event-based similarity
 *
 * Tracks which items co-occur in event contexts and provides similarity
 * scores based on co-occurrence patterns. Edges and popularity are defined by
 * the item states of every context and updated by the difference each state
 * transition makes. Decay is lazy: it advances one position, each row records
 * the position its stored values are expressed at, and readers apply the
 * factor between the two.
 *
 * Item names are interned into a private reference-counted id table: rows are
 * indexed by id and hold flat id -> value tables. Every ordering that reaches
 * results or state compares names, never ids, since id values depend on the
 * order names were first seen.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "events/item_id_table.h"
#include "events/item_state.h"
#include "events/seed_weight.h"
#include "events/validated.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/flat_u32_map.h"
#include "utils/wire_limits.h"

namespace nvecd::events {

/**
 * @brief Whether @p alpha is a decay factor ApplyDecay applies
 *
 * The one domain shared by config validation, the live decay pass and WAL
 * replay, so no maintenance record can be logged that replay then rejects:
 * finite and in [0, 1], where 0 clears the index.
 */
inline bool IsValidDecayAlpha(double alpha) {
  return std::isfinite(alpha) && alpha >= 0.0 && alpha <= 1.0;
}

/// Popularity entries kept ordered so GetTopItems needs no scan within this many: the largest
/// top_k plus the most ids one search may exclude.
inline constexpr size_t kTopItemsCacheCapacity = utils::kMaxTopKSchemaMax + utils::kMaxExcludeIds;

/// Entries the ordered popularity set may fall short of its capacity before a scan refills it,
/// so a run of demotions costs one scan per this many.
inline constexpr size_t kTopItemsRebuildSlack = 1000;

/// An edge whose magnitude is below this (or below min_support when that is set) counts as absent.
inline constexpr double kMinEdgeMagnitude = 1e-6;

/// A popularity score at or below this counts as absent.
inline constexpr double kMinItemScore = 1e-6;

/// Gap between the decay position and the popularity base position past which stored popularity
/// values are rescaled; exp() of it stays far inside the double range.
inline constexpr double kPopularityRebaseLog = 600.0;

/// How an edge read for ranking is scaled before it is returned.
enum class EdgeNorm : uint8_t {
  kNone,        ///< The effective edge value as stored
  kPopularity,  ///< C_ij / sqrt(max(P_i, floor) * max(P_j, floor)) over effective popularity P
};

/// Popularity below which an item is not divided by: one state of the smallest positive score, undecayed.
inline constexpr double kPopularityNormFloor = 1.0;

class CoOccurrenceEdgeValidator;

/**
 * @brief One symmetric co-occurrence edge
 */
struct CoOccurrenceEdge {
  std::string item1;  ///< First item ID
  std::string item2;  ///< Second item ID
  double score;       ///< Score to store in both directions
};

/// @brief A co-occurrence edge that satisfies every index invariant.
using ValidatedEdge = Validated<CoOccurrenceEdge, CoOccurrenceEdgeValidator>;

/**
 * @brief Sole producer of ValidatedEdge
 *
 * The ingestion paths cannot produce a self-edge or a non-finite score: they
 * skip self-pairs and multiply two bounded state scores. Direct writers
 * (snapshot restore) mint here so an untrusted snapshot cannot introduce an
 * edge the live path could never have built -- a self-edge corrupts the map
 * during pruning, a non-finite score breaks the strict weak ordering of every
 * later sort. A score of exactly 0.0 is a value, not a violation.
 */
class CoOccurrenceEdgeValidator {
 public:
  /**
   * @brief Check the index invariants and mint a ValidatedEdge
   * @param item1 First item ID
   * @param item2 Second item ID
   * @param score Score to store in both directions
   * @return Expected<ValidatedEdge, Error> The validated edge or the reason it
   *         was rejected
   */
  static utils::Expected<ValidatedEdge, utils::Error> Validate(const std::string& item1, const std::string& item2,
                                                               double score);
};

/**
 * @brief Co-occurrence index statistics
 */
struct CoOccurrenceIndexStatistics {
  size_t tracked_ids = 0;               ///< Number of item IDs that have a row
  size_t co_pairs = 0;                  ///< Number of co-occurrence pairs (undirected)
  size_t directed_pairs = 0;            ///< Stored directed edges, sub-threshold ones included
  size_t memory_bytes = 0;              ///< Estimated memory usage in bytes
  uint64_t decay_runs = 0;              ///< Decays applied with alpha < 1
  uint64_t last_decay_duration_us = 0;  ///< Time the newest such decay held the exclusive lock
  uint64_t sweep_passes = 0;            ///< Full passes the sweeper completed
  uint64_t sweep_removed = 0;           ///< Directed edges the sweeper removed
};

/**
 * @brief One seed's share of a weighted neighbour sum: its weight times its co-occurrence score
 */
struct SeedContribution {
  std::string seed_id;  ///< Seed item ID
  double value{0.0};    ///< Seed weight x co-occurrence score
};

/**
 * @brief Weighted co-occurrence sums over a seed list
 */
struct WeightedNeighborSums {
  std::unordered_map<std::string, double> sums;  ///< Neighbour ID -> sum over seeds of weight x score
  /// Neighbour ID -> per-seed contributions; filled only when requested
  std::unordered_map<std::string, std::vector<SeedContribution>> contributions;
};

/**
 * @brief Co-occurrence index for event-based similarity
 *
 * Maintains a symmetric matrix of co-occurrence scores between items and a
 * popularity score per item. For the states a context holds:
 * - its contribution to edge (i, j) is s_i * s_j * T(|t_i - t_j|) * D(max(L_i, L_j))
 * - its contribution to the popularity of i is s_i * D(L_i)
 *
 * where s is the score, t the timestamp, L the state's decay position, T the
 * temporal weight (1 when disabled) and D(P) = exp(-(L_now - P)), or 0 for a
 * position at or below the floor. A retraction subtracts what is left of a
 * contribution and stops at zero, so an edge that pruning already removed
 * never turns negative.
 *
 * Thread-safety:
 * - Multiple concurrent readers (GetSimilar, GetScore)
 * - Exclusive writer (ApplyTransition, RetractContext, RetractLeadingStates, ApplyDecay, SweepSlice)
 *
 * Example:
 * @code
 * CoOccurrenceIndex index;
 * auto result = store.ApplyEvent("user123", "item1", 10, EventType::SET, 0, index.GetDecayLog());
 * if (result && result->transition) {
 *   index.ApplyTransition(*result->transition, {});
 * }
 * auto similar = index.GetSimilar("item1", 10);
 * @endcode
 */
class CoOccurrenceIndex {
 public:
  /**
   * @brief Configuration for pruning behavior
   */
  struct Config {
    uint32_t max_neighbors_per_item = 0;    ///< Max neighbors per item (0 = unlimited)
    float min_support = 0.0F;               ///< Min score threshold (0 = no pruning)
    uint32_t negative_max_propagation = 1;  ///< Max hops for negative signal (0 = disabled)
  };

  /**
   * @brief Construct empty co-occurrence index with default config
   */
  CoOccurrenceIndex() = default;

  /**
   * @brief Construct co-occurrence index with pruning config
   * @param config Pruning configuration
   */
  explicit CoOccurrenceIndex(const Config& config);

  /**
   * @brief Options controlling how a state transition updates the index
   */
  struct IngestOptions {
    bool temporal_enabled = false;  ///< Enable temporal decay weighting
    double half_life_sec = 0.0;     ///< Half-life in seconds for temporal decay
    bool negative_signals = false;  ///< Apply negative signal on DEL events
    double negative_weight = 0.0;   ///< Weight for negative signal reduction
  };

  /**
   * @brief Apply the difference one state transition makes
   *
   * Under one exclusive lock: subtracts what is left of the replaced state's
   * contribution to its popularity and to the edge with every other state of
   * the context, adds the new state's contribution, applies the negative
   * signal when the transition carries one and the option enables it, drops
   * touched edges that fell below the threshold and enforces the retention
   * bounds on the rows it touched. A transition that carries an evicted state
   * retracts that state against the same other states first, under the same
   * lock.
   *
   * @param transition Transition produced by the event store
   * @param options Temporal / negative-signal options
   */
  void ApplyTransition(const StateTransition& transition, const IngestOptions& options);

  /**
   * @brief Subtract everything a removed context still contributes
   *
   * Retracts the states one at a time against the states after it, so every
   * pair is subtracted once. The exclusive lock is retaken per state, which
   * lets readers in between; the retention bounds are enforced once at the
   * end. Negative signals do not fire. Cost grows with the square of the
   * number of states.
   *
   * @param states States of the removed context, oldest first
   * @param options Temporal options the contributions were added with
   */
  void RetractContext(std::vector<ItemState> states, const IngestOptions& options);

  /**
   * @brief Subtract what the first @p count states of a context still contribute
   *
   * RetractContext() limited to the leading states: each is retracted against
   * every state after it, so a pair of two kept states is left alone. The
   * retention bounds are enforced on the rows of all @p states.
   *
   * @param states States of the context before the drop, oldest first
   * @param count Leading states to retract
   * @param options Temporal options the contributions were added with
   */
  void RetractLeadingStates(std::vector<ItemState> states, size_t count, const IngestOptions& options);

  /**
   * @brief Get the number of co-occurring neighbors for an item
   * @param item_id Item ID
   * @return Number of neighbors at or above the threshold (0 if item not found)
   */
  size_t GetNeighborCount(const std::string& item_id) const;

  /**
   * @brief Get the number of neighbors GetSimilar can return (score > 0)
   * @param item_id Item ID
   * @return Number of positively scored neighbors (0 if item not found)
   */
  size_t GetPositiveNeighborCount(const std::string& item_id) const;

  /**
   * @brief Get the generation counter (advanced when co-occurrence state changes)
   * @return Current generation value
   */
  uint64_t GetGeneration() const { return generation_.load(std::memory_order_acquire); }

  /**
   * @brief Popularity generation, advanced only when an effective popularity a reader sees changes
   *
   * Independent of GetGeneration(): a sweep that drops entries readers already
   * treat as absent, a restore, a clear and a decay leave it alone.
   *
   * @return Current popularity generation
   */
  uint64_t GetPopularityGeneration() const { return popularity_generation_.load(std::memory_order_acquire); }

  /**
   * @brief Get similar items based on co-occurrence scores
   *
   * Returns the top-k items with highest co-occurrence scores with the
   * given item, sorted by score descending, ties by ascending ID. Under
   * EdgeNorm::kPopularity the rank and the top-k cut use the returned float,
   * so rows equal as floats order by ID even when their doubles differ.
   *
   * @param item_id Item ID to find similar items for
   * @param top_k Maximum number of results
   * @param norm How each edge is scaled
   * @return Vector of (item_id, score) pairs, sorted by score descending
   */
  std::vector<std::pair<std::string, float>> GetSimilar(const std::string& item_id, int top_k,
                                                        EdgeNorm norm = EdgeNorm::kNone) const;

  /**
   * @brief Get co-occurrence score between two items
   *
   * @param item_id_1 First item ID
   * @param item_id_2 Second item ID
   * @return Co-occurrence score (0.0 if no co-occurrence)
   */
  float GetScore(const std::string& item_id_1, const std::string& item_id_2) const;

  /**
   * @brief Apply exponential decay to all scores
   *
   * Records @p decay_time_sec as the newest decay time, then advances the
   * decay position by -ln(alpha) without visiting any entry. Alpha 1 only
   * records the time; alpha 0 clears the index and raises the floor so states
   * set before the clear retract nothing. An alpha outside IsValidDecayAlpha()
   * is ignored.
   *
   * @param alpha Decay factor (typically 0.99)
   * @param decay_time_sec Unix seconds this decay is scheduled at
   */
  void ApplyDecay(double alpha, uint64_t decay_time_sec);

  /// @brief Decay position: the sum of -ln(alpha) over every decay applied
  double GetDecayLog() const;

  /// @brief Unix seconds of the newest decay; 0 when none was applied
  uint64_t GetLastDecayTime() const;

  /**
   * @brief Reclaim sub-threshold entries for a bounded time
   *
   * Continues from an item id cursor: removes edges whose effective magnitude is
   * below the threshold (both directions) and popularity entries at or below
   * theirs. Stored values and row positions are never rewritten, so no read
   * above the threshold changes. Returns after @p budget or one full pass.
   *
   * @param budget Time to spend under the exclusive lock
   */
  void SweepSlice(std::chrono::microseconds budget);

  /**
   * @brief Get total number of items tracked
   * @return Number of items that have a row
   */
  size_t GetItemCount() const;

  /**
   * @brief Remove an item's row, every edge pointing at it and its popularity score
   *
   * Rows left without neighbours are dropped. The generation advances only when
   * an edge was removed. Idempotent.
   *
   * @param item_id Item to remove
   * @return true if anything was removed
   */
  bool RemoveItem(const std::string& item_id);

  /**
   * @brief Sum weight x co-occurrence score over every seed's full row
   *
   * Only positive scores contribute. A seed that is a neighbour of another seed
   * appears in the sums like any other item. The sums stay double and are
   * narrowed to float once by the caller, which keeps a single seed of weight 1
   * bit-equal to GetSimilar().
   *
   * @param seeds Seeds and their weights
   * @param with_contributions Also record each seed's contribution per neighbour
   * @param norm How each edge is scaled before it is weighted
   * @return Sums keyed by neighbour ID
   */
  WeightedNeighborSums GetWeightedNeighborSums(const std::vector<SeedWeight>& seeds, bool with_contributions,
                                               EdgeNorm norm = EdgeNorm::kNone) const;

  /**
   * @brief Highest popularity scores
   * @param max_items Maximum number of items
   * @return (item_id, score) pairs above the threshold, score descending, ties by ascending ID
   */
  std::vector<std::pair<std::string, double>> GetTopItems(size_t max_items) const;

  /// @brief Every popularity score above the threshold, as effective values in ascending ID order
  std::vector<std::pair<std::string, double>> GetAllItemScores() const;

  /// @brief Effective popularity of each of @p item_ids in input order; 0 when absent or at or below the threshold
  std::vector<double> GetItemScores(const std::vector<std::string>& item_ids) const;

  /// @brief Set a popularity score given as an effective value (the caller validates it)
  void RestoreItemScore(const std::string& item_id, double score);

  /// @brief Number of stored popularity entries, sub-threshold ones included
  size_t GetItemScoreCount() const;

  /**
   * @brief Get all neighbors of an item at or above the threshold, unfiltered by sign
   *
   * Unlike GetSimilar(), this includes negative scores and applies no top-k
   * limit or sorting.
   *
   * @param item_id Item ID whose neighbors to enumerate
   * @return Vector of (neighbor_id, effective score) pairs in unspecified order
   */
  std::vector<std::pair<std::string, float>> GetAllNeighbors(const std::string& item_id) const;

  /**
   * @brief Effective edges of a row at full precision, the same set GetAllNeighbors() returns
   *
   * @param item_id Item ID whose row to read
   * @return (neighbor_id, effective score) pairs sorted by neighbor name; empty when the row is absent
   */
  std::vector<std::pair<std::string, double>> GetEffectiveEdges(const std::string& item_id) const;

  /// @brief Magnitude below which an edge counts as absent
  double EdgeThreshold() const;

  /**
   * @brief Directly set co-occurrence score between two items
   *
   * Sets the score in both directions (symmetric), as an effective value at
   * the current decay position. An edge whose endpoints are equal or whose
   * score is not finite is rejected instead of published, so a corrupt or
   * tampered snapshot cannot plant state that the ingestion paths could never
   * build.
   *
   * @param item1 First item ID
   * @param item2 Second item ID
   * @param score Co-occurrence score to set
   * @return Expected<void, Error> Success or the reason the edge was rejected
   */
  utils::Expected<void, utils::Error> SetScore(const std::string& item1, const std::string& item2, double score);

  /**
   * @brief Enforce the retention bounds on every row without rewriting values
   *
   * Removes edges whose effective magnitude is below the threshold and trims
   * rows exceeding max_neighbors_per_item by stored magnitude. Acquires write
   * lock internally.
   */
  void Prune();

  /**
   * @brief Clear all co-occurrence data and popularity scores and reset the decay state
   */
  void Clear();

  /** Exchange snapshot-managed state with a staged index. */
  void SwapState(CoOccurrenceIndex& other);

  /**
   * @brief Scalars that place stored values in time
   */
  struct DecayState {
    double decay_log{0.0};                                    ///< Current decay position
    double floor_log{std::numeric_limits<double>::lowest()};  ///< Positions at or below this are untracked
    uint64_t last_decay_time{0};                              ///< Unix seconds of the newest decay; 0 = never
    double popularity_base_log{0.0};                          ///< Position stored popularity values are scaled to
  };

  /// @brief The decay scalars (snapshot serialization)
  DecayState GetDecayState() const;

  /// @brief Restores the scalars; rejects non-finite values and a floor_log or popularity_base_log above decay_log.
  utils::Expected<void, utils::Error> RestoreDecayState(const DecayState& state);

  /**
   * @brief One row exactly as stored
   */
  struct RawRow {
    double decay_log{0.0};                                  ///< Position the values are expressed at
    std::vector<std::pair<std::string, double>> neighbors;  ///< Stored values, no factor applied
  };

  /// @brief Every item that has a row, in ascending ID order
  std::vector<std::string> GetRowItems() const;

  /// @brief The stored row of @p item with neighbours in ascending ID order; nullopt when it has none
  std::optional<RawRow> GetRawRow(const std::string& item) const;

  /// @brief Installs one row verbatim (one direction, no rescale); rejects non-finite values and a
  /// decay_log above the index's.
  utils::Expected<void, utils::Error> RestoreRawRow(const std::string& item, const RawRow& row);

  /// @brief Stored popularity values in ascending ID order, sub-threshold ones included
  std::vector<std::pair<std::string, double>> GetStoredItemScores() const;

  /// @brief Installs one stored popularity value verbatim; rejects an invalid id and a non-finite or negative value
  utils::Expected<void, utils::Error> RestoreStoredItemScore(const std::string& id, double stored);

  /**
   * @brief Get co-occurrence index statistics
   * @return Statistics snapshot
   */
  CoOccurrenceIndexStatistics GetStatistics() const;

  /**
   * @brief Get estimated memory usage in bytes
   * @return Estimated memory usage
   */
  size_t MemoryUsage() const;

  /**
   * @brief Acquire read lock for snapshot consistency
   * @return Shared lock guard
   */
  std::shared_lock<std::shared_mutex> AcquireReadLock() const;

  /**
   * @brief Acquire write lock for snapshot consistency
   * @return Unique lock guard
   */
  std::unique_lock<std::shared_mutex> AcquireWriteLock();

 private:
  friend class CoOccurrenceIndexTestHelper;

  /// One item's neighbours and the decay position their stored values are expressed at
  struct Row {
    double decay_log{0.0};                ///< Position the stored values are expressed at
    utils::FlatU32Map<double> neighbors;  ///< Neighbour id -> stored value; empty when the item has no row
  };

  /// (stored popularity value, item id) as GetTopItems ranks them
  using TopItemEntry = std::pair<double, uint32_t>;

  /// Higher score first, then ascending item name
  struct Better {
    const ItemIdTable* ids;  ///< Table the entries' ids belong to
    bool operator()(const TopItemEntry& lhs, const TopItemEntry& rhs) const {
      if (lhs.first != rhs.first) {
        return lhs.first > rhs.first;
      }
      return lhs.second != rhs.second && ids->Name(lhs.second) < ids->Name(rhs.second);
    }
  };

  /// References an operation holds on the ids it resolved, released when it returns
  class IdPins;

  mutable std::shared_mutex mutex_;
  /// Names behind every id. A row, each neighbour key, a popularity entry and a top_items_ entry hold one
  /// reference each.
  ItemIdTable ids_;
  /// Co-occurrence matrix indexed by item id, stored in both directions. At least as long as the id
  /// table's slots; every row at or past SlotCount() is empty. Freed when no id is live.
  std::vector<Row> rows_;
  size_t row_count_{0};  ///< Rows that hold at least one neighbour
  /// Item id -> stored popularity value: the effective value times exp(decay_log_ - popularity_base_log_)
  /// as of the write. Every entry shares the base, so decay never reorders them.
  utils::FlatU32Map<double> item_scores_;
  /// Ordered popularity entries; every entry outside the set ranks below its worst. At most
  /// kTopItemsCacheCapacity. Updated only under the exclusive lock.
  std::set<TopItemEntry, Better> top_items_{Better{&ids_}};
  std::atomic<uint64_t> generation_{0};  ///< Generation counter for cache invalidation (edges only)
  Config config_;                        ///< Pruning configuration
  /// Advanced when an effective popularity a reader sees changes; see GetPopularityGeneration()
  std::atomic<uint64_t> popularity_generation_{0};

  double decay_log_{0.0};                                    ///< Sum of -ln(alpha) over every decay applied
  double floor_log_{std::numeric_limits<double>::lowest()};  ///< Contributions stamped at or below this are untracked
  double popularity_base_log_{0.0};                          ///< Position the stored popularity values are scaled to
  uint64_t last_decay_time_{0};                              ///< Unix seconds of the newest decay; 0 = never

  // The sweep removes only what reads already ignore, so which rows one tick reaches may differ between nodes.
  size_t sweep_cursor_{0};  ///< Next id the sweeper visits

  uint64_t decay_runs_{0};              ///< Decays applied with alpha < 1
  uint64_t last_decay_duration_us_{0};  ///< Exclusive-lock time of the newest such decay
  uint64_t sweep_passes_{0};            ///< Full sweeper passes
  uint64_t sweep_removed_{0};           ///< Directed edges the sweeper removed

  /// @brief Factor that turns @p row's stored values into effective ones
  double RowFactorLocked(const Row& row) const;

  /// @brief Calls @p func(neighbor_id, effective) for each of @p row's edges at or above the threshold
  template <typename Fn>
  void ForEachEffectiveEdgeLocked(const Row& row, Fn&& func) const {
    const double factor = RowFactorLocked(row);
    row.neighbors.ForEach([&](uint32_t other_id, double stored) {
      double effective = 0.0;
      if (EffectiveEdge(stored, factor, &effective)) {
        func(other_id, effective);
      }
    });
  }

  /**
   * @brief Effective value of a stored edge
   *
   * The one scale-and-compare used by reads, writes and the sweeper, so all
   * three agree on which edges exist.
   *
   * @return false when the edge is below the threshold and counts as absent
   */
  bool EffectiveEdge(double stored, double factor, double* effective) const;

  /// @brief Factor that turns stored popularity values into effective ones
  double ItemScoreFactorLocked() const;

  /// @brief Effective value of a stored popularity entry; false when it counts as absent
  static bool EffectiveItemScore(double stored, double factor, double* effective);

  /// @brief Effective popularity of @p id as readers see it: 0 when absent or at or below the threshold
  double ReadItemScoreLocked(uint32_t id, double factor) const;

  /// @brief Popularity @p id is divided by under EdgeNorm::kPopularity, never below kPopularityNormFloor
  double NormPopularityLocked(uint32_t id) const;

  /// @brief @p effective scaled by the root of the seed's and @p neighbor's norm popularities
  double NormalizedEdgeLocked(double effective, double seed_popularity, uint32_t neighbor) const;

  /// @brief Decay factor D(P) for a contribution stamped at @p position; 0 at or below the floor
  double DecayFactorSinceLocked(double position) const;

  /// @brief What a pair of states of one context contributes to their edge right now
  double PairContributionLocked(const ItemState& first, const ItemState& second, bool temporal_enabled,
                                double inv_half_life) const;

  /// @brief The row of @p name when it has one; never changes the id table
  const Row* FindRowLocked(const std::string& name) const;

  /// @brief Rewind the sweep cursor so an entry created at @p id is visited by the current pass
  void NoteCreatedLocked(uint32_t id);

  /// @brief Free the row array and popularity table once no id is live; call at the end of an operation
  void FreeStorageIfEmptyLocked();

  /**
   * @brief Bring @p id's row to the current position
   *
   * Rewrites the stored values, drops the edges that fall below the threshold
   * in both directions and the row itself when it empties.
   */
  void RescaleRowLocked(uint32_t id);

  /// @brief Create the absent edge @p from -> @p to, creating the row at the current position if needed
  void InsertDirectedLocked(uint32_t from, uint32_t to, double value);

  /// @brief Erase @p from -> @p to, dropping the row if it empties
  /// @return true if the edge existed
  bool EraseDirectedLocked(uint32_t from, uint32_t to);

  /// @brief Drop @p id's row in this direction only, releasing its keys and the row's reference
  void ReleaseRowLocked(uint32_t id);

  /**
   * @brief Subtract @p sub from @p from -> @p to, stopping at zero, then add @p add
   *
   * A missing edge is left missing by the subtraction and created only by a
   * non-zero @p add. An existing row must be at the current position.
   *
   * @return true if the stored value changed
   */
  bool AdjustDirectedLocked(uint32_t from, uint32_t to, double sub, double add);

  /// @brief Add @p delta to @p from -> @p to, creating the edge; an existing row must be at the current position
  /// @return true if the stored value changed
  bool OffsetDirectedLocked(uint32_t from, uint32_t to, double delta);

  /**
   * @brief Apply one state change against the other states of its context
   *
   * @param before State replaced, or null
   * @param after State now stored
   * @param others The context's other states
   * @param other_count Number of entries in @p others
   * @param options Temporal / negative-signal options
   * @param negative_signal Whether the change carries a negative signal
   * @param prune_rows Enforce the retention bounds on the touched rows
   * @pre mutex_ is held exclusively
   */
  void ApplyStateChangeLocked(const ItemState* before, const ItemState& after, const ItemState* others,
                              size_t other_count, const IngestOptions& options, bool negative_signal, bool prune_rows);

  /// @brief Subtract @p sub (stopping at zero) from an item's popularity and add @p add, as effective values
  void AdjustItemScoreLocked(uint32_t id, double sub, double add);

  /// @brief Insert or overwrite a stored popularity value and keep top_items_ consistent
  void StoreItemScoreLocked(uint32_t id, double stored);

  /// @brief Erase an existing popularity entry and its top_items_ entry
  void EraseItemScoreLocked(uint32_t id);

  /// @brief Drop every row, popularity entry and id (caller holds write lock)
  void ClearContentsLocked();

  /// @brief Write a validated edge in both directions (acquires write lock)
  void SetValidatedScore(const ValidatedEdge& edge);

  /// @brief Prune every listed item's neighbor list when a retention bound is configured
  /// (caller must hold write lock and pin the ids; duplicates are ignored; rows are visited in name order)
  /// @return true if an edge at or above the threshold was removed
  bool PruneAffectedLocked(std::vector<uint32_t> affected_ids);

  /// @brief Order two ids by item name
  bool NameLess(uint32_t lhs, uint32_t rhs) const { return ids_.Name(lhs) < ids_.Name(rhs); }

  /// @brief Prune a single item's neighbor list without rewriting values (caller must hold write lock)
  /// @return true if an edge at or above the threshold was removed
  bool PruneItemLocked(uint32_t id);

  /// @brief Remove the sub-threshold edges of one row in both directions
  /// @return Directed edges removed
  size_t SweepRowLocked(uint32_t id);

  /// @brief Neighbours of @p row whose effective value is below the threshold
  std::vector<uint32_t> CollectSubThresholdLocked(const Row& row) const;

  /// @brief Erase each @p neighbors -> @p id edge, then its reverse
  /// @return Directed edges removed
  size_t EraseEdgePairsLocked(uint32_t id, const std::vector<uint32_t>& neighbors);

  /// @brief Estimate memory usage assuming the caller already holds the lock
  size_t MemoryUsageLocked() const;

  /// @brief Whether @p entry (an existing item at its current stored value) is in top_items_
  bool InTopItemsLocked(const TopItemEntry& entry) const;

  /// @brief Admit an entry not in top_items_ when the set holds every other item or the entry beats its worst
  void InsertTopItemLocked(const TopItemEntry& entry);

  /// @brief Refill top_items_ by a scan once it is short by more than the slack while items sit outside it
  void MaybeRebuildTopItemsLocked();

  /// @brief Refill top_items_ from item_scores_ (caller holds write lock)
  void RebuildTopItemsLocked();

  /// @brief Empty top_items_, releasing the reference each entry held
  void ClearTopItemsLocked();

  /// @brief The best @p max_items popularity entries, sorted, by one bounded-heap scan
  std::vector<TopItemEntry> SelectTopItemsLocked(size_t max_items) const;
};

}  // namespace nvecd::events
