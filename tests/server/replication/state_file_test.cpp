/**
 * @file state_file_test.cpp
 * @brief Replication state file: byte layout, round trip, corruption and standby start
 *
 * Expected file bytes come from an independent little-endian writer built from
 * the layout, never from StateStore's own output.
 */

#include "server/replication/state_file.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "../../utils/private_directory.h"
#include "storage/snapshot_format_v1.h"

namespace nvecd::server::replication {
namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using Id = std::array<uint8_t, 16>;
using utils::ErrorCode;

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
  Writer& Text(const std::string& s) {
    buf_.insert(buf_.end(), s.begin(), s.end());
    return *this;
  }
  Writer& Id16(const Id& id) {
    buf_.insert(buf_.end(), id.begin(), id.end());
    return *this;
  }
  Writer& Str8(const std::string& s) {
    U8(static_cast<uint8_t>(s.size()));
    return Text(s);
  }
  const Bytes& bytes() const { return buf_; }

 private:
  Bytes buf_;
};

uint32_t Crc(const Bytes& b) {
  return storage::snapshot_v1::CalculateCRC32(b.data(), b.size());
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
    out.push_back(LineageEntry{MakeId(static_cast<uint8_t>(0x10 + i)), 1 + i * 1000});
  }
  return out;
}

/// Body bytes per the layout, from raw field values so corrupt shapes can be built too.
struct BodySpec {
  uint8_t role = 0;
  uint8_t flags = 0;
  std::string source_host;
  uint16_t source_port = 0;
  std::string handover_host;
  uint16_t handover_port = 0;
  std::vector<LineageEntry> lineage;
};

Bytes BodyBytes(const BodySpec& s) {
  Writer w;
  w.U8(s.role).U8(s.flags).Str8(s.source_host).U16(s.source_port).Str8(s.handover_host).U16(s.handover_port);
  w.U8(static_cast<uint8_t>(s.lineage.size()));
  for (const auto& e : s.lineage) {
    w.Id16(e.history_id).U64(e.first_seq);
  }
  return w.bytes();
}

Bytes FileBytes(const Bytes& body, const std::string& magic = "NRST", uint16_t version = 1) {
  Writer w;
  w.Text(magic).U16(version).U32(static_cast<uint32_t>(body.size())).U32(Crc(body)).Raw(body);
  return w.bytes();
}

BodySpec SpecOf(const ReplicationState& s) {
  BodySpec b;
  b.role = s.role == Role::kReplica ? 1 : 0;
  b.flags = static_cast<uint8_t>((s.sync_pending ? 0x01 : 0) | (s.discard_pending ? 0x02 : 0));
  b.source_host = s.source_host;
  b.source_port = s.source_port;
  b.handover_host = s.handover_host;
  b.handover_port = s.handover_port;
  b.lineage = s.lineage;
  return b;
}

Bytes ExpectedFile(const ReplicationState& s) {
  return FileBytes(BodyBytes(SpecOf(s)));
}

ReplicationState PopulatedState() {
  ReplicationState s;
  s.role = Role::kReplica;
  s.source_host = "primary.example";
  s.source_port = 11019;
  s.handover_host = "10.1.2.3";
  s.handover_port = 4242;
  s.sync_pending = true;
  s.discard_pending = true;
  s.lineage = MakeLineage(3);
  return s;
}

void ExpectStateEq(const ReplicationState& a, const ReplicationState& e) {
  EXPECT_EQ(a.role, e.role);
  EXPECT_EQ(a.source_host, e.source_host);
  EXPECT_EQ(a.source_port, e.source_port);
  EXPECT_EQ(a.handover_host, e.handover_host);
  EXPECT_EQ(a.handover_port, e.handover_port);
  EXPECT_EQ(a.sync_pending, e.sync_pending);
  EXPECT_EQ(a.discard_pending, e.discard_pending);
  EXPECT_EQ(a.handover_pending(), !e.handover_host.empty());
  ASSERT_EQ(a.lineage.size(), e.lineage.size());
  for (size_t i = 0; i < e.lineage.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(a.lineage[i].history_id, e.lineage[i].history_id);
    EXPECT_EQ(a.lineage[i].first_seq, e.lineage[i].first_seq);
  }
}

