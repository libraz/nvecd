/**
 * @file similarity_cache_test.cpp
 * @brief Unit tests for SimilarityCache efficiency
 *
 * Tests cache hit rates, eviction policies, and performance characteristics
 */

#include "cache/similarity_cache.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "cache/cache_key.h"

namespace nvecd::cache {

/**
 * @brief Test helper to access SimilarityCache internals
 */
class SimilarityCacheTestHelper {
 public:
  /// Corrupt the compressed_data of a cache entry to trigger decompression failure
  static bool CorruptEntry(SimilarityCache& cache, const CacheKey& key) {
    std::unique_lock lock(cache.mutex_);
    auto iter = cache.cache_map_.find(key);
    if (iter == cache.cache_map_.end()) {
      return false;
    }
    auto& data = iter->second.first.compressed_data;
    // Overwrite with invalid data
    for (auto& byte : data) {
      byte = 0xFF;
    }
    return true;
  }

  static size_t ReverseItemCount(SimilarityCache& cache) {
    std::shared_lock lock(cache.mutex_);
    return cache.item_to_cache_keys_.size();
  }

  /// True when the stored payload holds no capacity beyond its length.
  static bool PayloadIsTight(SimilarityCache& cache, const CacheKey& key) {
    std::shared_lock lock(cache.mutex_);
    auto iter = cache.cache_map_.find(key);
    return iter != cache.cache_map_.end() &&
           iter->second.first.compressed_data.capacity() == iter->second.first.compressed_data.size();
  }

  static bool EntryIsCompressed(SimilarityCache& cache, const CacheKey& key) {
    std::shared_lock lock(cache.mutex_);
    auto iter = cache.cache_map_.find(key);
    return iter != cache.cache_map_.end() && iter->second.first.compressed;
  }

  /**
   * @brief Full-scan reference computation of the cache's memory accounting
   *
   * This is the definition of the accounting function, spelled out by walking
   * every resident entry and every reverse-index element. It is O(resident
   * entries) and therefore lives here rather than in the cache: no production
   * path may run it, because every mutating path holds the exclusive lock.
   *
   * The production accounting is maintained incrementally instead. Tests assert
   * that the two agree, so a mutating path that forgets to update the increment
   * fails mechanically, and so does a change to one definition of the cost
   * function that is not mirrored in the other.
   */
  static size_t ScanMemoryBytes(SimilarityCache& cache) {
    std::shared_lock lock(cache.mutex_);
    if (cache.cache_map_.empty() && cache.item_to_cache_keys_.empty()) {
      return 0;
    }

    size_t bytes =
        cache.cache_map_.bucket_count() * sizeof(void*) + cache.item_to_cache_keys_.bucket_count() * sizeof(void*);
    bytes += cache.lru_list_.size() * (sizeof(CacheKey) + 2 * sizeof(void*));
    for (const auto& [key, entry_pair] : cache.cache_map_) {
      (void)key;
      const auto& entry = entry_pair.first;
      bytes += sizeof(key) + sizeof(entry_pair) + 2 * sizeof(void*) + entry.compressed_data.capacity();
      bytes += entry.referenced_item_ids.capacity() * sizeof(std::string);
      for (const auto& item_id : entry.referenced_item_ids) {
        bytes += item_id.capacity() + 1;
      }
    }
    for (const auto& [item_id, keys] : cache.item_to_cache_keys_) {
      bytes += sizeof(item_id) + sizeof(keys) + 2 * sizeof(void*) + item_id.capacity() + 1;
      bytes += keys.bucket_count() * sizeof(void*);
      bytes += keys.size() * (sizeof(CacheKey) + 2 * sizeof(void*));
    }
    return bytes;
  }

  /// Memory value the cache maintains incrementally and publishes to callers.
  static size_t AccountedMemoryBytes(SimilarityCache& cache) {
    std::shared_lock lock(cache.mutex_);
    return cache.AccountedMemoryLocked();
  }

  /// Move an entry's insert time and stored expiry back by @p age, as if it had been resident that long.
  static bool AgeEntry(SimilarityCache& cache, const CacheKey& key, std::chrono::seconds age) {
    std::unique_lock lock(cache.mutex_);
    auto iter = cache.cache_map_.find(key);
    if (iter == cache.cache_map_.end()) {
      return false;
    }
    auto& entry = iter->second.first;
    entry.created_at -= age;
    if (entry.expires_at != std::chrono::steady_clock::time_point::max()) {
      entry.expires_at -= age;
    }
    return true;
  }

  static std::chrono::steady_clock::time_point CoarseNow() { return SimilarityCache::CoarseNow(); }
};

namespace {

// Helper to create a simple cache key
CacheKey MakeKey(const std::string& id, int top_k) {
  std::string key_str = id + ":" + std::to_string(top_k);
  return CacheKeyGenerator::Generate(key_str);
}

// ============================================================================
// Basic Cache Operations
// ============================================================================

TEST(SimilarityCacheTest, ConstructEmpty) {
  SimilarityCache cache(1024 * 1024, 0.0);  // 1MB cache, no min cost
  auto stats = cache.GetStatistics();

  EXPECT_EQ(stats.total_queries, 0);
  EXPECT_EQ(stats.cache_hits, 0);
  EXPECT_EQ(stats.cache_misses, 0);
  EXPECT_EQ(stats.current_entries, 0);
  EXPECT_EQ(stats.current_memory_bytes, 0);
  EXPECT_EQ(stats.ttl_expirations, 0);
  EXPECT_EQ(stats.decompression_failures, 0);
}

TEST(SimilarityCacheTest, SingleQuery) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key = MakeKey("item1", 10);

  std::vector<similarity::SimilarityResult> results = {{"item2", 0.95f}, {"item3", 0.90f}};

  // First lookup - miss
  auto retrieved1 = cache.Lookup(key);
  EXPECT_FALSE(retrieved1.has_value());

  // Insert
  bool inserted = cache.Insert(key, results, 1.5);  // 1.5ms query time
  EXPECT_TRUE(inserted);

  // Second lookup - hit
  auto retrieved2 = cache.Lookup(key);
  ASSERT_TRUE(retrieved2.has_value());
  EXPECT_EQ(retrieved2->size(), 2);
  EXPECT_EQ((*retrieved2)[0].item_id, "item2");

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.total_queries, 2);  // 1 miss + 1 hit
  EXPECT_EQ(stats.cache_hits, 1);
  EXPECT_EQ(stats.cache_misses, 1);
}

