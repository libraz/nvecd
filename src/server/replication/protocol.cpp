#include "server/replication/protocol.h"

#include <cassert>
#include <cstring>
#include <random>

#include "storage/snapshot_format_v1.h"

namespace nvecd::server::replication {

namespace {

/// length(4) + crc32(4) in front of every WAL record.
constexpr size_t kRecordFramePrefix = 8;

constexpr size_t kIdSize = 16;
constexpr size_t kLineageEntrySize = kIdSize + 8;

void PutU8(std::vector<uint8_t>& out, uint8_t v) {
  out.push_back(v);
}

void PutU16(std::vector<uint8_t>& out, uint16_t v) {
  for (int i = 0; i < 2; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

void PutU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

void PutU64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

void PutId(std::vector<uint8_t>& out, const std::array<uint8_t, 16>& id) {
  out.insert(out.end(), id.begin(), id.end());
}

void PutLineage(std::vector<uint8_t>& out, const std::vector<LineageEntry>& lineage) {
  assert(lineage.size() <= kMaxLineageEntries);
  PutU8(out, static_cast<uint8_t>(lineage.size()));
  for (const auto& entry : lineage) {
    PutId(out, entry.history_id);
    PutU64(out, entry.first_seq);
  }
}

void PutContinueFields(std::vector<uint8_t>& out, const ContinueFrame& f) {
  PutU16(out, f.proto);
  PutId(out, f.run_id);
  PutU64(out, f.start_seq);
  PutU64(out, f.durable_seq);
  PutLineage(out, f.lineage);
  PutU64(out, f.events_fingerprint);
}

std::vector<uint8_t> WrapFrame(FrameType type, const std::vector<uint8_t>& payload) {
  assert(payload.size() <= kMaxFramePayload);
  std::vector<uint8_t> frame;
  frame.reserve(kFrameHeaderSize + payload.size());
  PutU8(frame, static_cast<uint8_t>(type));
  PutU32(frame, static_cast<uint32_t>(payload.size()));
  PutU32(frame, storage::snapshot_v1::CalculateCRC32(payload.data(), payload.size()));
  frame.insert(frame.end(), payload.begin(), payload.end());
  return frame;
}

utils::Unexpected<utils::Error> Malformed(const char* what) {
  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kReplicationProtocolError, what));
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

  std::array<uint8_t, 16> Id() {
    std::array<uint8_t, 16> id{};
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

  /// Reads count u8 + entries; false on a bad count, a zero first_seq or a decreasing one.
  bool Lineage(std::vector<LineageEntry>& out) {
    const uint8_t count = U8();
    if (!ok_ || count > kMaxLineageEntries || !Need(static_cast<size_t>(count) * kLineageEntrySize)) {
      return false;
    }
    out.reserve(count);
    uint64_t prev = 0;
    for (uint8_t i = 0; i < count; ++i) {
      LineageEntry entry{};
      entry.history_id = Id();
      entry.first_seq = U64();
      if (entry.first_seq == 0 || entry.first_seq < prev) {
        return false;
      }
      prev = entry.first_seq;
      out.push_back(entry);
    }
    return true;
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

bool ReadContinueFields(Reader& r, ContinueFrame& f) {
  f.proto = r.U16();
  f.run_id = r.Id();
  f.start_seq = r.U64();
  f.durable_seq = r.U64();
  if (!r.ok() || !r.Lineage(f.lineage)) {
    return false;
  }
  f.events_fingerprint = r.U64();
  return r.ok();
}

}  // namespace

const char* RefuseCodeName(RefuseCode code) {
  switch (code) {
    case RefuseCode::kMalformed:
      return "malformed";
    case RefuseCode::kAuth:
      return "auth";
    case RefuseCode::kSelf:
      return "self";
    case RefuseCode::kNotPrimary:
      return "not-primary";
    case RefuseCode::kVersion:
      return "version";
    case RefuseCode::kDimension:
      return "dimension";
    case RefuseCode::kDiverged:
      return "diverged";
    case RefuseCode::kUnknownHistory:
      return "unknown-history";
    case RefuseCode::kBusy:
      return "busy";
  }
  return "unknown";
}

utils::Expected<FrameHeader, utils::Error> DecodeFrameHeader(const uint8_t* data) {
  Reader r(data, kFrameHeaderSize);
  const uint8_t type = r.U8();
  FrameHeader header;
  header.length = r.U32();
  header.crc32 = r.U32();
  if (type == 0 || type == 5 || type > static_cast<uint8_t>(FrameType::kReject)) {
    return Malformed("Unknown replication frame type");
  }
  header.type = static_cast<FrameType>(type);
  if (header.length > kMaxFramePayload) {
    return Malformed("Replication frame exceeds the maximum payload size");
  }
  return header;
}

utils::Expected<void, utils::Error> VerifyPayload(const FrameHeader& header, const uint8_t* payload, size_t size) {
  if (size != header.length) {
    return Malformed("Replication payload size does not match the frame header");
  }
  if (storage::snapshot_v1::CalculateCRC32(payload, size) != header.crc32) {
    return Malformed("Replication payload CRC mismatch");
  }
  return {};
}

std::vector<uint8_t> EncodeFrame(const HelloFields& f) {
  assert(f.node_version.size() <= 0xFF);
  assert(f.password.size() <= 0xFFFF);
  std::vector<uint8_t> p;
  PutU16(p, f.proto);
  PutId(p, f.run_id);
  PutU8(p, f.flags);
  PutU16(p, f.wal_ver_min);
  PutU16(p, f.wal_ver_max);
  PutU16(p, f.snap_ver_min);
  PutU16(p, f.snap_ver_max);
  PutU64(p, f.applied_seq);
  PutLineage(p, f.lineage);
  PutU64(p, f.events_fingerprint);
  PutU32(p, f.dimension);
  PutU16(p, f.listen_port);
  PutU8(p, static_cast<uint8_t>(f.node_version.size()));
  p.insert(p.end(), f.node_version.begin(), f.node_version.end());
  PutU16(p, static_cast<uint16_t>(f.password.size()));
  p.insert(p.end(), f.password.begin(), f.password.end());
  return WrapFrame(FrameType::kHello, p);
}

std::vector<uint8_t> EncodeFrame(const ContinueFrame& f) {
  std::vector<uint8_t> p;
  PutContinueFields(p, f);
  return WrapFrame(FrameType::kContinue, p);
}

std::vector<uint8_t> EncodeFrame(const FullSyncFrame& f) {
  std::vector<uint8_t> p;
  PutContinueFields(p, f.header);
  PutU64(p, f.checkpoint_seq);
  PutU64(p, f.snapshot_size);
  return WrapFrame(FrameType::kFullSync, p);
}

std::vector<uint8_t> EncodeFrame(const RefuseFrame& f) {
  assert(f.detail.size() <= 0xFFFF);
  std::vector<uint8_t> p;
  PutU8(p, static_cast<uint8_t>(f.code));
  PutU16(p, static_cast<uint16_t>(f.detail.size()));
  p.insert(p.end(), f.detail.begin(), f.detail.end());
  return WrapFrame(FrameType::kRefuse, p);
}

std::vector<uint8_t> EncodeFrame(const SnapshotChunkFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.offset);
  p.insert(p.end(), f.data.begin(), f.data.end());
  return WrapFrame(FrameType::kSnapshotChunk, p);
}

std::vector<uint8_t> EncodeFrame(const SnapshotEndFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.total);
  return WrapFrame(FrameType::kSnapshotEnd, p);
}

std::vector<uint8_t> EncodeFrame(const RecordsFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.first_seq);
  PutU32(p, f.count);
  p.insert(p.end(), f.raw.begin(), f.raw.end());
  return WrapFrame(FrameType::kRecords, p);
}

std::vector<uint8_t> EncodeFrame(const HeartbeatFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.durable_seq);
  PutU64(p, f.send_time_us);
  return WrapFrame(FrameType::kHeartbeat, p);
}