void ExpectDefaultState(const ReplicationState& s) {
  EXPECT_EQ(s.role, Role::kPrimary);
  EXPECT_TRUE(s.source_host.empty());
  EXPECT_EQ(s.source_port, 0);
  EXPECT_TRUE(s.handover_host.empty());
  EXPECT_EQ(s.handover_port, 0);
  EXPECT_FALSE(s.sync_pending);
  EXPECT_FALSE(s.discard_pending);
  EXPECT_FALSE(s.handover_pending());
  EXPECT_TRUE(s.lineage.empty());
}

class ReplicationStateFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    dir_ = fs::temp_directory_path() /
           ("nvecd_repl_state_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(dir_, ec);
    nvecd::test::CreatePrivateDirectories(dir_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  fs::path StatePath() const { return dir_ / kStateFileName; }
  std::string Dir() const { return dir_.string(); }

  Bytes ReadState() const {
    std::ifstream in(StatePath(), std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

  void WriteState(const Bytes& bytes) const {
    std::ofstream out(StatePath(), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  std::vector<std::string> DirEntries() const {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir_)) {
      names.push_back(e.path().filename().string());
    }
    return names;
  }

  /// Assert that Open() rejects `bytes` as corrupt.
  void ExpectCorrupt(const Bytes& bytes) {
    WriteState(bytes);
    auto opened = StateStore::Open(Dir());
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::kReplicationStateCorrupt);
  }

  fs::path dir_;
};

// ---------------------------------------------------------------------------
// Open and Update
// ---------------------------------------------------------------------------

TEST_F(ReplicationStateFileTest, FileNameIsFixed) {
  EXPECT_STREQ(kStateFileName, "replication.state");
}

TEST_F(ReplicationStateFileTest, OpenMissingFileYieldsDefaultsAndCreatesNothing) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_FALSE(store->exists());
  ExpectDefaultState(store->Get());
  EXPECT_FALSE(fs::exists(StatePath()));
  EXPECT_TRUE(DirEntries().empty());
}

TEST_F(ReplicationStateFileTest, UpdateCreatesFileWithExpectedBytes) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  const ReplicationState want = PopulatedState();
  ASSERT_TRUE(store->Update([&want](ReplicationState& s) { s = want; }).has_value());

  EXPECT_TRUE(store->exists());
  ExpectStateEq(store->Get(), want);
  EXPECT_EQ(ReadState(), ExpectedFile(want));
}

TEST_F(ReplicationStateFileTest, MinimalStateBytes) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store->Update([](ReplicationState&) {}).has_value());

  const Bytes expected = {'N', 'R', 'S', 'T', 1, 0, 9, 0, 0, 0};
  const Bytes body(9, 0);
  Bytes whole = expected;
  Writer crc;
  crc.U32(Crc(body));
  whole.insert(whole.end(), crc.bytes().begin(), crc.bytes().end());
  whole.insert(whole.end(), body.begin(), body.end());
  EXPECT_EQ(ReadState(), whole);
}

TEST_F(ReplicationStateFileTest, RoleAndFlagCombinationsMatchLayout) {
  for (const Role role : {Role::kPrimary, Role::kReplica}) {
    for (const bool sync : {false, true}) {
      for (const bool discard : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << "role=" << static_cast<int>(role) << " sync=" << sync << " discard=" << discard);
        ReplicationState want;
        want.role = role;
        want.sync_pending = sync;
        want.discard_pending = discard;
        {
          auto store = StateStore::Open(Dir());
          ASSERT_TRUE(store.has_value());
          ASSERT_TRUE(store->Update([&want](ReplicationState& s) { s = want; }).has_value());
        }
        EXPECT_EQ(ReadState(), ExpectedFile(want));
        auto reopened = StateStore::Open(Dir());
        ASSERT_TRUE(reopened.has_value());
        EXPECT_TRUE(reopened->exists());
        ExpectStateEq(reopened->Get(), want);
      }
    }
  }
}

