/**
 * @file similarity_cache.cpp
 * @brief LRU cache for similarity search results implementation
 *
 * Adapted for: nvecd similarity search caching
 */

#include "cache/similarity_cache.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>

namespace nvecd::cache {

namespace {

/// TTL applied to filtered searches by default, in seconds.
constexpr int kDefaultFilteredSearchTtlSeconds = 60;

/// Per-node list/hash bookkeeping charged to every container element.
constexpr size_t kNodeOverheadBytes = 2 * sizeof(void*);

/// One lookup in this many is timed; a precise clock read costs about a microsecond on some virtualized hosts.
constexpr uint64_t kLatencySampleInterval = 64;

/// Milliseconds elapsed since @p start_time.
double ElapsedMs(std::chrono::high_resolution_clock::time_point start_time) {
  return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start_time).count();
}

}  // namespace

SimilarityCache::SimilarityCache(size_t max_memory_bytes, double min_query_cost_ms, int ttl_sec,
                                 bool compression_enabled, size_t eviction_batch_size)
    : max_memory_bytes_(max_memory_bytes),
      compression_enabled_(compression_enabled),
      eviction_batch_size_(std::max<size_t>(1, eviction_batch_size)),
      min_query_cost_ms_(min_query_cost_ms),
      ttl_sec_(ttl_sec) {
  // Default policies: item_search enabled, vector_search disabled, filtered_search enabled with 60s TTL
  policies_[static_cast<size_t>(SearchType::kItemSearch)] = {true, 0};
  policies_[static_cast<size_t>(SearchType::kVectorSearch)] = {false, 0};
  policies_[static_cast<size_t>(SearchType::kFilteredSearch)] = {true, kDefaultFilteredSearchTtlSeconds};
}

bool SimilarityCache::AdmitsCost(double query_cost_ms) const {
  return enabled_.load(std::memory_order_relaxed) &&
         query_cost_ms >= min_query_cost_ms_.load(std::memory_order_relaxed);
}

bool SimilarityCache::WouldAdmit(double query_cost_ms, SearchType search_type) const {
  return AdmitsCost(query_cost_ms) && ResolveEffectiveTtl(search_type).has_value();
}

std::optional<int> SimilarityCache::ResolveEffectiveTtl(SearchType search_type) const {
  // A positive per-type override wins, otherwise the global TTL applies.
  int effective_ttl = ttl_sec_.load(std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(policy_mutex_);
  const auto& policy = policies_[static_cast<size_t>(search_type)];
  if (!policy.enabled) {
    return std::nullopt;
  }
  if (policy.ttl_sec > 0) {
    effective_ttl = policy.ttl_sec;
  }
  return effective_ttl;
}

bool SimilarityCache::IsExpired(const CachedEntry& entry, std::chrono::steady_clock::time_point now, int ttl_sec) {
  if (now >= entry.expires_at) {
    return true;
  }
  if (ttl_sec <= 0) {
    return false;
  }
  const auto age_seconds = std::chrono::duration_cast<std::chrono::seconds>(now - entry.created_at).count();
  return age_seconds >= ttl_sec;
}

void SimilarityCache::CountMiss(std::atomic<uint64_t>& reason) {
  stats_.cache_misses++;
  reason++;
}

std::optional<std::vector<similarity::SimilarityResult>> SimilarityCache::Miss(
    std::atomic<uint64_t>& reason, std::optional<std::chrono::high_resolution_clock::time_point> start_time) {
  CountMiss(reason);
  RecordMissLatency(start_time);
  return std::nullopt;
}

void SimilarityCache::EraseIfSameEntry(const CacheKey& key, uint64_t entry_generation) {
  std::unique_lock write_lock(mutex_);
  auto iter = cache_map_.find(key);
  if (iter != cache_map_.end() && iter->second.first.entry_generation == entry_generation) {
    EraseLocked(key);
  }
}

void SimilarityCache::RecordMissLatency(std::optional<std::chrono::high_resolution_clock::time_point> start_time) {
  if (!start_time) {
    return;
  }
  const double miss_time_ms = ElapsedMs(*start_time);
  std::lock_guard<std::mutex> timing_lock(stats_.timing_mutex_);
  stats_.sampled_miss_time_ms += miss_time_ms;
  ++stats_.sampled_misses;
}

std::chrono::steady_clock::time_point SimilarityCache::CoarseNow() {
#ifdef __linux__
  timespec now{};
  ::clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
  return std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
      std::chrono::seconds(now.tv_sec) + std::chrono::nanoseconds(now.tv_nsec)));