std::vector<uint8_t> EncodeFrame(const AckFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.applied_seq);
  PutU64(p, f.echo_time_us);
  return WrapFrame(FrameType::kAck, p);
}

std::vector<uint8_t> EncodeFrame(const PromoteFrame& f) {
  std::vector<uint8_t> p;
  PutU64(p, f.final_seq);
  PutId(p, f.history_id);
  PutU32(p, f.window_ms);
  return WrapFrame(FrameType::kPromote, p);
}

std::vector<uint8_t> EncodeFrame(const PromotedFrame& f) {
  std::vector<uint8_t> p;
  PutId(p, f.new_history_id);
  PutU64(p, f.first_seq);
  return WrapFrame(FrameType::kPromoted, p);
}

std::vector<uint8_t> EncodeFrame(const RejectFrame& f) {
  std::vector<uint8_t> p;
  PutU8(p, static_cast<uint8_t>(f.code));
  PutU64(p, f.applied_seq);
  return WrapFrame(FrameType::kReject, p);
}

utils::Expected<HelloFields, utils::Error> DecodeHello(const uint8_t* data, size_t size) {
  Reader r(data, size);
  HelloFields f;
  f.proto = r.U16();
  f.run_id = r.Id();
  f.flags = r.U8();
  f.wal_ver_min = r.U16();
  f.wal_ver_max = r.U16();
  f.snap_ver_min = r.U16();
  f.snap_ver_max = r.U16();
  f.applied_seq = r.U64();
  if (!r.ok() || !r.Lineage(f.lineage)) {
    return Malformed("Malformed HELLO");
  }
  f.events_fingerprint = r.U64();
  f.dimension = r.U32();
  f.listen_port = r.U16();
  f.node_version = r.Str(r.U8());
  f.password = r.Str(r.U16());
  if (!r.ok()) {
    return Malformed("Malformed HELLO");
  }
  if (r.remaining() != 0 && f.proto <= kProtocolVersion) {
    return Malformed("Trailing bytes in HELLO");
  }
  return f;
}