TEST_F(ReplicationStateFileTest, ReopenRoundTripsEveryField) {
  const ReplicationState want = PopulatedState();
  {
    auto store = StateStore::Open(Dir());
    ASSERT_TRUE(store.has_value());
    ASSERT_TRUE(store->Update([&want](ReplicationState& s) { s = want; }).has_value());
  }
  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  EXPECT_TRUE(reopened->exists());
  ExpectStateEq(reopened->Get(), want);
  EXPECT_TRUE(reopened->Get().handover_pending());
}

TEST_F(ReplicationStateFileTest, UpdateSeesCurrentStateAndAccumulates) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store
                  ->Update([](ReplicationState& s) {
                    s.source_host = "a";
                    s.source_port = 1;
                  })
                  .has_value());
  ASSERT_TRUE(store
                  ->Update([](ReplicationState& s) {
                    EXPECT_EQ(s.source_host, "a");
                    s.sync_pending = true;
                  })
                  .has_value());

  ReplicationState want;
  want.source_host = "a";
  want.source_port = 1;
  want.sync_pending = true;
  ExpectStateEq(store->Get(), want);
  EXPECT_EQ(ReadState(), ExpectedFile(want));
}

TEST_F(ReplicationStateFileTest, UpdateLeavesNoTemporaryFile) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(store->Update([i](ReplicationState& s) { s.source_port = static_cast<uint16_t>(i + 1); }).has_value());
  }
  const auto names = DirEntries();
  ASSERT_EQ(names.size(), 1U);
  EXPECT_EQ(names[0], kStateFileName);
}

TEST_F(ReplicationStateFileTest, HeldInMemoryUpdatesWriteNothingUntilPersistFromNow) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  store->HoldInMemory();
  EXPECT_FALSE(store->persistent());

  const ReplicationState want = PopulatedState();
  ASSERT_TRUE(store->Update([&want](ReplicationState& s) { s = want; }).has_value());
  ExpectStateEq(store->Get(), want);
  EXPECT_FALSE(store->exists());
  EXPECT_TRUE(DirEntries().empty());

  // Validation still applies while held.
  auto refused = store->Update([](ReplicationState& s) { s.source_host.assign(256, 'h'); });
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), ErrorCode::kInvalidArgument);
  ExpectStateEq(store->Get(), want);

  store->PersistFromNow();
  EXPECT_TRUE(store->persistent());
  EXPECT_TRUE(DirEntries().empty());
  ASSERT_TRUE(store->Update([](ReplicationState& s) { s.sync_pending = !s.sync_pending; }).has_value());
  ReplicationState next = want;
  next.sync_pending = !want.sync_pending;
  EXPECT_TRUE(store->exists());
  EXPECT_EQ(ReadState(), ExpectedFile(next));

  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  EXPECT_TRUE(reopened->persistent());
  ExpectStateEq(reopened->Get(), next);
}

TEST_F(ReplicationStateFileTest, LineageTrimmedToNewest32OnUpdate) {
  struct Case {
    size_t count;
    size_t expected_first_index;
  };
  const std::vector<Case> cases = {{31, 0}, {32, 0}, {33, 1}, {40, 8}};
  for (const auto& c : cases) {
    SCOPED_TRACE(c.count);
    fs::remove(StatePath());
    auto store = StateStore::Open(Dir());
    ASSERT_TRUE(store.has_value());
    const auto all = MakeLineage(c.count);
    ASSERT_TRUE(store->Update([&all](ReplicationState& s) { s.lineage = all; }).has_value());

    ReplicationState want;
    want.lineage.assign(all.begin() + static_cast<std::ptrdiff_t>(c.expected_first_index), all.end());
    ASSERT_LE(want.lineage.size(), kMaxLineageEntries);
    ExpectStateEq(store->Get(), want);
    EXPECT_EQ(ReadState(), ExpectedFile(want));

    auto reopened = StateStore::Open(Dir());
    ASSERT_TRUE(reopened.has_value());
    ExpectStateEq(reopened->Get(), want);
  }
}

