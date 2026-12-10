/**
 * @file wal_replication_test.cpp
 * @brief Durability tracking, replicated appends, reset, retention and pins of WriteAheadLog
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "../utils/private_directory.h"
#include "storage/wal.h"
#include "storage/wal_reader.h"

namespace nvecd::storage {
namespace {

namespace fs = std::filesystem;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

// Every record carries a 100-byte payload: 8 + 17 + 100 = 125 bytes on disk,
// so a 508-byte segment holds exactly four records.
constexpr uint32_t kPayloadSize = 100;
constexpr uint64_t kRecordBytes = 8 + kWalRecordHeaderSize + kPayloadSize;
constexpr uint64_t kRecordsPerSegment = 4;
constexpr uint64_t kSegmentBytes = kWalFileHeaderSize + kRecordsPerSegment * kRecordBytes;
constexpr uint32_t kQuietSyncIntervalMs = 60000;

std::vector<uint8_t> PayloadFor(uint64_t seq) {
  std::vector<uint8_t> payload(kPayloadSize);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>((seq * 31 + i) & 0xFFU);
  }
  return payload;
}

class WalReplicationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    test_dir_ = "/tmp/nvecd_wal_replication_test_" + std::to_string(::getpid());
    fs::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
  }

  void TearDown() override { fs::remove_all(test_dir_); }

  /// Batch sync with an interval long enough that only explicit fsync sites run.
  WriteAheadLog::Config QuietConfig(const std::string& dir, uint64_t max_file_size = 64ULL * 1024 * 1024) const {
    WriteAheadLog::Config config;
    config.dir = dir;
    config.max_file_size_bytes = max_file_size;
    config.sync_on_write = false;
    config.sync_interval_ms = kQuietSyncIntervalMs;
    return config;
  }

  static void AppendRecords(WriteAheadLog& wal, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
      const uint64_t seq = wal.CurrentSequence() + 1;
      const auto payload = PayloadFor(seq);
      auto appended = wal.Append(WalOpType::kEventAdd, payload.data(), kPayloadSize);
      ASSERT_TRUE(appended) << appended.error().to_string();
      ASSERT_EQ(*appended, seq);
    }
  }

  size_t SegmentCount(const std::string& dir) const {
    size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
      if (entry.path().filename().string().rfind("wal-", 0) == 0) {
        ++count;
      }
    }
    return count;
  }

  /// Opens a log with five full segments: [1-4] [5-8] [9-12] [13-16] [17-20], the last one active.
  void OpenFiveSegments(WriteAheadLog& wal) const {
    ASSERT_TRUE(wal.Open(QuietConfig(test_dir_, kSegmentBytes)));
    AppendRecords(wal, 5 * kRecordsPerSegment);
    ASSERT_EQ(SegmentCount(test_dir_), 5U);
  }

  /// Every sequence from `first` to 20 is retained and nothing before it is.
  static void ExpectRetainedFrom(const WriteAheadLog& wal, uint64_t first) {
    for (uint64_t seq = 1; seq <= 20; ++seq) {
      EXPECT_EQ(wal.IsRetained(seq), seq >= first) << "seq=" << seq;
    }
    std::vector<uint64_t> replayed;
    auto count = wal.Replay(first, [&](const WalRecord& record) {
      replayed.push_back(record.sequence);
      EXPECT_EQ(record.payload, PayloadFor(record.sequence));
    });
    ASSERT_TRUE(count) << count.error().to_string();
    ASSERT_EQ(replayed.size(), 20 - first + 1);
    for (size_t i = 0; i < replayed.size(); ++i) {
      EXPECT_EQ(replayed[i], first + i);
    }
  }

  std::string test_dir_;
};

// --- Durable sequence ---

TEST_F(WalReplicationTest, SyncNowMakesEveryWrittenRecordDurable) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  AppendRecords(wal, 3);
  EXPECT_EQ(wal.CurrentSequence(), 3U);
  EXPECT_EQ(wal.DurableSequence(), 0U);

  auto synced = wal.SyncNow();
  ASSERT_TRUE(synced) << synced.error().to_string();
  EXPECT_EQ(*synced, 3U);
  EXPECT_EQ(wal.DurableSequence(), 3U);
}

TEST_F(WalReplicationTest, SyncOnWriteAdvancesDurableWithEveryAppend) {
  WriteAheadLog wal;
  auto config = QuietConfig(test_dir_);
  config.sync_on_write = true;
  ASSERT_TRUE(wal.Open(config));
  for (uint64_t seq = 1; seq <= 5; ++seq) {
    AppendRecords(wal, 1);
    EXPECT_EQ(wal.DurableSequence(), seq);
  }
}

TEST_F(WalReplicationTest, ZeroSyncIntervalAdvancesDurableWithEveryAppend) {
  WriteAheadLog wal;
  auto config = QuietConfig(test_dir_);
  config.sync_interval_ms = 0;
  ASSERT_TRUE(wal.Open(config));
  AppendRecords(wal, 2);
  EXPECT_EQ(wal.DurableSequence(), 2U);
}

TEST_F(WalReplicationTest, RotationAdvancesDurableToTheClosedSegment) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_, kSegmentBytes)));
  AppendRecords(wal, kRecordsPerSegment);
  EXPECT_EQ(wal.DurableSequence(), 0U);
  AppendRecords(wal, 1);  // Rotates first, fsyncing records 1-4.
  EXPECT_EQ(wal.DurableSequence(), kRecordsPerSegment);
}

TEST_F(WalReplicationTest, PeriodicSyncAdvancesDurable) {
  WriteAheadLog wal;
  auto config = QuietConfig(test_dir_);
  config.sync_interval_ms = 5;
  ASSERT_TRUE(wal.Open(config));
  AppendRecords(wal, 4);
  EXPECT_TRUE(wal.WaitDurable(4, steady_clock::now() + std::chrono::seconds(10)));
  EXPECT_EQ(wal.DurableSequence(), 4U);
}

TEST_F(WalReplicationTest, CloseAdvancesDurable) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  AppendRecords(wal, 2);
  wal.Close();
  EXPECT_EQ(wal.DurableSequence(), 2U);
}

TEST_F(WalReplicationTest, OpenCountsRecordsOnDiskAndTheFloorAsDurable) {
  {
    WriteAheadLog wal;
    ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
    AppendRecords(wal, 3);
  }
  WriteAheadLog reopened;
  ASSERT_TRUE(reopened.Open(QuietConfig(test_dir_)));
  EXPECT_EQ(reopened.DurableSequence(), 3U);

  // A floor above every record on disk is a log/snapshot mismatch, so the floor
  // case starts from an empty directory.
  WriteAheadLog floored;
  ASSERT_TRUE(floored.Open(QuietConfig(test_dir_ + "/floored"), 7));
  EXPECT_EQ(floored.CurrentSequence(), 7U);
  EXPECT_EQ(floored.DurableSequence(), 7U);
}

TEST_F(WalReplicationTest, WaitDurableExpiresWithoutAnFsync) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  AppendRecords(wal, 1);
  EXPECT_FALSE(wal.WaitDurable(1, steady_clock::now() + milliseconds(50)));
  EXPECT_TRUE(wal.WaitDurable(0, steady_clock::now()));
}

TEST_F(WalReplicationTest, WaitDurableWakesOnSyncNow) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  AppendRecords(wal, 2);
  std::atomic<bool> result{false};
  std::thread waiter([&] { result = wal.WaitDurable(2, steady_clock::now() + std::chrono::seconds(30)); });
  std::this_thread::sleep_for(milliseconds(20));
  ASSERT_TRUE(wal.SyncNow());
  waiter.join();
  EXPECT_TRUE(result.load());
}

TEST_F(WalReplicationTest, WaitDurableReturnsWhenTheLogCloses) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  AppendRecords(wal, 1);
  std::atomic<bool> result{true};
  const auto started = steady_clock::now();
  std::thread waiter([&] { result = wal.WaitDurable(5, steady_clock::now() + std::chrono::seconds(30)); });
  std::this_thread::sleep_for(milliseconds(20));
  wal.Close();
  waiter.join();
  EXPECT_FALSE(result.load());
  EXPECT_LT(steady_clock::now() - started, std::chrono::seconds(10));
}

TEST_F(WalReplicationTest, SyncNowOnClosedLogFails) {
  WriteAheadLog wal;
  auto synced = wal.SyncNow();
  ASSERT_FALSE(synced);
  EXPECT_EQ(synced.error().code(), utils::ErrorCode::kWalNotOpen);
}

// --- Replicated append ---

TEST_F(WalReplicationTest, AppendReplicatedKeepsSequenceTimestampAndPayload) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_)));
  for (uint64_t seq = 1; seq <= 3; ++seq) {
    const auto payload = PayloadFor(seq);
    auto appended = wal.AppendReplicated(seq, 1000 + seq, WalOpType::kVecSet, payload.data(), payload.size());
    ASSERT_TRUE(appended) << appended.error().to_string();
  }
  EXPECT_EQ(wal.CurrentSequence(), 3U);

  std::vector<WalRecord> records;
  ASSERT_TRUE(wal.Replay(1, [&](const WalRecord& record) { records.push_back(record); }));
  ASSERT_EQ(records.size(), 3U);
  for (uint64_t i = 0; i < 3; ++i) {
    EXPECT_EQ(records[i].sequence, i + 1);
    EXPECT_EQ(records[i].timestamp_us, 1000 + i + 1);
    EXPECT_EQ(records[i].op, WalOpType::kVecSet);
    EXPECT_EQ(records[i].payload, PayloadFor(i + 1));
  }

  // A later client append continues the replicated numbering.
  AppendRecords(wal, 1);
  EXPECT_EQ(wal.CurrentSequence(), 4U);
}

TEST_F(WalReplicationTest, AppendReplicatedRejectsEverySequenceButTheNext) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(QuietConfig(test_dir_), 10));
  const auto payload = PayloadFor(1);
  for (uint64_t seq : {uint64_t{0}, uint64_t{1}, uint64_t{10}, uint64_t{12}, UINT64_MAX}) {
    auto appended = wal.AppendReplicated(seq, 1, WalOpType::kEventAdd, payload.data(), payload.size());
    ASSERT_FALSE(appended) << "seq=" << seq;
    EXPECT_EQ(appended.error().code(), utils::ErrorCode::kWalSequenceGap) << "seq=" << seq;
  }
  EXPECT_EQ(wal.CurrentSequence(), 10U);
  EXPECT_FALSE(wal.IsRetained(11));

  ASSERT_TRUE(wal.AppendReplicated(11, 1, WalOpType::kEventAdd, payload.data(), payload.size()));
  EXPECT_EQ(wal.CurrentSequence(), 11U);
}

TEST_F(WalReplicationTest, AppendReplicatedOnClosedLogFails) {
  WriteAheadLog wal;
  const auto payload = PayloadFor(1);
  auto appended = wal.AppendReplicated(1, 1, WalOpType::kEventAdd, payload.data(), payload.size());
  ASSERT_FALSE(appended);
  EXPECT_EQ(appended.error().code(), utils::ErrorCode::kWalNotOpen);
}

TEST_F(WalReplicationTest, ReplicatedLogIsByteIdenticalToTheSource) {
  const std::string primary_dir = test_dir_ + "/primary";
  const std::string replica_dir = test_dir_ + "/replica";
  WriteAheadLog primary;
  ASSERT_TRUE(primary.Open(QuietConfig(primary_dir, kSegmentBytes)));
  AppendRecords(primary, 10);

  auto source = WalReader::Open(primary, 1);
  ASSERT_TRUE(source) << source.error().to_string();
  std::vector<uint8_t> primary_raw;
  uint64_t first_seq = 0;
  auto read = source->ReadBatch(10, SIZE_MAX, &primary_raw, &first_seq);
  ASSERT_TRUE(read) << read.error().to_string();
  ASSERT_EQ(*read, 10U);

  WriteAheadLog replica;
  ASSERT_TRUE(replica.Open(QuietConfig(replica_dir, kSegmentBytes)));
  size_t offset = 0;
  while (offset < primary_raw.size()) {
    uint32_t length = 0;
    std::memcpy(&length, primary_raw.data() + offset, sizeof(length));
    const uint8_t* body = primary_raw.data() + offset + 8;
    uint64_t seq = 0;
    uint64_t timestamp = 0;
    std::memcpy(&seq, body, sizeof(seq));
    std::memcpy(&timestamp, body + 8, sizeof(timestamp));
    const auto op = static_cast<WalOpType>(body[16]);
    auto appended =
        replica.AppendReplicated(seq, timestamp, op, body + kWalRecordHeaderSize, length - kWalRecordHeaderSize);
    ASSERT_TRUE(appended) << appended.error().to_string();
    offset += 8 + length;
  }

  auto mirror = WalReader::Open(replica, 1);
  ASSERT_TRUE(mirror) << mirror.error().to_string();
  std::vector<uint8_t> replica_raw;
  ASSERT_TRUE(mirror->ReadBatch(10, SIZE_MAX, &replica_raw, &first_seq));
  EXPECT_EQ(replica_raw, primary_raw);
}

// --- Reset ---

TEST_F(WalReplicationTest, ResetDropsEverySegmentAndRestartsAfterTheFloor) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);

  ASSERT_TRUE(wal.Reset(100));
  EXPECT_EQ(wal.CurrentSequence(), 100U);
  EXPECT_EQ(wal.DurableSequence(), 100U);
  EXPECT_EQ(SegmentCount(test_dir_), 1U);
  for (uint64_t seq = 1; seq <= 20; ++seq) {
    EXPECT_FALSE(wal.IsRetained(seq)) << "seq=" << seq;
  }

  AppendRecords(wal, 2);
  EXPECT_EQ(wal.CurrentSequence(), 102U);
  wal.Close();

  // The caller binds the floor through a snapshot sidecar; reopening at it resumes the log.
  WriteAheadLog reopened;
  ASSERT_TRUE(reopened.Open(QuietConfig(test_dir_, kSegmentBytes), 100));
  EXPECT_EQ(reopened.CurrentSequence(), 102U);
  std::vector<uint64_t> replayed;
  ASSERT_TRUE(reopened.Replay(101, [&](const WalRecord& record) { replayed.push_back(record.sequence); }));
  EXPECT_EQ(replayed, (std::vector<uint64_t>{101, 102}));
}

TEST_F(WalReplicationTest, ResetToZeroRestartsAtOne) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  ASSERT_TRUE(wal.Reset(0));
  EXPECT_EQ(wal.CurrentSequence(), 0U);
  const auto payload = PayloadFor(1);
  ASSERT_TRUE(wal.AppendReplicated(1, 5, WalOpType::kEventAdd, payload.data(), payload.size()));
  EXPECT_EQ(wal.CurrentSequence(), 1U);
}

TEST_F(WalReplicationTest, ResetOnClosedLogFails) {
  WriteAheadLog wal;
  auto reset = wal.Reset(5);
  ASSERT_FALSE(reset);
  EXPECT_EQ(reset.error().code(), utils::ErrorCode::kWalNotOpen);
}

// --- Retention and pins ---

TEST_F(WalReplicationTest, IsRetainedFollowsTruncation) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  EXPECT_FALSE(wal.IsRetained(0));
  EXPECT_TRUE(wal.IsRetained(1));
  EXPECT_TRUE(wal.IsRetained(20));
  EXPECT_FALSE(wal.IsRetained(21));

  ASSERT_TRUE(wal.Truncate(8));
  EXPECT_FALSE(wal.IsRetained(8));
  EXPECT_TRUE(wal.IsRetained(9));
}

TEST_F(WalReplicationTest, WithoutRetentionTruncateKeepsOnlyTheActiveSegment) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  ASSERT_TRUE(wal.Truncate(20));
  EXPECT_EQ(SegmentCount(test_dir_), 1U);
  ExpectRetainedFrom(wal, 17);
}

TEST_F(WalReplicationTest, RetentionAndPinsBoundTruncation) {
  constexpr uint64_t kNoPin = 0;
  constexpr uint64_t kAllBytes = 1ULL << 30;
  struct Row {
    uint64_t up_to;
    uint64_t retain_bytes;
    uint64_t pin;  // kNoPin = none
    uint64_t first_retained;
  };
  // Segments [1-4] [5-8] [9-12] [13-16] [17-20], the last one active. A segment
  // goes only when it ends at or below up_to and before the pin, and the newest
  // such segments stay while they fit the retention budget whole.
  const std::vector<Row> rows = {
      {20, 0, 3, 1},
      {12, 0, 10, 9},
      {20, kSegmentBytes * 3 / 2, kNoPin, 13},
      {0, 0, 21, 1},
      {6, 0, kNoPin, 5},
      {0, kAllBytes, 10, 1},
      {0, kSegmentBytes, 3, 1},
      {6, kSegmentBytes * 3 / 2, 10, 1},
      {12, kAllBytes, kNoPin, 1},
      {20, kSegmentBytes, 10, 5},
      {0, kSegmentBytes * 3 / 2, kNoPin, 1},
      {20, kAllBytes, 21, 1},
      {6, kSegmentBytes, kNoPin, 1},
      {6, kAllBytes, 3, 1},
      {12, 0, 3, 1},
      {12, kSegmentBytes * 3 / 2, 3, 1},
      {20, kSegmentBytes * 3 / 2, 21, 13},
      {12, kSegmentBytes, 21, 9},
      {6, kAllBytes, 21, 1},
  };
  for (size_t index = 0; index < rows.size(); ++index) {
    const Row& row = rows[index];
    SCOPED_TRACE("row " + std::to_string(index));
    fs::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);

    WriteAheadLog wal;
    OpenFiveSegments(wal);
    wal.SetRetainBytes(row.retain_bytes);
    EXPECT_EQ(wal.RetainBytes(), row.retain_bytes);
    if (row.pin != kNoPin) {
      wal.Pin(row.pin);
    }
    ASSERT_TRUE(wal.Truncate(row.up_to));
    EXPECT_EQ(SegmentCount(test_dir_), 5 - (row.first_retained - 1) / kRecordsPerSegment);
    ExpectRetainedFrom(wal, row.first_retained);
  }
}

TEST_F(WalReplicationTest, PinnedBytesCountsSegmentsFromThePin) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  const auto from_first = wal.Pin(1);
  const auto from_middle = wal.Pin(10);
  const auto at_tail = wal.Pin(21);
  EXPECT_EQ(wal.PinnedBytes(from_first), 5 * kSegmentBytes);
  EXPECT_EQ(wal.PinnedBytes(from_middle), 3 * kSegmentBytes);
  EXPECT_EQ(wal.PinnedBytes(at_tail), kSegmentBytes);

  wal.AdvancePin(from_first, 13);
  EXPECT_EQ(wal.PinnedBytes(from_first), 2 * kSegmentBytes);

  wal.Unpin(from_middle);
  EXPECT_EQ(wal.PinnedBytes(from_middle), 0U);
  EXPECT_EQ(wal.PinnedBytes(9999), 0U);
}

TEST_F(WalReplicationTest, MovingAndRemovingPinsReleasesSegments) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  const auto pin = wal.Pin(1);
  ASSERT_TRUE(wal.Truncate(20));
  ExpectRetainedFrom(wal, 1);

  wal.AdvancePin(pin, 13);
  ASSERT_TRUE(wal.Truncate(20));
  ExpectRetainedFrom(wal, 13);

  wal.Unpin(pin);
  ASSERT_TRUE(wal.Truncate(20));
  ExpectRetainedFrom(wal, 17);
}

TEST_F(WalReplicationTest, TheOldestPinGoverns) {
  WriteAheadLog wal;
  OpenFiveSegments(wal);
  wal.Pin(14);
  const auto older = wal.Pin(6);
  ASSERT_TRUE(wal.Truncate(20));
  ExpectRetainedFrom(wal, 5);
  wal.Unpin(older);
  ASSERT_TRUE(wal.Truncate(20));
  ExpectRetainedFrom(wal, 13);
}

}  // namespace
}  // namespace nvecd::storage