#else
  return std::chrono::steady_clock::now();
#endif
}

std::chrono::steady_clock::time_point SimilarityCache::ComputeExpiry(int effective_ttl_sec,
                                                                     std::chrono::steady_clock::time_point now) {
  if (effective_ttl_sec <= 0) {
    return std::chrono::steady_clock::time_point::max();
  }
  return now + std::chrono::seconds(effective_ttl_sec);
}

std::optional<std::vector<similarity::SimilarityResult>> SimilarityCache::Lookup(const CacheKey& key) {
  return LookupWithTtl(key, ttl_sec_.load(std::memory_order_relaxed));
}

std::optional<std::vector<similarity::SimilarityResult>> SimilarityCache::LookupWithTtl(const CacheKey& key,
                                                                                        int effective_ttl_sec) {
  if (!enabled_.load(std::memory_order_relaxed)) {
    return std::nullopt;
  }

  // The query counter picks the sampled lookups; unsampled ones read no clock for statistics.
  std::optional<std::chrono::high_resolution_clock::time_point> start_time;
  if (stats_.total_queries++ % kLatencySampleInterval == 0) {
    start_time = std::chrono::high_resolution_clock::now();
  }

  // Shared lock for read
  std::shared_lock lock(mutex_);

  auto iter = cache_map_.find(key);
  if (iter == cache_map_.end()) {
    return Miss(stats_.cache_misses_not_found, start_time);
  }

  // Check invalidation flag
  if (iter->second.first.invalidated.load()) {
    return Miss(stats_.cache_misses_invalidated, start_time);
  }

  // Check TTL expiration.
  // An entry is expired if either its stored absolute expiry (set from the
  // effective TTL at insert time) has passed, or the caller-supplied effective
  // TTL would expire it relative to its creation time. The latter covers a
  // global TTL that was set or lowered after the entry was inserted.
  if (IsExpired(iter->second.first, CoarseNow(), effective_ttl_sec)) {
    // Entry has expired - treat as miss
    CountMiss(stats_.cache_misses_not_found);
    stats_.ttl_expirations++;

    // Save the generation for verification after lock upgrade
    const uint64_t expired_generation = iter->second.first.entry_generation;

    // Release shared lock, acquire unique lock to erase expired entry
    lock.unlock();
    EraseIfSameEntry(key, expired_generation);

    RecordMissLatency(start_time);

    return std::nullopt;
  }

  // Decompress result and copy query_cost_ms before releasing lock
  const auto& entry = iter->second.first;
  const uint64_t entry_generation = entry.entry_generation;
  auto decompress_result =
      entry.compressed ? ResultCompressor::DecompressSimilarityResults(entry.compressed_data, entry.original_size)
                       : ResultCompressor::DeserializeSimilarityResults(entry.compressed_data);
  if (!decompress_result.has_value()) {
    // Decompression failed, treat as miss
    CountMiss(stats_.cache_misses_not_found);
    stats_.decompression_failures++;

    // Release shared lock, acquire unique lock to erase corrupted entry
    lock.unlock();
    EraseIfSameEntry(key, entry_generation);

    RecordMissLatency(start_time);

    return std::nullopt;
  }
  auto result = std::move(*decompress_result);

  // Cache hit (counted after successful decompression)
  stats_.cache_hits++;

  // Copy query_cost_ms before releasing lock to avoid use-after-free
  const double query_cost_ms = entry.query_cost_ms;

  // Update access time (need to upgrade to unique lock)
  lock.unlock();
  std::unique_lock write_lock(mutex_);

  // Re-check existence and verify it's the same entry (not a new entry with same key)
  iter = cache_map_.find(key);
  if (iter != cache_map_.end() && iter->second.first.entry_generation == entry_generation) {
    Touch(key);

    // Record saved time on every hit, hit latency on a sampled one
    const double hit_time_ms = start_time ? ElapsedMs(*start_time) : 0.0;
    {
      std::lock_guard<std::mutex> timing_lock(stats_.timing_mutex_);
      stats_.total_query_saved_time_ms += query_cost_ms;
      if (start_time) {
        stats_.sampled_hit_time_ms += hit_time_ms;
        ++stats_.sampled_hits;
      }
    }
  }

  return result;
}