TEST_F(ReplicationStateFileTest, HostLengthBoundaries) {
  const std::string max_host(255, 'h');
  const std::string long_host(256, 'h');

  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store
                  ->Update([&max_host](ReplicationState& s) {
                    s.source_host = max_host;
                    s.handover_host = max_host;
                  })
                  .has_value());
  ReplicationState accepted;
  accepted.source_host = max_host;
  accepted.handover_host = max_host;
  ExpectStateEq(store->Get(), accepted);
  EXPECT_EQ(ReadState(), ExpectedFile(accepted));
  const Bytes before = ReadState();

  for (const bool source : {true, false}) {
    SCOPED_TRACE(source ? "source_host" : "handover_host");
    auto failed = store->Update([&long_host, source](ReplicationState& s) {
      s.sync_pending = true;
      s.source_port = 9;
      (source ? s.source_host : s.handover_host) = long_host;
    });
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::kInvalidArgument);
    ExpectStateEq(store->Get(), accepted);
    EXPECT_EQ(ReadState(), before);
  }
  EXPECT_EQ(DirEntries().size(), 1U);
}

TEST_F(ReplicationStateFileTest, OverlongHostOnFreshStoreCreatesNothing) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  auto failed = store->Update([](ReplicationState& s) { s.source_host = std::string(256, 'x'); });
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error().code(), ErrorCode::kInvalidArgument);
  EXPECT_FALSE(store->exists());
  EXPECT_FALSE(fs::exists(StatePath()));
  ExpectDefaultState(store->Get());
}

TEST_F(ReplicationStateFileTest, EmptyAndSingleCharacterHostsRoundTrip) {
  for (const std::string& host : {std::string(), std::string("h")}) {
    SCOPED_TRACE(host);
    auto store = StateStore::Open(Dir());
    ASSERT_TRUE(store.has_value());
    ASSERT_TRUE(store->Update([&host](ReplicationState& s) { s.source_host = host; }).has_value());
    ReplicationState want;
    want.source_host = host;
    EXPECT_EQ(ReadState(), ExpectedFile(want));
    auto reopened = StateStore::Open(Dir());
    ASSERT_TRUE(reopened.has_value());
    EXPECT_EQ(reopened->Get().source_host, host);
  }
}

TEST_F(ReplicationStateFileTest, PortExtremesRoundTrip) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store
                  ->Update([](ReplicationState& s) {
                    s.source_host = "a";
                    s.source_port = 65535;
                    s.handover_host = "b";
                    s.handover_port = 1;
                  })
                  .has_value());
  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  EXPECT_EQ(reopened->Get().source_port, 65535);
  EXPECT_EQ(reopened->Get().handover_port, 1);
}

TEST_F(ReplicationStateFileTest, LineageFirstSeqExtremesRoundTrip) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store
                  ->Update([](ReplicationState& s) {
                    s.lineage = {LineageEntry{MakeId(1), 1}, LineageEntry{MakeId(2), UINT64_MAX}};
                  })
                  .has_value());
  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  ASSERT_EQ(reopened->Get().lineage.size(), 2U);
  EXPECT_EQ(reopened->Get().lineage[0].first_seq, 1U);
  EXPECT_EQ(reopened->Get().lineage[1].first_seq, UINT64_MAX);
}

// ---------------------------------------------------------------------------
// Corrupt files
// ---------------------------------------------------------------------------

TEST_F(ReplicationStateFileTest, ValidHandWrittenFileOpens) {
  const ReplicationState want = PopulatedState();
  WriteState(ExpectedFile(want));
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_TRUE(store->exists());
  ExpectStateEq(store->Get(), want);
}

TEST_F(ReplicationStateFileTest, CorruptBadMagic) {
  const Bytes body = BodyBytes(SpecOf(PopulatedState()));
  ExpectCorrupt(FileBytes(body, "NRSX"));
  ExpectCorrupt(FileBytes(body, "nrst"));
  ExpectCorrupt(FileBytes(body, std::string("\0\0\0\0", 4)));
}

TEST_F(ReplicationStateFileTest, CorruptUnknownVersion) {
  const Bytes body = BodyBytes(SpecOf(PopulatedState()));
  for (const uint16_t version : {0, 2, 256, 65535}) {
    SCOPED_TRACE(version);
    ExpectCorrupt(FileBytes(body, "NRST", version));
  }
}

