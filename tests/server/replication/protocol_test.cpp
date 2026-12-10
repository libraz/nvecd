/**
 * @file protocol_test.cpp
 * @brief Replication stream v1 codec, events fingerprint and stream fixture tests
 *
 * Expected bytes come from an independent little-endian writer built from the
 * layout table, never from the encoder under test.
 */

#include "server/replication/protocol.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../../utils/private_directory.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/command_parser.h"
#include "server/replication/config_fingerprint.h"
#include "server/wal_codec.h"
#include "storage/snapshot_format_v1.h"
#include "storage/wal.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server::replication {
namespace {

using Bytes = std::vector<uint8_t>;
using Id = std::array<uint8_t, 16>;
using utils::ErrorCode;

constexpr size_t kHeader = 9;

// ---------------------------------------------------------------------------
// Independent little-endian writer
// ---------------------------------------------------------------------------

class Writer {
 public:
  Writer& U8(uint8_t v) {
    buf_.push_back(v);
    return *this;
  }
  Writer& U16(uint16_t v) {
    for (int i = 0; i < 2; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFU));
    }
    return *this;
  }
  Writer& U32(uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFU));
    }
    return *this;
  }
  Writer& U64(uint64_t v) {
    for (int i = 0; i < 8; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFU));
    }
    return *this;
  }
  Writer& Raw(const Bytes& b) {
    buf_.insert(buf_.end(), b.begin(), b.end());
    return *this;
  }
  Writer& Id16(const Id& id) {
    buf_.insert(buf_.end(), id.begin(), id.end());
    return *this;
  }
  Writer& Str8(const std::string& s) {
    U8(static_cast<uint8_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
    return *this;
  }
  Writer& Str16(const std::string& s) {
    U16(static_cast<uint16_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
    return *this;
  }
  const Bytes& bytes() const { return buf_; }

 private:
  Bytes buf_;
};

uint32_t Crc(const Bytes& b) {
  return storage::snapshot_v1::CalculateCRC32(b.data(), b.size());
}

Bytes Frame(uint8_t type, const Bytes& payload) {
  Writer w;
  w.U8(type).U32(static_cast<uint32_t>(payload.size())).U32(Crc(payload)).Raw(payload);
  return w.bytes();
}

Bytes HeaderBytes(uint8_t type, uint32_t length, uint32_t crc) {
  Writer w;
  w.U8(type).U32(length).U32(crc);
  return w.bytes();
}

Id MakeId(uint8_t base) {
  Id id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<uint8_t>(base + i);
  }
  return id;
}

std::vector<LineageEntry> MakeLineage(size_t n) {
  std::vector<LineageEntry> out;
  for (size_t i = 0; i < n; ++i) {
    out.push_back(LineageEntry{MakeId(static_cast<uint8_t>(0x40 + i)), 1 + i * 100});
  }
  return out;
}

void PutLineage(Writer& w, const std::vector<LineageEntry>& lineage) {
  w.U8(static_cast<uint8_t>(lineage.size()));
  for (const auto& e : lineage) {
    w.Id16(e.history_id).U64(e.first_seq);
  }
}

Bytes HelloPayload(const HelloFields& h) {
  Writer w;
  w.U16(h.proto).Id16(h.run_id).U8(h.flags);
  w.U16(h.wal_ver_min).U16(h.wal_ver_max).U16(h.snap_ver_min).U16(h.snap_ver_max);
  w.U64(h.applied_seq);
  PutLineage(w, h.lineage);
  w.U64(h.events_fingerprint).U32(h.dimension).U16(h.listen_port);
  w.Str8(h.node_version).Str16(h.password);
  return w.bytes();
}

void PutContinue(Writer& w, const ContinueFrame& c) {
  w.U16(c.proto).Id16(c.run_id).U64(c.start_seq).U64(c.durable_seq);
  PutLineage(w, c.lineage);
  w.U64(c.events_fingerprint);
}

Bytes ContinuePayload(const ContinueFrame& c) {
  Writer w;
  PutContinue(w, c);
  return w.bytes();
}

Bytes FullSyncPayload(const FullSyncFrame& f) {
  Writer w;
  PutContinue(w, f.header);
  w.U64(f.checkpoint_seq).U64(f.snapshot_size);
  return w.bytes();
}

Bytes RefusePayload(uint8_t code, const std::string& detail) {
  Writer w;
  w.U8(code).Str16(detail);
  return w.bytes();
}

Bytes ChunkPayload(uint64_t offset, const Bytes& data) {
  Writer w;
  w.U64(offset).Raw(data);
  return w.bytes();
}

Bytes RecordsPayload(uint64_t first_seq, uint32_t count, const Bytes& raw) {
  Writer w;
  w.U64(first_seq).U32(count).Raw(raw);
  return w.bytes();
}

Bytes U64U64(uint64_t a, uint64_t b) {
  Writer w;
  w.U64(a).U64(b);
  return w.bytes();
}

Bytes PromotePayload(const PromoteFrame& p) {
  Writer w;
  w.U64(p.final_seq).Id16(p.history_id).U32(p.window_ms);
  return w.bytes();
}

Bytes PromotedPayload(const PromotedFrame& p) {
  Writer w;
  w.Id16(p.new_history_id).U64(p.first_seq);
  return w.bytes();
}

Bytes RejectPayload(uint8_t code, uint64_t applied_seq) {
  Writer w;
  w.U8(code).U64(applied_seq);
  return w.bytes();
}

/// One on-disk WAL record: [length u32][crc32 u32][sequence u64][timestamp_us u64][op u8][payload].
Bytes WalRecordBytes(uint64_t seq, uint64_t ts, uint8_t op, const Bytes& payload) {
  Writer body;
  body.U64(seq).U64(ts).U8(op).Raw(payload);
  Writer w;
  w.U32(static_cast<uint32_t>(body.bytes().size())).U32(Crc(body.bytes())).Raw(body.bytes());
  return w.bytes();
}

Bytes Concat(const Bytes& a, const Bytes& b) {
  Bytes out = a;
  out.insert(out.end(), b.begin(), b.end());
  return out;
}

// ---------------------------------------------------------------------------
// Helpers over the code under test
// ---------------------------------------------------------------------------

/// Decode header, verify payload and return the payload bytes of a whole frame.
void ParseFrame(const Bytes& frame, FrameType expected_type, Bytes* payload) {
  ASSERT_GE(frame.size(), kHeader);
  auto header = DecodeFrameHeader(frame.data());
  ASSERT_TRUE(header.has_value());
  EXPECT_EQ(header->type, expected_type);
  EXPECT_EQ(header->length, frame.size() - kHeader);
  const auto verified = VerifyPayload(*header, frame.data() + kHeader, frame.size() - kHeader);
  ASSERT_TRUE(verified.has_value());
  payload->assign(frame.begin() + kHeader, frame.end());
}

template <typename T>
void ExpectProtocolError(const utils::Expected<T, utils::Error>& r) {
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code(), ErrorCode::kReplicationProtocolError);
}

void ExpectLineage(const std::vector<LineageEntry>& actual, const std::vector<LineageEntry>& expected) {
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(actual[i].history_id, expected[i].history_id);
    EXPECT_EQ(actual[i].first_seq, expected[i].first_seq);
  }
}

void ExpectContinueEq(const ContinueFrame& a, const ContinueFrame& e) {
  EXPECT_EQ(a.proto, e.proto);
  EXPECT_EQ(a.run_id, e.run_id);
  EXPECT_EQ(a.start_seq, e.start_seq);
  EXPECT_EQ(a.durable_seq, e.durable_seq);
  ExpectLineage(a.lineage, e.lineage);
  EXPECT_EQ(a.events_fingerprint, e.events_fingerprint);
}

HelloFields PopulatedHello() {
  HelloFields h;
  h.run_id = MakeId(0x10);
  h.flags = kHelloFlagDiscard | kHelloFlagHasLocalData | kHelloFlagProbe;
  h.wal_ver_min = 1;
  h.wal_ver_max = 2;
  h.snap_ver_min = 3;
  h.snap_ver_max = 4;
  h.applied_seq = 0x0102030405060708ULL;
  h.lineage = MakeLineage(2);
  h.events_fingerprint = 0xA1B2C3D4E5F60718ULL;
  h.dimension = 384;
  h.listen_port = 11019;
  h.node_version = "0.7.0";
  h.password = "s3cret";
  return h;
}