bool SimilarityCache::Insert(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                             double query_cost_ms) {
  return InsertWithTtl(key, results, query_cost_ms, ttl_sec_.load(std::memory_order_relaxed));
}

bool SimilarityCache::InsertWithTtl(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                                    double query_cost_ms, int effective_ttl_sec,
                                    const std::vector<std::string>* item_ids) {
  if (!AdmitsCost(query_cost_ms)) {
    return false;
  }

  auto compress_result = compression_enabled_ ? ResultCompressor::CompressSimilarityResults(results)
                                              : ResultCompressor::SerializeSimilarityResults(results);
  if (!compress_result.has_value()) {
    return false;
  }
  auto compressed = std::move(*compress_result);

  // Calculate original size in bytes (for decompression)
  // Must use serialized size, not sizeof(SimilarityResult) which includes std::string overhead
  // Guard against integer overflow in size calculation
  if (results.size() > SIZE_MAX / ResultCompressor::kSerializedResultSize) {
    return false;
  }
  const size_t original_size = results.size() * ResultCompressor::kSerializedResultSize;

  // Calculate entry memory usage
  // Entry overhead + compressed data + key size
  const size_t entry_memory = sizeof(CachedEntry) + compressed.capacity() + sizeof(CacheKey);

  // Don't cache if entry is too large
  if (entry_memory > max_memory_bytes_) {
    return false;
  }

  // Exclusive lock for write
  std::unique_lock lock(mutex_);

  // A live entry keeps its slot; an invalidated one is replaced.
  if (auto existing = cache_map_.find(key); existing != cache_map_.end()) {
    if (!existing->second.first.invalidated.load()) {
      return false;
    }
    EraseLocked(key);
  }

  // Evict entries if needed
  if (!EvictForSpace(entry_memory)) {
    return false;
  }

  // Create cache entry
  CachedEntry entry;
  entry.compressed_data = std::move(compressed);
  entry.compressed = compression_enabled_;
  entry.original_size = original_size;
  entry.query_cost_ms = query_cost_ms;
  entry.created_at = CoarseNow();
  // Store an absolute expiry from the effective TTL so per-type expiration is
  // honored independently of the global TTL and works in the background purge.
  entry.expires_at = ComputeExpiry(effective_ttl_sec, entry.created_at);
  entry.invalidated.store(false);
  entry.entry_generation = ++next_entry_generation_;

  // Insert into LRU list (front = most recent)
  lru_list_.push_front(key);
  auto lru_it = lru_list_.begin();

  // Insert into cache map
  const auto inserted = cache_map_.emplace(key, std::make_pair(std::move(entry), lru_it)).first;
  stats_.current_entries++;

  account_.AddEntry(EntryFootprint(inserted->second.first));
  if (item_ids != nullptr) {
    RegisterResultItemsLocked(key, inserted->second.first, *item_ids);
  }

  // Account for cache-map/LRU nodes, entry strings, and the reverse index.
  RefreshMemoryLocked();
  EvictForSpace(0);
  if (cache_map_.find(key) == cache_map_.end()) {
    // The newly inserted entry could not fit even after evicting older keys.
    return false;
  }

  return true;
}

void SimilarityCache::RegisterResultItemsLocked(const CacheKey& key, CachedEntry& entry,
                                                const std::vector<std::string>& item_ids) {
  account_.RemoveEntry(EntryFootprint(entry));
  std::unordered_set<std::string> already_registered(entry.referenced_item_ids.begin(),
                                                     entry.referenced_item_ids.end());
  for (const auto& item_id : item_ids) {
    if (entry.referenced_item_ids.size() >= kMaxTrackedItemsPerEntry) {
      break;
    }
    if (!already_registered.insert(item_id).second) {
      continue;
    }
    entry.referenced_item_ids.push_back(item_id);

    // Re-measure only the reverse-index element being touched: the stored key
    // string and the referencing set are both measured in O(1).
    auto reverse = item_to_cache_keys_.find(item_id);
    if (reverse == item_to_cache_keys_.end()) {
      reverse = item_to_cache_keys_.emplace(item_id, std::unordered_set<CacheKey>{}).first;
    } else {
      account_.RemoveReverse(ReverseFootprint(reverse->first, reverse->second));
    }
    reverse->second.insert(key);
    account_.AddReverse(ReverseFootprint(reverse->first, reverse->second));
  }
  account_.AddEntry(EntryFootprint(entry));
}