TEST_F(ReplicationStateFileTest, CorruptCrcFlip) {
  const Bytes good = ExpectedFile(PopulatedState());
  // Flip one bit in the stored CRC (bytes 10..13) and one in each body byte.
  for (size_t i = 10; i < good.size(); ++i) {
    SCOPED_TRACE(i);
    Bytes bad = good;
    bad[i] ^= 0x01;
    ExpectCorrupt(bad);
  }
}

TEST_F(ReplicationStateFileTest, CorruptTruncatedFile) {
  const Bytes good = ExpectedFile(PopulatedState());
  for (size_t keep = 0; keep < good.size(); ++keep) {
    SCOPED_TRACE(keep);
    ExpectCorrupt(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(keep)));
  }
}

TEST_F(ReplicationStateFileTest, CorruptTruncatedBodyWithConsistentLengthAndCrc) {
  const Bytes body = BodyBytes(SpecOf(PopulatedState()));
  for (size_t keep = 0; keep < body.size(); ++keep) {
    SCOPED_TRACE(keep);
    ExpectCorrupt(FileBytes(Bytes(body.begin(), body.begin() + static_cast<std::ptrdiff_t>(keep))));
  }
}

TEST_F(ReplicationStateFileTest, CorruptTrailingBodyByteWithFixedUpLengthAndCrc) {
  Bytes body = BodyBytes(SpecOf(PopulatedState()));
  body.push_back(0x00);
  ExpectCorrupt(FileBytes(body));
}

TEST_F(ReplicationStateFileTest, CorruptTrailingFileByteAfterBody) {
  Bytes file = ExpectedFile(PopulatedState());
  file.push_back(0x00);
  ExpectCorrupt(file);
}

TEST_F(ReplicationStateFileTest, CorruptBodyLengthDisagreesWithFile) {
  const Bytes body = BodyBytes(SpecOf(PopulatedState()));
  for (const int delta : {-1, 1}) {
    SCOPED_TRACE(delta);
    Writer w;
    w.Text("NRST").U16(1).U32(static_cast<uint32_t>(static_cast<int>(body.size()) + delta)).U32(Crc(body)).Raw(body);
    ExpectCorrupt(w.bytes());
  }
}

TEST_F(ReplicationStateFileTest, CorruptRoleOutOfRange) {
  for (const uint8_t role : {2, 3, 255}) {
    SCOPED_TRACE(static_cast<int>(role));
    BodySpec spec = SpecOf(PopulatedState());
    spec.role = role;
    ExpectCorrupt(FileBytes(BodyBytes(spec)));
  }
}

TEST_F(ReplicationStateFileTest, CorruptUnknownFlagBit) {
  for (const uint8_t flags : {0x04, 0x08, 0x80, 0x07, 0xFF}) {
    SCOPED_TRACE(static_cast<int>(flags));
    BodySpec spec = SpecOf(PopulatedState());
    spec.flags = flags;
    ExpectCorrupt(FileBytes(BodyBytes(spec)));
  }
}

TEST_F(ReplicationStateFileTest, CorruptLineageOverLimit) {
  BodySpec spec = SpecOf(PopulatedState());
  spec.lineage = MakeLineage(33);
  ExpectCorrupt(FileBytes(BodyBytes(spec)));
}

TEST_F(ReplicationStateFileTest, LineageAtLimitOpens) {
  BodySpec spec = SpecOf(PopulatedState());
  spec.lineage = MakeLineage(32);
  WriteState(FileBytes(BodyBytes(spec)));
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_EQ(store->Get().lineage.size(), 32U);
}

TEST_F(ReplicationStateFileTest, CorruptLineageFirstSeqZero) {
  for (const size_t position : {size_t{0}, size_t{1}, size_t{2}}) {
    SCOPED_TRACE(position);
    BodySpec spec = SpecOf(PopulatedState());
    spec.lineage = MakeLineage(3);
    spec.lineage[position].first_seq = 0;
    ExpectCorrupt(FileBytes(BodyBytes(spec)));
  }
}

TEST_F(ReplicationStateFileTest, CorruptEmptyFile) {
  ExpectCorrupt({});
}