ContinueFrame PopulatedContinue() {
  ContinueFrame c;
  c.run_id = MakeId(0x20);
  c.start_seq = 1001;
  c.durable_seq = 2002;
  c.lineage = MakeLineage(3);
  c.events_fingerprint = 0x1122334455667788ULL;
  return c;
}

FullSyncFrame PopulatedFullSync() {
  FullSyncFrame f;
  f.header = PopulatedContinue();
  f.header.start_seq = 501;
  f.checkpoint_seq = 500;
  f.snapshot_size = 0x0000000200000001ULL;
  return f;
}

using DecodeProbe = std::function<std::optional<ErrorCode>(const uint8_t*, size_t)>;

template <typename T>
DecodeProbe Probe(utils::Expected<T, utils::Error> (*decode)(const uint8_t*, size_t)) {
  return [decode](const uint8_t* p, size_t n) -> std::optional<ErrorCode> {
    auto r = decode(p, n);
    if (r.has_value()) {
      return std::nullopt;
    }
    return r.error().code();
  };
}

struct TypeCase {
  const char* name;
  uint8_t type;
  Bytes minimal;  ///< Smallest valid payload
  Bytes full;     ///< A populated valid payload
  DecodeProbe decode;
  bool trailing_rejected;
};

std::vector<TypeCase> AllTypeCases() {
  const Bytes record = WalRecordBytes(7, 99, 3, {1, 2, 3});
  const Bytes minimal_record = WalRecordBytes(1, 0, 1, {});
  std::vector<TypeCase> cases;
  cases.push_back({"hello", 1, HelloPayload(HelloFields{}), HelloPayload(PopulatedHello()), Probe(&DecodeHello), true});
  cases.push_back({"continue", 2, ContinuePayload(ContinueFrame{}), ContinuePayload(PopulatedContinue()),
                   Probe(&DecodeContinue), true});
  cases.push_back({"fullsync", 3, FullSyncPayload(FullSyncFrame{}), FullSyncPayload(PopulatedFullSync()),
                   Probe(&DecodeFullSync), true});
  cases.push_back({"refuse", 4, RefusePayload(1, ""), RefusePayload(4, "10.0.0.1:11019"), Probe(&DecodeRefuse), true});
  cases.push_back({"snapshot_chunk", 6, ChunkPayload(0, {0xAB}), ChunkPayload(4096, {1, 2, 3, 4, 5}),
                   Probe(&DecodeSnapshotChunk), false});
  cases.push_back(
      {"snapshot_end", 7, Writer().U64(0).bytes(), Writer().U64(123456789).bytes(), Probe(&DecodeSnapshotEnd), true});
  cases.push_back(
      {"records", 8, RecordsPayload(1, 1, minimal_record), RecordsPayload(7, 1, record), Probe(&DecodeRecords), false});
  cases.push_back({"heartbeat", 9, U64U64(0, 0), U64U64(77, 88), Probe(&DecodeHeartbeat), true});
  cases.push_back({"ack", 10, U64U64(0, 0), U64U64(77, 88), Probe(&DecodeAck), true});
  cases.push_back({"promote", 11, PromotePayload(PromoteFrame{}), PromotePayload(PromoteFrame{42, MakeId(0x50), 3000}),
                   Probe(&DecodePromote), true});
  cases.push_back({"promoted", 12, PromotedPayload(PromotedFrame{}), PromotedPayload(PromotedFrame{MakeId(0x60), 43}),
                   Probe(&DecodePromoted), true});
  cases.push_back({"reject", 13, RejectPayload(1, 0), RejectPayload(2, 9), Probe(&DecodeReject), true});
  return cases;
}

// ---------------------------------------------------------------------------
// Frame header
// ---------------------------------------------------------------------------

TEST(ReplicationProtocolTest, HeaderParsesFieldsLittleEndian) {
  const Bytes raw = HeaderBytes(8, 0x00010203U, 0xA1B2C3D4U);
  auto header = DecodeFrameHeader(raw.data());
  ASSERT_TRUE(header.has_value());
  EXPECT_EQ(header->type, FrameType::kRecords);
  EXPECT_EQ(header->length, 0x00010203U);
  EXPECT_EQ(header->crc32, 0xA1B2C3D4U);
}

TEST(ReplicationProtocolTest, HeaderAcceptsEveryAssignedType) {
  const std::vector<uint8_t> assigned = {1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13};
  for (const uint8_t type : assigned) {
    SCOPED_TRACE(static_cast<int>(type));
    const Bytes raw = HeaderBytes(type, 16, 0);
    auto header = DecodeFrameHeader(raw.data());
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(static_cast<uint8_t>(header->type), type);
  }
}

TEST(ReplicationProtocolTest, HeaderRejectsUnknownTypes) {
  for (const uint8_t type : {0, 5, 14, 255}) {
    SCOPED_TRACE(static_cast<int>(type));
    const Bytes raw = HeaderBytes(type, 16, 0);
    EXPECT_FALSE(DecodeFrameHeader(raw.data()).has_value());
  }
}

TEST(ReplicationProtocolTest, HeaderLengthBoundaries) {
  const uint32_t max = kMaxFramePayload;
  EXPECT_EQ(max, storage::kMaxWalRecordBodySize + 65536U);

  const Bytes at_max = HeaderBytes(8, max, 0);
  auto accepted = DecodeFrameHeader(at_max.data());
  ASSERT_TRUE(accepted.has_value());
  EXPECT_EQ(accepted->length, max);

  const uint32_t rejected[] = {max + 1U, 0x80000000U, std::numeric_limits<uint32_t>::max()};
  for (const uint32_t length : rejected) {
    SCOPED_TRACE(length);
    const Bytes raw = HeaderBytes(8, length, 0);
    EXPECT_FALSE(DecodeFrameHeader(raw.data()).has_value());
  }
}

TEST(ReplicationProtocolTest, ZeroLengthFrameNeverDecodes) {
  // Every type carries a payload: a zero-length frame must fail at the header
  // or at the payload decoder, whichever the codec checks first.
  const uint8_t empty[1] = {0};
  for (const auto& c : AllTypeCases()) {
    SCOPED_TRACE(c.name);
    const Bytes raw = HeaderBytes(c.type, 0, Crc({}));
    auto header = DecodeFrameHeader(raw.data());
    if (header.has_value()) {
      EXPECT_TRUE(VerifyPayload(*header, empty, 0).has_value());
    }
    const auto code = c.decode(empty, 0);
    ASSERT_TRUE(code.has_value());
    EXPECT_EQ(*code, ErrorCode::kReplicationProtocolError);
  }
}

TEST(ReplicationProtocolTest, VerifyPayloadAcceptsMatchingPayload) {
  const Bytes payload = U64U64(5, 6);
  const Bytes frame = Frame(9, payload);
  auto header = DecodeFrameHeader(frame.data());
  ASSERT_TRUE(header.has_value());
  EXPECT_TRUE(VerifyPayload(*header, frame.data() + kHeader, payload.size()).has_value());
}

TEST(ReplicationProtocolTest, VerifyPayloadRejectsCrcFlip) {
  const Bytes payload = U64U64(5, 6);
  Bytes frame = Frame(9, payload);
  auto header = DecodeFrameHeader(frame.data());
  ASSERT_TRUE(header.has_value());

  for (size_t i = 0; i < payload.size(); ++i) {
    SCOPED_TRACE(i);
    Bytes flipped = payload;
    flipped[i] ^= 0x01;
    EXPECT_FALSE(VerifyPayload(*header, flipped.data(), flipped.size()).has_value());
  }

  FrameHeader bad_crc = *header;
  bad_crc.crc32 ^= 0x80000000U;
  EXPECT_FALSE(VerifyPayload(bad_crc, payload.data(), payload.size()).has_value());
}

TEST(ReplicationProtocolTest, VerifyPayloadRejectsSizeMismatch) {
  const Bytes payload = U64U64(5, 6);
  const Bytes frame = Frame(9, payload);
  auto header = DecodeFrameHeader(frame.data());
  ASSERT_TRUE(header.has_value());

  Bytes longer = payload;
  longer.push_back(0);
  EXPECT_FALSE(VerifyPayload(*header, payload.data(), payload.size() - 1).has_value());
  EXPECT_FALSE(VerifyPayload(*header, longer.data(), longer.size()).has_value());
  EXPECT_FALSE(VerifyPayload(*header, payload.data(), 0).has_value());
}

