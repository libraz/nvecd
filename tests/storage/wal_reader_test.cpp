/**
 * @file wal_reader_test.cpp
 * @brief Tests for WalReader: tailing, segment boundaries, batching and gaps
 */

#include "storage/wal_reader.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "../utils/private_directory.h"
#include "storage/wal.h"

namespace nvecd::storage {
namespace {

namespace fs = std::filesystem;

// 100-byte payloads make every record 125 bytes on disk; a 508-byte segment holds four.
constexpr uint32_t kPayloadSize = 100;
constexpr size_t kRecordBytes = 8 + kWalRecordHeaderSize + kPayloadSize;
constexpr uint64_t kRecordsPerSegment = 4;
constexpr uint64_t kSegmentBytes = kWalFileHeaderSize + kRecordsPerSegment * kRecordBytes;

std::vector<uint8_t> PayloadFor(uint64_t seq) {
  std::vector<uint8_t> payload(kPayloadSize);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>((seq * 17 + i) & 0xFFU);
  }
  return payload;
}

struct ParsedRecord {
  uint64_t sequence = 0;
  WalOpType op = WalOpType::kVecSet;
  std::vector<uint8_t> payload;
};

/// Splits concatenated on-disk records, checking each frame's length and position.
std::vector<ParsedRecord> ParseRaw(const std::vector<uint8_t>& raw) {
  std::vector<ParsedRecord> records;
  size_t offset = 0;
  while (offset < raw.size()) {
    EXPECT_LE(offset + 8, raw.size());
    uint32_t length = 0;
    std::memcpy(&length, raw.data() + offset, sizeof(length));
    EXPECT_LE(offset + 8 + length, raw.size());
    ParsedRecord record;
    std::memcpy(&record.sequence, raw.data() + offset + 8, sizeof(record.sequence));
    record.op = static_cast<WalOpType>(raw[offset + 8 + 16]);
    record.payload.assign(raw.begin() + static_cast<std::ptrdiff_t>(offset + 8 + kWalRecordHeaderSize),
                          raw.begin() + static_cast<std::ptrdiff_t>(offset + 8 + length));
    records.push_back(std::move(record));
    offset += 8 + length;
  }
  return records;
}

class WalReaderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    test_dir_ = "/tmp/nvecd_wal_reader_test_" + std::to_string(::getpid());
    fs::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
  }

  void TearDown() override { fs::remove_all(test_dir_); }

  WriteAheadLog::Config MakeConfig(uint64_t max_file_size = kSegmentBytes) const {
    WriteAheadLog::Config config;
    config.dir = test_dir_;
    config.max_file_size_bytes = max_file_size;
    config.sync_on_write = true;
    return config;
  }

  static void AppendRecords(WriteAheadLog& wal, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
      const uint64_t seq = wal.CurrentSequence() + 1;
      const auto payload = PayloadFor(seq);
      ASSERT_TRUE(wal.Append(WalOpType::kMetaSet, payload.data(), kPayloadSize));
    }
  }

  /// Every segment file's bytes after its 8-byte header, in segment order.
  std::vector<uint8_t> SegmentBodies() const {
    std::vector<std::string> paths;
    for (const auto& entry : fs::directory_iterator(test_dir_)) {
      paths.push_back(entry.path().string());
    }
    std::sort(paths.begin(), paths.end());
    std::vector<uint8_t> bytes;
    for (const auto& path : paths) {
      std::ifstream file(path, std::ios::binary);
      std::vector<uint8_t> content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      bytes.insert(bytes.end(), content.begin() + kWalFileHeaderSize, content.end());
    }
    return bytes;
  }

  /// Every record in `records` is the expected one, numbered from `first`.
  static void ExpectRecords(const std::vector<ParsedRecord>& records, uint64_t first) {
    for (size_t i = 0; i < records.size(); ++i) {
      EXPECT_EQ(records[i].sequence, first + i);
      EXPECT_EQ(records[i].op, WalOpType::kMetaSet);
      EXPECT_EQ(records[i].payload, PayloadFor(first + i));
    }
  }

  std::string test_dir_;
};