utils::Expected<ContinueFrame, utils::Error> DecodeContinue(const uint8_t* data, size_t size) {
  Reader r(data, size);
  ContinueFrame f;
  if (!ReadContinueFields(r, f) || r.remaining() != 0) {
    return Malformed("Malformed CONTINUE");
  }
  return f;
}

utils::Expected<FullSyncFrame, utils::Error> DecodeFullSync(const uint8_t* data, size_t size) {
  Reader r(data, size);
  FullSyncFrame f;
  if (!ReadContinueFields(r, f.header)) {
    return Malformed("Malformed FULLSYNC");
  }
  f.checkpoint_seq = r.U64();
  f.snapshot_size = r.U64();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed FULLSYNC");
  }
  return f;
}

utils::Expected<RefuseFrame, utils::Error> DecodeRefuse(const uint8_t* data, size_t size) {
  Reader r(data, size);
  RefuseFrame f;
  const uint8_t code = r.U8();
  f.detail = r.Str(r.U16());
  if (!r.ok() || r.remaining() != 0 || code < static_cast<uint8_t>(RefuseCode::kMalformed) ||
      code > static_cast<uint8_t>(RefuseCode::kBusy)) {
    return Malformed("Malformed REFUSE");
  }
  f.code = static_cast<RefuseCode>(code);
  return f;
}

utils::Expected<SnapshotChunkFrame, utils::Error> DecodeSnapshotChunk(const uint8_t* data, size_t size) {
  Reader r(data, size);
  SnapshotChunkFrame f;
  f.offset = r.U64();
  if (!r.ok() || r.remaining() == 0 || r.remaining() > kStreamChunkBytes) {
    return Malformed("Malformed SNAPSHOT_CHUNK");
  }
  f.data = r.Bytes(r.remaining());
  return f;
}