size_t SimilarityCache::InvalidateByItemId(const std::string& item_id) {
  std::unique_lock lock(mutex_);

  auto rev_it = item_to_cache_keys_.find(item_id);
  if (rev_it == item_to_cache_keys_.end()) {
    return 0;
  }

  // Move keys to avoid iterator invalidation during erasure
  account_.RemoveReverse(ReverseFootprint(rev_it->first, rev_it->second));
  auto keys_to_invalidate = std::move(rev_it->second);
  item_to_cache_keys_.erase(rev_it);

  size_t count = 0;
  for (const auto& cache_key : keys_to_invalidate) {
    if (EraseLocked(cache_key)) {
      ++count;
    }
  }

  return count;
}

bool SimilarityCache::MarkInvalidated(const CacheKey& key) {
  std::shared_lock lock(mutex_);

  auto iter = cache_map_.find(key);
  if (iter == cache_map_.end()) {
    return false;
  }

  // Atomic flag set (no lock upgrade needed)
  iter->second.first.invalidated.store(true);

  return true;
}

bool SimilarityCache::Erase(const CacheKey& key) {
  std::unique_lock lock(mutex_);
  return EraseLocked(key);
}

bool SimilarityCache::EraseLocked(const CacheKey& key) {
  auto iter = cache_map_.find(key);
  if (iter == cache_map_.end()) {
    return false;
  }

  for (const auto& ref_id : iter->second.first.referenced_item_ids) {
    auto reverse = item_to_cache_keys_.find(ref_id);
    if (reverse == item_to_cache_keys_.end()) {
      continue;
    }
    account_.RemoveReverse(ReverseFootprint(reverse->first, reverse->second));
    reverse->second.erase(key);
    if (reverse->second.empty()) {
      item_to_cache_keys_.erase(reverse);
    } else {
      account_.AddReverse(ReverseFootprint(reverse->first, reverse->second));
    }
  }
  account_.RemoveEntry(EntryFootprint(iter->second.first));

  // Remove from LRU list
  lru_list_.erase(iter->second.second);

  stats_.current_entries--;

  // Remove from cache map
  cache_map_.erase(iter);
  RefreshMemoryLocked();

  return true;
}

size_t SimilarityCache::EntryFootprint(const CachedEntry& entry) {
  size_t bytes = sizeof(CacheKey) + sizeof(EntrySlot) + kNodeOverheadBytes + entry.compressed_data.capacity();
  bytes += entry.referenced_item_ids.capacity() * sizeof(std::string);
  for (const auto& item_id : entry.referenced_item_ids) {
    bytes += item_id.capacity() + 1;
  }
  return bytes;
}

size_t SimilarityCache::ReverseFootprint(const std::string& item_id, const std::unordered_set<CacheKey>& keys) {
  size_t bytes =
      sizeof(std::string) + sizeof(std::unordered_set<CacheKey>) + kNodeOverheadBytes + item_id.capacity() + 1;
  bytes += keys.bucket_count() * sizeof(void*);
  bytes += keys.size() * (sizeof(CacheKey) + kNodeOverheadBytes);
  return bytes;
}

size_t SimilarityCache::ContainerOverheadLocked() const {
  return cache_map_.bucket_count() * sizeof(void*) + item_to_cache_keys_.bucket_count() * sizeof(void*) +
         lru_list_.size() * (sizeof(CacheKey) + kNodeOverheadBytes);
}

size_t SimilarityCache::AccountedMemoryLocked() const {
  // An empty cache reports zero rather than the residual bucket arrays the
  // containers keep after their last erase.
  if (cache_map_.empty() && item_to_cache_keys_.empty()) {
    return 0;
  }
  return account_.Total(ContainerOverheadLocked());
}