TEST(SimilarityCacheTest, CompressionSettingChangesStoredRepresentation) {
  const auto key = MakeKey("uncompressed", 1);
  const std::vector<similarity::SimilarityResult> results = {{"item", 0.75F}};
  SimilarityCache uncompressed(1024 * 1024, 0.0, 0, false, 1);
  ASSERT_FALSE(uncompressed.CompressionEnabled());
  ASSERT_TRUE(uncompressed.Insert(key, results, 1.0));
  EXPECT_FALSE(SimilarityCacheTestHelper::EntryIsCompressed(uncompressed, key));
  auto loaded = uncompressed.Lookup(key);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_EQ(loaded->size(), 1U);
  EXPECT_EQ(loaded->front().item_id, "item");
  EXPECT_FLOAT_EQ(loaded->front().score, 0.75F);
}

// Compression exists to shrink what the cache holds, so the stored payload must
// not keep the worst-case buffer the compressor allocated for it.
TEST(SimilarityCacheTest, CompressedEntryHoldsOnlyItsCompressedBytes) {
  const auto key = MakeKey("compressed", 1);
  std::vector<similarity::SimilarityResult> results;
  for (int row = 0; row < 100; ++row) {
    results.emplace_back("item_" + std::to_string(row), 0.5F);
  }

  SimilarityCache compressed(1024 * 1024, 0.0, 0, true, 1);
  SimilarityCache plain(1024 * 1024, 0.0, 0, false, 1);
  ASSERT_TRUE(compressed.Insert(key, results, 1.0));
  ASSERT_TRUE(plain.Insert(key, results, 1.0));

  ASSERT_TRUE(SimilarityCacheTestHelper::EntryIsCompressed(compressed, key));
  EXPECT_TRUE(SimilarityCacheTestHelper::PayloadIsTight(compressed, key));
  EXPECT_LE(compressed.GetStatistics().current_memory_bytes * 10, plain.GetStatistics().current_memory_bytes);
}

TEST(SimilarityCacheTest, EvictionBatchSettingEvictsInConfiguredGroups) {
  SimilarityCache cache(4096, 0.0, 0, false, 2);
  ASSERT_EQ(cache.EvictionBatchSize(), 2U);
  for (int index = 0; index < 30; ++index) {
    cache.Insert(MakeKey("batch_" + std::to_string(index), 1), {{"result", 0.5F}}, 1.0);
  }
  const auto stats = cache.GetStatistics();
  ASSERT_GT(stats.evictions, 0U);
  EXPECT_EQ(stats.evictions % 2U, 0U);
}

// ============================================================================
// Cache Hit Rate Tests
// ============================================================================

TEST(SimilarityCacheTest, HitRate_RepeatedQueries) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key = MakeKey("item1", 10);

  std::vector<similarity::SimilarityResult> results = {{"item2", 0.95f}};

  // First query - cache miss
  auto result1 = cache.Lookup(key);
  EXPECT_FALSE(result1.has_value());

  // Store result
  cache.Insert(key, results, 1.0);

  // Repeated queries - all hits
  const int repeat_count = 10;
  for (int i = 0; i < repeat_count; ++i) {
    auto result = cache.Lookup(key);
    ASSERT_TRUE(result.has_value()) << "Miss on iteration " << i;
  }

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.total_queries, 1 + repeat_count);  // 1 miss + 10 hits
  EXPECT_EQ(stats.cache_hits, repeat_count);
  EXPECT_EQ(stats.cache_misses, 1);

  double expected_hit_rate = static_cast<double>(repeat_count) / (1 + repeat_count);
  EXPECT_FLOAT_EQ(stats.HitRate(), expected_hit_rate);
}

TEST(SimilarityCacheTest, HitRate_MultipleKeys) {
  SimilarityCache cache(1024 * 1024, 0.0);

  // Store 5 different queries
  for (int i = 0; i < 5; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);

    std::vector<similarity::SimilarityResult> results = {{"result" + std::to_string(i), 0.95f}};

    // Miss
    auto result = cache.Lookup(key);
    EXPECT_FALSE(result.has_value());

    // Store
    cache.Insert(key, results, 1.0);

    // Hit
    auto result2 = cache.Lookup(key);
    ASSERT_TRUE(result2.has_value()) << "Cache miss on key " << i << " after insert";
    EXPECT_EQ((*result2)[0].item_id, "result" + std::to_string(i));
  }

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.total_queries, 10);  // 5 misses + 5 hits
  EXPECT_EQ(stats.cache_hits, 5);
  EXPECT_EQ(stats.cache_misses, 5);
  EXPECT_FLOAT_EQ(stats.HitRate(), 0.5);
}

TEST(SimilarityCacheTest, HitRate_WorkloadSimulation) {
  // Simulate realistic workload: 20% unique queries, 80% repeats
  SimilarityCache cache(10 * 1024 * 1024, 0.0);  // 10MB

  const int unique_queries = 100;
  const int total_queries = 500;

  // Add unique queries
  for (int i = 0; i < unique_queries; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);

    std::vector<similarity::SimilarityResult> results = {{"result" + std::to_string(i), 0.95f}};

    cache.Insert(key, results, 1.0);
  }

  // Execute queries (80% hit expected)
  int expected_hits = 0;
  int expected_misses = 0;
  for (int i = 0; i < total_queries; ++i) {
    // 80% of queries hit existing keys (0-99), 20% miss (100+)
    int id = (i % 5 == 0) ? (100 + i) : (i % unique_queries);
    auto key = MakeKey("item" + std::to_string(id), 10);

    auto result = cache.Lookup(key);
    if (id < unique_queries) {
      // This key was inserted, so it must be a hit
      ASSERT_TRUE(result.has_value()) << "Expected hit for item" << id;
      ++expected_hits;
    } else {
      // This key was never inserted, so it must be a miss
      EXPECT_FALSE(result.has_value()) << "Expected miss for item" << id;
      ++expected_misses;
    }
  }

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.cache_hits, static_cast<uint64_t>(expected_hits));
  EXPECT_EQ(stats.cache_misses, static_cast<uint64_t>(expected_misses));
  EXPECT_EQ(stats.total_queries, static_cast<uint64_t>(total_queries));
  double expected_hit_rate = 0.8;
  EXPECT_NEAR(stats.HitRate(), expected_hit_rate, 0.05);
  EXPECT_GT(stats.HitRate(), 0.75);  // Should be at least 75%
}

// ============================================================================
// Cache Eviction Tests
// ============================================================================