TEST_F(WalReaderTest, ReadsEveryRecordAcrossSegmentsAsOnDiskBytes) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 18);

  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader) << reader.error().to_string();
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(18, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count) << count.error().to_string();
  EXPECT_EQ(*count, 18U);
  EXPECT_EQ(first_seq, 1U);
  EXPECT_EQ(raw, SegmentBodies());
  const auto records = ParseRaw(raw);
  ASSERT_EQ(records.size(), 18U);
  ExpectRecords(records, 1);
}

TEST_F(WalReaderTest, StartsInsideASegment) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 12);

  auto reader = WalReader::Open(wal, 6);
  ASSERT_TRUE(reader);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(12, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 7U);
  EXPECT_EQ(first_seq, 6U);
  const auto records = ParseRaw(raw);
  ASSERT_EQ(records.size(), 7U);
  ExpectRecords(records, 6);
}

TEST_F(WalReaderTest, UpToSequenceBoundsEachBatch) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 10);

  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(5, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 5U);
  ExpectRecords(ParseRaw(raw), 1);

  count = reader->ReadBatch(5, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0U);
  EXPECT_TRUE(raw.empty());
  EXPECT_EQ(first_seq, 6U);

  count = reader->ReadBatch(10, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 5U);
  EXPECT_EQ(first_seq, 6U);
  ExpectRecords(ParseRaw(raw), 6);
}

TEST_F(WalReaderTest, MaxBytesSplitsBatchesButAlwaysReturnsOneRecord) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 9);

  for (const size_t max_bytes : {size_t{1}, kRecordBytes, 2 * kRecordBytes, 2 * kRecordBytes + 1}) {
    SCOPED_TRACE("max_bytes=" + std::to_string(max_bytes));
    const uint64_t per_batch = std::max<uint64_t>(1, max_bytes / kRecordBytes);
    auto reader = WalReader::Open(wal, 1);
    ASSERT_TRUE(reader);
    uint64_t next = 1;
    while (next <= 9) {
      std::vector<uint8_t> raw;
      uint64_t first_seq = 0;
      auto count = reader->ReadBatch(9, max_bytes, &raw, &first_seq);
      ASSERT_TRUE(count);
      ASSERT_EQ(*count, std::min<uint64_t>(per_batch, 9 - next + 1));
      EXPECT_EQ(first_seq, next);
      EXPECT_EQ(raw.size(), *count * kRecordBytes);
      ExpectRecords(ParseRaw(raw), next);
      next += *count;
    }
  }
}

TEST_F(WalReaderTest, OpenAtTheNextSequenceWaitsForIt) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 4);  // Fills the first segment exactly.

  auto reader = WalReader::Open(wal, 5);
  ASSERT_TRUE(reader) << reader.error().to_string();
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(UINT64_MAX, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0U);

  AppendRecords(wal, 3);  // Rotates into a new segment.
  count = reader->ReadBatch(UINT64_MAX, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count) << count.error().to_string();
  EXPECT_EQ(*count, 3U);
  EXPECT_EQ(first_seq, 5U);
  ExpectRecords(ParseRaw(raw), 5);
}

TEST_F(WalReaderTest, EmptyLogAboveAFloorIsReadableFromTheFloor) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig(), 40));
  auto reader = WalReader::Open(wal, 41);
  ASSERT_TRUE(reader) << reader.error().to_string();
  AppendRecords(wal, 2);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(UINT64_MAX, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 2U);
  ExpectRecords(ParseRaw(raw), 41);
}

TEST_F(WalReaderTest, OpenRejectsSequencesThatAreNotOnDisk) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 20);
  ASSERT_TRUE(wal.Truncate(12));  // Leaves [13-16] [17-20].

  for (const uint64_t seq : {uint64_t{0}, uint64_t{1}, uint64_t{12}, uint64_t{22}, UINT64_MAX}) {
    auto reader = WalReader::Open(wal, seq);
    ASSERT_FALSE(reader) << "seq=" << seq;
    EXPECT_EQ(reader.error().code(), utils::ErrorCode::kWalSequenceGap) << "seq=" << seq;
  }
  for (const uint64_t seq : {uint64_t{13}, uint64_t{20}, uint64_t{21}}) {
    EXPECT_TRUE(WalReader::Open(wal, seq)) << "seq=" << seq;
  }
}