// ---------------------------------------------------------------------------
// Per-type layout and round trip
// ---------------------------------------------------------------------------

TEST(ReplicationProtocolTest, HelloEncodesExpectedBytesAndRoundTrips) {
  const HelloFields hello = PopulatedHello();
  const Bytes frame = EncodeFrame(hello);
  EXPECT_EQ(frame, Frame(1, HelloPayload(hello)));

  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->proto, 1);
  EXPECT_EQ(decoded->run_id, hello.run_id);
  EXPECT_EQ(decoded->flags, 0x07);
  EXPECT_EQ(decoded->wal_ver_min, 1);
  EXPECT_EQ(decoded->wal_ver_max, 2);
  EXPECT_EQ(decoded->snap_ver_min, 3);
  EXPECT_EQ(decoded->snap_ver_max, 4);
  EXPECT_EQ(decoded->applied_seq, hello.applied_seq);
  ExpectLineage(decoded->lineage, hello.lineage);
  EXPECT_EQ(decoded->events_fingerprint, hello.events_fingerprint);
  EXPECT_EQ(decoded->dimension, 384U);
  EXPECT_EQ(decoded->listen_port, 11019);
  EXPECT_EQ(decoded->node_version, "0.7.0");
  EXPECT_EQ(decoded->password, "s3cret");
}

TEST(ReplicationProtocolTest, HelloFlagBitsMatchLayout) {
  EXPECT_EQ(kHelloFlagDiscard, 0x01);
  EXPECT_EQ(kHelloFlagHasLocalData, 0x02);
  EXPECT_EQ(kHelloFlagProbe, 0x04);
  for (const uint8_t flags : {0x00, 0x01, 0x02, 0x04, 0x05}) {
    SCOPED_TRACE(static_cast<int>(flags));
    HelloFields h;
    h.flags = flags;
    const Bytes frame = EncodeFrame(h);
    EXPECT_EQ(frame, Frame(1, HelloPayload(h)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
    auto decoded = DecodeHello(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->flags, flags);
  }
}

TEST(ReplicationProtocolTest, HelloMinimalHasNoHistoryAndEmptyStrings) {
  const HelloFields hello;
  const Bytes payload = HelloPayload(hello);
  EXPECT_EQ(payload.size(), 53U);
  EXPECT_EQ(EncodeFrame(hello), Frame(1, payload));

  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(decoded->lineage.empty());
  EXPECT_TRUE(decoded->node_version.empty());
  EXPECT_TRUE(decoded->password.empty());
  EXPECT_EQ(decoded->dimension, 0U);
  EXPECT_EQ(decoded->listen_port, 0);
}

TEST(ReplicationProtocolTest, HelloAppliedSeqExtremesRoundTrip) {
  for (const uint64_t seq : {uint64_t{0}, uint64_t{1}, std::numeric_limits<uint64_t>::max()}) {
    SCOPED_TRACE(seq);
    HelloFields h;
    h.applied_seq = seq;
    const Bytes frame = EncodeFrame(h);
    EXPECT_EQ(frame, Frame(1, HelloPayload(h)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
    auto decoded = DecodeHello(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->applied_seq, seq);
  }
}

TEST(ReplicationProtocolTest, HelloStringLengthBoundariesRoundTrip) {
  HelloFields h;
  h.node_version = std::string(255, 'v');
  h.password = std::string(65535, 'p');
  const Bytes frame = EncodeFrame(h);
  EXPECT_EQ(frame, Frame(1, HelloPayload(h)));
  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->node_version, h.node_version);
  EXPECT_EQ(decoded->password, h.password);

  h.node_version = "x";
  h.password = std::string("\0\xff pass", 7);
  const Bytes binary = HelloPayload(h);
  auto binary_decoded = DecodeHello(binary.data(), binary.size());
  ASSERT_TRUE(binary_decoded.has_value());
  EXPECT_EQ(binary_decoded->password, h.password);
}

TEST(ReplicationProtocolTest, HelloLineageCountBoundaries) {
  for (const size_t n : {size_t{0}, size_t{1}, size_t{32}}) {
    SCOPED_TRACE(n);
    HelloFields h;
    h.lineage = MakeLineage(n);
    const Bytes frame = EncodeFrame(h);
    EXPECT_EQ(frame, Frame(1, HelloPayload(h)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
    auto decoded = DecodeHello(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    ExpectLineage(decoded->lineage, h.lineage);
  }

  HelloFields over;
  over.lineage = MakeLineage(33);
  const Bytes payload = HelloPayload(over);
  ExpectProtocolError(DecodeHello(payload.data(), payload.size()));
}

TEST(ReplicationProtocolTest, LineageFirstSeqRules) {
  struct Case {
    const char* name;
    std::vector<uint64_t> first_seqs;
    bool ok;
  };
  const std::vector<Case> cases = {
      {"one entry at 1", {1}, true},
      {"strictly increasing", {1, 2, 1000}, true},
      {"equal neighbours after a quiet switch", {1, 11, 11}, true},
      {"zero first entry", {0}, false},
      {"zero later entry", {1, 0}, false},
      {"equal neighbours", {5, 5}, true},
      {"decreasing", {9, 3}, false},
      {"increase then drop", {1, 10, 4}, false},
      {"max value", {1, std::numeric_limits<uint64_t>::max()}, true},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    std::vector<LineageEntry> lineage;
    for (size_t i = 0; i < c.first_seqs.size(); ++i) {
      lineage.push_back(LineageEntry{MakeId(static_cast<uint8_t>(i)), c.first_seqs[i]});
    }

    HelloFields h;
    h.lineage = lineage;
    ContinueFrame cont;
    cont.lineage = lineage;
    FullSyncFrame full;
    full.header.lineage = lineage;

    const Bytes hello = HelloPayload(h);
    const Bytes cont_bytes = ContinuePayload(cont);
    const Bytes full_bytes = FullSyncPayload(full);
    EXPECT_EQ(DecodeHello(hello.data(), hello.size()).has_value(), c.ok);
    EXPECT_EQ(DecodeContinue(cont_bytes.data(), cont_bytes.size()).has_value(), c.ok);
    EXPECT_EQ(DecodeFullSync(full_bytes.data(), full_bytes.size()).has_value(), c.ok);
  }
}

TEST(ReplicationProtocolTest, ContinueEncodesExpectedBytesAndRoundTrips) {
  const ContinueFrame c = PopulatedContinue();
  const Bytes frame = EncodeFrame(c);
  EXPECT_EQ(frame, Frame(2, ContinuePayload(c)));

  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kContinue, &payload));
  auto decoded = DecodeContinue(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  ExpectContinueEq(*decoded, c);
}

TEST(ReplicationProtocolTest, ContinueMinimalAndLineageBoundaries) {
  EXPECT_EQ(ContinuePayload(ContinueFrame{}).size(), 43U);
  for (const size_t n : {size_t{0}, size_t{32}}) {
    SCOPED_TRACE(n);
    ContinueFrame c = PopulatedContinue();
    c.lineage = MakeLineage(n);
    const Bytes frame = EncodeFrame(c);
    EXPECT_EQ(frame, Frame(2, ContinuePayload(c)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kContinue, &payload));
    auto decoded = DecodeContinue(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    ExpectContinueEq(*decoded, c);
  }
  ContinueFrame over;
  over.lineage = MakeLineage(33);
  const Bytes payload = ContinuePayload(over);
  ExpectProtocolError(DecodeContinue(payload.data(), payload.size()));
}

TEST(ReplicationProtocolTest, FullSyncEncodesExpectedBytesAndRoundTrips) {
  const FullSyncFrame f = PopulatedFullSync();
  const Bytes frame = EncodeFrame(f);
  EXPECT_EQ(frame, Frame(3, FullSyncPayload(f)));

  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kFullSync, &payload));
  auto decoded = DecodeFullSync(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  ExpectContinueEq(decoded->header, f.header);
  EXPECT_EQ(decoded->checkpoint_seq, 500U);
  EXPECT_EQ(decoded->snapshot_size, 0x0000000200000001ULL);
  EXPECT_EQ(FullSyncPayload(FullSyncFrame{}).size(), 59U);
}

TEST(ReplicationProtocolTest, FullSyncLineageOverLimitRejected) {
  FullSyncFrame f;
  f.header.lineage = MakeLineage(33);
  const Bytes payload = FullSyncPayload(f);
  ExpectProtocolError(DecodeFullSync(payload.data(), payload.size()));
}

TEST(ReplicationProtocolTest, RefuseEncodesEveryCodeAndRoundTrips) {
  for (uint8_t code = 1; code <= 9; ++code) {
    SCOPED_TRACE(static_cast<int>(code));
    RefuseFrame r;
    r.code = static_cast<RefuseCode>(code);
    r.detail = code == 4 ? "10.0.0.1:11019" : "";
    const Bytes frame = EncodeFrame(r);
    EXPECT_EQ(frame, Frame(4, RefusePayload(code, r.detail)));

    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kRefuse, &payload));
    auto decoded = DecodeRefuse(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->code, r.code);
    EXPECT_EQ(decoded->detail, r.detail);
  }
}

TEST(ReplicationProtocolTest, RefuseDetailLengthBoundaries) {
  for (const size_t len : {size_t{0}, size_t{1}, size_t{65535}}) {
    SCOPED_TRACE(len);
    RefuseFrame r;
    r.code = RefuseCode::kNotPrimary;
    r.detail = std::string(len, 'h');
    const Bytes frame = EncodeFrame(r);
    EXPECT_EQ(frame, Frame(4, RefusePayload(4, r.detail)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kRefuse, &payload));
    auto decoded = DecodeRefuse(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->detail, r.detail);
  }
}

TEST(ReplicationProtocolTest, AcceptRefusalFrameIsAclForAnAddressDenialAndCapacityOtherwise) {
  EXPECT_EQ(AcceptRefusalFrame(utils::MakeError(utils::ErrorCode::kNetworkIPNotAllowed)).code, RefuseCode::kAcl);
  EXPECT_EQ(AcceptRefusalFrame(utils::MakeError(utils::ErrorCode::kServerBusy)).code, RefuseCode::kCapacity);
}

TEST(ReplicationProtocolTest, RefuseUnknownCodeRejected) {
  for (const uint8_t code : {0, 12, 13, 128, 255}) {
    SCOPED_TRACE(static_cast<int>(code));
    const Bytes payload = RefusePayload(code, "x");
    ExpectProtocolError(DecodeRefuse(payload.data(), payload.size()));
  }
}

TEST(ReplicationProtocolTest, RefuseCodeNamesAreSnakeCase) {
  const std::vector<std::pair<RefuseCode, std::string>> names = {
      {RefuseCode::kMalformed, "malformed"}, {RefuseCode::kAuth, "auth"},
      {RefuseCode::kSelf, "self"},           {RefuseCode::kNotPrimary, "not_primary"},
      {RefuseCode::kVersion, "version"},     {RefuseCode::kDimension, "dimension"},
      {RefuseCode::kDiverged, "diverged"},   {RefuseCode::kUnknownHistory, "unknown_history"},
      {RefuseCode::kBusy, "busy"},           {RefuseCode::kAcl, "acl"},
      {RefuseCode::kCapacity, "capacity"},
  };
  ASSERT_EQ(names.size(), 11U);
  for (size_t i = 0; i < names.size(); ++i) {
    SCOPED_TRACE(names[i].second);
    EXPECT_EQ(static_cast<uint8_t>(names[i].first), i + 1);
    EXPECT_STREQ(RefuseCodeName(names[i].first), names[i].second.c_str());
  }
}

TEST(ReplicationProtocolTest, SnapshotChunkEncodesExpectedBytesAndRoundTrips) {
  SnapshotChunkFrame c;
  c.offset = 0x0000000100000000ULL;
  c.data = {0x00, 0xFF, 0x10, 0x20};
  const Bytes frame = EncodeFrame(c);
  EXPECT_EQ(frame, Frame(6, ChunkPayload(c.offset, c.data)));

  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kSnapshotChunk, &payload));
  auto decoded = DecodeSnapshotChunk(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->offset, c.offset);
  EXPECT_EQ(decoded->data, c.data);
}

TEST(ReplicationProtocolTest, SnapshotChunkSizeBoundaries) {
  const Bytes one = ChunkPayload(0, Bytes(1, 0x5A));
  EXPECT_TRUE(DecodeSnapshotChunk(one.data(), one.size()).has_value());

  const Bytes full = ChunkPayload(8, Bytes(kStreamChunkBytes, 0x5A));
  auto decoded = DecodeSnapshotChunk(full.data(), full.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->data.size(), kStreamChunkBytes);

  const Bytes empty = ChunkPayload(0, {});
  EXPECT_EQ(empty.size(), 8U);
  ExpectProtocolError(DecodeSnapshotChunk(empty.data(), empty.size()));

  const Bytes over = ChunkPayload(0, Bytes(kStreamChunkBytes + 1, 0x5A));
  ExpectProtocolError(DecodeSnapshotChunk(over.data(), over.size()));
}

TEST(ReplicationProtocolTest, SnapshotEndEncodesExpectedBytesAndRoundTrips) {
  for (const uint64_t total : {uint64_t{0}, uint64_t{12345}, std::numeric_limits<uint64_t>::max()}) {
    SCOPED_TRACE(total);
    SnapshotEndFrame e;
    e.total = total;
    const Bytes frame = EncodeFrame(e);
    EXPECT_EQ(frame, Frame(7, Writer().U64(total).bytes()));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kSnapshotEnd, &payload));
    auto decoded = DecodeSnapshotEnd(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->total, total);
  }
}