utils::Expected<SnapshotEndFrame, utils::Error> DecodeSnapshotEnd(const uint8_t* data, size_t size) {
  Reader r(data, size);
  SnapshotEndFrame f;
  f.total = r.U64();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed SNAPSHOT_END");
  }
  return f;
}

utils::Expected<RecordsFrame, utils::Error> DecodeRecords(const uint8_t* data, size_t size) {
  Reader r(data, size);
  RecordsFrame f;
  f.first_seq = r.U64();
  f.count = r.U32();
  if (!r.ok() || f.count == 0) {
    return Malformed("Malformed RECORDS");
  }
  f.raw = r.Bytes(r.remaining());

  // Split raw into exactly `count` records by their length prefixes.
  size_t pos = 0;
  for (uint32_t i = 0; i < f.count; ++i) {
    if (f.raw.size() - pos < kRecordFramePrefix) {
      return Malformed("Malformed RECORDS");
    }
    Reader len(f.raw.data() + pos, 4);
    const uint32_t body = len.U32();
    if (body < storage::kWalRecordHeaderSize || body > storage::kMaxWalRecordBodySize ||
        f.raw.size() - pos - kRecordFramePrefix < body) {
      return Malformed("Malformed RECORDS");
    }
    pos += kRecordFramePrefix + body;
  }
  if (pos != f.raw.size()) {
    return Malformed("Malformed RECORDS");
  }
  return f;
}

utils::Expected<HeartbeatFrame, utils::Error> DecodeHeartbeat(const uint8_t* data, size_t size) {
  Reader r(data, size);
  HeartbeatFrame f;
  f.durable_seq = r.U64();
  f.send_time_us = r.U64();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed HEARTBEAT");
  }
  return f;
}

utils::Expected<AckFrame, utils::Error> DecodeAck(const uint8_t* data, size_t size) {
  Reader r(data, size);
  AckFrame f;
  f.applied_seq = r.U64();
  f.echo_time_us = r.U64();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed ACK");
  }
  return f;
}

utils::Expected<PromoteFrame, utils::Error> DecodePromote(const uint8_t* data, size_t size) {
  Reader r(data, size);
  PromoteFrame f;
  f.final_seq = r.U64();
  f.history_id = r.Id();
  f.window_ms = r.U32();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed PROMOTE");
  }
  return f;
}

utils::Expected<PromotedFrame, utils::Error> DecodePromoted(const uint8_t* data, size_t size) {
  Reader r(data, size);
  PromotedFrame f;
  f.new_history_id = r.Id();
  f.first_seq = r.U64();
  if (!r.ok() || r.remaining() != 0) {
    return Malformed("Malformed PROMOTED");
  }
  return f;
}

utils::Expected<RejectFrame, utils::Error> DecodeReject(const uint8_t* data, size_t size) {
  Reader r(data, size);
  RejectFrame f;
  const uint8_t code = r.U8();
  f.applied_seq = r.U64();
  if (!r.ok() || r.remaining() != 0 || code < static_cast<uint8_t>(RejectCode::kNotFollowing) ||
      code > static_cast<uint8_t>(RejectCode::kWindowExceeded)) {
    return Malformed("Malformed REJECT");
  }
  f.code = static_cast<RejectCode>(code);
  return f;
}

std::array<uint8_t, 16> RandomId128() {
  static thread_local std::random_device device;
  std::array<uint8_t, 16> id{};
  for (size_t i = 0; i < id.size(); i += 4) {
    const uint32_t word = device();
    for (size_t j = 0; j < 4; ++j) {
      id[i + j] = static_cast<uint8_t>(word >> (8 * j));
    }
  }
  return id;
}

std::string IdToHex(const std::array<uint8_t, 16>& id) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (uint8_t b : id) {
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 0x0F]);
  }
  return out;
}

}  // namespace nvecd::server::replication