void SimilarityCache::RefreshMemoryLocked() {
  total_memory_bytes_ = AccountedMemoryLocked();
  stats_.current_memory_bytes = total_memory_bytes_;
}

void SimilarityCache::Clear() {
  std::unique_lock lock(mutex_);

  lru_list_.clear();
  cache_map_.clear();
  item_to_cache_keys_.clear();
  account_.Reset();
  total_memory_bytes_ = 0;
  stats_.current_entries = 0;
  stats_.current_memory_bytes = 0;
}

size_t SimilarityCache::PurgeExpired() {
  // The global TTL covers entries inserted with no per-type override. Per-type
  // entries carry their own absolute expiry, so the scan runs even when the
  // global TTL is disabled.
  const int global_ttl = ttl_sec_.load(std::memory_order_relaxed);

  std::unique_lock lock(mutex_);

  const auto now = CoarseNow();
  std::vector<CacheKey> expired_keys;
  for (const auto& [key, entry_pair] : cache_map_) {
    const auto& entry = entry_pair.first;
    if (IsExpired(entry, now, global_ttl) || entry.invalidated.load()) {
      expired_keys.push_back(key);
    }
  }

  for (const auto& key : expired_keys) {
    EraseLocked(key);
  }
  stats_.ttl_expirations += expired_keys.size();

  return expired_keys.size();
}

bool SimilarityCache::EvictForSpace(size_t required_bytes) {
  if (total_memory_bytes_ + required_bytes <= max_memory_bytes_) {
    return true;
  }
  // Evict from LRU tail until enough space is available
  size_t evicted_in_batch = 0;
  while ((total_memory_bytes_ + required_bytes > max_memory_bytes_ || evicted_in_batch < eviction_batch_size_) &&
         !lru_list_.empty()) {
    // Get least recently used key
    const CacheKey lru_key = lru_list_.back();

    EraseLocked(lru_key);
    stats_.evictions++;
    ++evicted_in_batch;
  }

  // Check if enough space was freed
  return total_memory_bytes_ + required_bytes <= max_memory_bytes_;
}

std::optional<std::vector<similarity::SimilarityResult>> SimilarityCache::Lookup(const CacheKey& key,
                                                                                 SearchType search_type) {
  auto idx = static_cast<size_t>(search_type);

  const auto effective_ttl = ResolveEffectiveTtl(search_type);
  if (!effective_ttl) {
    return std::nullopt;
  }

  stats_.per_type_queries[idx]++;

  auto result = LookupWithTtl(key, *effective_ttl);

  if (result.has_value()) {
    stats_.per_type_hits[idx]++;
  }

  return result;
}

bool SimilarityCache::Insert(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                             double query_cost_ms, SearchType search_type) {
  const auto effective_ttl = ResolveEffectiveTtl(search_type);
  if (!effective_ttl) {
    return false;
  }
  return InsertWithTtl(key, results, query_cost_ms, *effective_ttl);
}

bool SimilarityCache::InsertAndRegister(const CacheKey& key, const std::vector<similarity::SimilarityResult>& results,
                                        const std::vector<std::string>& item_ids, double query_cost_ms,
                                        SearchType search_type) {
  const auto effective_ttl = ResolveEffectiveTtl(search_type);
  if (!effective_ttl) {
    return false;
  }
  return InsertWithTtl(key, results, query_cost_ms, *effective_ttl, &item_ids);
}

void SimilarityCache::SetSearchTypePolicy(SearchType search_type, const CachePolicy& policy) {
  std::lock_guard<std::mutex> lock(policy_mutex_);
  policies_[static_cast<size_t>(search_type)] = policy;
}

CachePolicy SimilarityCache::GetSearchTypePolicy(SearchType search_type) const {
  std::lock_guard<std::mutex> lock(policy_mutex_);
  return policies_[static_cast<size_t>(search_type)];
}

void SimilarityCache::Touch(const CacheKey& key) {
  auto iter = cache_map_.find(key);
  if (iter == cache_map_.end()) {
    return;
  }

  // Move to front without reallocating the list node; the stored iterator stays valid.
  lru_list_.splice(lru_list_.begin(), lru_list_, iter->second.second);
}

}  // namespace nvecd::cache