TEST(ReplicationProtocolTest, RecordsEncodesExpectedBytesAndRoundTrips) {
  const Bytes raw = Concat(Concat(WalRecordBytes(10, 1000, 3, {1, 2, 3}), WalRecordBytes(11, 1001, 9, {})),
                           WalRecordBytes(12, 1002, 1, Bytes(100, 0x7E)));
  RecordsFrame r;
  r.first_seq = 10;
  r.count = 3;
  r.raw = raw;
  const Bytes frame = EncodeFrame(r);
  EXPECT_EQ(frame, Frame(8, RecordsPayload(10, 3, raw)));

  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kRecords, &payload));
  auto decoded = DecodeRecords(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->first_seq, 10U);
  EXPECT_EQ(decoded->count, 3U);
  EXPECT_EQ(decoded->raw, raw);
}

TEST(ReplicationProtocolTest, RecordsRecordFramingMatchesLayout) {
  // The record writer used for expectations follows [length][crc][body]; pin it.
  const Bytes rec = WalRecordBytes(1, 2, 3, {0xAA});
  ASSERT_EQ(rec.size(), 8U + 17U + 1U);
  EXPECT_EQ(rec[0], 18);
  EXPECT_EQ(rec[1], 0);
  EXPECT_EQ(rec[8], 1);
  EXPECT_EQ(rec[16], 2);
  EXPECT_EQ(rec[24], 3);
  EXPECT_EQ(rec[25], 0xAA);
}

TEST(ReplicationProtocolTest, RecordsCountMustMatchRaw) {
  const Bytes one = WalRecordBytes(5, 1, 1, {1});
  const Bytes two = Concat(one, WalRecordBytes(6, 2, 1, {2}));

  const Bytes count_zero_empty = RecordsPayload(5, 0, {});
  ExpectProtocolError(DecodeRecords(count_zero_empty.data(), count_zero_empty.size()));
  const Bytes count_zero_raw = RecordsPayload(5, 0, one);
  ExpectProtocolError(DecodeRecords(count_zero_raw.data(), count_zero_raw.size()));
  const Bytes too_many = RecordsPayload(5, 2, one);
  ExpectProtocolError(DecodeRecords(too_many.data(), too_many.size()));
  const Bytes too_few = RecordsPayload(5, 1, two);
  ExpectProtocolError(DecodeRecords(too_few.data(), too_few.size()));
  const Bytes huge_count = RecordsPayload(5, std::numeric_limits<uint32_t>::max(), one);
  ExpectProtocolError(DecodeRecords(huge_count.data(), huge_count.size()));

  const Bytes exact = RecordsPayload(5, 2, two);
  EXPECT_TRUE(DecodeRecords(exact.data(), exact.size()).has_value());
}