TEST_F(ReplicationStateFileTest, CorruptFileLeavesItUntouchedByOpen) {
  Bytes bad = ExpectedFile(PopulatedState());
  bad[0] = 'X';
  WriteState(bad);
  auto opened = StateStore::Open(Dir());
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(ReadState(), bad);
}

// ---------------------------------------------------------------------------
// OpenStandby
// ---------------------------------------------------------------------------

TEST_F(ReplicationStateFileTest, StandbyWithMissingFile) {
  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_TRUE(store->exists());

  ReplicationState want;
  want.role = Role::kReplica;
  ExpectStateEq(store->Get(), want);
  EXPECT_EQ(ReadState(), ExpectedFile(want));

  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  ExpectStateEq(reopened->Get(), want);
}

TEST_F(ReplicationStateFileTest, StandbyWithReadableFileKeepsLineageAndSyncPending) {
  for (const bool sync : {false, true}) {
    SCOPED_TRACE(sync);
    ReplicationState previous = PopulatedState();
    previous.role = Role::kPrimary;
    previous.sync_pending = sync;
    WriteState(ExpectedFile(previous));

    auto store = StateStore::OpenStandby(Dir());
    ASSERT_TRUE(store.has_value());
    EXPECT_TRUE(store->exists());

    ReplicationState want;
    want.role = Role::kReplica;
    want.sync_pending = sync;
    want.lineage = previous.lineage;
    ExpectStateEq(store->Get(), want);
    EXPECT_EQ(ReadState(), ExpectedFile(want));
    EXPECT_FALSE(store->Get().handover_pending());
  }
}

TEST_F(ReplicationStateFileTest, StandbyFromReplicaFileClearsSourceHandoverAndDiscard) {
  ReplicationState previous = PopulatedState();
  previous.role = Role::kReplica;
  previous.sync_pending = false;
  previous.discard_pending = true;
  WriteState(ExpectedFile(previous));

  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  const ReplicationState got = store->Get();
  EXPECT_EQ(got.role, Role::kReplica);
  EXPECT_TRUE(got.source_host.empty());
  EXPECT_EQ(got.source_port, 0);
  EXPECT_TRUE(got.handover_host.empty());
  EXPECT_EQ(got.handover_port, 0);
  EXPECT_FALSE(got.discard_pending);
  EXPECT_FALSE(got.sync_pending);
  EXPECT_EQ(got.lineage.size(), 3U);

  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  EXPECT_TRUE(reopened->Get().source_host.empty());
  EXPECT_FALSE(reopened->Get().discard_pending);
  EXPECT_EQ(reopened->Get().lineage.size(), 3U);
}

TEST_F(ReplicationStateFileTest, StandbyWithCorruptFileOverwritesWithEmptyLineageAndSyncPending) {
  Bytes bad = ExpectedFile(PopulatedState());
  bad[bad.size() - 1] ^= 0xFF;
  WriteState(bad);
  ASSERT_FALSE(StateStore::Open(Dir()).has_value());

  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_TRUE(store->exists());

  ReplicationState want;
  want.role = Role::kReplica;
  want.sync_pending = true;
  ExpectStateEq(store->Get(), want);
  EXPECT_FALSE(store->Get().discard_pending);
  EXPECT_EQ(ReadState(), ExpectedFile(want));

  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  ExpectStateEq(reopened->Get(), want);
}

TEST_F(ReplicationStateFileTest, StandbyWithEmptyFileTreatedAsCorrupt) {
  WriteState({});
  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  EXPECT_EQ(store->Get().role, Role::kReplica);
  EXPECT_TRUE(store->Get().sync_pending);
  EXPECT_TRUE(store->Get().lineage.empty());
}

TEST_F(ReplicationStateFileTest, StandbyLeavesNoTemporaryFile) {
  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  const auto names = DirEntries();
  ASSERT_EQ(names.size(), 1U);
  EXPECT_EQ(names[0], kStateFileName);
}

TEST_F(ReplicationStateFileTest, UpdateAfterStandbyPersistsOnTopOfStandbyState) {
  auto store = StateStore::OpenStandby(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store
                  ->Update([](ReplicationState& s) {
                    s.source_host = "p";
                    s.source_port = 7;
                  })
                  .has_value());
  ReplicationState want;
  want.role = Role::kReplica;
  want.source_host = "p";
  want.source_port = 7;
  EXPECT_EQ(ReadState(), ExpectedFile(want));
}