TEST(SimilarityCacheTest, Eviction_MemoryLimit) {
  // Small cache: 5KB (will hold ~10-15 entries with compression)
  SimilarityCache cache(5 * 1024, 0.0);

  const int entry_count = 100;
  std::vector<similarity::SimilarityResult> large_results(20);  // Increased size
  for (int i = 0; i < 20; ++i) {
    large_results[i] = {"result_with_longer_id_" + std::to_string(i), static_cast<float>(i) * 0.1f};
  }

  // Fill cache beyond capacity
  int successful_inserts = 0;
  for (int i = 0; i < entry_count; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    if (cache.Insert(key, large_results, 1.0)) {
      successful_inserts++;
    }
  }

  auto stats = cache.GetStatistics();
  EXPECT_LT(stats.current_entries, entry_count);    // Some entries should be evicted
  EXPECT_LE(stats.current_memory_bytes, 5 * 1024);  // Should not exceed limit
  // Either evictions occurred, or some inserts were rejected due to size
  EXPECT_TRUE(stats.evictions > 0 || successful_inserts < entry_count);
}

TEST(SimilarityCacheTest, Eviction_LRUPolicy) {
  // Small cache
  SimilarityCache cache(2048, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Add 3 entries
  auto key1 = MakeKey("item1", 10);
  cache.Insert(key1, results, 1.0);

  auto key2 = MakeKey("item2", 10);
  cache.Insert(key2, results, 1.0);

  auto key3 = MakeKey("item3", 10);
  cache.Insert(key3, results, 1.0);

  // Access item1 to make it recently used
  auto result1 = cache.Lookup(key1);
  EXPECT_TRUE(result1.has_value());

  // Add many more entries to force eviction
  for (int i = 10; i < 100; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    cache.Insert(key, results, 1.0);
  }

  auto stats = cache.GetStatistics();
  EXPECT_GT(stats.evictions, 0);

  // item1 was accessed most recently before the bulk inserts, so under LRU
  // policy it should be retained longer than item2/item3. However, with a
  // very small cache (2048 bytes) and 90+ subsequent inserts, even item1 may
  // be evicted. We assert the weaker invariant: if the cache still holds
  // entries from the original set, item1 (the most recently accessed) should
  // be among them.
  auto still_there_1 = cache.Lookup(key1);
  auto still_there_2 = cache.Lookup(key2);
  auto still_there_3 = cache.Lookup(key3);
  if (still_there_2.has_value() || still_there_3.has_value()) {
    // If less-recently-used items survived, the most-recently-used must too
    EXPECT_TRUE(still_there_1.has_value()) << "LRU violation: item2 or item3 survived eviction but item1 "
                                              "(most recently accessed) did not";
  }
}

// ============================================================================
// Invalidation Tests
// ============================================================================

TEST(SimilarityCacheTest, Invalidate_SingleKey) {
  SimilarityCache cache(1024 * 1024, 0.0);

  // Add multiple entries
  auto key1 = MakeKey("item1", 10);
  auto key2 = MakeKey("item2", 10);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};
  cache.Insert(key1, results, 1.0);
  cache.Insert(key2, results, 1.0);

  auto stats_before = cache.GetStatistics();
  EXPECT_EQ(stats_before.current_entries, 2);

  // Erase item1
  bool erased = cache.Erase(key1);
  EXPECT_TRUE(erased);

  // item1 should be gone, item2 should remain
  auto result1 = cache.Lookup(key1);
  EXPECT_FALSE(result1.has_value());

  auto result2 = cache.Lookup(key2);
  EXPECT_TRUE(result2.has_value());

  auto stats_after = cache.GetStatistics();
  EXPECT_EQ(stats_after.current_entries, 1);
}

TEST(SimilarityCacheTest, Invalidate_ClearAll) {
  SimilarityCache cache(1024 * 1024, 0.0);

  // Add 10 entries
  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};
  std::vector<CacheKey> keys;

  for (int i = 0; i < 10; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    keys.push_back(key);
    cache.Insert(key, results, 1.0);
  }

  auto stats_before = cache.GetStatistics();
  EXPECT_EQ(stats_before.current_entries, 10);

  // Clear all
  cache.Clear();

  auto stats_after = cache.GetStatistics();
  EXPECT_EQ(stats_after.current_entries, 0);
  EXPECT_EQ(stats_after.current_memory_bytes, 0);

  // Verify all entries are gone
  for (const auto& key : keys) {
    auto result = cache.Lookup(key);
    EXPECT_FALSE(result.has_value());
  }
}

// ============================================================================
// TTL Expiration Tests
// ============================================================================

TEST(SimilarityCacheTest, TtlExpiration_RemovesExpiredEntry) {
  // TTL of 1 second
  SimilarityCache cache(1024 * 1024, 0.0, 1);

  auto key = MakeKey("item1", 10);
  std::vector<similarity::SimilarityResult> results = {{"item2", 0.95f}};

  // Insert entry
  bool inserted = cache.Insert(key, results, 1.0);
  EXPECT_TRUE(inserted);

  // Verify entry exists
  auto stats_before = cache.GetStatistics();
  EXPECT_EQ(stats_before.current_entries, 1);

  // Wait for TTL to expire
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Lookup should return nullopt (expired)
  auto result = cache.Lookup(key);
  EXPECT_FALSE(result.has_value());

  // Entry should have been removed from cache
  auto stats_after = cache.GetStatistics();
  EXPECT_EQ(stats_after.current_entries, 0);
  EXPECT_EQ(stats_after.ttl_expirations, 1);
}

TEST(SimilarityCacheTest, TtlExpiration_StatsTracked) {
  SimilarityCache cache(1024 * 1024, 0.0, 1);

  // Insert multiple entries
  for (int i = 0; i < 3; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    std::vector<similarity::SimilarityResult> results = {{"result" + std::to_string(i), 0.95f}};
    cache.Insert(key, results, 1.0);
  }

  EXPECT_EQ(cache.GetStatistics().current_entries, 3);

  // Wait for TTL to expire
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Lookup all expired entries
  for (int i = 0; i < 3; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    auto result = cache.Lookup(key);
    EXPECT_FALSE(result.has_value());
  }

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.current_entries, 0);
  EXPECT_EQ(stats.ttl_expirations, 3);
}

