/**
 * @file similarity_cache.h
 * @brief LRU cache for similarity search results
 *
 * Adapted for: nvecd similarity search caching
 */

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cache/cache_key.h"
#include "cache/result_compressor.h"
#include "similarity/similarity_result.h"

namespace nvecd::cache {

/**
 * @brief Search type for per-type cache policies
 */
enum class SearchType : uint8_t {
  kItemSearch = 0,      ///< SIM item_id (events/vectors/fusion)
  kVectorSearch = 1,    ///< SIMV query_vector
  kFilteredSearch = 2,  ///< Any search with filter= parameter
};

/// Number of search types
static constexpr size_t kSearchTypeCount = 3;

/**
 * @brief Per-search-type cache policy
 */
struct CachePolicy {
  bool enabled = true;  ///< Whether caching is enabled for this type
  int ttl_sec = 0;      ///< TTL override (0 = use global TTL)
};

/**
 * @brief Cache statistics snapshot (copyable)
 *
 * Snapshot of cache statistics for reporting.
 */
struct CacheStatisticsSnapshot {
  // Query statistics
  uint64_t total_queries = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t cache_misses_invalidated = 0;
  uint64_t cache_misses_not_found = 0;

  // Memory statistics
  uint64_t current_entries = 0;
  uint64_t current_memory_bytes = 0;
  uint64_t evictions = 0;
  uint64_t ttl_expirations = 0;
  uint64_t decompression_failures = 0;

  // Timing statistics; latencies cover only the sampled lookups
  double sampled_hit_time_ms = 0.0;
  double sampled_miss_time_ms = 0.0;
  uint64_t sampled_hits = 0;
  uint64_t sampled_misses = 0;
  double total_query_saved_time_ms = 0.0;

  // Per-search-type statistics
  uint64_t item_search_queries = 0;
  uint64_t item_search_hits = 0;
  uint64_t vector_search_queries = 0;
  uint64_t vector_search_hits = 0;
  uint64_t filtered_search_queries = 0;
  uint64_t filtered_search_hits = 0;

  /**
   * @brief Calculate cache hit rate
   */
  [[nodiscard]] double HitRate() const {
    return total_queries > 0 ? static_cast<double>(cache_hits) / static_cast<double>(total_queries) : 0.0;
  }

  /**
   * @brief Calculate average cache hit latency over the sampled hits
   */
  [[nodiscard]] double AverageCacheHitLatency() const {
    return sampled_hits > 0 ? sampled_hit_time_ms / static_cast<double>(sampled_hits) : 0.0;
  }

  /**
   * @brief Calculate average cache miss latency over the sampled misses
   */
  [[nodiscard]] double AverageCacheMissLatency() const {
    return sampled_misses > 0 ? sampled_miss_time_ms / static_cast<double>(sampled_misses) : 0.0;
  }

  /**
   * @brief Get total time saved by cache hits
   */
  [[nodiscard]] double TotalTimeSaved() const { return total_query_saved_time_ms; }
};

/**
 * @brief Internal cache statistics (thread-safe)
 */
struct CacheStatistics {
  // Query statistics
  std::atomic<uint64_t> total_queries{0};
  std::atomic<uint64_t> cache_hits{0};
  std::atomic<uint64_t> cache_misses{0};
  std::atomic<uint64_t> cache_misses_invalidated{0};
  std::atomic<uint64_t> cache_misses_not_found{0};

  // Memory statistics
  std::atomic<uint64_t> current_entries{0};
  std::atomic<uint64_t> current_memory_bytes{0};
  std::atomic<uint64_t> evictions{0};
  std::atomic<uint64_t> ttl_expirations{0};
  std::atomic<uint64_t> decompression_failures{0};

  // Per-search-type statistics
  std::atomic<uint64_t> per_type_queries[kSearchTypeCount]{};
  std::atomic<uint64_t> per_type_hits[kSearchTypeCount]{};

