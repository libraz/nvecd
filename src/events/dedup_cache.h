/**
 * @file dedup_cache.h
 * @brief LRU cache for event deduplication
 *
 * Lightweight LRU cache to track recent events and prevent duplicate processing
 * within a configurable time window.
 *
 * Design:
 * - Fixed-size LRU cache with O(1) lookup and insertion
 * - Key: (ctx, id, score) tuple
 * - Value: timestamp of last seen event
 * - Thread-safe with shared_mutex (reader-writer lock)
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace nvecd::events {

/**
 * @brief Event key for deduplication
 */
struct EventKey {
  std::string ctx;  ///< Context identifier
  std::string id;   ///< Event ID
  int score;        ///< Event score

  EventKey(std::string ctx_, std::string id_, int score_) : ctx(std::move(ctx_)), id(std::move(id_)), score(score_) {}

  bool operator==(const EventKey& other) const { return ctx == other.ctx && id == other.id && score == other.score; }
};

}  // namespace nvecd::events

// Hash function for EventKey
namespace std {
template <>
struct hash<nvecd::events::EventKey> {
  size_t operator()(const nvecd::events::EventKey& key) const {
    // Combine hashes using FNV-1a-like algorithm
    size_t ctx_hash = std::hash<std::string>{}(key.ctx);
    size_t id_hash = std::hash<std::string>{}(key.id);
    size_t score_hash = std::hash<int>{}(key.score);
    return ctx_hash ^ (id_hash << 1) ^ (score_hash << 2);
  }
};
}  // namespace std

namespace nvecd::events {

/**
 * @brief LRU cache for event deduplication
 *
 * Thread-safe LRU cache that tracks recent events to detect duplicates
 * within a time window.
 *
 * Example:
 * @code
 * DedupCache cache(10000, 60);  // 10k entries, 60 second window
 * EventKey key{"user123", "item456", 95};
 * if (cache.CheckAndInsert(key, current_timestamp)) {
 *   // Skip duplicate event
 * } else {
 *   // Process new event
 * }
 * @endcode
 */
class DedupCache {
 public:
  /**
   * @brief Construct deduplication cache
   * @param max_size Maximum number of entries (LRU eviction)
   * @param window_sec Time window in seconds for duplicate detection
   */
  DedupCache(size_t max_size, uint32_t window_sec);

  /**
   * @brief Check duplicate state without updating counters, LRU state, or entries
   *
   * An event is a duplicate if the same (ctx, id, score) is cached and its
   * previous timestamp is within window_sec of the new one (a window of 0
   * disables deduplication). CheckAndInsert() applies the same rule.
   */
  bool WouldDeduplicate(const EventKey& key, uint64_t current_timestamp) const;

  /**
   * @brief Atomically test for a duplicate and record a new event.
   *
   * Keeping the check and update under one exclusive lock prevents two
   * concurrent requests for the same event from both observing a miss and
   * being counted. A new key evicts the least recently used entry when full; an
   * existing key is moved to the front.
   *
   * @return true when an in-window duplicate was already present.
   */
  bool CheckAndInsert(const EventKey& key, uint64_t timestamp);

  /**
   * @brief Record an already accepted event without testing for a duplicate.
   *
   * Used by WAL replay so the window is seeded exactly as a live accept would
   * leave it. A snapshot restore cannot seed it: a stored state does not carry
   * the score of the event that set it. The stored timestamp only moves
   * forward. Counters are untouched.
   */
  void Seed(const EventKey& key, uint64_t timestamp);

  /**
   * @brief Estimated memory usage in bytes, including container bookkeeping
   */
  size_t MemoryUsage() const;

  /**
   * @brief Clear all entries from cache
   */
  void Clear();

  /**
   * @brief Get current cache size
   * @return Number of entries in cache
   */
  size_t Size() const;

  /**
   * @brief Get cache statistics
   */
  struct Statistics {
    size_t size;            ///< Current number of entries
    size_t max_size;        ///< Maximum cache size
    uint64_t total_hits;    ///< Total number of duplicate detections
    uint64_t total_misses;  ///< Total number of new events
  };

  Statistics GetStatistics() const;

 private:
  // LRU list: most recent at front, least recent at back
  using LRUList = std::list<EventKey>;
  using LRUIterator = LRUList::iterator;

  // Cache entry: timestamp + iterator to LRU list
  struct CacheEntry {
    uint64_t timestamp{0};
    LRUIterator lru_iter;
  };

  bool IsWithinWindow(const CacheEntry& entry, uint64_t timestamp) const;

  size_t max_size_;      ///< Maximum cache size
  uint32_t window_sec_;  ///< Time window in seconds

  mutable std::shared_mutex mutex_;                 ///< Reader-writer lock
  LRUList lru_list_;                                ///< LRU list (front = most recent)
  std::unordered_map<EventKey, CacheEntry> cache_;  ///< Key -> Entry map

  // Statistics (atomic for thread-safe const access)
  mutable std::atomic<uint64_t> total_hits_{0};
  mutable std::atomic<uint64_t> total_misses_{0};

  /**
   * @brief Insert @p key or advance its timestamp (never backwards) and make it most recent
   * @pre mutex_ is locked for writing
   */
  void RecordLocked(const EventKey& key, uint64_t timestamp);

  /**
   * @brief Evict least recently used entry
   * @pre mutex_ is locked for writing
   */
  void EvictLRU();
};

}  // namespace nvecd::events