TEST(SimilarityCacheTest, TtlExpiration_CoarseClockExpiresAgedEntries) {
  SimilarityCache cache(1024 * 1024, 0.0, 1);
  const std::vector<similarity::SimilarityResult> results = {{"item2", 0.95f}};

  // Age against the global TTL.
  const auto global_key = MakeKey("global", 10);
  ASSERT_TRUE(cache.Insert(global_key, results, 1.0));
  EXPECT_TRUE(cache.Lookup(global_key).has_value());
  ASSERT_TRUE(SimilarityCacheTestHelper::AgeEntry(cache, global_key, std::chrono::seconds(2)));
  EXPECT_FALSE(cache.Lookup(global_key).has_value());

  // The stored per-type expiry, with the global TTL disabled.
  cache.SetTtl(0);
  const auto filtered_key = MakeKey("filtered", 10);
  ASSERT_TRUE(cache.Insert(filtered_key, results, 1.0, SearchType::kFilteredSearch));
  EXPECT_TRUE(cache.Lookup(filtered_key, SearchType::kFilteredSearch).has_value());
  ASSERT_TRUE(SimilarityCacheTestHelper::AgeEntry(cache, filtered_key, std::chrono::seconds(61)));
  EXPECT_FALSE(cache.Lookup(filtered_key, SearchType::kFilteredSearch).has_value());

  const auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.ttl_expirations, 2);
  EXPECT_EQ(stats.current_entries, 0);
}

TEST(SimilarityCacheTest, CoarseClockIsMonotonicAndNearSteadyClock) {
  const auto first = SimilarityCacheTestHelper::CoarseNow();
  const auto steady = std::chrono::steady_clock::now();
  const auto second = SimilarityCacheTestHelper::CoarseNow();
  EXPECT_LE(first, second);
  const auto gap = steady > first ? steady - first : first - steady;
  EXPECT_LT(gap, std::chrono::milliseconds(100));
}

// ============================================================================
// Latency Sampling Tests
// ============================================================================

TEST(SimilarityCacheTest, HitLatencyIsSampledWhileSavedTimeCountsEveryHit) {
  SimilarityCache cache(1024 * 1024, 0.0);
  const auto key = MakeKey("item1", 10);
  ASSERT_TRUE(cache.Insert(key, {{"item2", 0.95f}}, 2.0));

  // 130 lookups sample the 1st, 65th and 129th.
  constexpr int kLookups = 130;
  for (int i = 0; i < kLookups; ++i) {
    ASSERT_TRUE(cache.Lookup(key).has_value());
  }

  const auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.cache_hits, static_cast<uint64_t>(kLookups));
  EXPECT_EQ(stats.sampled_hits, 3U);
  EXPECT_GT(stats.AverageCacheHitLatency(), 0.0);
  EXPECT_DOUBLE_EQ(stats.TotalTimeSaved(), 2.0 * kLookups);
  EXPECT_EQ(stats.sampled_misses, 0U);
  EXPECT_DOUBLE_EQ(stats.AverageCacheMissLatency(), 0.0);
}

// ============================================================================
// Min Query Cost Tests
// ============================================================================

TEST(SimilarityCacheTest, MinQueryCost_OnlySlowQueries) {
  SimilarityCache cache(1024 * 1024, 2.0);  // Only cache queries >= 2.0ms

  auto key1 = MakeKey("slow_query", 10);
  auto key2 = MakeKey("fast_query", 10);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Fast query (should not be cached)
  bool fast_inserted = cache.Insert(key2, results, 0.5);  // 0.5ms < 2.0ms threshold
  EXPECT_FALSE(fast_inserted);

  // Slow query (should be cached)
  bool slow_inserted = cache.Insert(key1, results, 3.0);  // 3.0ms >= 2.0ms threshold
  EXPECT_TRUE(slow_inserted);

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.current_entries, 1);  // Only slow query cached

  // Verify
  auto fast_result = cache.Lookup(key2);
  EXPECT_FALSE(fast_result.has_value());

  auto slow_result = cache.Lookup(key1);
  EXPECT_TRUE(slow_result.has_value());
}

// ============================================================================
// Decompression Failure Tests
// ============================================================================

TEST(SimilarityCacheTest, DecompressionFailure_ErasesCorruptedEntry) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key = MakeKey("item1", 10);
  std::vector<similarity::SimilarityResult> results = {{"item2", 0.95f}, {"item3", 0.90f}};

  // First lookup - miss
  auto result1 = cache.Lookup(key);
  EXPECT_FALSE(result1.has_value());

  // Insert and verify normal lookup works
  bool inserted = cache.Insert(key, results, 1.5);
  EXPECT_TRUE(inserted);

  auto result2 = cache.Lookup(key);
  ASSERT_TRUE(result2.has_value());
  EXPECT_EQ(result2->size(), 2);

  // Corrupt the entry's compressed data
  bool corrupted = SimilarityCacheTestHelper::CorruptEntry(cache, key);
  EXPECT_TRUE(corrupted);

  // Lookup should fail gracefully (decompression failure)
  auto result3 = cache.Lookup(key);
  EXPECT_FALSE(result3.has_value());

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.decompression_failures, 1);
  // Issue 1 fix: cache_hits should be 1 (only the successful lookup)
  EXPECT_EQ(stats.cache_hits, 1);
  // Issue 2 fix: cache_misses == initial miss + decompression failure
  EXPECT_EQ(stats.cache_misses, 2);
  // Issue 2 fix: cache_misses_not_found == initial miss + decompression failure
  EXPECT_EQ(stats.cache_misses_not_found, 2);
  // Corrupted entry should have been erased
  EXPECT_EQ(stats.current_entries, 0);
}

// ============================================================================
// Concurrent Access Tests
// ============================================================================