  // Timing statistics (protected by mutex); latencies cover only the sampled lookups
  mutable std::mutex timing_mutex_;
  double sampled_hit_time_ms{0.0};
  double sampled_miss_time_ms{0.0};
  uint64_t sampled_hits{0};
  uint64_t sampled_misses{0};
  double total_query_saved_time_ms{0.0};
};

/**
 * @brief LRU cache for similarity search results
 *
 * Thread-safe cache with LRU eviction policy.
 * Caches results for SIM (ID-based) and SIMV (vector-based) queries.
 */
class SimilarityCache {
 public:
  /**
   * @brief Constructor
   * @param max_memory_bytes Maximum memory usage in bytes
   * @param min_query_cost_ms Minimum query cost to cache (ms)
   * @param ttl_sec TTL for cache entries (0 = no expiration)
   */
  explicit SimilarityCache(size_t max_memory_bytes, double min_query_cost_ms, int ttl_sec = 0,
                           bool compression_enabled = true, size_t eviction_batch_size = 1);

  [[nodiscard]] bool CompressionEnabled() const { return compression_enabled_; }
  [[nodiscard]] size_t EvictionBatchSize() const { return eviction_batch_size_; }
  [[nodiscard]] size_t MaxMemoryBytes() const { return max_memory_bytes_; }

  /**
   * @brief Destructor
   */
  ~SimilarityCache() = default;

  // Non-copyable, non-movable
  SimilarityCache(const SimilarityCache&) = delete;
  SimilarityCache& operator=(const SimilarityCache&) = delete;
  SimilarityCache(SimilarityCache&&) = delete;
  SimilarityCache& operator=(SimilarityCache&&) = delete;

  /**
   * @brief Lookup cache entry
   * @param key Cache key
   * @return Cached results if found and not invalidated, nullopt otherwise
   */
  [[nodiscard]] std::optional<std::vector<similarity::SimilarityResult>> Lookup(const CacheKey& key);

  /**
   * @brief Lookup cache entry with search type policy check
   * @param key Cache key
   * @param search_type Type of search for policy routing
   * @return Cached results if policy allows and entry found, nullopt otherwise
   */
  [[nodiscard]] std::optional<std::vector<similarity::SimilarityResult>> Lookup(const CacheKey& key,
                                                                                SearchType search_type);

  /**
   * @brief Insert cache entry
   * @param key Cache key
   * @param results Search results to cache
   * @param query_cost_ms Query execution time
   * @return true if inserted, false if not cached (below threshold or eviction failure)
   */
  bool Insert(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results, double query_cost_ms);

  /**
   * @brief Insert cache entry with search type policy check
   * @param key Cache key
   * @param results Search results to cache
   * @param query_cost_ms Query execution time
   * @param search_type Type of search for policy routing
   * @return true if inserted, false if policy disables caching for this type
   */
  bool Insert(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results, double query_cost_ms,
              SearchType search_type);

  /**
   * @brief Atomically insert an entry and its reverse-index references
   * @return true only when this caller's entry remains admitted
   */
  bool InsertAndRegister(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                         const std::vector<std::string>& item_ids, double query_cost_ms, SearchType search_type);

  /**
   * @brief Whether an insert of a result costing @p query_cost_ms would be admitted
   *
   * The admission rule the insert paths apply (enabled, cost threshold, type
   * policy), so a caller can skip preparing a result the cache would refuse.
   */
  [[nodiscard]] bool WouldAdmit(double query_cost_ms, SearchType search_type) const;

  /**
   * @brief Set cache policy for a search type
   * @param search_type Search type
   * @param policy Cache policy
   */
  void SetSearchTypePolicy(SearchType search_type, const CachePolicy& policy);

  /**
   * @brief Get cache policy for a search type
   * @param search_type Search type
   * @return Current policy
   */
  [[nodiscard]] CachePolicy GetSearchTypePolicy(SearchType search_type) const;

  /**
   * @brief Mark cache entry as invalidated (immediate invalidation)
   * @param key Cache key
   * @return true if entry was found and marked
   */
  bool MarkInvalidated(const CacheKey& key);

  /**
   * @brief Erase cache entry (deferred invalidation)
   * @param key Cache key
   * @return true if entry was found and erased
   */
  bool Erase(const CacheKey& key);