TEST_F(WalReaderTest, TruncationUnderAnUnpinnedReaderIsAGap) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 20);

  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  ASSERT_TRUE(reader->ReadBatch(2, SIZE_MAX, &raw, &first_seq));
  ASSERT_TRUE(wal.Truncate(16));

  // The open segment still yields its remaining records; the next one is gone.
  auto count = reader->ReadBatch(20, SIZE_MAX, &raw, &first_seq);
  ASSERT_FALSE(count);
  EXPECT_EQ(count.error().code(), utils::ErrorCode::kWalSequenceGap);
}

TEST_F(WalReaderTest, PinnedReaderSurvivesTruncation) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 20);
  const auto pin = wal.Pin(1);
  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader);
  ASSERT_TRUE(wal.Truncate(16));

  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(20, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count) << count.error().to_string();
  EXPECT_EQ(*count, 20U);
  ExpectRecords(ParseRaw(raw), 1);
  wal.Unpin(pin);
}

TEST_F(WalReaderTest, IncompleteTailReadsAsNotYet) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig(64ULL * 1024 * 1024)));
  AppendRecords(wal, 3);

  // A frame header promising a body that is not there yet.
  const std::string active = test_dir_ + "/wal-000001.log";
  const int fd = ::open(active.c_str(), O_WRONLY | O_APPEND);
  ASSERT_GE(fd, 0);
  const uint8_t partial[12] = {200, 0, 0, 0, 1, 2, 3, 4, 9, 9, 9, 9};
  ASSERT_EQ(::write(fd, partial, sizeof(partial)), static_cast<ssize_t>(sizeof(partial)));
  ::close(fd);

  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  auto count = reader->ReadBatch(UINT64_MAX, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count) << count.error().to_string();
  EXPECT_EQ(*count, 3U);
  ExpectRecords(ParseRaw(raw), 1);

  count = reader->ReadBatch(UINT64_MAX, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0U);
}

TEST_F(WalReaderTest, MovedReaderKeepsItsPosition) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 6);
  auto opened = WalReader::Open(wal, 1);
  ASSERT_TRUE(opened);
  WalReader reader = std::move(*opened);
  std::vector<uint8_t> raw;
  uint64_t first_seq = 0;
  ASSERT_TRUE(reader.ReadBatch(3, SIZE_MAX, &raw, &first_seq));

  WalReader assigned = std::move(reader);
  auto count = assigned.ReadBatch(6, SIZE_MAX, &raw, &first_seq);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 3U);
  EXPECT_EQ(first_seq, 4U);
  ExpectRecords(ParseRaw(raw), 4);
}

TEST_F(WalReaderTest, TailsConcurrentAppendsWithoutLosingOrRepeatingRecords) {
  constexpr uint64_t kTotal = 600;
  WriteAheadLog wal;
  auto config = MakeConfig();
  config.sync_on_write = false;
  config.sync_interval_ms = 1;
  ASSERT_TRUE(wal.Open(config));
  const auto pin = wal.Pin(1);

  auto reader = WalReader::Open(wal, 1);
  ASSERT_TRUE(reader);

  std::thread writer([&] { AppendRecords(wal, kTotal); });

  std::vector<ParsedRecord> received;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (received.size() < kTotal && std::chrono::steady_clock::now() < deadline) {
    std::vector<uint8_t> raw;
    uint64_t first_seq = 0;
    auto count = reader->ReadBatch(wal.DurableSequence(), 3 * kRecordBytes, &raw, &first_seq);
    ASSERT_TRUE(count) << count.error().to_string();
    if (*count == 0) {
      std::this_thread::yield();
      continue;
    }
    EXPECT_EQ(first_seq, received.size() + 1);
    auto batch = ParseRaw(raw);
    ASSERT_EQ(batch.size(), *count);
    received.insert(received.end(), batch.begin(), batch.end());
  }
  writer.join();
  wal.Unpin(pin);

  ASSERT_EQ(received.size(), kTotal);
  ExpectRecords(received, 1);
}

}  // namespace
}  // namespace nvecd::storage