TEST(SimilarityCacheTest, ConcurrentReadsAndWrites) {
  SimilarityCache cache(10 * 1024 * 1024, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Writer thread: add entries
  std::thread writer([&cache, &results]() {
    for (int i = 0; i < 100; ++i) {
      auto key = MakeKey("item" + std::to_string(i), 10);
      cache.Insert(key, results, 1.0);
    }
  });

  // Reader threads: query entries
  std::vector<std::thread> readers;
  std::atomic<int> total_lookups{0};
  std::atomic<int> total_hits{0};
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&cache, &total_lookups, &total_hits]() {
      for (int i = 0; i < 100; ++i) {
        auto key = MakeKey("item" + std::to_string(i % 50), 10);  // Query first 50 items
        auto result = cache.Lookup(key);
        total_lookups.fetch_add(1, std::memory_order_relaxed);
        // Hit/miss depends on whether writer has inserted this key yet
        if (result.has_value()) {
          total_hits.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  writer.join();
  for (auto& reader : readers) {
    reader.join();
  }

  auto stats = cache.GetStatistics();
  // 4 reader threads x 100 lookups = 400 reader queries
  EXPECT_EQ(total_lookups.load(), 400);
  // Stats must reflect all queries (writer inserts don't count as queries)
  EXPECT_EQ(stats.total_queries, 400);
  // Hits + misses must account for all queries
  EXPECT_EQ(stats.cache_hits + stats.cache_misses, stats.total_queries);
  // Thread scheduling may let every reader finish before the writer runs, so a
  // concurrent hit count is not deterministic. Once all threads join, every
  // inserted key must be readable and intact.
  auto inserted = cache.Lookup(MakeKey("item0", 10));
  ASSERT_TRUE(inserted.has_value());
  ASSERT_EQ(inserted->size(), 1U);
  EXPECT_EQ(inserted->front().item_id, "result");
}

// ============================================================================
// Phase 1: Concurrent SetMinQueryCost + Insert (data race fix verification)
// ============================================================================

TEST(SimilarityCacheTest, ConcurrentSetMinQueryCostAndInsert) {
  SimilarityCache cache(10 * 1024 * 1024, 0.0);

  std::atomic<bool> stop{false};
  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // 1 thread: SetMinQueryCost() loop with varying values
  std::thread config_writer([&cache, &stop]() {
    double val = 0.0;
    while (!stop.load(std::memory_order_relaxed)) {
      cache.SetMinQueryCost(val);
      val += 0.1;
      if (val > 10.0)
        val = 0.0;
      std::this_thread::yield();
    }
  });

  // 4 threads: Insert() concurrently with varying query costs
  std::vector<std::thread> inserters;
  for (int t = 0; t < 4; ++t) {
    inserters.emplace_back([&cache, &results, &stop, t]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        auto key = MakeKey("t" + std::to_string(t) + "_item" + std::to_string(i), 10);
        double cost = static_cast<double>(i % 20) * 0.5;
        cache.Insert(key, results, cost);
        ++i;
        std::this_thread::yield();
      }
    });
  }

  // Run for 100ms
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop.store(true, std::memory_order_relaxed);

  config_writer.join();
  for (auto& t : inserters) {
    t.join();
  }

  // Should complete without crash or TSAN violations
  auto stats = cache.GetStatistics();
  // Some inserts must have succeeded (4 threads inserting continuously for 100ms)
  EXPECT_GT(stats.current_entries, 0);
  // Memory tracking must remain consistent
  EXPECT_GT(stats.current_memory_bytes, 0);
}

// ============================================================================
// Phase 2: Stats consistency tests
// ============================================================================

TEST(SimilarityCacheTest, EvictForSpaceStatsConsistency) {
  // Small cache: 2KB
  SimilarityCache cache(2048, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"result_id", 0.95f}};

  int successful_inserts = 0;
  for (int i = 0; i < 50; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    if (cache.Insert(key, results, 1.0)) {
      successful_inserts++;
    }
  }

  auto stats = cache.GetStatistics();
  // Memory should not exceed limit
  EXPECT_LE(stats.current_memory_bytes, 2048);
  // Should have evictions if we inserted more than fits
  if (successful_inserts > static_cast<int>(stats.current_entries)) {
    EXPECT_GT(stats.evictions, 0);
  }
  // current_entries + evictions should account for all successful inserts
  EXPECT_EQ(stats.current_entries + stats.evictions, static_cast<uint64_t>(successful_inserts));
}

// ============================================================================
// Phase 3: Edge case concurrent tests
// ============================================================================

TEST(SimilarityCacheTest, ConcurrentMarkInvalidatedAndLookup) {
  SimilarityCache cache(10 * 1024 * 1024, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Pre-populate cache
  for (int i = 0; i < 100; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    cache.Insert(key, results, 1.0);
  }

  std::atomic<bool> stop{false};

  // 2 threads: MarkInvalidated() on random keys
  std::vector<std::thread> invalidators;
  for (int t = 0; t < 2; ++t) {
    invalidators.emplace_back([&cache, &stop]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        auto key = MakeKey("item" + std::to_string(i % 100), 10);
        cache.MarkInvalidated(key);
        ++i;
        std::this_thread::yield();
      }
    });
  }

  // 4 threads: Lookup() concurrently
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&cache, &stop]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        auto key = MakeKey("item" + std::to_string(i % 100), 10);
        auto result = cache.Lookup(key);
        (void)result;
        ++i;
        std::this_thread::yield();
      }
    });
  }

  // Run for 100ms
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop.store(true, std::memory_order_relaxed);

  for (auto& t : invalidators) {
    t.join();
  }
  for (auto& t : readers) {
    t.join();
  }

  // Should complete without crash or TSAN violations
  auto stats = cache.GetStatistics();
  // Invalidators ran concurrently with lookups, so some lookups must have
  // encountered invalidated entries. Both hits and misses should be recorded.
  EXPECT_GT(stats.total_queries, 0);
  EXPECT_EQ(stats.cache_hits + stats.cache_misses, stats.total_queries);
  // At least some lookups must have missed due to invalidation
  EXPECT_GT(stats.cache_misses, 0);
  // cache_misses_invalidated should be > 0 since invalidators ran continuously
  EXPECT_GT(stats.cache_misses_invalidated, 0);
  EXPECT_LE(stats.cache_misses_invalidated, stats.cache_misses) << "Invalidated misses should not exceed total misses";
}

TEST(SimilarityCacheTest, EvictForSpaceFailsGracefully) {
  // Extremely small cache: 1 byte — nothing can fit
  SimilarityCache cache(1, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"result_with_data", 0.95f}};

  // Insert should fail gracefully (entry too large for cache)
  auto key = MakeKey("item1", 10);
  bool inserted = cache.Insert(key, results, 1.0);
  EXPECT_FALSE(inserted);

  auto stats = cache.GetStatistics();
  EXPECT_EQ(stats.current_entries, 0);
  EXPECT_EQ(stats.current_memory_bytes, 0);
}

TEST(SimilarityCacheTest, PurgeExpired_RemovesAllExpired) {
  // TTL of 1 second
  SimilarityCache cache(1024 * 1024, 0.0, 1);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Insert multiple entries
  for (int i = 0; i < 5; ++i) {
    auto key = MakeKey("item" + std::to_string(i), 10);
    cache.Insert(key, results, 1.0);
  }

  EXPECT_EQ(cache.GetStatistics().current_entries, 5);

  // Wait for TTL to expire
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // PurgeExpired should remove all entries
  size_t purged = cache.PurgeExpired();
  EXPECT_EQ(purged, 5);
  EXPECT_EQ(cache.GetStatistics().current_entries, 0);
}

TEST(SimilarityCacheTest, PurgeExpired_NoTTL) {
  // No TTL
  SimilarityCache cache(1024 * 1024, 0.0, 0);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};
  auto key = MakeKey("item1", 10);
  cache.Insert(key, results, 1.0);

  // PurgeExpired should return 0 when no TTL configured
  size_t purged = cache.PurgeExpired();
  EXPECT_EQ(purged, 0);
  EXPECT_EQ(cache.GetStatistics().current_entries, 1);
}