  /**
   * @brief Invalidate all cache entries that reference a given item ID
   *
   * Uses reverse index for O(k) invalidation where k is the number
   * of affected cache entries, instead of O(n) full cache clear.
   *
   * @param item_id The mutated item ID
   * @return Number of entries invalidated
   */
  size_t InvalidateByItemId(const std::string& item_id);

  /**
   * @brief Clear all cache entries
   */
  void Clear();

  /**
   * @brief Purge all TTL-expired entries
   *
   * Scans all entries and removes those that have exceeded the TTL.
   * Can be called periodically from a background thread.
   *
   * @return Number of entries purged
   */
  size_t PurgeExpired();

  /**
   * @brief Set TTL for cache entries (runtime configuration)
   * @param ttl_sec TTL in seconds (0 = no expiration)
   */
  void SetTtl(int ttl_sec) { ttl_sec_.store(ttl_sec, std::memory_order_relaxed); }

  /**
   * @brief Get current TTL setting
   * @return TTL in seconds (0 = no expiration)
   */
  [[nodiscard]] int GetTtl() const { return ttl_sec_.load(std::memory_order_relaxed); }

  /**
   * @brief Set minimum query cost threshold (runtime configuration)
   * @param min_query_cost_ms Minimum query cost in ms
   */
  void SetMinQueryCost(double min_query_cost_ms) {
    min_query_cost_ms_.store(min_query_cost_ms, std::memory_order_relaxed);
  }

  /**
   * @brief Get current minimum query cost threshold
   * @return Minimum query cost in ms
   */
  [[nodiscard]] double GetMinQueryCost() const { return min_query_cost_ms_.load(std::memory_order_relaxed); }

  /**
   * @brief Enable or disable the cache
   * @param enabled Whether the cache should be enabled
   */
  void SetEnabled(bool enabled) { enabled_.store(enabled, std::memory_order_relaxed); }

  /**
   * @brief Check if the cache is enabled
   * @return true if enabled
   */
  [[nodiscard]] bool IsEnabled() const { return enabled_.load(std::memory_order_relaxed); }

  /**
   * @brief Get cache statistics snapshot (thread-safe)
   */
  [[nodiscard]] CacheStatisticsSnapshot GetStatistics() const {
    CacheStatisticsSnapshot snapshot;
    snapshot.total_queries = stats_.total_queries.load();
    snapshot.cache_hits = stats_.cache_hits.load();
    snapshot.cache_misses = stats_.cache_misses.load();
    snapshot.cache_misses_invalidated = stats_.cache_misses_invalidated.load();
    snapshot.cache_misses_not_found = stats_.cache_misses_not_found.load();
    snapshot.current_entries = stats_.current_entries.load();
    snapshot.current_memory_bytes = stats_.current_memory_bytes.load();
    snapshot.evictions = stats_.evictions.load();
    snapshot.ttl_expirations = stats_.ttl_expirations.load();
    snapshot.decompression_failures = stats_.decompression_failures.load();
    {
      std::lock_guard<std::mutex> lock(stats_.timing_mutex_);
      snapshot.sampled_hit_time_ms = stats_.sampled_hit_time_ms;
      snapshot.sampled_miss_time_ms = stats_.sampled_miss_time_ms;
      snapshot.sampled_hits = stats_.sampled_hits;
      snapshot.sampled_misses = stats_.sampled_misses;
      snapshot.total_query_saved_time_ms = stats_.total_query_saved_time_ms;
    }
    // Per-type stats
    snapshot.item_search_queries = stats_.per_type_queries[static_cast<size_t>(SearchType::kItemSearch)].load();
    snapshot.item_search_hits = stats_.per_type_hits[static_cast<size_t>(SearchType::kItemSearch)].load();
    snapshot.vector_search_queries = stats_.per_type_queries[static_cast<size_t>(SearchType::kVectorSearch)].load();
    snapshot.vector_search_hits = stats_.per_type_hits[static_cast<size_t>(SearchType::kVectorSearch)].load();
    snapshot.filtered_search_queries = stats_.per_type_queries[static_cast<size_t>(SearchType::kFilteredSearch)].load();
    snapshot.filtered_search_hits = stats_.per_type_hits[static_cast<size_t>(SearchType::kFilteredSearch)].load();
    return snapshot;
  }