TEST(ReplicationProtocolTest, RecordsRawMustBeWholeRecords) {
  const Bytes one = WalRecordBytes(5, 1, 1, {1, 2, 3});

  Bytes trailing = one;
  trailing.push_back(0);
  const Bytes with_trailing = RecordsPayload(5, 1, trailing);
  ExpectProtocolError(DecodeRecords(with_trailing.data(), with_trailing.size()));

  for (size_t cut = 1; cut < one.size(); ++cut) {
    SCOPED_TRACE(cut);
    const Bytes truncated = RecordsPayload(5, 1, Bytes(one.begin(), one.end() - static_cast<std::ptrdiff_t>(cut)));
    ExpectProtocolError(DecodeRecords(truncated.data(), truncated.size()));
  }

  Bytes bad_length = one;
  bad_length[0] = 0xFF;
  bad_length[1] = 0xFF;
  bad_length[2] = 0xFF;
  bad_length[3] = 0x7F;
  const Bytes with_bad_length = RecordsPayload(5, 1, bad_length);
  ExpectProtocolError(DecodeRecords(with_bad_length.data(), with_bad_length.size()));
}

TEST(ReplicationProtocolTest, HeartbeatEncodesExpectedBytesAndRoundTrips) {
  HeartbeatFrame h;
  h.durable_seq = 0x1122334455667788ULL;
  h.send_time_us = std::numeric_limits<uint64_t>::max();
  const Bytes frame = EncodeFrame(h);
  EXPECT_EQ(frame, Frame(9, U64U64(h.durable_seq, h.send_time_us)));
  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHeartbeat, &payload));
  auto decoded = DecodeHeartbeat(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->durable_seq, h.durable_seq);
  EXPECT_EQ(decoded->send_time_us, h.send_time_us);
}

TEST(ReplicationProtocolTest, AckEncodesExpectedBytesAndRoundTrips) {
  const std::vector<std::pair<uint64_t, uint64_t>> values = {
      {0, 0}, {1, 2}, {std::numeric_limits<uint64_t>::max(), 0}, {0, std::numeric_limits<uint64_t>::max()}};
  for (const auto& [applied, echo] : values) {
    SCOPED_TRACE(applied);
    AckFrame a;
    a.applied_seq = applied;
    a.echo_time_us = echo;
    const Bytes frame = EncodeFrame(a);
    EXPECT_EQ(frame, Frame(10, U64U64(applied, echo)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kAck, &payload));
    auto decoded = DecodeAck(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->applied_seq, applied);
    EXPECT_EQ(decoded->echo_time_us, echo);
  }
}

TEST(ReplicationProtocolTest, PromoteEncodesExpectedBytesAndRoundTrips) {
  PromoteFrame p;
  p.final_seq = 987654321ULL;
  p.history_id = MakeId(0x70);
  p.window_ms = 0xA0B0C0D0U;
  const Bytes frame = EncodeFrame(p);
  EXPECT_EQ(frame, Frame(11, PromotePayload(p)));
  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kPromote, &payload));
  auto decoded = DecodePromote(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->final_seq, p.final_seq);
  EXPECT_EQ(decoded->history_id, p.history_id);
  EXPECT_EQ(decoded->window_ms, p.window_ms);
  EXPECT_EQ(PromotePayload(PromoteFrame{}).size(), 28U);
}

TEST(ReplicationProtocolTest, PromotedEncodesExpectedBytesAndRoundTrips) {
  PromotedFrame p;
  p.new_history_id = MakeId(0x80);
  p.first_seq = 555;
  const Bytes frame = EncodeFrame(p);
  EXPECT_EQ(frame, Frame(12, PromotedPayload(p)));
  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kPromoted, &payload));
  auto decoded = DecodePromoted(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->new_history_id, p.new_history_id);
  EXPECT_EQ(decoded->first_seq, 555U);
  EXPECT_EQ(PromotedPayload(PromotedFrame{}).size(), 24U);
}

TEST(ReplicationProtocolTest, RejectEncodesEveryCodeAndRoundTrips) {
  for (uint8_t code = 1; code <= 5; ++code) {
    SCOPED_TRACE(static_cast<int>(code));
    RejectFrame r;
    r.code = static_cast<RejectCode>(code);
    r.applied_seq = std::numeric_limits<uint64_t>::max() - code;
    const Bytes frame = EncodeFrame(r);
    EXPECT_EQ(frame, Frame(13, RejectPayload(code, r.applied_seq)));
    Bytes payload;
    ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kReject, &payload));
    auto decoded = DecodeReject(payload.data(), payload.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->code, r.code);
    EXPECT_EQ(decoded->applied_seq, r.applied_seq);
  }
}

TEST(ReplicationProtocolTest, RejectUnknownCodeRejected) {
  for (const uint8_t code : {0, 6, 7, 128, 255}) {
    SCOPED_TRACE(static_cast<int>(code));
    const Bytes payload = RejectPayload(code, 1);
    ExpectProtocolError(DecodeReject(payload.data(), payload.size()));
  }
}

// ---------------------------------------------------------------------------
// Cross-type malformed input
// ---------------------------------------------------------------------------

TEST(ReplicationProtocolTest, MinimalPayloadDecodesAndOneByteShortFails) {
  for (const auto& c : AllTypeCases()) {
    SCOPED_TRACE(c.name);
    EXPECT_FALSE(c.decode(c.minimal.data(), c.minimal.size()).has_value());
    const auto code = c.decode(c.minimal.data(), c.minimal.size() - 1);
    ASSERT_TRUE(code.has_value());
    EXPECT_EQ(*code, ErrorCode::kReplicationProtocolError);
  }
}

TEST(ReplicationProtocolTest, PopulatedPayloadDecodesAndEveryTruncationFails) {
  for (const auto& c : AllTypeCases()) {
    SCOPED_TRACE(c.name);
    EXPECT_FALSE(c.decode(c.full.data(), c.full.size()).has_value());
    // A chunk of any length >= 9 is itself a valid shorter chunk.
    const size_t first_valid = std::string(c.name) == "snapshot_chunk" ? 9 : c.full.size();
    for (size_t n = 0; n < first_valid; ++n) {
      SCOPED_TRACE(n);
      const auto code = c.decode(c.full.data(), n);
      ASSERT_TRUE(code.has_value());
      EXPECT_EQ(*code, ErrorCode::kReplicationProtocolError);
    }
  }
}

TEST(ReplicationProtocolTest, TrailingByteRejectedOnEveryFixedLayoutType) {
  for (const auto& c : AllTypeCases()) {
    if (!c.trailing_rejected) {
      continue;
    }
    SCOPED_TRACE(c.name);
    for (const Bytes* base : {&c.minimal, &c.full}) {
      Bytes extended = *base;
      extended.push_back(0x00);
      const auto code = c.decode(extended.data(), extended.size());
      ASSERT_TRUE(code.has_value());
      EXPECT_EQ(*code, ErrorCode::kReplicationProtocolError);
    }
  }
}

TEST(ReplicationProtocolTest, HelloOfNewerProtocolIgnoresTrailingBytes) {
  HelloFields h = PopulatedHello();
  h.proto = 2;
  Bytes payload = HelloPayload(h);
  payload.insert(payload.end(), {0xDE, 0xAD, 0xBE, 0xEF, 0x01});

  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->proto, 2);
  EXPECT_EQ(decoded->run_id, h.run_id);
  EXPECT_EQ(decoded->flags, h.flags);
  EXPECT_EQ(decoded->applied_seq, h.applied_seq);
  ExpectLineage(decoded->lineage, h.lineage);
  EXPECT_EQ(decoded->events_fingerprint, h.events_fingerprint);
  EXPECT_EQ(decoded->dimension, 384U);
  EXPECT_EQ(decoded->listen_port, 11019);
  EXPECT_EQ(decoded->node_version, "0.7.0");
  EXPECT_EQ(decoded->password, "s3cret");
}

TEST(ReplicationProtocolTest, HelloOfNewerProtocolWithoutTrailingBytesDecodes) {
  HelloFields h = PopulatedHello();
  h.proto = 2;
  const Bytes payload = HelloPayload(h);
  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->proto, 2);
  EXPECT_EQ(decoded->password, "s3cret");
}

