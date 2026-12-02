/**
 * @file wal_reader.cpp
 * @brief Tailing reader over a WriteAheadLog's segment files
 */

#include "storage/wal_reader.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include "storage/fd_io.h"

namespace nvecd::storage {

namespace {

Error SequenceGap(uint64_t seq) {
  return utils::MakeError(utils::ErrorCode::kWalSequenceGap,
                          "WAL sequence " + std::to_string(seq) + " is no longer retained");
}

}  // namespace

Expected<WalReader, Error> WalReader::Open(const WriteAheadLog& wal, uint64_t from_seq) {
  WalReader reader(&wal, from_seq);
  auto opened = reader.OpenSegmentForNext();
  if (!opened) {
    return utils::MakeUnexpected(opened.error());
  }
  return reader;
}

WalReader::WalReader(WalReader&& other) noexcept
    : wal_(other.wal_),
      next_seq_(other.next_seq_),
      fd_(std::exchange(other.fd_, -1)),
      file_number_(other.file_number_),
      path_(std::move(other.path_)),
      offset_(other.offset_),
      previous_sequence_(other.previous_sequence_) {}

WalReader& WalReader::operator=(WalReader&& other) noexcept {
  if (this != &other) {
    CloseSegment();
    wal_ = other.wal_;
    next_seq_ = other.next_seq_;
    fd_ = std::exchange(other.fd_, -1);
    file_number_ = other.file_number_;
    path_ = std::move(other.path_);
    offset_ = other.offset_;
    previous_sequence_ = other.previous_sequence_;
  }
  return *this;
}

WalReader::~WalReader() {
  CloseSegment();
}

void WalReader::CloseSegment() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Expected<void, Error> WalReader::OpenSegmentForNext() {
  auto location = wal_->LocateSegment(next_seq_);
  if (!location) {
    return utils::MakeUnexpected(SequenceGap(next_seq_));
  }
  off_t file_size = 0;
  auto opened = wal_detail::OpenSegment(location->path, O_RDONLY, &file_size);
  if (!opened) {
    return utils::MakeUnexpected(opened.error());
  }
  auto header = wal_detail::ValidateSegmentHeader(*opened, location->path);
  if (!header) {
    ::close(*opened);
    return utils::MakeUnexpected(header.error());
  }
  fd_ = *opened;
  file_number_ = location->file_number;
  path_ = location->path;
  offset_ = kWalFileHeaderSize;
  return {};
}

Expected<uint32_t, Error> WalReader::ReadBatch(uint64_t up_to_seq, size_t max_bytes, std::vector<uint8_t>* raw,
                                               uint64_t* first_seq) {
  raw->clear();
  *first_seq = next_seq_;
  uint32_t count = 0;

  while (next_seq_ <= up_to_seq) {
    if (fd_ < 0) {
      auto opened = OpenSegmentForNext();
      if (!opened) {
        return utils::MakeUnexpected(opened.error());
      }
    }
    // The active segment grows while it is read, so its size is taken afresh.
    struct stat info {};
    if (::fstat(fd_, &info) != 0 || ::lseek(fd_, offset_, SEEK_SET) != offset_) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kWalReadError,
                           "Failed to position WAL reader: " + std::string(std::strerror(errno)), path_));
    }

    wal_detail::SegmentRecord record;
    const auto previous = previous_sequence_;
    auto next = wal_detail::ReadNextRecord(fd_, info.st_size, path_, previous_sequence_, record);
    if (!next) {
      return utils::MakeUnexpected(next.error());
    }
    if (*next == wal_detail::NextRecord::kTornHeader || *next == wal_detail::NextRecord::kTornBody) {
      break;  // Still being written.
    }
    if (*next == wal_detail::NextRecord::kEnd) {
      // The segment is finished once the log places next_seq_ in a later one.
      auto location = wal_->LocateSegment(next_seq_);
      if (!location) {
        return utils::MakeUnexpected(SequenceGap(next_seq_));
      }
      if (location->file_number == file_number_) {
        break;
      }
      CloseSegment();
      continue;
    }

    if (record.sequence < next_seq_) {
      offset_ = record.end_offset;  // Positioning inside the first segment.
      continue;
    }
    if (record.sequence != next_seq_) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kWalCorrupted,
          "WAL reader expected sequence " + std::to_string(next_seq_) + ", found " + std::to_string(record.sequence),
          path_));
    }
    const size_t record_bytes = wal_detail::kRecordFrameSize + record.body.size();
    if (count > 0 && raw->size() + record_bytes > max_bytes) {
      previous_sequence_ = previous;
      break;
    }

    const size_t start = raw->size();
    raw->resize(start + record_bytes);
    fd_io::WriteU32(raw->data() + start, static_cast<uint32_t>(record.body.size()));
    fd_io::WriteU32(raw->data() + start + 4, record.crc32);
    std::memcpy(raw->data() + start + wal_detail::kRecordFrameSize, record.body.data(), record.body.size());

    offset_ = record.end_offset;
    ++next_seq_;
    ++count;
  }

  return count;
}

}  // namespace nvecd::storage