  friend class SimilarityCacheTestHelper;  // Test-only access to internals

 private:
  /**
   * @brief Cached entry data structure
   */
  struct CachedEntry {
    std::vector<uint8_t> compressed_data;              ///< Compressed result data
    bool compressed = true;                            ///< Whether compressed_data is LZ4 encoded
    size_t original_size = 0;                          ///< Original size before compression
    double query_cost_ms = 0.0;                        ///< Original query execution time
    std::chrono::steady_clock::time_point created_at;  ///< Creation timestamp
    /// Absolute expiry time computed from the effective TTL at insert time.
    /// Equals time_point::max() when the entry has no expiration.
    std::chrono::steady_clock::time_point expires_at = std::chrono::steady_clock::time_point::max();
    std::atomic<bool> invalidated{false};          ///< Invalidation flag (lock-free)
    std::vector<std::string> referenced_item_ids;  ///< Item IDs in results (for reverse index cleanup)
    uint64_t entry_generation = 0;                 ///< Distinguishes successive entries under one key

    CachedEntry() = default;
    ~CachedEntry() = default;
    CachedEntry(const CachedEntry& other)
        : compressed_data(other.compressed_data),
          compressed(other.compressed),
          original_size(other.original_size),
          query_cost_ms(other.query_cost_ms),
          created_at(other.created_at),
          expires_at(other.expires_at),
          invalidated(other.invalidated.load()),
          referenced_item_ids(other.referenced_item_ids),
          entry_generation(other.entry_generation) {}
    CachedEntry& operator=(const CachedEntry& other) {
      if (this != &other) {
        compressed_data = other.compressed_data;
        original_size = other.original_size;
        compressed = other.compressed;
        query_cost_ms = other.query_cost_ms;
        created_at = other.created_at;
        expires_at = other.expires_at;
        invalidated.store(other.invalidated.load());
        referenced_item_ids = other.referenced_item_ids;
        entry_generation = other.entry_generation;
      }
      return *this;
    }
    CachedEntry(CachedEntry&& other) noexcept
        : compressed_data(std::move(other.compressed_data)),
          compressed(other.compressed),
          original_size(other.original_size),
          query_cost_ms(other.query_cost_ms),
          created_at(other.created_at),
          expires_at(other.expires_at),
          invalidated(other.invalidated.load()),
          referenced_item_ids(std::move(other.referenced_item_ids)),
          entry_generation(other.entry_generation) {}
    CachedEntry& operator=(CachedEntry&& other) noexcept {
      if (this != &other) {
        compressed_data = std::move(other.compressed_data);
        original_size = other.original_size;
        compressed = other.compressed;
        query_cost_ms = other.query_cost_ms;
        created_at = other.created_at;
        expires_at = other.expires_at;
        invalidated.store(other.invalidated.load());
        referenced_item_ids = std::move(other.referenced_item_ids);
        entry_generation = other.entry_generation;
      }
      return *this;
    }
  };

  /// Value stored in cache_map_: the entry plus its position in lru_list_.
  using EntrySlot = std::pair<CachedEntry, std::list<CacheKey>::iterator>;

  /**
   * @brief Incrementally maintained components of the memory estimate
   *
   * Holds the two summed terms of the accounting function. Every operation is
   * constant-cost and the type deliberately has no access to the cache
   * containers, so nothing reachable through it can scan them. Mutating cache
   * paths hold mutex_ exclusively and touch the accounting only through this
   * handle, which is what keeps the critical section independent of the number
   * of resident entries.
   *
   * The full-scan reference computation lives outside the production library
   * (see SimilarityCacheTestHelper in the cache tests) precisely so it cannot
   * be reached from a locked path; the tests assert that it agrees with the
   * value maintained here.
   */
  class LockedMemoryAccount {
   public:
    void AddEntry(size_t bytes) { entry_bytes_ += bytes; }
    void RemoveEntry(size_t bytes) { entry_bytes_ -= bytes; }
    void AddReverse(size_t bytes) { reverse_bytes_ += bytes; }
    void RemoveReverse(size_t bytes) { reverse_bytes_ -= bytes; }
    void Reset() {
      entry_bytes_ = 0;
      reverse_bytes_ = 0;
    }