TEST(ReplicationProtocolTest, HelloOfNewerProtocolStillRejectsShortKnownFields) {
  HelloFields h = PopulatedHello();
  h.proto = 2;
  const Bytes payload = HelloPayload(h);
  for (size_t n = 0; n < payload.size(); ++n) {
    SCOPED_TRACE(n);
    ExpectProtocolError(DecodeHello(payload.data(), n));
  }
}

TEST(ReplicationProtocolTest, HelloOfCurrentProtocolRejectsTrailingBytes) {
  const Bytes base = HelloPayload(PopulatedHello());
  for (const size_t extra : {size_t{1}, size_t{2}, size_t{16}}) {
    SCOPED_TRACE(extra);
    Bytes payload = base;
    payload.insert(payload.end(), extra, 0x00);
    ExpectProtocolError(DecodeHello(payload.data(), payload.size()));
  }
}

TEST(ReplicationProtocolTest, EveryEncodedFrameCarriesCrcOverPayloadOnly) {
  const Bytes frame = EncodeFrame(PopulatedContinue());
  const Bytes payload(frame.begin() + kHeader, frame.end());
  Writer expected_crc;
  expected_crc.U32(Crc(payload));
  EXPECT_EQ(Bytes(frame.begin() + 5, frame.begin() + 9), expected_crc.bytes());
  EXPECT_EQ(frame[0], 2);
}

// ---------------------------------------------------------------------------
// Ids
// ---------------------------------------------------------------------------

TEST(ReplicationProtocolTest, IdToHexKnownVectors) {
  Id ascending{};
  for (size_t i = 0; i < ascending.size(); ++i) {
    ascending[i] = static_cast<uint8_t>(i);
  }
  EXPECT_EQ(IdToHex(ascending), "000102030405060708090a0b0c0d0e0f");

  Id mixed{};
  mixed.fill(0xFF);
  mixed[0] = 0xAB;
  mixed[15] = 0x0C;
  EXPECT_EQ(IdToHex(mixed), "abffffffffffffffffffffffffffff0c");

  EXPECT_EQ(IdToHex(Id{}), std::string(32, '0'));
}

TEST(ReplicationProtocolTest, RandomIdsDifferAndAreNotZero) {
  const Id a = RandomId128();
  const Id b = RandomId128();
  EXPECT_NE(a, b);
  EXPECT_NE(a, Id{});
  EXPECT_NE(b, Id{});
  EXPECT_EQ(IdToHex(a).size(), 32U);
}

// ---------------------------------------------------------------------------
// EventsFingerprint
// ---------------------------------------------------------------------------

std::string FormatDouble(double v) {
  char buf[40];
  const int len = std::snprintf(buf, sizeof(buf), "%.17g", v);
  return std::string(buf, static_cast<size_t>(len));
}

std::string ExpectedFingerprintText(const config::EventsConfig& e) {
  const auto b = [](bool v) { return std::string(v ? "true" : "false"); };
  std::string t;
  t += "events.ctx_buffer_size=" + std::to_string(e.context_buffer_size) + "\n";
  t += "events.max_contexts=" + std::to_string(e.max_contexts) + "\n";
  t += "events.retract_on_evict=" + b(e.retract_on_evict) + "\n";
  t += "events.max_neighbors_per_item=" + std::to_string(e.max_neighbors_per_item) + "\n";
  t += "events.min_support=" + FormatDouble(e.min_support) + "\n";
  t += "events.temporal_cooccurrence=" + b(e.temporal_cooccurrence) + "\n";
  t += "events.temporal_half_life_sec=" + FormatDouble(e.temporal_half_life_sec) + "\n";
  t += "events.negative_signals=" + b(e.negative_signals) + "\n";
  t += "events.negative_weight=" + FormatDouble(e.negative_weight) + "\n";
  t += "events.evict_order=zero_first\n";
  t += "events.overwrite_order=timestamp\n";
  return t;
}

uint64_t Fnv1a64(const std::string& s) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (const unsigned char c : s) {
    h ^= c;
    h *= 0x100000001b3ULL;
  }
  return h;
}

config::EventsConfig AllNineChanged() {
  config::EventsConfig e;
  e.context_buffer_size = 7;
  e.max_contexts = 1234;
  e.retract_on_evict = true;
  e.max_neighbors_per_item = 32;
  e.min_support = 0.25;
  e.temporal_cooccurrence = true;
  e.temporal_half_life_sec = 3600.0;
  e.negative_signals = true;
  e.negative_weight = 0.1;
  return e;
}

TEST(ReplicationProtocolTest, FingerprintMatchesIndependentHashForDefaults) {
  const config::EventsConfig e;
  const std::string text = ExpectedFingerprintText(e);
  EXPECT_EQ(EventsFingerprintText(e), text);
  EXPECT_EQ(EventsFingerprint(e), Fnv1a64(text));
}

// The hashed text is part of the stream format: it keeps the original key names and values byte for byte.
TEST(ReplicationProtocolTest, FingerprintTextAndValueArePinnedForDefaults) {
  const config::EventsConfig e;
  const std::string literal =
      "events.ctx_buffer_size=50\n"
      "events.max_contexts=0\n"
      "events.retract_on_evict=false\n"
      "events.max_neighbors_per_item=0\n"
      "events.min_support=0\n"
      "events.temporal_cooccurrence=false\n"
      "events.temporal_half_life_sec=86400\n"
      "events.negative_signals=false\n"
      "events.negative_weight=0.5\n"
      "events.evict_order=zero_first\n"
      "events.overwrite_order=timestamp\n";
  EXPECT_EQ(EventsFingerprintText(e), literal);
  EXPECT_EQ(Fnv1a64(literal), 0x6e24195af4281c4dULL);
  EXPECT_EQ(EventsFingerprint(e), 0x6e24195af4281c4dULL);
}

TEST(ReplicationProtocolTest, FingerprintMatchesIndependentHashWhenEveryFieldChanged) {
  const config::EventsConfig e = AllNineChanged();
  const std::string literal =
      "events.ctx_buffer_size=7\n"
      "events.max_contexts=1234\n"
      "events.retract_on_evict=true\n"
      "events.max_neighbors_per_item=32\n"
      "events.min_support=0.25\n"
      "events.temporal_cooccurrence=true\n"
      "events.temporal_half_life_sec=3600\n"
      "events.negative_signals=true\n"
      "events.negative_weight=0.10000000000000001\n"
      "events.evict_order=zero_first\n"
      "events.overwrite_order=timestamp\n";
  EXPECT_EQ(ExpectedFingerprintText(e), literal);
  EXPECT_EQ(EventsFingerprintText(e), literal);
  EXPECT_EQ(EventsFingerprint(e), Fnv1a64(literal));
}

// A rule the build applies is not a setting: the text names it once, and a build without the line hashes
// differently, so a node applying another rule reports a mismatch.
void ExpectRuleLineIsHashed(const std::string& rule_line) {
  for (const config::EventsConfig& e : {config::EventsConfig{}, AllNineChanged()}) {
    std::string text = EventsFingerprintText(e);
    const size_t at = text.find(rule_line);
    ASSERT_NE(at, std::string::npos) << rule_line;
    EXPECT_EQ(text.find(rule_line, at + 1), std::string::npos) << rule_line;
    text.erase(at, rule_line.size());
    EXPECT_NE(EventsFingerprint(e), Fnv1a64(text)) << rule_line;
  }
}

// The eviction order drops score-0 states first, and a score-0 event never makes room.
TEST(ReplicationProtocolTest, FingerprintTextNamesTheEvictionOrder) {
  ExpectRuleLineIsHashed("events.evict_order=zero_first\n");
}

// A SET or DEL older than the state it meets changes nothing.
TEST(ReplicationProtocolTest, FingerprintTextNamesTheOverwriteOrder) {
  ExpectRuleLineIsHashed("events.overwrite_order=timestamp\n");
}

TEST(ReplicationProtocolTest, FingerprintHashKnownVectors) {
  // FNV-1a 64 of the empty string and "a" are the published reference values.
  EXPECT_EQ(Fnv1a64(""), 0xcbf29ce484222325ULL);
  EXPECT_EQ(Fnv1a64("a"), 0xaf63dc4c8601ec8cULL);
}

