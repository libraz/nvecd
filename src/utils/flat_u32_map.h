/**
 * @file flat_u32_map.h
 * @brief Open-addressing map from uint32_t keys to values, keys and values in separate arrays
 *
 * Linear probing over a power-of-two table, deletion by backward shift, so no
 * tombstones accumulate. An empty map allocates nothing and the object itself
 * is three words, which keeps a per-row map cheap when most rows are small.
 *
 * Key UINT32_MAX marks an empty slot and cannot be stored. Iteration order is
 * slot order: it depends on the key values and the insertion history, so a
 * caller whose output depends on order must sort.
 *
 * Not thread-safe; the owner serializes access.
 */

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace nvecd::utils {

template <typename V>
class FlatU32Map {
 public:
  static constexpr uint32_t kEmptyKey = UINT32_MAX;

  FlatU32Map() = default;
  FlatU32Map(FlatU32Map&& other) noexcept { Swap(other); }
  FlatU32Map& operator=(FlatU32Map&& other) noexcept {
    FlatU32Map moved(std::move(other));
    Swap(moved);
    return *this;
  }
  FlatU32Map(const FlatU32Map&) = delete;
  FlatU32Map& operator=(const FlatU32Map&) = delete;
  ~FlatU32Map() = default;

  size_t Size() const { return size_; }
  bool Empty() const { return size_ == 0; }
  /// Slots allocated, occupied or not.
  size_t Capacity() const { return capacity_; }
  /// Bytes held by the key and value arrays, empty slots included.
  size_t MemoryUsage() const { return static_cast<size_t>(capacity_) * (sizeof(uint32_t) + sizeof(V)); }

  V* Find(uint32_t key) {
    const uint32_t slot = SlotOf(key);
    return slot == kEmptyKey ? nullptr : &values_[slot];
  }
  const V* Find(uint32_t key) const {
    const uint32_t slot = SlotOf(key);
    return slot == kEmptyKey ? nullptr : &values_[slot];
  }
  bool Contains(uint32_t key) const { return SlotOf(key) != kEmptyKey; }

  /// Returns the value for @p key, inserting a value-initialized one if absent; second is true on insert.
  std::pair<V*, bool> TryEmplace(uint32_t key) {
    assert(key != kEmptyKey);
    if (capacity_ != 0) {
      const uint32_t slot = SlotOf(key);
      if (slot != kEmptyKey) {
        return {&values_[slot], false};
      }
    }
    if ((static_cast<uint64_t>(size_) + 1) * kLoadDen > static_cast<uint64_t>(capacity_) * kLoadNum) {
      Rehash(capacity_ == 0 ? kMinCapacity : capacity_ * 2);
    }
    const uint32_t slot = InsertNew(key);
    values_[slot] = V{};
    return {&values_[slot], true};
  }

  V& operator[](uint32_t key) { return *TryEmplace(key).first; }

  /// Removes @p key; returns false if it was absent.
  bool Erase(uint32_t key) {
    uint32_t hole = SlotOf(key);
    if (hole == kEmptyKey) {
      return false;
    }
    const uint32_t mask = capacity_ - 1;
    for (uint32_t next = (hole + 1) & mask; keys_[next] != kEmptyKey; next = (next + 1) & mask) {
      // The entry at `next` may fill the hole only if the hole lies on its probe path.
      const uint32_t home = Home(keys_[next]);
      if (((next - home) & mask) >= ((next - hole) & mask)) {
        keys_[hole] = keys_[next];
        values_[hole] = std::move(values_[next]);
        hole = next;
      }
    }
    keys_[hole] = kEmptyKey;
    values_[hole] = V{};
    --size_;
    return true;
  }

  /// Removes every entry for which @p pred(key, value) is true; returns the count removed.
  template <typename Pred>
  size_t EraseIf(Pred&& pred) {
    std::vector<uint32_t> doomed;
    for (uint32_t slot = 0; slot < capacity_; ++slot) {
      if (keys_[slot] != kEmptyKey && pred(keys_[slot], static_cast<const V&>(values_[slot]))) {
        doomed.push_back(keys_[slot]);
      }
    }
    for (const uint32_t key : doomed) {
      Erase(key);
    }
    return doomed.size();
  }

  /// Calls @p func(key, value) for every entry, in slot order.
  template <typename Fn>
  void ForEach(Fn&& func) {
    for (uint32_t slot = 0; slot < capacity_; ++slot) {
      if (keys_[slot] != kEmptyKey) {
        func(keys_[slot], values_[slot]);
      }
    }
  }
  template <typename Fn>
  void ForEach(Fn&& func) const {
    for (uint32_t slot = 0; slot < capacity_; ++slot) {
      if (keys_[slot] != kEmptyKey) {
        func(keys_[slot], static_cast<const V&>(values_[slot]));
      }
    }
  }

  /// Grows the table so @p count entries fit without rehashing.
  void Reserve(size_t count) {
    const uint32_t wanted = CapacityFor(count);
    if (wanted > capacity_) {
      Rehash(wanted);
    }
  }

  /// Rehashes into the smallest table that holds the current entries; frees everything when empty.
  void ShrinkToFit() {
    const uint32_t wanted = CapacityFor(size_);
    if (wanted < capacity_) {
      Rehash(wanted);
    }
  }

  /// Removes every entry and frees the arrays.
  void Clear() {
    keys_.reset();
    values_.reset();
    capacity_ = 0;
    size_ = 0;
  }

 private:
  // Maximum load factor kLoadNum / kLoadDen.
  static constexpr uint64_t kLoadNum = 3;
  static constexpr uint64_t kLoadDen = 4;
  static constexpr uint32_t kMinCapacity = 4;

  static uint32_t Mix(uint32_t key) {
    // MurmurHash3 finalizer: spreads keys that differ only in high bits.
    constexpr uint32_t kMul1 = 0x85EBCA6BU;
    constexpr uint32_t kMul2 = 0xC2B2AE35U;
    constexpr int kShift1 = 16;
    constexpr int kShift2 = 13;
    key ^= key >> kShift1;
    key *= kMul1;
    key ^= key >> kShift2;
    key *= kMul2;
    key ^= key >> kShift1;
    return key;
  }

  static uint32_t CapacityFor(size_t count) {
    if (count == 0) {
      return 0;
    }
    uint64_t capacity = kMinCapacity;
    while (static_cast<uint64_t>(count) * kLoadDen > capacity * kLoadNum) {
      capacity *= 2;
    }
    assert(capacity <= (uint64_t{1} << 31));
    return static_cast<uint32_t>(capacity);
  }

  uint32_t Home(uint32_t key) const { return Mix(key) & (capacity_ - 1); }

  /// Slot holding @p key, or kEmptyKey.
  uint32_t SlotOf(uint32_t key) const {
    if (capacity_ == 0 || key == kEmptyKey) {
      return kEmptyKey;
    }
    const uint32_t mask = capacity_ - 1;
    for (uint32_t slot = Home(key);; slot = (slot + 1) & mask) {
      if (keys_[slot] == key) {
        return slot;
      }
      if (keys_[slot] == kEmptyKey) {
        return kEmptyKey;
      }
    }
  }

  /// Places @p key, known absent, into its first free slot; the table has room.
  uint32_t InsertNew(uint32_t key) {
    const uint32_t mask = capacity_ - 1;
    uint32_t slot = Home(key);
    while (keys_[slot] != kEmptyKey) {
      slot = (slot + 1) & mask;
    }
    keys_[slot] = key;
    ++size_;
    return slot;
  }

  void Rehash(uint32_t new_capacity) {
    std::unique_ptr<uint32_t[]> old_keys =
        std::move(keys_);  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    std::unique_ptr<V[]> old_values =
        std::move(values_);  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    const uint32_t old_capacity = capacity_;

    capacity_ = new_capacity;
    size_ = 0;
    if (new_capacity != 0) {
      keys_ = std::make_unique<uint32_t[]>(
          new_capacity);  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
      values_ =
          std::make_unique<V[]>(new_capacity);  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
      for (uint32_t slot = 0; slot < new_capacity; ++slot) {
        keys_[slot] = kEmptyKey;
      }
    }
    for (uint32_t slot = 0; slot < old_capacity; ++slot) {
      if (old_keys[slot] != kEmptyKey) {
        values_[InsertNew(old_keys[slot])] = std::move(old_values[slot]);
      }
    }
  }

  void Swap(FlatU32Map& other) noexcept {
    std::swap(keys_, other.keys_);
    std::swap(values_, other.values_);
    std::swap(capacity_, other.capacity_);
    std::swap(size_, other.size_);
  }

  std::unique_ptr<uint32_t[]> keys_;  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
  std::unique_ptr<V[]> values_;       // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
  uint32_t capacity_ = 0;
  uint32_t size_ = 0;
};

}  // namespace nvecd::utils