    /**
     * @brief Total accounted bytes
     * @param container_overhead_bytes Bucket/list overhead, computed by the caller in O(1)
     */
    [[nodiscard]] size_t Total(size_t container_overhead_bytes) const {
      return container_overhead_bytes + entry_bytes_ + reverse_bytes_;
    }

   private:
    size_t entry_bytes_ = 0;    ///< Sum of the per-cache_map_-entry terms
    size_t reverse_bytes_ = 0;  ///< Sum of the per-reverse-index-item terms
  };

  // LRU list: most recently used at front
  std::list<CacheKey> lru_list_;

  // Map: cache key -> (cached entry, LRU iterator)
  std::unordered_map<CacheKey, EntrySlot> cache_map_;

  // Configuration
  size_t max_memory_bytes_;
  bool compression_enabled_ = true;
  size_t eviction_batch_size_ = 1;
  std::atomic<double> min_query_cost_ms_;
  std::atomic<int> ttl_sec_{0};      ///< TTL in seconds (0 = no expiration)
  std::atomic<bool> enabled_{true};  ///< Cache enabled flag

  /// Reverse index: item_id -> set of CacheKeys containing that item in results
  std::unordered_map<std::string, std::unordered_set<CacheKey>> item_to_cache_keys_;

  /// Maximum item IDs tracked per cache entry for reverse index
  static constexpr size_t kMaxTrackedItemsPerEntry = 50;

  // Per-search-type policies
  mutable std::mutex policy_mutex_;
  CachePolicy policies_[kSearchTypeCount];

  // Memory tracking. total_memory_bytes_ is the published value; account_ holds
  // the incrementally maintained terms it is recomputed from in O(1).
  size_t total_memory_bytes_ = 0;
  LockedMemoryAccount account_;

  /// Generation the next inserted entry takes. Guarded by mutex_ held exclusively.
  uint64_t next_entry_generation_ = 0;

  // Thread safety
  mutable std::shared_mutex mutex_;

  // Statistics
  CacheStatistics stats_;

  /**
   * @brief Monotonic time for entry ages and expiry
   *
   * Coarse where the platform offers a cheaper monotonic clock (Linux
   * CLOCK_MONOTONIC_COARSE, one scheduler tick of resolution), steady_clock
   * elsewhere. TTLs are whole seconds, so the tick is below their resolution.
   */
  static std::chrono::steady_clock::time_point CoarseNow();

  /**
   * @brief Compute the absolute expiry time for an effective TTL
   * @param effective_ttl_sec TTL in seconds (<= 0 means no expiration)
   * @param now Insert time the TTL counts from
   * @return Absolute expiry time, or time_point::max() when there is no expiration
   */
  static std::chrono::steady_clock::time_point ComputeExpiry(int effective_ttl_sec,
                                                             std::chrono::steady_clock::time_point now);

  /**
   * @brief Lookup cache entry using a precomputed effective TTL
   *
   * The effective TTL is passed explicitly so callers can apply a per-type
   * override without mutating shared cache state.
   *
   * @param key Cache key
   * @param effective_ttl_sec Effective TTL in seconds (<= 0 means no expiration)
   * @return Cached results if found and not expired/invalidated, nullopt otherwise
   */
  std::optional<std::vector<similarity::SimilarityResult>> LookupWithTtl(const CacheKey& key, int effective_ttl_sec);

  /**
   * @brief Insert cache entry using a precomputed effective TTL
   *
   * The effective TTL is passed explicitly and stored as an absolute expiry on
   * the entry so per-type expiration is honored independently of the global TTL.
   *
   * @param key Cache key
   * @param results Search results to cache
   * @param query_cost_ms Query execution time
   * @param effective_ttl_sec Effective TTL in seconds (<= 0 means no expiration)
   * @return true if inserted, false if not cached
   */
  bool InsertWithTtl(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                     double query_cost_ms, int effective_ttl_sec, const std::vector<std::string>* item_ids = nullptr);

