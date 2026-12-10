/**
 * @file wal_record_corruption_test.cpp
 * @brief Recovery (Open) and Replay must report the same error code for the same damaged record
 */

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../utils/private_directory.h"
#include "storage/wal.h"

namespace nvecd::storage {
namespace {

namespace fs = std::filesystem;

constexpr off_t kRecordFrameBytes = 8;  // length(4) + crc32(4)

bool PatchBytes(const std::string& path, off_t offset, const void* data, size_t size) {
  const int fd = ::open(path.c_str(), O_WRONLY);
  if (fd < 0) {
    return false;
  }
  const bool written = ::pwrite(fd, data, size, offset) == static_cast<ssize_t>(size);
  return ::close(fd) == 0 && written;
}

/// Rewrite the sequence of the first record in a segment and refresh its CRC32.
bool RewriteFirstSequence(const std::string& path, uint64_t sequence) {
  const int fd = ::open(path.c_str(), O_RDWR);
  if (fd < 0) {
    return false;
  }
  uint8_t frame[kRecordFrameBytes]{};
  bool ok = ::pread(fd, frame, sizeof(frame), kWalFileHeaderSize) == static_cast<ssize_t>(sizeof(frame));
  uint32_t body_length = 0;
  std::memcpy(&body_length, frame, sizeof(body_length));
  std::vector<uint8_t> body(body_length);
  ok = ok && ::pread(fd, body.data(), body.size(), kWalFileHeaderSize + kRecordFrameBytes) ==
                 static_cast<ssize_t>(body.size());
  if (ok) {
    std::memcpy(body.data(), &sequence, sizeof(sequence));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto crc = static_cast<uint32_t>(crc32(0L, reinterpret_cast<const Bytef*>(body.data()), body.size()));
    std::memcpy(frame + sizeof(uint32_t), &crc, sizeof(crc));
    ok = ::pwrite(fd, body.data(), body.size(), kWalFileHeaderSize + kRecordFrameBytes) ==
             static_cast<ssize_t>(body.size()) &&
         ::pwrite(fd, frame, sizeof(frame), kWalFileHeaderSize) == static_cast<ssize_t>(sizeof(frame));
  }
  return ::close(fd) == 0 && ok;
}

class WalRecordCorruptionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    test_dir_ = "/tmp/nvecd_wal_record_corruption_test_" + std::to_string(::getpid());
    fs::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
  }

  void TearDown() override { fs::remove_all(test_dir_); }

  WriteAheadLog::Config MakeConfig(uint64_t max_file_size = 64 * 1024 * 1024) const {
    WriteAheadLog::Config config;
    config.dir = test_dir_;
    config.max_file_size_bytes = max_file_size;
    config.sync_on_write = true;
    return config;
  }

  std::string Segment(int number) const {
    char name[32];
    std::snprintf(name, sizeof(name), "/wal-%06d.log", number);
    return test_dir_ + name;
  }

  /// Error code Replay reports on an open log, then the code a fresh Open reports on the same files.
  void ExpectSameCode(WriteAheadLog& wal, utils::ErrorCode expected) {
    const auto replayed = wal.Replay(0, [](const WalRecord&) {});
    ASSERT_FALSE(replayed.has_value());
    EXPECT_EQ(replayed.error().code(), expected) << "Replay: " << replayed.error().message();
    wal.Close();

    WriteAheadLog recovered;
    const auto opened = recovered.Open(MakeConfig());
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), expected) << "Open: " << opened.error().message();
  }

  void AppendRecords(WriteAheadLog& wal, int count) {
    const std::string payload = "payload";
    for (int i = 0; i < count; ++i) {
      ASSERT_TRUE(wal.Append(WalOpType::kEventAdd, payload.data(), static_cast<uint32_t>(payload.size())));
    }
  }

  std::string test_dir_;
};

