/**
 * @file metadata_store.h
 * @brief Per-item metadata storage with filter support
 *
 * Stores metadata for each item keyed by the stable external string item ID.
 * Keying by ID (rather than by VectorStore compact_index) keeps metadata
 * correctly associated with its item across defragmentation and tombstone-slot
 * reuse, which both change the compact_index of an item without notice.
 *
 * Filtering is a per-item check (Matches); callers scan their own candidates.
 *
 * Thread-safety:
 * - Multiple concurrent reads (Get, Matches) via shared_mutex
 * - Exclusive writes (Set, Delete)
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "vectors/metadata.h"
#include "vectors/metadata_filter.h"

namespace nvecd::vectors {

/**
 * @brief Thread-safe metadata store keyed by stable item ID
 */
class MetadataStore {
 public:
  MetadataStore() = default;

  /**
   * @brief Set metadata for an item
   *
   * Presence is tracked by ID. Setting an empty metadata map records the item
   * as present with an empty value; this is distinct from an item that was
   * never set. To remove an item's metadata, use Delete().
   *
   * @param id Item's stable external ID
   * @param meta Metadata key-value pairs (may be empty)
   */
  void Set(const std::string& id, Metadata meta);

  /**
   * @brief Get metadata for an item
   * @param id Item's stable external ID
   * @return Copy of the metadata (nullopt only if the item was never set, a
   *         value for an item set with an empty map)
   */
  std::optional<Metadata> Get(const std::string& id) const;

  /**
   * @brief Get a single metadata field of an item without copying the map
   * @param id Item's stable external ID
   * @param field Metadata field name
   * @return The field's value (nullopt if the item or the field is missing)
   */
  std::optional<MetadataValue> GetField(const std::string& id, const std::string& field) const;

  /**
   * @brief Delete metadata for an item
   * @param id Item's stable external ID
   */
  void Delete(const std::string& id);

  /**
   * @brief Check if a single item matches the filter
   * @param id Item to check
   * @param filter Filter conditions
   * @return True if matches (or filter is empty)
   */
  bool Matches(const std::string& id, const MetadataFilter& filter) const;

  /**
   * @brief Matches() for a caller that already holds AcquireReadLock()
   * @param id Item to check
   * @param filter Filter conditions
   * @return True if matches (or filter is empty)
   */
  bool MatchesLocked(const std::string& id, const MetadataFilter& filter) const;

  /**
   * @brief GetField() for a caller that already holds AcquireReadLock()
   * @param id Item's stable external ID
   * @param field Metadata field name
   * @return The field's value (nullopt if the item or the field is missing)
   */
  std::optional<MetadataValue> GetFieldLocked(const std::string& id, const std::string& field) const;

  /**
   * @brief Get number of items with metadata
   */
  uint32_t Size() const;

  /**
   * @brief Get estimated memory usage in bytes
   * @return Estimated memory usage
   */
  size_t MemoryUsage() const;

  /**
   * @brief Clear all metadata
   */
  void Clear();

  /** Exchange snapshot-managed state with a staged metadata store. */
  void SwapState(MetadataStore& other);

  /**
   * @brief Acquire read lock for batch operations
   */
  std::shared_lock<std::shared_mutex> AcquireReadLock() const;

  /**
   * @brief Acquire write lock for snapshot consistency
   */
  std::unique_lock<std::shared_mutex> AcquireWriteLock();

  /**
   * @brief Get all metadata as (id -> metadata) pairs (for serialization).
   *        Caller must hold read lock.
   */
  const std::unordered_map<std::string, Metadata>& GetAll() const { return metadata_; }

 private:
  mutable std::shared_mutex mutex_;
  std::unordered_map<std::string, Metadata> metadata_;  ///< Keyed by item ID
};

}  // namespace nvecd::vectors