  /// Enabled and @p query_cost_ms at or above the threshold; the cost half of the admission rule.
  [[nodiscard]] bool AdmitsCost(double query_cost_ms) const;

  /**
   * @brief Effective TTL for a search type, or nullopt when its policy disables caching
   *
   * Reads the policy without mutating shared state. A positive per-type TTL
   * overrides the global one.
   */
  std::optional<int> ResolveEffectiveTtl(SearchType search_type) const;

  /// True when the stored expiry has passed or, for a positive @p ttl_sec, the entry's age has reached it.
  [[nodiscard]] static bool IsExpired(const CachedEntry& entry, std::chrono::steady_clock::time_point now, int ttl_sec);

  /// Count a cache miss and the specific @p reason counter.
  void CountMiss(std::atomic<uint64_t>& reason);

  /// Count a miss under @p reason, record its latency if the lookup is sampled, and return an empty lookup result.
  std::optional<std::vector<similarity::SimilarityResult>> Miss(
      std::atomic<uint64_t>& reason, std::optional<std::chrono::high_resolution_clock::time_point> start_time);

  /// Erase @p key if it still holds the entry of @p entry_generation. Takes mutex_ exclusively; caller holds no lock.
  void EraseIfSameEntry(const CacheKey& key, uint64_t entry_generation);

  /// Add the time elapsed since @p start_time to the sampled miss latency; no-op for an unsampled lookup.
  void RecordMissLatency(std::optional<std::chrono::high_resolution_clock::time_point> start_time);

  /// Track up to kMaxTrackedItemsPerEntry of @p item_ids for @p key. Caller holds mutex_ exclusively.
  void RegisterResultItemsLocked(const CacheKey& key, CachedEntry& entry, const std::vector<std::string>& item_ids);

  /**
   * @brief Memory attributed to a single cache_map_ entry
   *
   * Cost is bounded by kMaxTrackedItemsPerEntry, not by the number of resident
   * entries. Caller must hold mutex_.
   */
  [[nodiscard]] static size_t EntryFootprint(const CachedEntry& entry);

  /**
   * @brief Memory attributed to a single item_to_cache_keys_ element
   *
   * Constant cost: the referencing key set is measured through size() and
   * bucket_count(), never iterated. Caller must hold mutex_.
   *
   * @param item_id The stored key string (its capacity is what is accounted)
   * @param keys The set of cache keys referencing that item
   */
  [[nodiscard]] static size_t ReverseFootprint(const std::string& item_id, const std::unordered_set<CacheKey>& keys);

  /**
   * @brief Container overhead that cannot be attributed to an individual element
   *
   * Bucket arrays and LRU nodes; read in O(1) from the containers themselves.
   * Caller must hold mutex_.
   */
  [[nodiscard]] size_t ContainerOverheadLocked() const;

  /**
   * @brief Current memory estimate from the incrementally maintained account
   *
   * Constant cost. Caller must hold mutex_.
   */
  [[nodiscard]] size_t AccountedMemoryLocked() const;

  /**
   * @brief Republish the memory estimate into total_memory_bytes_ and stats_
   *
   * Constant cost. Caller must hold mutex_ exclusively.
   */
  void RefreshMemoryLocked();

  /**
   * @brief Erase a cache entry (caller must hold unique_lock on mutex_)
   * @param key Cache key to erase
   * @return true if entry was found and erased
   */
  bool EraseLocked(const CacheKey& key);

  /**
   * @brief Evict entries to make room for new entry
   * @param required_bytes Bytes needed for new entry
   * @return true if enough space was freed
   */
  bool EvictForSpace(size_t required_bytes);

  /**
   * @brief Move key to front of LRU list (most recently used)
   */
  void Touch(const CacheKey& key);
};

}  // namespace nvecd::cache
