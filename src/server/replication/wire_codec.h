/**
 * @file wire_codec.h
 * @brief Little-endian field codec shared by the replication stream and the state file
 */

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "server/replication/state_file.h"

namespace nvecd::server::replication {

/// history_id(16) + first_seq(8).
constexpr size_t kLineageEntrySize = kIdSize + 8;

inline void PutU8(std::vector<uint8_t>& out, uint8_t v) {
  out.push_back(v);
}

inline void PutU16(std::vector<uint8_t>& out, uint16_t v) {
  for (int i = 0; i < 2; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

inline void PutU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

inline void PutU64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

inline void PutId(std::vector<uint8_t>& out, const Id128& id) {
  out.insert(out.end(), id.begin(), id.end());
}

/// Writes count u8 + entries; at most kMaxLineageEntries.
inline void PutLineage(std::vector<uint8_t>& out, const std::vector<LineageEntry>& lineage) {
  assert(lineage.size() <= kMaxLineageEntries);
  PutU8(out, static_cast<uint8_t>(lineage.size()));
  for (const auto& entry : lineage) {
    PutId(out, entry.history_id);
    PutU64(out, entry.first_seq);
  }
}

/// Every first_seq is non-zero and none is below the one before it.
inline bool ValidLineage(const std::vector<LineageEntry>& lineage) {
  for (size_t i = 0; i < lineage.size(); ++i) {
    if (lineage[i].first_seq == 0 || (i > 0 && lineage[i].first_seq < lineage[i - 1].first_seq)) {
      return false;
    }
  }
  return true;
}

/// Bounds-checked little-endian reader; any overrun latches `ok_` to false.
class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool ok() const { return ok_; }
  size_t remaining() const { return size_ - pos_; }

  uint8_t U8() { return static_cast<uint8_t>(Get(1)); }
  uint16_t U16() { return static_cast<uint16_t>(Get(2)); }
  uint32_t U32() { return static_cast<uint32_t>(Get(4)); }
  uint64_t U64() { return Get(8); }

  Id128 Id() {
    Id128 id{};
    if (Need(kIdSize)) {
      std::memcpy(id.data(), data_ + pos_, kIdSize);
      pos_ += kIdSize;
    }
    return id;
  }

  std::string Str(size_t n) {
    std::string s;
    if (Need(n)) {
      s.assign(reinterpret_cast<const char*>(data_ + pos_), n);
      pos_ += n;
    }
    return s;
  }

  std::vector<uint8_t> Bytes(size_t n) {
    std::vector<uint8_t> v;
    if (Need(n)) {
      v.assign(data_ + pos_, data_ + pos_ + n);
      pos_ += n;
    }
    return v;
  }

  /// Reads count u8 + entries; false on a bad count or a lineage ValidLineage() refuses.
  bool Lineage(std::vector<LineageEntry>& out) {
    const uint8_t count = U8();
    if (!ok_ || count > kMaxLineageEntries || !Need(static_cast<size_t>(count) * kLineageEntrySize)) {
      return false;
    }
    out.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
      LineageEntry entry{};
      entry.history_id = Id();
      entry.first_seq = U64();
      out.push_back(entry);
    }
    return ValidLineage(out);
  }

 private:
  bool Need(size_t n) {
    if (!ok_ || remaining() < n) {
      ok_ = false;
      return false;
    }
    return true;
  }

  uint64_t Get(size_t n) {
    if (!Need(n)) {
      return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
      v |= static_cast<uint64_t>(data_[pos_ + i]) << (8 * i);
    }
    pos_ += n;
    return v;
  }

  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

}  // namespace nvecd::server::replication