TEST_F(WalRecordCorruptionTest, InvalidRecordLengthIsReportedAlike) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 1);
  const uint32_t bogus_length = kMaxWalRecordBodySize + 1;
  ASSERT_TRUE(PatchBytes(Segment(1), kWalFileHeaderSize, &bogus_length, sizeof(bogus_length)));

  ExpectSameCode(wal, utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalRecordCorruptionTest, SequenceZeroIsReportedAlike) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 1);
  ASSERT_TRUE(RewriteFirstSequence(Segment(1), 0));

  ExpectSameCode(wal, utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalRecordCorruptionTest, SequenceGapAcrossSegmentsIsReportedAlike) {
  WriteAheadLog wal;
  // A tiny segment limit puts each record in its own segment.
  ASSERT_TRUE(wal.Open(MakeConfig(/*max_file_size=*/1)));
  AppendRecords(wal, 2);
  ASSERT_TRUE(fs::exists(Segment(2)));
  ASSERT_TRUE(RewriteFirstSequence(Segment(2), 9));

  ExpectSameCode(wal, utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalRecordCorruptionTest, TornBodyInOlderSegmentIsReportedAlike) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig(/*max_file_size=*/1)));
  AppendRecords(wal, 2);
  ASSERT_TRUE(fs::exists(Segment(2)));
  fs::resize_file(Segment(1), fs::file_size(Segment(1)) - 1);

  ExpectSameCode(wal, utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalRecordCorruptionTest, ChecksumMismatchIsReportedAlike) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  AppendRecords(wal, 1);
  const uint8_t flipped = 0xFF;
  ASSERT_TRUE(PatchBytes(Segment(1), kWalFileHeaderSize + kRecordFrameBytes + kWalRecordHeaderSize, &flipped, 1));

  ExpectSameCode(wal, utils::ErrorCode::kWalCRCMismatch);
}

/// Segment bytes after the file header: the framed records exactly as Append wrote them.
std::vector<uint8_t> RecordBytes(const std::string& path) {
  std::vector<uint8_t> bytes;
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return bytes;
  }
  const auto size = static_cast<size_t>(fs::file_size(path)) - kWalFileHeaderSize;
  bytes.resize(size);
  if (::pread(fd, bytes.data(), size, kWalFileHeaderSize) != static_cast<ssize_t>(size)) {
    bytes.clear();
  }
  ::close(fd);
  return bytes;
}

utils::ErrorCode DecodeError(const std::vector<uint8_t>& bytes, size_t size) {
  wal_detail::SegmentRecord record;
  const auto decoded = wal_detail::DecodeRecordAt(bytes.data(), size, record);
  EXPECT_FALSE(decoded.has_value());
  return decoded ? utils::ErrorCode::kSuccess : decoded.error().code();
}

class WalDecodeRecordAtTest : public WalRecordCorruptionTest {
 protected:
  /// Appends one record to an empty log and stores its framed bytes in @p bytes; callers wrap it in
  /// ASSERT_NO_FATAL_FAILURE so a refused log stops the test before the bytes are indexed.
  void OneRecord(std::vector<uint8_t>& bytes) {
    fs::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
    WriteAheadLog wal;
    auto opened = wal.Open(MakeConfig());
    ASSERT_TRUE(opened) << opened.error().message();
    AppendRecords(wal, 1);
    wal.Close();
    bytes = RecordBytes(Segment(1));
    ASSERT_GT(bytes.size(), kRecordFrameBytes + kWalRecordHeaderSize);
  }
};

TEST_F(WalDecodeRecordAtTest, MatchesReadNextRecordAndConsumesInSequence) {
  WriteAheadLog wal;
  ASSERT_TRUE(wal.Open(MakeConfig()));
  const std::string first = "first payload";
  const std::string second = "second, longer payload";
  ASSERT_TRUE(wal.Append(WalOpType::kVecSet, first.data(), static_cast<uint32_t>(first.size())));
  ASSERT_TRUE(wal.Append(WalOpType::kEventAdd, second.data(), static_cast<uint32_t>(second.size())));
  wal.Close();

  const std::vector<uint8_t> bytes = RecordBytes(Segment(1));
  ASSERT_FALSE(bytes.empty());

  off_t file_size = 0;
  auto fd = wal_detail::OpenSegment(Segment(1), O_RDONLY, &file_size);
  ASSERT_TRUE(fd);
  ASSERT_TRUE(wal_detail::ValidateSegmentHeader(*fd, Segment(1)));
  std::optional<uint64_t> previous;

  size_t offset = 0;
  for (int i = 0; i < 2; ++i) {
    wal_detail::SegmentRecord from_fd;
    auto next = wal_detail::ReadNextRecord(*fd, file_size, Segment(1), previous, from_fd);
    ASSERT_TRUE(next);
    ASSERT_EQ(*next, wal_detail::NextRecord::kRecord);

    wal_detail::SegmentRecord from_buffer;
    auto consumed = wal_detail::DecodeRecordAt(bytes.data() + offset, bytes.size() - offset, from_buffer);
    ASSERT_TRUE(consumed) << consumed.error().message();
    EXPECT_EQ(from_buffer.sequence, from_fd.sequence);
    EXPECT_EQ(from_buffer.timestamp_us, from_fd.timestamp_us);
    EXPECT_EQ(from_buffer.op, from_fd.op);
    EXPECT_EQ(from_buffer.body, from_fd.body);
    EXPECT_EQ(from_buffer.crc32, from_fd.crc32);
    EXPECT_EQ(from_buffer.end_offset, static_cast<off_t>(*consumed));
    offset += *consumed;
    EXPECT_EQ(static_cast<off_t>(kWalFileHeaderSize + offset), from_fd.end_offset);
  }
  ::close(*fd);
  EXPECT_EQ(offset, bytes.size());
}