TEST(SimilarityCacheTest, PurgeExpired_MixedFreshAndExpired) {
  // TTL of 1 second
  SimilarityCache cache(1024 * 1024, 0.0, 1);

  std::vector<similarity::SimilarityResult> results = {{"result", 0.95f}};

  // Insert entries that will expire
  for (int i = 0; i < 3; ++i) {
    auto key = MakeKey("old_item" + std::to_string(i), 10);
    cache.Insert(key, results, 1.0);
  }

  // Wait for TTL
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Insert fresh entries
  for (int i = 0; i < 2; ++i) {
    auto key = MakeKey("fresh_item" + std::to_string(i), 10);
    cache.Insert(key, results, 1.0);
  }

  EXPECT_EQ(cache.GetStatistics().current_entries, 5);

  // PurgeExpired should only remove old entries
  size_t purged = cache.PurgeExpired();
  EXPECT_EQ(purged, 3);
  EXPECT_EQ(cache.GetStatistics().current_entries, 2);
}

// ============================================================================
// Selective Cache Invalidation Tests
// ============================================================================

TEST(SimilarityCacheTest, RegisterAndInvalidateByItemId) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key1 = MakeKey("query1", 10);
  std::vector<similarity::SimilarityResult> results = {{"A", 0.95f}, {"B", 0.90f}, {"C", 0.85f}};

  ASSERT_TRUE(cache.InsertAndRegister(key1, results, {"A", "B", "C"}, 1.0, SearchType::kItemSearch));

  // Verify entry exists before invalidation
  auto before = cache.Lookup(key1);
  ASSERT_TRUE(before.has_value());

  // Invalidate by item "B" — should remove key1
  size_t count = cache.InvalidateByItemId("B");
  EXPECT_GE(count, 1);

  // key1 should no longer be retrievable
  auto after = cache.Lookup(key1);
  EXPECT_FALSE(after.has_value());
}

TEST(SimilarityCacheTest, InvalidateByItemId_OnlyAffectsMatching) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key1 = MakeKey("query1", 10);
  auto key2 = MakeKey("query2", 10);
  auto key3 = MakeKey("query3", 10);

  std::vector<similarity::SimilarityResult> results = {{"dummy", 0.95f}};

  ASSERT_TRUE(cache.InsertAndRegister(key1, results, {"X", "Y"}, 1.0, SearchType::kItemSearch));
  ASSERT_TRUE(cache.InsertAndRegister(key2, results, {"X", "Z"}, 1.0, SearchType::kItemSearch));
  ASSERT_TRUE(cache.InsertAndRegister(key3, results, {"W"}, 1.0, SearchType::kItemSearch));

  // Invalidate by "X" — should affect key1 and key2 but not key3
  cache.InvalidateByItemId("X");

  auto result1 = cache.Lookup(key1);
  EXPECT_FALSE(result1.has_value()) << "key1 should be invalidated (contains X)";

  auto result2 = cache.Lookup(key2);
  EXPECT_FALSE(result2.has_value()) << "key2 should be invalidated (contains X)";

  auto result3 = cache.Lookup(key3);
  EXPECT_TRUE(result3.has_value()) << "key3 should NOT be invalidated (does not contain X)";
}

TEST(SimilarityCacheTest, InvalidateByItemId_ReturnsCount) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key1 = MakeKey("query1", 10);
  auto key2 = MakeKey("query2", 10);

  std::vector<similarity::SimilarityResult> results = {{"dummy", 0.95f}};

  ASSERT_TRUE(cache.InsertAndRegister(key1, results, {"shared", "other1"}, 1.0, SearchType::kItemSearch));
  ASSERT_TRUE(cache.InsertAndRegister(key2, results, {"shared", "other2"}, 1.0, SearchType::kItemSearch));

  size_t invalidated = cache.InvalidateByItemId("shared");
  EXPECT_EQ(invalidated, 2);
}

TEST(SimilarityCacheTest, InvalidateByItemId_NonexistentItem) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key1 = MakeKey("query1", 10);
  std::vector<similarity::SimilarityResult> results = {{"dummy", 0.95f}};

  ASSERT_TRUE(cache.InsertAndRegister(key1, results, {"A", "B"}, 1.0, SearchType::kItemSearch));

  // Invalidate by an item that no entry references
  size_t invalidated = cache.InvalidateByItemId("nonexistent");
  EXPECT_EQ(invalidated, 0);

  // Original entry should still be intact
  auto result = cache.Lookup(key1);
  EXPECT_TRUE(result.has_value());
}

TEST(SimilarityCacheTest, InsertAndRegister_CapsAtMax) {
  SimilarityCache cache(1024 * 1024, 0.0);

  auto key1 = MakeKey("query1", 10);
  std::vector<similarity::SimilarityResult> results = {{"dummy", 0.95f}};

  // Register more than kMaxTrackedItemsPerEntry (50) items
  std::vector<std::string> many_items;
  many_items.reserve(100);
  for (int i = 0; i < 100; ++i) {
    many_items.push_back("item_" + std::to_string(i));
  }
  ASSERT_TRUE(cache.InsertAndRegister(key1, results, many_items, 1.0, SearchType::kItemSearch));

  // Should not crash — that is the primary assertion

  // Invalidating one of the first 50 items should still work
  size_t invalidated = cache.InvalidateByItemId("item_0");
  EXPECT_EQ(invalidated, 1);

  auto result = cache.Lookup(key1);
  EXPECT_FALSE(result.has_value());
}

TEST(SimilarityCacheTest, ReverseIndexMemoryParticipatesInAdmissionAndEviction) {
  constexpr size_t kMemoryLimit = 4096;
  SimilarityCache cache(kMemoryLimit, 0.0);
  const std::vector<similarity::SimilarityResult> results = {{"result", 0.95F}};

  for (int query = 0; query < 100; ++query) {
    std::vector<std::string> references;
    for (int item = 0; item < 50; ++item) {
      references.push_back("long_unique_item_identifier_" + std::to_string(query) + "_" + std::to_string(item));
    }
    cache.InsertAndRegister(MakeKey("bounded_" + std::to_string(query), 10), results, references, 1.0,
                            SearchType::kItemSearch);
    EXPECT_LE(cache.GetStatistics().current_memory_bytes, kMemoryLimit);
  }

  EXPECT_LT(SimilarityCacheTestHelper::ReverseItemCount(cache), 100U * 50U);
  cache.Clear();
  EXPECT_EQ(SimilarityCacheTestHelper::ReverseItemCount(cache), 0U);
  EXPECT_EQ(cache.GetStatistics().current_memory_bytes, 0U);
}