TEST(ReplicationProtocolTest, FingerprintChangesWithEachListedField) {
  const config::EventsConfig base;
  const uint64_t base_fp = EventsFingerprint(base);
  const std::vector<std::pair<const char*, std::function<void(config::EventsConfig&)>>> mutations = {
      {"ctx_buffer_size", [](config::EventsConfig& e) { e.context_buffer_size += 1; }},
      {"max_contexts", [](config::EventsConfig& e) { e.max_contexts += 1; }},
      {"retract_on_evict", [](config::EventsConfig& e) { e.retract_on_evict = !e.retract_on_evict; }},
      {"max_neighbors_per_item", [](config::EventsConfig& e) { e.max_neighbors_per_item += 1; }},
      {"min_support", [](config::EventsConfig& e) { e.min_support += 0.5; }},
      {"temporal_cooccurrence", [](config::EventsConfig& e) { e.temporal_cooccurrence = !e.temporal_cooccurrence; }},
      {"temporal_half_life_sec", [](config::EventsConfig& e) { e.temporal_half_life_sec += 1.0; }},
      {"negative_signals", [](config::EventsConfig& e) { e.negative_signals = !e.negative_signals; }},
      {"negative_weight", [](config::EventsConfig& e) { e.negative_weight += 0.25; }},
  };
  ASSERT_EQ(mutations.size(), 9U);
  std::set<uint64_t> seen = {base_fp};
  for (const auto& [name, mutate] : mutations) {
    SCOPED_TRACE(name);
    config::EventsConfig changed = base;
    mutate(changed);
    EXPECT_NE(EventsFingerprint(changed), base_fp);
    EXPECT_EQ(EventsFingerprint(changed), Fnv1a64(ExpectedFingerprintText(changed)));
    EXPECT_TRUE(seen.insert(EventsFingerprint(changed)).second);
  }
}

TEST(ReplicationProtocolTest, FingerprintIgnoresUnlistedFields) {
  const config::EventsConfig base;
  const uint64_t base_fp = EventsFingerprint(base);

  config::EventsConfig changed = base;
  changed.decay_factor = 0.123;
  changed.dedup_window_sec += 17;
  changed.seed_recency_floor = 0.5;
  changed.decay_interval_sec += 5;
  changed.dedup_cache_size += 5;
  EXPECT_EQ(EventsFingerprint(changed), base_fp);
  EXPECT_EQ(EventsFingerprintText(changed), EventsFingerprintText(base));
}

TEST(ReplicationProtocolTest, FingerprintTravelsInHandshakeFrames) {
  HelloFields h;
  h.events_fingerprint = EventsFingerprint(AllNineChanged());
  const Bytes frame = EncodeFrame(h);
  Bytes payload;
  ASSERT_NO_FATAL_FAILURE(ParseFrame(frame, FrameType::kHello, &payload));
  auto decoded = DecodeHello(payload.data(), payload.size());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->events_fingerprint, Fnv1a64(ExpectedFingerprintText(AllNineChanged())));
}

// ---------------------------------------------------------------------------
// Golden stream fixture
// ---------------------------------------------------------------------------

#ifndef NVECD_REPLICATION_STREAM_V1_FIXTURE
#define NVECD_REPLICATION_STREAM_V1_FIXTURE ""
#endif