TEST_F(ReplicationStateFileTest, StoreIsMovable) {
  auto opened = StateStore::Open(Dir());
  ASSERT_TRUE(opened.has_value());
  StateStore moved = std::move(*opened);
  ASSERT_TRUE(moved.Update([](ReplicationState& s) { s.source_port = 5; }).has_value());
  EXPECT_EQ(moved.Get().source_port, 5);
  EXPECT_TRUE(moved.exists());
}

TEST_F(ReplicationStateFileTest, EqualFirstSeqLineageRoundTrips) {
  // A promotion and a handover with no write between them start histories at the same sequence.
  const std::vector<LineageEntry> lineage = {LineageEntry{MakeId(0xA0), 1}, LineageEntry{MakeId(0xB0), 11},
                                             LineageEntry{MakeId(0xC0), 11}};
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store->Update([&lineage](ReplicationState& s) { s.lineage = lineage; }).has_value());

  ReplicationState want;
  want.lineage = lineage;
  EXPECT_EQ(ReadState(), ExpectedFile(want));

  auto reopened = StateStore::Open(Dir());
  ASSERT_TRUE(reopened.has_value());
  const auto got = reopened->Get().lineage;
  ASSERT_EQ(got.size(), lineage.size());
  for (size_t i = 0; i < lineage.size(); ++i) {
    EXPECT_EQ(got[i].history_id, lineage[i].history_id);
    EXPECT_EQ(got[i].first_seq, lineage[i].first_seq);
  }
}

TEST_F(ReplicationStateFileTest, CorruptDecreasingLineage) {
  BodySpec spec = SpecOf(PopulatedState());
  spec.lineage = {LineageEntry{MakeId(0xA0), 1}, LineageEntry{MakeId(0xB0), 11}, LineageEntry{MakeId(0xC0), 10}};
  ExpectCorrupt(FileBytes(BodyBytes(spec)));
}

TEST_F(ReplicationStateFileTest, UpdateRejectsZeroOrDecreasingLineage) {
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  ASSERT_TRUE(store->Update([](ReplicationState& s) { s.lineage = {LineageEntry{MakeId(0xA0), 1}}; }).has_value());
  const Bytes before = ReadState();

  const std::vector<std::vector<LineageEntry>> bad = {
      {LineageEntry{MakeId(0xA0), 1}, LineageEntry{MakeId(0xB0), 11}, LineageEntry{MakeId(0xC0), 10}},
      {LineageEntry{MakeId(0xA0), 0}},
  };
  for (const auto& lineage : bad) {
    auto result = store->Update([&lineage](ReplicationState& s) { s.lineage = lineage; });
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kInvalidArgument);
    EXPECT_EQ(store->Get().lineage.size(), 1U);
    EXPECT_EQ(ReadState(), before);
  }
}

TEST_F(ReplicationStateFileTest, FailedDirectoryFsyncLeavesMemoryMatchingTheFile) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores directory permissions";
  }
  auto store = StateStore::Open(Dir());
  ASSERT_TRUE(store.has_value());
  // Write and search permission let the rename through; without read permission the directory cannot be opened to
  // fsync.
  fs::permissions(dir_, fs::perms::owner_write | fs::perms::owner_exec, fs::perm_options::replace);
  auto result = store->Update([](ReplicationState& s) {
    s.role = Role::kReplica;
    s.sync_pending = true;
  });
  fs::permissions(dir_, fs::perms::owner_all, fs::perm_options::replace);

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), utils::ErrorCode::kStorageWriteError);
  ReplicationState want;
  want.role = Role::kReplica;
  want.sync_pending = true;
  EXPECT_EQ(ReadState(), ExpectedFile(want));
  EXPECT_TRUE(store->exists());
  EXPECT_EQ(store->Get().role, Role::kReplica);
  EXPECT_TRUE(store->Get().sync_pending);
}

}  // namespace
}  // namespace nvecd::server::replication