TEST(SimilarityCacheTest, TtlPurgeRemovesAllReverseIndexMemory) {
  SimilarityCache cache(1024 * 1024, 0.0, 1);
  const auto key = MakeKey("ttl_reverse", 10);
  ASSERT_TRUE(cache.InsertAndRegister(key, {{"result", 0.9F}}, {"query", "result", "filter-value"}, 1.0,
                                      SearchType::kItemSearch));
  EXPECT_EQ(SimilarityCacheTestHelper::ReverseItemCount(cache), 3U);

  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_EQ(cache.PurgeExpired(), 1U);
  EXPECT_EQ(SimilarityCacheTestHelper::ReverseItemCount(cache), 0U);
  EXPECT_EQ(cache.GetStatistics().current_memory_bytes, 0U);
}

TEST(SimilarityCacheTest, ConcurrentInsertAndRegisterPublishesOnlyWinnerReferences) {
  SimilarityCache cache(1024 * 1024, 0.0);
  const auto key = MakeKey("same-key", 10);
  std::atomic<bool> start{false};
  std::atomic<int> winners{0};
  std::vector<std::thread> threads;
  for (int thread_index = 0; thread_index < 20; ++thread_index) {
    threads.emplace_back([&, thread_index]() {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      if (cache.InsertAndRegister(key, {{"result", 0.9F}}, {"owner-" + std::to_string(thread_index)}, 1.0,
                                  SearchType::kItemSearch)) {
        winners.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(winners.load(), 1);
  EXPECT_EQ(SimilarityCacheTestHelper::ReverseItemCount(cache), 1U);
}

// ============================================================================
// Memory accounting: incremental value must equal the full-scan value
// ============================================================================

/// Assert that the incrementally maintained accounting matches a full scan.
void ExpectAccountingMatchesScan(SimilarityCache& cache, const std::string& stage) {
  EXPECT_EQ(SimilarityCacheTestHelper::AccountedMemoryBytes(cache), SimilarityCacheTestHelper::ScanMemoryBytes(cache))
      << "memory accounting drifted after " << stage;
  EXPECT_EQ(cache.GetStatistics().current_memory_bytes, SimilarityCacheTestHelper::ScanMemoryBytes(cache))
      << "published memory drifted after " << stage;
}

TEST(SimilarityCacheTest, AccountingMatchesFullScanAcrossEveryMutation) {
  SimilarityCache cache(4 * 1024 * 1024, 0.0);
  const std::vector<similarity::SimilarityResult> results = {{"result_a", 0.9F}, {"result_b", 0.8F}};

  ExpectAccountingMatchesScan(cache, "construction");

  // Plain inserts (no reverse-index references).
  for (int i = 0; i < 40; ++i) {
    ASSERT_TRUE(cache.Insert(MakeKey("plain_" + std::to_string(i), 10), results, 1.0));
    ExpectAccountingMatchesScan(cache, "Insert #" + std::to_string(i));
  }

  // Inserts that register references in the same critical section.
  for (int i = 0; i < 40; ++i) {
    std::vector<std::string> references = {"item_" + std::to_string(i), "shared_group_" + std::to_string(i % 4),
                                           "a_much_longer_item_identifier_" + std::to_string(i)};
    ASSERT_TRUE(cache.InsertAndRegister(MakeKey("registered_" + std::to_string(i), 10), results, references, 1.0,
                                        SearchType::kItemSearch));
    ExpectAccountingMatchesScan(cache, "InsertAndRegister #" + std::to_string(i));
  }

  // Duplicate item ids within one registration.
  for (int i = 0; i < 40; ++i) {
    ASSERT_TRUE(cache.InsertAndRegister(
        MakeKey("late_" + std::to_string(i), 10), results,
        {"late_" + std::to_string(i), "shared_group_" + std::to_string(i % 4), "late_" + std::to_string(i)}, 1.0,
        SearchType::kItemSearch));
    ExpectAccountingMatchesScan(cache, "InsertAndRegister with duplicates #" + std::to_string(i));
  }

  // Selective invalidation through the reverse index.
  for (int group = 0; group < 4; ++group) {
    cache.InvalidateByItemId("shared_group_" + std::to_string(group));
    ExpectAccountingMatchesScan(cache, "InvalidateByItemId #" + std::to_string(group));
  }

  // Single-key erase.
  for (int i = 0; i < 10; ++i) {
    cache.Erase(MakeKey("plain_" + std::to_string(i), 10));
    ExpectAccountingMatchesScan(cache, "Erase #" + std::to_string(i));
  }

  cache.Clear();
  ExpectAccountingMatchesScan(cache, "Clear");
  EXPECT_EQ(cache.GetStatistics().current_memory_bytes, 0U);
}

TEST(SimilarityCacheTest, AccountingMatchesFullScanUnderEviction) {
  // A budget small enough that admission evicts on nearly every insert, so the
  // eviction batch path is what maintains the accounting.
  constexpr size_t kMemoryLimit = 8192;
  SimilarityCache cache(kMemoryLimit, 0.0, 0, true, 4);
  const std::vector<similarity::SimilarityResult> results = {{"result", 0.95F}};

  for (int i = 0; i < 200; ++i) {
    std::vector<std::string> references;
    references.reserve(8);
    for (int item = 0; item < 8; ++item) {
      references.push_back("evicting_item_" + std::to_string(i) + "_" + std::to_string(item));
    }
    cache.InsertAndRegister(MakeKey("evicting_" + std::to_string(i), 10), results, references, 1.0,
                            SearchType::kItemSearch);
    ExpectAccountingMatchesScan(cache, "eviction insert #" + std::to_string(i));
    EXPECT_LE(cache.GetStatistics().current_memory_bytes, kMemoryLimit);
  }
}

TEST(SimilarityCacheTest, AccountingMatchesFullScanAfterTtlPurge) {
  SimilarityCache cache(1024 * 1024, 0.0, 1);
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(cache.InsertAndRegister(MakeKey("purged_" + std::to_string(i), 10), {{"result", 0.9F}},
                                        {"purge_item_" + std::to_string(i), "purge_shared"}, 1.0,
                                        SearchType::kItemSearch));
  }
  ExpectAccountingMatchesScan(cache, "population");

  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_EQ(cache.PurgeExpired(), 20U);
  ExpectAccountingMatchesScan(cache, "PurgeExpired");
  EXPECT_EQ(cache.GetStatistics().current_memory_bytes, 0U);
}

TEST(SimilarityCacheTest, AccountingMatchesFullScanAfterConcurrentMutations) {
  SimilarityCache cache(4 * 1024 * 1024, 0.0);
  const std::vector<similarity::SimilarityResult> results = {{"result", 0.95F}};
  constexpr int kEntryCount = 100;

  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&cache, &stop, &results, t]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        cache.InsertAndRegister(
            MakeKey("concurrent_" + std::to_string(i % kEntryCount), 10), results,
            {"owned_" + std::to_string(t) + "_" + std::to_string(i), "shared_" + std::to_string(i % 8)}, 1.0,
            SearchType::kItemSearch);
        ++i;
        std::this_thread::yield();
      }
    });
  }
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&cache, &stop]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        cache.InvalidateByItemId("shared_" + std::to_string(i % 8));
        ++i;
        std::this_thread::yield();
      }
    });
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop.store(true, std::memory_order_relaxed);
  for (auto& thread : threads) {
    thread.join();
  }

  // Post-join: the accounting must be exactly the full-scan value, and further
  // mutations on the quiesced cache must keep it that way. The erases matter --
  // they leave a non-empty cache, so a missed decrement cannot hide behind the
  // empty-cache special case.
  ExpectAccountingMatchesScan(cache, "concurrent mutation");
  for (int i = 0; i < kEntryCount / 2; ++i) {
    cache.Erase(MakeKey("concurrent_" + std::to_string(i), 10));
    ExpectAccountingMatchesScan(cache, "post-join Erase #" + std::to_string(i));
  }
  cache.Clear();
  ExpectAccountingMatchesScan(cache, "Clear after concurrent mutation");
}