TEST_F(WalDecodeRecordAtTest, TruncatedHeaderIsCorruption) {
  std::vector<uint8_t> bytes;
  ASSERT_NO_FATAL_FAILURE(OneRecord(bytes));
  EXPECT_EQ(DecodeError(bytes, 0), utils::ErrorCode::kWalCorrupted);
  EXPECT_EQ(DecodeError(bytes, kRecordFrameBytes - 1), utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalDecodeRecordAtTest, TruncatedBodyIsCorruption) {
  std::vector<uint8_t> bytes;
  ASSERT_NO_FATAL_FAILURE(OneRecord(bytes));
  EXPECT_EQ(DecodeError(bytes, kRecordFrameBytes), utils::ErrorCode::kWalCorrupted);
  EXPECT_EQ(DecodeError(bytes, bytes.size() - 1), utils::ErrorCode::kWalCorrupted);
}

TEST_F(WalDecodeRecordAtTest, LengthOutsideBoundsIsCorruption) {
  for (const uint32_t length : {uint32_t{0}, kWalRecordHeaderSize - 1, kMaxWalRecordBodySize + 1}) {
    std::vector<uint8_t> bytes;
    ASSERT_NO_FATAL_FAILURE(OneRecord(bytes));
    std::memcpy(bytes.data(), &length, sizeof(length));
    EXPECT_EQ(DecodeError(bytes, bytes.size()), utils::ErrorCode::kWalCorrupted) << "length " << length;
  }
}

TEST_F(WalDecodeRecordAtTest, ChecksumMismatchIsReported) {
  std::vector<uint8_t> body_flipped;
  ASSERT_NO_FATAL_FAILURE(OneRecord(body_flipped));
  body_flipped[kRecordFrameBytes + kWalRecordHeaderSize] ^= 0xFFU;
  EXPECT_EQ(DecodeError(body_flipped, body_flipped.size()), utils::ErrorCode::kWalCRCMismatch);

  std::vector<uint8_t> crc_flipped;
  ASSERT_NO_FATAL_FAILURE(OneRecord(crc_flipped));
  crc_flipped[sizeof(uint32_t)] ^= 0x01U;
  EXPECT_EQ(DecodeError(crc_flipped, crc_flipped.size()), utils::ErrorCode::kWalCRCMismatch);
}

TEST_F(WalDecodeRecordAtTest, SequenceZeroIsCorruption) {
  std::vector<uint8_t> bytes;
  ASSERT_NO_FATAL_FAILURE(OneRecord(bytes));
  const uint64_t zero = 0;
  std::memcpy(bytes.data() + kRecordFrameBytes, &zero, sizeof(zero));
  uint32_t body_length = 0;
  std::memcpy(&body_length, bytes.data(), sizeof(body_length));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto crc =
      static_cast<uint32_t>(crc32(0L, reinterpret_cast<const Bytef*>(bytes.data() + kRecordFrameBytes), body_length));
  std::memcpy(bytes.data() + sizeof(uint32_t), &crc, sizeof(crc));
  EXPECT_EQ(DecodeError(bytes, bytes.size()), utils::ErrorCode::kWalCorrupted);
}

}  // namespace
}  // namespace nvecd::storage
