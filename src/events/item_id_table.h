/**
 * @file item_id_table.h
 * @brief Reference-counted interning of item and context names to dense uint32_t ids
 *
 * Each holder of an id takes one reference through Acquire and drops it
 * through Release. At zero the name's storage is freed and the id goes onto a
 * LIFO free list, so ids stay dense as names come and go. When no id is live
 * the table frees everything and starts over from id 0, so an empty owner
 * holds no memory. Id values depend on the order names were first seen: never
 * persist ids or order results by them, compare names.
 *
 * The name lookup is an open-addressing table of ids hashed by their names, so
 * each name is stored once. Find never changes the table.
 *
 * Not thread-safe; the owner serializes access.
 */

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nvecd::events {

class ItemIdTable {
 public:
  /// Returns the id of @p name, assigning one if absent, and takes a reference to it.
  uint32_t Acquire(std::string_view name) {
    const uint32_t found = Lookup(name);
    if (found != kEmptySlot) {
      ++refs_[found];
      return found;
    }

    uint32_t id = 0;
    if (!free_ids_.empty()) {
      id = free_ids_.back();
      free_ids_.pop_back();
      names_[id].assign(name.data(), name.size());
      refs_[id] = 1;
    } else {
      assert(names_.size() < kEmptySlot);
      id = static_cast<uint32_t>(names_.size());
      names_.emplace_back(name);
      refs_.push_back(1);
    }
    string_heap_bytes_ += HeapBytesOf(names_[id]);
    ++live_count_;

    if ((live_count_ + 1) * kLoadDen > slots_.size() * kLoadNum) {
      Rehash(slots_.empty() ? kMinSlots : slots_.size() * 2);
    }
    InsertSlot(id);
    return id;
  }

  /// Takes one more reference to live @p id.
  void AddRef(uint32_t id) {
    assert(id < refs_.size() && refs_[id] > 0);
    ++refs_[id];
  }

  /// Drops one reference to live @p id; at zero frees its name and recycles the id.
  /// The last live id going frees every array, so the next Acquire starts at id 0.
  void Release(uint32_t id) {
    assert(id < refs_.size() && refs_[id] > 0);
    if (--refs_[id] != 0) {
      return;
    }
    if (live_count_ == 1) {
      *this = ItemIdTable();
      return;
    }
    EraseSlot(id);
    string_heap_bytes_ -= HeapBytesOf(names_[id]);
    std::string().swap(names_[id]);
    free_ids_.push_back(id);
    --live_count_;
  }

  /// Id of @p name if live. Does not change the table.
  std::optional<uint32_t> Find(std::string_view name) const {
    const uint32_t found = Lookup(name);
    if (found == kEmptySlot) {
      return std::nullopt;
    }
    return found;
  }

  /// Name of live @p id.
  const std::string& Name(uint32_t id) const {
    assert(id < refs_.size() && refs_[id] > 0);
    return names_[id];
  }

  /// Ids currently holding a reference.
  size_t LiveCount() const { return live_count_; }
  /// Ids ever assigned, live or waiting for reuse.
  size_t SlotCount() const { return names_.size(); }

  /// Bytes held by names, per-id arrays, the free list and the lookup table, unused capacity included.
  size_t MemoryUsage() const {
    return names_.capacity() * sizeof(std::string) + string_heap_bytes_ + refs_.capacity() * sizeof(uint32_t) +
           free_ids_.capacity() * sizeof(uint32_t) + slots_.capacity() * sizeof(uint32_t);
  }

 private:
  static constexpr uint32_t kEmptySlot = UINT32_MAX;
  // Maximum load factor kLoadNum / kLoadDen.
  static constexpr size_t kLoadNum = 3;
  static constexpr size_t kLoadDen = 4;
  static constexpr size_t kMinSlots = 16;

  /// Heap block behind @p name, zero while it fits the inline buffer.
  static size_t HeapBytesOf(const std::string& name) {
    static const size_t kInlineCapacity = std::string().capacity();
    return name.capacity() > kInlineCapacity ? name.capacity() + 1 : 0;
  }

  size_t Home(std::string_view name) const { return std::hash<std::string_view>{}(name) & (slots_.size() - 1); }

  uint32_t Lookup(std::string_view name) const {
    if (slots_.empty()) {
      return kEmptySlot;
    }
    const size_t mask = slots_.size() - 1;
    for (size_t slot = Home(name);; slot = (slot + 1) & mask) {
      const uint32_t id = slots_[slot];
      if (id == kEmptySlot) {
        return kEmptySlot;
      }
      if (names_[id] == name) {
        return id;
      }
    }
  }

  void InsertSlot(uint32_t id) {
    const size_t mask = slots_.size() - 1;
    size_t slot = Home(names_[id]);
    while (slots_[slot] != kEmptySlot) {
      slot = (slot + 1) & mask;
    }
    slots_[slot] = id;
  }

  /// Removes live @p id from the lookup table by backward shift.
  void EraseSlot(uint32_t id) {
    const size_t mask = slots_.size() - 1;
    size_t hole = Home(names_[id]);
    while (slots_[hole] != id) {
      hole = (hole + 1) & mask;
    }
    for (size_t next = (hole + 1) & mask; slots_[next] != kEmptySlot; next = (next + 1) & mask) {
      // The entry at `next` may fill the hole only if the hole lies on its probe path.
      const size_t home = Home(names_[slots_[next]]);
      if (((next - home) & mask) >= ((next - hole) & mask)) {
        slots_[hole] = slots_[next];
        hole = next;
      }
    }
    slots_[hole] = kEmptySlot;
  }

  void Rehash(size_t slot_count) {
    std::vector<uint32_t> old_slots(slot_count, kEmptySlot);
    old_slots.swap(slots_);
    for (const uint32_t id : old_slots) {
      if (id != kEmptySlot) {
        InsertSlot(id);
      }
    }
  }

  std::vector<std::string> names_;  ///< Indexed by id; empty for recycled ids
  std::vector<uint32_t> refs_;      ///< Indexed by id; zero for recycled ids
  std::vector<uint32_t> free_ids_;  ///< Recycled ids, reused last-in first-out
  std::vector<uint32_t> slots_;     ///< Lookup table of ids, power-of-two size
  size_t live_count_ = 0;
  size_t string_heap_bytes_ = 0;
};

}  // namespace nvecd::events