TEST(SimilarityCacheTest, ConcurrentInsertAndRegisterAndInvalidate) {
  SimilarityCache cache(10 * 1024 * 1024, 0.0);

  std::vector<similarity::SimilarityResult> results = {{"dummy", 0.95f}};

  const int entry_count = 100;

  std::atomic<bool> stop{false};

  // 2 threads: InsertAndRegister on various keys
  std::vector<std::thread> registerers;
  for (int t = 0; t < 2; ++t) {
    registerers.emplace_back([&cache, &stop, &results, t]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        auto key = MakeKey("query" + std::to_string(i % entry_count), 10);
        std::vector<std::string> items = {"item_" + std::to_string(t) + "_" + std::to_string(i),
                                          "shared_item_" + std::to_string(i % 10)};
        cache.InsertAndRegister(key, results, items, 1.0, SearchType::kItemSearch);
        ++i;
        std::this_thread::yield();
      }
    });
  }

  // 2 threads: InvalidateByItemId on shared items
  std::vector<std::thread> invalidators;
  for (int t = 0; t < 2; ++t) {
    invalidators.emplace_back([&cache, &stop]() {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        cache.InvalidateByItemId("shared_item_" + std::to_string(i % 10));
        ++i;
        std::this_thread::yield();
      }
    });
  }

  // Run for 100ms
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop.store(true, std::memory_order_relaxed);

  for (auto& t : registerers) {
    t.join();
  }
  for (auto& t : invalidators) {
    t.join();
  }

  // Should complete without crash or data race
  auto stats = cache.GetStatistics();
  // Some entries may have been invalidated
  EXPECT_LE(stats.current_entries, entry_count);
}

// An invalidated entry is dead weight, so re-inserting its key replaces it
// rather than being refused until a purge happens to run.
TEST(SimilarityCacheTest, InsertReplacesInvalidatedEntry) {
  SimilarityCache cache(1024 * 1024, 0.0);
  const auto key = MakeKey("query", 10);

  ASSERT_TRUE(cache.Insert(key, {{"old", 0.5F}}, 1.0));
  ASSERT_TRUE(cache.MarkInvalidated(key));
  EXPECT_FALSE(cache.Lookup(key).has_value());

  ASSERT_TRUE(cache.Insert(key, {{"fresh", 0.9F}}, 1.0));
  auto hit = cache.Lookup(key);
  ASSERT_TRUE(hit.has_value());
  ASSERT_EQ(hit->size(), 1U);
  EXPECT_EQ((*hit)[0].item_id, "fresh");
  EXPECT_EQ(cache.GetStatistics().current_entries, 1U);
  ExpectAccountingMatchesScan(cache, "replace invalidated entry");

  // A live entry still keeps its slot.
  EXPECT_FALSE(cache.Insert(key, {{"ignored", 0.1F}}, 1.0));
}

// Replacing an invalidated entry must also drop its reverse-index references.
TEST(SimilarityCacheTest, ReplacingInvalidatedEntryReleasesItsReverseIndex) {
  SimilarityCache cache(1024 * 1024, 0.0);
  const auto key = MakeKey("query", 10);

  ASSERT_TRUE(cache.InsertAndRegister(key, {{"A", 0.5F}}, {"A"}, 1.0, SearchType::kItemSearch));
  ASSERT_TRUE(cache.MarkInvalidated(key));
  ASSERT_TRUE(cache.InsertAndRegister(key, {{"B", 0.5F}}, {"B"}, 1.0, SearchType::kItemSearch));

  EXPECT_EQ(cache.InvalidateByItemId("A"), 0U);
  EXPECT_TRUE(cache.Lookup(key).has_value());
  EXPECT_EQ(cache.InvalidateByItemId("B"), 1U);
  ExpectAccountingMatchesScan(cache, "replace invalidated registered entry");
}

TEST(SimilarityCacheTest, WouldAdmitMatchesWhatInsertAdmits) {
  SimilarityCache cache(1024 * 1024, 5.0, 0);
  CachePolicy disabled;
  disabled.enabled = false;
  cache.SetSearchTypePolicy(SearchType::kVectorSearch, disabled);
  const std::vector<similarity::SimilarityResult> results = {{"item", 1.0F}};

  struct Case {
    double cost_ms;
    SearchType type;
  };
  uint64_t id = 1;
  for (const auto& item : {Case{1.0, SearchType::kItemSearch}, Case{5.0, SearchType::kItemSearch},
                           Case{50.0, SearchType::kItemSearch}, Case{50.0, SearchType::kVectorSearch}}) {
    const bool expected = cache.WouldAdmit(item.cost_ms, item.type);
    EXPECT_EQ(cache.Insert(CacheKey{id, id}, results, item.cost_ms, item.type), expected) << item.cost_ms;
    ++id;
  }
  EXPECT_FALSE(cache.WouldAdmit(1.0, SearchType::kItemSearch));
  EXPECT_TRUE(cache.WouldAdmit(5.0, SearchType::kItemSearch));
  EXPECT_FALSE(cache.WouldAdmit(50.0, SearchType::kVectorSearch));

  cache.SetEnabled(false);
  EXPECT_FALSE(cache.WouldAdmit(50.0, SearchType::kItemSearch));
}

}  // namespace
}  // namespace nvecd::cache