class TempDir {
 public:
  TempDir() {
    static std::atomic<int> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("nvecd_repl_proto_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(path_);
    nvecd::test::CreatePrivateDirectories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

Bytes ReadFile(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

constexpr uint64_t kFixtureTimestampSec = 1700000000ULL;

/// Write a small snapshot v3 from real stores and return its bytes.
void BuildSnapshot(const std::filesystem::path& file, Bytes* out) {
  config::Config cfg;
  config::VectorsConfig vcfg;
  events::EventStore event_store(cfg.events);
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vcfg);
  vectors::MetadataStore metadata;

  ASSERT_TRUE(event_store.ApplyEvent("ctx1", "item1", 10, events::EventType::ADD, kFixtureTimestampSec, 0.0));
  ASSERT_TRUE(event_store.ApplyEvent("ctx1", "item2", 20, events::EventType::ADD, kFixtureTimestampSec + 1, 0.0));
  ASSERT_TRUE(vector_store.SetVector("item1", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(vector_store.SetVector("item2", {0.0F, 1.0F, 0.0F}));
  metadata.Set("item1", vectors::Metadata{{"color", std::string("red")}, {"rank", int64_t{3}}});

  const auto written = storage::snapshot_v1::WriteSnapshotV1(file.string(), cfg, event_store, co_index, vector_store,
                                                             nullptr, nullptr, &metadata);
  ASSERT_TRUE(written.has_value());
  *out = ReadFile(file);
  ASSERT_FALSE(out->empty());
}

/// Append one record per op 1,2,3,4,5,7,8,9 to a fresh WAL and return the segment bytes after the file header.
void BuildRecordsRaw(const std::filesystem::path& dir, Bytes* raw) {
  struct Entry {
    storage::WalOpType op;
    std::vector<uint8_t> payload;
  };
  std::vector<Entry> entries;
  const auto add_command = [&entries](const Command& cmd, storage::WalOpType expected) {
    ASSERT_EQ(WalOpForCommand(cmd), expected);
    entries.push_back({expected, EncodeCommand(cmd)});
  };

  Command vecset;
  vecset.type = CommandType::kVecset;
  vecset.id = "item3";
  vecset.vector = {0.0F, 0.0F, 1.0F};
  ASSERT_NO_FATAL_FAILURE(add_command(vecset, storage::WalOpType::kVecSet));

  Command vecdel;
  vecdel.type = CommandType::kVecdel;
  vecdel.id = "item2";
  ASSERT_NO_FATAL_FAILURE(add_command(vecdel, storage::WalOpType::kVecDel));

  Command event_add;
  event_add.type = CommandType::kEvent;
  event_add.event_type = events::EventType::ADD;
  event_add.ctx = "ctx2";
  event_add.id = "item3";
  event_add.score = 5;
  event_add.timestamp = kFixtureTimestampSec + 10;
  ASSERT_NO_FATAL_FAILURE(add_command(event_add, storage::WalOpType::kEventAdd));

  Command event_del = event_add;
  event_del.event_type = events::EventType::DEL;
  event_del.score = 0;
  ASSERT_NO_FATAL_FAILURE(add_command(event_del, storage::WalOpType::kEventDel));

  Command metaset;
  metaset.type = CommandType::kMetaset;
  metaset.id = "item1";
  metaset.filter_expr = "color:blue";
  ASSERT_NO_FATAL_FAILURE(add_command(metaset, storage::WalOpType::kMetaSet));

  entries.push_back({storage::WalOpType::kCoOccurrenceMaintenance, EncodeMaintenance(0.5, kFixtureTimestampSec + 20)});

  Command itemdel;
  itemdel.type = CommandType::kItemdel;
  itemdel.id = "item1";
  ASSERT_NO_FATAL_FAILURE(add_command(itemdel, storage::WalOpType::kItemDel));

  Command ctxdel;
  ctxdel.type = CommandType::kCtxdel;
  ctxdel.ctx = "ctx1";
  ASSERT_NO_FATAL_FAILURE(add_command(ctxdel, storage::WalOpType::kCtxDel));

  nvecd::test::CreatePrivateDirectories(dir);
  storage::WriteAheadLog wal;
  storage::WriteAheadLog::Config wal_cfg;
  wal_cfg.dir = dir.string();
  wal_cfg.sync_on_write = true;
  ASSERT_TRUE(wal.Open(wal_cfg).has_value());
  for (size_t i = 0; i < entries.size(); ++i) {
    auto seq = wal.Append(entries[i].op, entries[i].payload.data(), static_cast<uint32_t>(entries[i].payload.size()));
    ASSERT_TRUE(seq.has_value());
    ASSERT_EQ(*seq, i + 1);
  }
  wal.Close();

  std::vector<std::filesystem::path> segments;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("wal-", 0) == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".log") {
      segments.push_back(entry.path());
    }
  }
  ASSERT_EQ(segments.size(), 1U);
  const Bytes file = ReadFile(segments[0]);
  ASSERT_GT(file.size(), storage::kWalFileHeaderSize);
  raw->assign(file.begin() + storage::kWalFileHeaderSize, file.end());
}

/// Split concatenated WAL records into (sequence, op) pairs; false when the bytes are not whole records.
bool WalSequenceAndOps(const Bytes& raw, std::vector<std::pair<uint64_t, uint8_t>>* out) {
  size_t pos = 0;
  while (pos < raw.size()) {
    if (raw.size() - pos < 8 + 17) {
      return false;
    }
    uint32_t length = 0;
    for (int i = 0; i < 4; ++i) {
      length |= static_cast<uint32_t>(raw[pos + static_cast<size_t>(i)]) << (8 * i);
    }
    if (length < 17 || raw.size() - pos - 8 < length) {
      return false;
    }
    uint64_t seq = 0;
    for (int i = 0; i < 8; ++i) {
      seq |= static_cast<uint64_t>(raw[pos + 8 + static_cast<size_t>(i)]) << (8 * i);
    }
    out->emplace_back(seq, raw[pos + 8 + 16]);
    pos += 8 + length;
  }
  return true;
}

TEST(ReplicationProtocolTest, WriteStreamFixture) {
  const char* flag = std::getenv("NVECD_WRITE_STREAM_FIXTURE");
  if (flag == nullptr || std::string(flag) != "1") {
    GTEST_SKIP() << "set NVECD_WRITE_STREAM_FIXTURE=1 to regenerate the golden stream";
  }
  const std::string target = NVECD_REPLICATION_STREAM_V1_FIXTURE;
  ASSERT_FALSE(target.empty());

  TempDir tmp;
  Bytes snapshot;
  ASSERT_NO_FATAL_FAILURE(BuildSnapshot(tmp.path() / "snapshot.nvec", &snapshot));
  Bytes records_raw;
  ASSERT_NO_FATAL_FAILURE(BuildRecordsRaw(tmp.path() / "wal", &records_raw));

  const uint64_t fingerprint = EventsFingerprint(config::EventsConfig{});

  HelloFields hello;
  hello.run_id = MakeId(0x10);
  hello.flags = kHelloFlagHasLocalData;
  hello.wal_ver_min = 1;
  hello.wal_ver_max = 1;
  hello.snap_ver_min = 1;
  hello.snap_ver_max = 3;
  hello.applied_seq = 0;
  hello.events_fingerprint = fingerprint;
  hello.dimension = 3;
  hello.listen_port = 11019;
  hello.node_version = "0.7.0";

  FullSyncFrame full;
  full.header.run_id = MakeId(0x20);
  full.header.start_seq = 1;
  full.header.durable_seq = 8;
  full.header.lineage = {LineageEntry{MakeId(0x30), 1}};
  full.header.events_fingerprint = fingerprint;
  full.checkpoint_seq = 0;
  full.snapshot_size = snapshot.size();

  Bytes stream = EncodeFrame(hello);
  const Bytes full_frame = EncodeFrame(full);
  stream.insert(stream.end(), full_frame.begin(), full_frame.end());

  for (size_t offset = 0; offset < snapshot.size(); offset += kStreamChunkBytes) {
    SnapshotChunkFrame chunk;
    chunk.offset = offset;
    const size_t n = std::min(kStreamChunkBytes, snapshot.size() - offset);
    chunk.data.assign(snapshot.begin() + static_cast<std::ptrdiff_t>(offset),
                      snapshot.begin() + static_cast<std::ptrdiff_t>(offset + n));
    const Bytes f = EncodeFrame(chunk);
    stream.insert(stream.end(), f.begin(), f.end());
  }

  SnapshotEndFrame end;
  end.total = snapshot.size();
  const Bytes end_frame = EncodeFrame(end);
  stream.insert(stream.end(), end_frame.begin(), end_frame.end());

  RecordsFrame records;
  records.first_seq = 1;
  records.count = 8;
  records.raw = records_raw;
  const Bytes records_frame = EncodeFrame(records);
  stream.insert(stream.end(), records_frame.begin(), records_frame.end());

  HeartbeatFrame hb;
  hb.durable_seq = 8;
  hb.send_time_us = kFixtureTimestampSec * 1000000ULL;
  const Bytes hb_frame = EncodeFrame(hb);
  stream.insert(stream.end(), hb_frame.begin(), hb_frame.end());

  const std::filesystem::path target_path(target);
  nvecd::test::CreatePrivateDirectories(target_path.parent_path());
  std::ofstream out(target_path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open());
  out.write(reinterpret_cast<const char*>(stream.data()), static_cast<std::streamsize>(stream.size()));
  out.close();
  ASSERT_TRUE(out.good());
}

TEST(ReplicationProtocolTest, GoldenStreamDecodesFrameByFrame) {
  const std::filesystem::path path(NVECD_REPLICATION_STREAM_V1_FIXTURE);
  // The fixture is committed; its absence means a broken checkout, not a reason to skip.
  ASSERT_TRUE(!path.empty() && std::filesystem::exists(path) && std::filesystem::file_size(path) > 0)
      << "golden stream missing: " << path;
  const Bytes stream = ReadFile(path);

  std::vector<FrameType> types;
  std::vector<Bytes> payloads;
  size_t pos = 0;
  while (pos < stream.size()) {
    ASSERT_GE(stream.size() - pos, kHeader);
    auto header = DecodeFrameHeader(stream.data() + pos);
    ASSERT_TRUE(header.has_value());
    pos += kHeader;
    ASSERT_GE(stream.size() - pos, header->length);
    ASSERT_TRUE(VerifyPayload(*header, stream.data() + pos, header->length).has_value());
    types.push_back(header->type);
    payloads.emplace_back(stream.begin() + static_cast<std::ptrdiff_t>(pos),
                          stream.begin() + static_cast<std::ptrdiff_t>(pos + header->length));
    pos += header->length;
  }
  ASSERT_EQ(pos, stream.size());
  ASSERT_GE(types.size(), 6U);

  EXPECT_EQ(types.front(), FrameType::kHello);
  EXPECT_EQ(types[1], FrameType::kFullSync);
  EXPECT_EQ(types[types.size() - 3], FrameType::kSnapshotEnd);
  EXPECT_EQ(types[types.size() - 2], FrameType::kRecords);
  EXPECT_EQ(types.back(), FrameType::kHeartbeat);
  for (size_t i = 2; i + 3 < types.size(); ++i) {
    EXPECT_EQ(types[i], FrameType::kSnapshotChunk) << i;
  }

  auto hello = DecodeHello(payloads[0].data(), payloads[0].size());
  ASSERT_TRUE(hello.has_value());
  EXPECT_EQ(hello->proto, kProtocolVersion);
  EXPECT_EQ(hello->events_fingerprint, EventsFingerprint(config::EventsConfig{}));

  auto full = DecodeFullSync(payloads[1].data(), payloads[1].size());
  ASSERT_TRUE(full.has_value());
  EXPECT_EQ(full->header.start_seq, full->checkpoint_seq + 1);

  uint64_t expected_offset = 0;
  for (size_t i = 2; i + 3 < types.size(); ++i) {
    auto chunk = DecodeSnapshotChunk(payloads[i].data(), payloads[i].size());
    ASSERT_TRUE(chunk.has_value());
    EXPECT_EQ(chunk->offset, expected_offset);
    expected_offset += chunk->data.size();
  }
  EXPECT_EQ(expected_offset, full->snapshot_size);

  auto end = DecodeSnapshotEnd(payloads[types.size() - 3].data(), payloads[types.size() - 3].size());
  ASSERT_TRUE(end.has_value());
  EXPECT_EQ(end->total, full->snapshot_size);

  auto records = DecodeRecords(payloads[types.size() - 2].data(), payloads[types.size() - 2].size());
  ASSERT_TRUE(records.has_value());
  EXPECT_EQ(records->first_seq, full->header.start_seq);
  ASSERT_EQ(records->count, 8U);
  std::vector<std::pair<uint64_t, uint8_t>> seq_ops;
  ASSERT_TRUE(WalSequenceAndOps(records->raw, &seq_ops));
  const std::vector<uint8_t> ops = {1, 2, 3, 4, 5, 7, 8, 9};
  ASSERT_EQ(seq_ops.size(), ops.size());
  for (size_t i = 0; i < ops.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(seq_ops[i].first, records->first_seq + i);
    EXPECT_EQ(seq_ops[i].second, ops[i]);
  }

  auto hb = DecodeHeartbeat(payloads.back().data(), payloads.back().size());
  ASSERT_TRUE(hb.has_value());
  EXPECT_EQ(hb->durable_seq, records->first_seq + 7);
}

}  // namespace
}  // namespace nvecd::server::replication
