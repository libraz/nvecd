/**
 * @file metadata_store.cpp
 * @brief Metadata store implementation
 */

#include "vectors/metadata_store.h"

#include "utils/container_memory.h"

namespace nvecd::vectors {

namespace {

/// What an item with no stored entry is evaluated as, so that matching depends
/// on the metadata fields alone and not on whether an entry was ever written.
const Metadata& NoMetadata() {
  static const Metadata kEmpty;
  return kEmpty;
}

}  // namespace

void MetadataStore::Set(const std::string& id, Metadata meta) {
  std::unique_lock lock(mutex_);
  // Presence is determined solely by map membership. An explicitly set but
  // empty metadata map is retained so that it reports as present (with an
  // empty value), distinct from an item that was never set. Callers wanting
  // to remove an entry must use Delete().
  metadata_[id] = std::move(meta);
}

std::optional<Metadata> MetadataStore::Get(const std::string& id) const {
  std::shared_lock lock(mutex_);
  auto it = metadata_.find(id);
  if (it == metadata_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<MetadataValue> MetadataStore::GetField(const std::string& id, const std::string& field) const {
  std::shared_lock lock(mutex_);
  return GetFieldLocked(id, field);
}

void MetadataStore::Delete(const std::string& id) {
  std::unique_lock lock(mutex_);
  metadata_.erase(id);
}

bool MetadataStore::Matches(const std::string& id, const MetadataFilter& filter) const {
  std::shared_lock lock(mutex_);
  return MatchesLocked(id, filter);
}

bool MetadataStore::MatchesLocked(const std::string& id, const MetadataFilter& filter) const {
  if (filter.Empty()) {
    return true;
  }
  auto it = metadata_.find(id);
  return filter.Match(it != metadata_.end() ? it->second : NoMetadata());
}

std::optional<MetadataValue> MetadataStore::GetFieldLocked(const std::string& id, const std::string& field) const {
  auto item = metadata_.find(id);
  if (item == metadata_.end()) {
    return std::nullopt;
  }
  auto value = item->second.find(field);
  if (value == item->second.end()) {
    return std::nullopt;
  }
  return value->second;
}

uint32_t MetadataStore::Size() const {
  std::shared_lock lock(mutex_);
  return static_cast<uint32_t>(metadata_.size());
}

size_t MetadataStore::MemoryUsage() const {
  std::shared_lock lock(mutex_);
  size_t total = sizeof(*this) + utils::UnorderedBookkeeping(metadata_);
  for (const auto& [id, fields] : metadata_) {
    total += sizeof(std::pair<const std::string, Metadata>) + id.capacity() + utils::UnorderedBookkeeping(fields);
    for (const auto& [key, value] : fields) {
      total += sizeof(std::pair<const std::string, MetadataValue>) + key.capacity();
      if (const auto* text = std::get_if<std::string>(&value)) {
        total += text->capacity();
      }
    }
  }
  return total;
}

void MetadataStore::Clear() {
  std::unique_lock lock(mutex_);
  metadata_.clear();
}

void MetadataStore::SwapState(MetadataStore& other) {
  if (this == &other) {
    return;
  }
  std::scoped_lock lock(mutex_, other.mutex_);
  metadata_.swap(other.metadata_);
}

std::shared_lock<std::shared_mutex> MetadataStore::AcquireReadLock() const {
  return std::shared_lock(mutex_);
}

std::unique_lock<std::shared_mutex> MetadataStore::AcquireWriteLock() {
  return std::unique_lock(mutex_);
}

}  // namespace nvecd::vectors
