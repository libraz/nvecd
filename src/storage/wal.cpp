/**
 * @file wal.cpp
 * @brief Lightweight Write-Ahead Log implementation
 */

#include "storage/wal.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>

#include "storage/fd_io.h"
#include "storage/snapshot_format_v1.h"
#include "utils/path_utils.h"
#include "utils/structured_log.h"

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
constexpr int kWalNoFollowFlag = 0;
constexpr bool kWalNeedsPathIdentityCheck = true;
#else
constexpr int kWalNoFollowFlag = O_NOFOLLOW;
constexpr bool kWalNeedsPathIdentityCheck = false;
#endif

namespace nvecd::storage {

namespace {

/// Get current time in microseconds
uint64_t NowMicros() {
  auto now = std::chrono::system_clock::now();
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
}

/// WAL segment file name parts: "wal-NNNNNN.log".
constexpr std::string_view kSegmentPrefix = "wal-";
constexpr std::string_view kSegmentSuffix = ".log";

/// Number of digits in a WAL segment file name.
constexpr int kFileNumberDigits = 6;

/// Highest segment number that still fits kFileNumberDigits. A larger number
/// would widen the file name, and the reader matches a fixed-width name only,
/// so such a segment would be invisible to recovery and to truncation.
constexpr uint32_t kMaxFileNumber = 999999;

/// Length of a WAL segment file name: prefix + digits + suffix.
constexpr size_t kFileNameLength = kSegmentPrefix.size() + kFileNumberDigits + kSegmentSuffix.size();

/// A torn tail is repairable only on the newest segment: cut it off and make the cut durable.
Expected<void, Error> RepairTornTail(bool latest_segment, int fd, off_t length, const std::string& path,
                                     const char* what) {
  const std::string message = std::string(what) + " in segment: " + path;
  if (!latest_segment) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalCorrupted, message));
  }
  if (::ftruncate(fd, length) != 0 || ::fsync(fd) != 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, message + " (repair failed: " + std::strerror(errno) + ")"));
  }
  return {};
}

using wal_detail::kRecordFrameSize;
using wal_detail::NextRecord;
using wal_detail::SegmentRecord;

/// Description of a torn tail, for error messages.
const char* TornTailDescription(NextRecord status) {
  return status == NextRecord::kTornHeader ? "Torn WAL header" : "Torn WAL body";
}

/// Error-message location of a record read from memory rather than a segment file.
const std::string kRecordBufferSource = "WAL record buffer";

/// Where a record came from: its segment file, or the in-memory buffer when `path` is null.
const std::string& RecordSource(const std::string* path) {
  return path != nullptr ? *path : kRecordBufferSource;
}

Expected<void, Error> CheckRecordLength(uint32_t body_length, const std::string* path) {
  if (body_length >= kWalRecordHeaderSize && body_length <= kMaxWalRecordBodySize) {
    return {};
  }
  utils::StructuredLog log;
  log.Event(utils::kLogWalRecordLengthInvalid);
  if (path != nullptr) {
    log.Field(utils::kLogFieldPath, *path);
  }
  log.Field(utils::kLogFieldBodyLength, static_cast<int64_t>(body_length)).Warn();
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kWalCorrupted, "Invalid WAL record length in " + RecordSource(path)));
}

/// Checks the CRC of `record.body` and decodes its header fields into `record`; `path` is null for a buffer.
Expected<void, Error> CheckRecordBody(uint32_t expected_crc, const std::string* path, SegmentRecord& record) {
  const std::string& where = RecordSource(path);
  // A CRC mismatch means the length prefix is itself untrustworthy, so the rest
  // of the segment is never reinterpreted as records. It is corruption, not a
  // torn tail: only a short header or body is repaired.
  const uint32_t actual_crc = snapshot_v1::CalculateCRC32(record.body.data(), record.body.size());
  if (actual_crc != expected_crc) {
    utils::StructuredLog log;
    log.Event(utils::kLogWalCrcMismatch);
    if (path != nullptr) {
      log.Field(utils::kLogFieldPath, *path);
    }
    log.Field(utils::kLogFieldExpectedCrc, static_cast<int64_t>(expected_crc))
        .Field(utils::kLogFieldActualCrc, static_cast<int64_t>(actual_crc))
        .Warn();
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCRCMismatch, "WAL record CRC mismatch in " + where));
  }

  record.crc32 = expected_crc;
  record.sequence = fd_io::ReadU64(record.body.data());
  record.timestamp_us = fd_io::ReadU64(record.body.data() + 8);
  record.op = static_cast<WalOpType>(record.body[16]);
  if (record.sequence == 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, "WAL sequence zero is invalid in " + where));
  }
  return {};
}

}  // namespace

namespace wal_detail {

// Every corruption is reported here, so recovery, replay and the reader agree
// on the code for the same damage.
Expected<NextRecord, Error> ReadNextRecord(int fd, off_t file_size, const std::string& path,
                                           std::optional<uint64_t>& previous_sequence, SegmentRecord& record) {
  const off_t offset = ::lseek(fd, 0, SEEK_CUR);
  if (offset < 0 || offset > file_size) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "Invalid offset in WAL segment: " + path));
  }
  const auto remaining = static_cast<uint64_t>(file_size - offset);
  if (remaining == 0) {
    return NextRecord::kEnd;
  }
  if (remaining < kRecordFrameSize) {
    return NextRecord::kTornHeader;
  }
  uint8_t frame[kRecordFrameSize];
  if (!fd_io::ReadAll(fd, frame, sizeof(frame))) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "Failed to read WAL record header: " + path));
  }

  const uint32_t body_length = fd_io::ReadU32(frame);
  const uint32_t expected_crc = fd_io::ReadU32(frame + 4);
  auto length_ok = CheckRecordLength(body_length, &path);
  if (!length_ok) {
    return utils::MakeUnexpected(length_ok.error());
  }
  if (remaining - kRecordFrameSize < body_length) {
    return NextRecord::kTornBody;
  }
  record.body.resize(body_length);
  if (!fd_io::ReadAll(fd, record.body.data(), body_length)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "Failed to read WAL record body: " + path));
  }

  auto body_ok = CheckRecordBody(expected_crc, &path, record);
  if (!body_ok) {
    return utils::MakeUnexpected(body_ok.error());
  }
  if (previous_sequence.has_value() &&
      (*previous_sequence == std::numeric_limits<uint64_t>::max() || record.sequence != *previous_sequence + 1)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted,
                         "WAL sequence is not contiguous: previous=" + std::to_string(*previous_sequence) +
                             ", current=" + std::to_string(record.sequence)));
  }
  previous_sequence = record.sequence;
  record.end_offset = offset + static_cast<off_t>(kRecordFrameSize + body_length);
  return NextRecord::kRecord;
}

Expected<size_t, Error> DecodeRecordAt(const uint8_t* data, size_t size, SegmentRecord& record) {
  if (size < kRecordFrameSize) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, "Truncated WAL record header in " + kRecordBufferSource));
  }
  const uint32_t body_length = fd_io::ReadU32(data);
  const uint32_t expected_crc = fd_io::ReadU32(data + 4);
  auto length_ok = CheckRecordLength(body_length, nullptr);
  if (!length_ok) {
    return utils::MakeUnexpected(length_ok.error());
  }
  if (size - kRecordFrameSize < body_length) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, "Truncated WAL record body in " + kRecordBufferSource));
  }
  record.body.assign(data + kRecordFrameSize, data + kRecordFrameSize + body_length);
  auto body_ok = CheckRecordBody(expected_crc, nullptr, record);
  if (!body_ok) {
    return utils::MakeUnexpected(body_ok.error());
  }
  const size_t consumed = kRecordFrameSize + body_length;
  record.end_offset = static_cast<off_t>(consumed);
  return consumed;
}

// The opened inode is validated before any read or recovery truncation.
Expected<int, Error> OpenSegment(const std::string& path, int access_flags, off_t* file_size) {
  struct stat file_info {};
  struct stat path_info {};
  if (kWalNeedsPathIdentityCheck &&
      (::lstat(path.c_str(), &path_info) != 0 || !S_ISREG(path_info.st_mode) || path_info.st_size < 0)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "WAL segment path is not a regular file: " + path, path));
  }

  const int fd = ::open(path.c_str(), access_flags | kWalNoFollowFlag | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError,
                         "Failed to open WAL segment: " + path + ": " + std::string(std::strerror(errno)), path));
  }
  if (::fstat(fd, &file_info) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError,
                         "Failed to stat WAL segment: " + path + ": " + std::string(std::strerror(saved_errno)), path));
  }
  if (!S_ISREG(file_info.st_mode) || file_info.st_size < 0) {
    ::close(fd);
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kWalReadError, "WAL segment is not a regular file with a valid size: " + path, path));
  }
  if (kWalNeedsPathIdentityCheck && (file_info.st_dev != path_info.st_dev || file_info.st_ino != path_info.st_ino)) {
    ::close(fd);
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "WAL segment path changed while opening: " + path, path));
  }
  *file_size = file_info.st_size;
  return fd;
}

Expected<void, Error> ValidateSegmentHeader(int fd, const std::string& path) {
  uint8_t header[kWalFileHeaderSize];
  if (!fd_io::ReadAll(fd, header, sizeof(header))) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalReadError, "Failed to read WAL file header", path));
  }

  uint32_t magic = fd_io::ReadU32(header);
  uint32_t version = fd_io::ReadU32(header + 4);

  if (magic != kWalMagic) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalCorrupted, "Invalid WAL magic number", path));
  }
  if (version != kWalVersion) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, "Unsupported WAL version: " + std::to_string(version), path));
  }

  return {};
}

}  // namespace wal_detail

using wal_detail::OpenSegment;
using wal_detail::ReadNextRecord;
using wal_detail::ValidateSegmentHeader;

// ---------------------------------------------------------------------------
// WriteAheadLog
// ---------------------------------------------------------------------------

WriteAheadLog::~WriteAheadLog() {
  Close();
}

Expected<void, Error> WriteAheadLog::Open(const Config& config, uint64_t sequence_floor) {
  // Close owns mutex_ while releasing the active fd. Calling it after taking
  // mutex_ here deadlocks when Open is used to rotate to a new configuration.
  // Lifecycle calls are serialized by the server; close first, then acquire
  // the data-path lock for initialization.
  Close();
  std::lock_guard<std::mutex> lock(mutex_);

  config_ = config;

  // A zero batch interval leaves nobody to consume needs_sync_: the periodic
  // sync thread never starts, so an accepted record would only reach the platter
  // when a segment happens to rotate or the process exits cleanly. Treat it as
  // "fsync on every append" so every schema-valid combination of sync_on_write
  // and sync_interval_ms still makes accepted records durable in bounded time.
  if (!config_.sync_on_write && config_.sync_interval_ms == 0) {
    config_.sync_on_write = true;
  }

  // Ensure directory exists
  if (::mkdir(config_.dir.c_str(), 0700) != 0 && errno != EEXIST) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalWriteError,
                         "Failed to create WAL directory: " + std::string(std::strerror(errno)), config_.dir));
  }
  auto directory_valid = utils::ValidatePrivateDirectory(config_.dir);
  if (!directory_valid) {
    return utils::MakeUnexpected(directory_valid.error());
  }
  std::error_code canonical_error;
  const auto canonical_directory = std::filesystem::canonical(config_.dir, canonical_error);
  if (canonical_error) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalWriteError,
                                                  "Failed to resolve WAL directory: " + canonical_error.message(),
                                                  config_.dir));
  }
  config_.dir = canonical_directory.string();

  // Scan existing files to recover state
  auto scan_result = ScanExistingFiles();
  if (!scan_result) {
    return utils::MakeUnexpected(scan_result.error());
  }

  // A previous clean Open/Close without appends leaves a header-only segment.
  // Keeping it forever makes repeated restarts leak one WAL file each time;
  // it has no recovery value, so discard it before creating the next segment.
  bool removed_empty_segment = false;
  std::vector<WalFile> nonempty_files;
  nonempty_files.reserve(files_.size());
  for (auto& file : files_) {
    if (file.max_sequence != 0) {
      nonempty_files.push_back(std::move(file));
      continue;
    }
    if (::unlink(file.path.c_str()) != 0) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kWalTruncateFailed,
          "Failed to remove empty WAL segment '" + file.path + "': " + std::string(std::strerror(errno))));
    }
    removed_empty_segment = true;
  }
  files_ = std::move(nonempty_files);
  if (removed_empty_segment && !fd_io::FsyncDirectory(config_.dir)) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kWalTruncateFailed,
        "Failed to fsync WAL directory after removing empty segments: " + std::string(std::strerror(errno))));
  }

  // Truncation removes only segments wholly at or below a checkpoint and never
  // the current one, so a surviving log ends at or above the checkpoint.
  if (current_sequence_ != 0 && current_sequence_ < sequence_floor) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted, "WAL ends at sequence " + std::to_string(current_sequence_) +
                                                              ", below the loaded snapshot checkpoint " +
                                                              std::to_string(sequence_floor)));
  }
  current_sequence_ = std::max(current_sequence_, sequence_floor);

  // Open or create the current file
  auto rotate_result = RotateFile();
  if (!rotate_result) {
    return utils::MakeUnexpected(rotate_result.error());
  }

  open_ = true;
  // Records found on disk are as durable as this host can make them, and the
  // floor is covered by the loaded snapshot.
  MarkDurableLocked();

  // Start batch fsync thread if not sync_on_write
  if (!config_.sync_on_write && config_.sync_interval_ms > 0) {
    sync_running_.store(true);
    sync_thread_ = std::thread(&WriteAheadLog::SyncLoop, this);
    utils::StructuredLog().Event(utils::kLogComponentStarted).Component(utils::kLogComponentWal).Info();
  } else {
    utils::StructuredLog().Event(utils::kLogComponentInitialized).Component(utils::kLogComponentWal).Info();
  }

  utils::StructuredLog()
      .Event(utils::kLogWalOpened)
      .Field(utils::kLogFieldDirectory, config_.dir)
      .Field(utils::kLogFieldFiles, static_cast<int64_t>(files_.size()))
      .Field(utils::kLogFieldWalSequence, static_cast<int64_t>(current_sequence_))
      .Info();

  return {};
}

void WriteAheadLog::Close() {
  // Stop sync thread. The stop flag is published under sync_mutex_ so it cannot
  // be stored between the sync thread's predicate check and its wait: a lost
  // wakeup there would stall shutdown for a whole sync_interval_ms.
  if (sync_running_.load()) {
    {
      std::lock_guard<std::mutex> sync_lock(sync_mutex_);
      sync_running_.store(false);
    }
    sync_cv_.notify_all();
    if (sync_thread_.joinable()) {
      sync_thread_.join();
    }
    utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentWal).Info();
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (current_fd_ >= 0) {
    if (::fsync(current_fd_) != 0) {
      utils::StructuredLog()
          .Event(utils::kLogWalCloseFsyncFailed)
          .Field(utils::kLogFieldError, std::string(std::strerror(errno)))
          .Error();
    } else {
      MarkDurableLocked();
    }
    if (::close(current_fd_) != 0) {
      utils::StructuredLog()
          .Event(utils::kLogWalCloseFailed)
          .Field(utils::kLogFieldError, std::string(std::strerror(errno)))
          .Error();
    }
    current_fd_ = -1;
  }
  open_ = false;
  durable_cv_.notify_all();
}

Expected<void, Error> WriteAheadLog::RequireOpenLocked() const {
  if (!open_ || current_fd_ < 0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalNotOpen, "WAL is not open"));
  }
  return {};
}

Expected<uint64_t, Error> WriteAheadLog::Append(WalOpType op, const void* payload, uint32_t payload_size) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (auto open_check = RequireOpenLocked(); !open_check) {
    return utils::MakeUnexpected(open_check.error());
  }
  if (current_sequence_ == std::numeric_limits<uint64_t>::max()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalWriteError, "WAL sequence number space exhausted"));
  }
  const uint64_t seq = current_sequence_ + 1;
  auto appended = AppendLocked(seq, NowMicros(), op, payload, payload_size);
  if (!appended) {
    return utils::MakeUnexpected(appended.error());
  }
  return seq;
}

Expected<void, Error> WriteAheadLog::AppendReplicated(uint64_t seq, uint64_t timestamp_us, WalOpType op,
                                                      const uint8_t* payload, size_t size) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (auto open_check = RequireOpenLocked(); !open_check) {
    return utils::MakeUnexpected(open_check.error());
  }
  if (current_sequence_ == std::numeric_limits<uint64_t>::max() || seq != current_sequence_ + 1) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kWalSequenceGap, "Replicated WAL record " + std::to_string(seq) +
                                               " does not follow sequence " + std::to_string(current_sequence_)));
  }
  return AppendLocked(seq, timestamp_us, op, payload, size);
}

void WriteAheadLog::PoisonLocked() {
  if (current_fd_ >= 0) {
    ::close(current_fd_);
    current_fd_ = -1;
  }
  open_ = false;
  durable_cv_.notify_all();
}

void WriteAheadLog::MarkDurableLocked() {
  durable_sequence_.store(current_sequence_);
  durable_cv_.notify_all();
}

Expected<void, Error> WriteAheadLog::AppendLocked(uint64_t seq, uint64_t timestamp_us, WalOpType op,
                                                  const void* payload, size_t payload_size) {
  if (payload_size > kMaxWalRecordBodySize - kWalRecordHeaderSize) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalWriteError, "WAL payload exceeds maximum record size"));
  }

  // length(4) + crc32(4) + record_header(17) + payload
  const auto record_body_size = static_cast<uint32_t>(kWalRecordHeaderSize + payload_size);
  const uint32_t total_record_size = static_cast<uint32_t>(kRecordFrameSize) + record_body_size;

  if (current_file_size_ + total_record_size > config_.max_file_size_bytes && current_file_size_ > kWalFileHeaderSize) {
    // Finalize current file info
    if (!files_.empty()) {
      files_.back().max_sequence = current_sequence_;
    }
    auto result = RotateFile();
    if (!result) {
      return utils::MakeUnexpected(result.error());
    }
  }

  // Build record body: sequence(8) + timestamp(8) + op(1) + payload
  std::vector<uint8_t> body(record_body_size);
  fd_io::WriteU64(body.data(), seq);
  fd_io::WriteU64(body.data() + 8, timestamp_us);
  body[16] = static_cast<uint8_t>(op);
  if (payload_size > 0 && payload != nullptr) {
    std::memcpy(body.data() + kWalRecordHeaderSize, payload, payload_size);
  }

  // Calculate CRC32 of the body
  uint32_t crc = snapshot_v1::CalculateCRC32(body.data(), body.size());

  // Write: [length:u32] [crc32:u32] [body...]
  uint8_t header[kRecordFrameSize];
  fd_io::WriteU32(header, record_body_size);
  fd_io::WriteU32(header + 4, crc);

  auto poison_current_segment = [this](const std::string& message) -> Expected<void, Error> {
    // A short/failed write leaves an untrusted tail. Never append another ACKed
    // record to that segment: recovery cuts only a torn tail on the newest
    // segment, so any record written after it would be lost or fail startup.
    PoisonLocked();
    utils::StructuredLog().Event(utils::kLogWalSegmentPoisoned).Field(utils::kLogFieldError, message).Error();
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalWriteError, message));
  };

  if (!fd_io::WriteAll(current_fd_, header, sizeof(header))) {
    return poison_current_segment("Failed to write record header: " + std::string(std::strerror(errno)));
  }
  if (!fd_io::WriteAll(current_fd_, body.data(), body.size())) {
    return poison_current_segment("Failed to write record body: " + std::string(std::strerror(errno)));
  }

  // The counter advances only once the record is completely written, so a
  // checkpoint taken from CurrentSequence() never names a torn record. An fsync
  // failure below still leaves a complete record.
  current_sequence_ = seq;
  current_file_size_ += total_record_size;

  // Update file metadata
  if (!files_.empty()) {
    auto& active = files_.back();
    if (active.min_sequence == 0) {
      active.min_sequence = seq;
    }
    active.max_sequence = seq;
    active.size_bytes = current_file_size_;
  }

  if (config_.sync_on_write) {
    if (::fsync(current_fd_) != 0) {
      return poison_current_segment("Failed to fsync WAL record: " + std::string(std::strerror(errno)));
    }
    MarkDurableLocked();
  } else {
    needs_sync_.store(true);
  }

  return {};
}

Expected<uint64_t, Error> WriteAheadLog::ReplayValidated(
    uint64_t from_sequence, const std::function<Expected<void, Error>(const WalRecord&)>& callback) const {
  std::lock_guard<std::mutex> lock(mutex_);

  uint64_t count = 0;
  bool replay_floor_seen = from_sequence == 0;

  // Collect relevant file paths (sorted by file number)
  std::vector<std::string> paths;
  for (const auto& f : files_) {
    // Include file if it might contain records >= from_sequence
    if (f.max_sequence >= from_sequence || f.max_sequence == 0) {
      paths.push_back(f.path);
    }
  }

  std::optional<uint64_t> previous_sequence;
  for (size_t path_index = 0; path_index < paths.size(); ++path_index) {
    const auto& path = paths[path_index];
    const bool latest_segment = path_index + 1 == paths.size();
    off_t file_size = 0;
    auto opened = OpenSegment(path, O_RDONLY, &file_size);
    if (!opened) {
      return utils::MakeUnexpected(opened.error());
    }
    const int fd = *opened;

    // Validate file header
    auto header_result = ValidateSegmentHeader(fd, path);
    if (!header_result) {
      ::close(fd);
      return utils::MakeUnexpected(header_result.error());
    }

    // Read records
    while (true) {
      SegmentRecord segment_record;
      auto next = ReadNextRecord(fd, file_size, path, previous_sequence, segment_record);
      if (!next) {
        ::close(fd);
        return utils::MakeUnexpected(next.error());
      }
      if (*next == NextRecord::kEnd) {
        break;
      }
      if (*next != NextRecord::kRecord) {
        ::close(fd);
        if (latest_segment) {
          return count;  // Recoverable torn tail at the newest segment's end.
        }
        return utils::MakeUnexpected(
            utils::MakeError(utils::ErrorCode::kWalCorrupted,
                             std::string(TornTailDescription(*next)) + " in non-latest segment: " + path));
      }

      if (segment_record.sequence == from_sequence) {
        replay_floor_seen = true;
      }
      if (segment_record.sequence < from_sequence) {
        continue;  // Skip records before requested sequence
      }

      WalRecord record;
      record.sequence = segment_record.sequence;
      record.timestamp_us = segment_record.timestamp_us;
      record.op = segment_record.op;
      record.payload.assign(segment_record.body.begin() + kWalRecordHeaderSize, segment_record.body.end());

      auto applied = callback(record);
      if (!applied) {
        ::close(fd);
        return utils::MakeUnexpected(applied.error());
      }
      ++count;
    }

    ::close(fd);
  }

  if (!replay_floor_seen && from_sequence <= current_sequence_) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalCorrupted,
                         "WAL does not contain requested replay floor sequence " + std::to_string(from_sequence)));
  }

  return count;
}

Expected<void, Error> WriteAheadLog::Truncate(uint64_t up_to_sequence) {
  std::lock_guard<std::mutex> lock(mutex_);

  // A pin protects every segment holding a record at or after its position.
  uint64_t pin_floor = std::numeric_limits<uint64_t>::max();
  for (const auto& [id, from_seq] : pins_) {
    pin_floor = std::min(pin_floor, from_seq);
  }
  auto candidate = [&](const WalFile& f) {
    return f.max_sequence <= up_to_sequence && f.max_sequence > 0 && f.max_sequence < pin_floor &&
           f.file_number != current_file_number_;
  };

  // Candidates form a prefix of files_. The retention budget keeps the newest
  // of them in whole segments, so the oldest `delete_count` are removed.
  size_t candidate_count = 0;
  while (candidate_count < files_.size() && candidate(files_[candidate_count])) {
    ++candidate_count;
  }
  size_t delete_count = candidate_count;
  uint64_t retained_bytes = 0;
  while (delete_count > 0 && retained_bytes + files_[delete_count - 1].size_bytes <= retain_bytes_) {
    retained_bytes += files_[delete_count - 1].size_bytes;
    --delete_count;
  }

  std::vector<WalFile> remaining;
  remaining.reserve(files_.size());
  uint64_t deleted_count = 0;
  std::optional<Error> unlink_error;

  for (size_t index = 0; index < files_.size(); ++index) {
    auto& f = files_[index];
    const bool deletable = index < delete_count;
    // Stop deleting at the first failure. files_ is ordered by segment number,
    // so the deleted set stays a prefix and the surviving set stays a single
    // contiguous range. Continuing past a failure would leave a gap that the
    // next Open() rejects, making the server unstartable until the directory is
    // repaired by hand.
    if (!deletable || unlink_error.has_value()) {
      remaining.push_back(std::move(f));
      continue;
    }
    if (::unlink(f.path.c_str()) == 0) {
      ++deleted_count;
      continue;
    }
    const int saved_errno = errno;
    remaining.push_back(std::move(f));
    unlink_error = utils::MakeError(
        utils::ErrorCode::kWalTruncateFailed,
        "Failed to unlink WAL segment '" + remaining.back().path + "': " + std::string(std::strerror(saved_errno)));
  }

  files_ = std::move(remaining);

  if (deleted_count > 0 && !fd_io::FsyncDirectory(config_.dir)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kWalTruncateFailed,
                         "Failed to fsync WAL directory after truncate: " + std::string(std::strerror(errno))));
  }

  if (deleted_count > 0) {
    utils::StructuredLog()
        .Event(utils::kLogWalTruncated)
        .Field(utils::kLogFieldDeletedFiles, static_cast<int64_t>(deleted_count))
        .Field(utils::kLogFieldUpToSequence, static_cast<int64_t>(up_to_sequence))
        .Field(utils::kLogFieldRemainingFiles, static_cast<int64_t>(files_.size()))
        .Info();
  }

  if (unlink_error.has_value()) {
    return utils::MakeUnexpected(*unlink_error);
  }

  return {};
}

uint64_t WriteAheadLog::CurrentSequence() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_sequence_;
}

bool WriteAheadLog::IsOpen() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return open_;
}

uint64_t WriteAheadLog::DurableSequence() const {
  return durable_sequence_.load();
}

bool WriteAheadLog::WaitDurable(uint64_t seq, std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lock(mutex_);
  durable_cv_.wait_until(lock, deadline, [&] { return durable_sequence_.load() >= seq || !open_; });
  return durable_sequence_.load() >= seq;
}

Expected<uint64_t, Error> WriteAheadLog::SyncNow() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (auto open_check = RequireOpenLocked(); !open_check) {
    return utils::MakeUnexpected(open_check.error());
  }
  needs_sync_.store(false);
  if (::fsync(current_fd_) != 0) {
    const std::string message = "WAL fsync failed: " + std::string(std::strerror(errno));
    PoisonLocked();
    utils::StructuredLog().Event(utils::kLogWalSyncFailed).Field(utils::kLogFieldError, message).Error();
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalWriteError, message));
  }
  MarkDurableLocked();
  return current_sequence_;
}

Expected<void, Error> WriteAheadLog::Reset(uint64_t floor) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (auto open_check = RequireOpenLocked(); !open_check) {
    return utils::MakeUnexpected(open_check.error());
  }

  // The discarded records are never read again, so the active segment is
  // closed without an fsync.
  ::close(current_fd_);
  current_fd_ = -1;
  needs_sync_.store(false);

  auto fail = [this](const std::string& message) -> Expected<void, Error> {
    PoisonLocked();
    utils::StructuredLog().Event(utils::kLogWalResetFailed).Field(utils::kLogFieldError, message).Error();
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalTruncateFailed, message));
  };

  while (!files_.empty()) {
    const std::string& path = files_.back().path;
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
      return fail("Failed to unlink WAL segment '" + path + "': " + std::string(std::strerror(errno)));
    }
    files_.pop_back();
  }
  if (!fd_io::FsyncDirectory(config_.dir)) {
    return fail("Failed to fsync WAL directory after reset: " + std::string(std::strerror(errno)));
  }

  current_sequence_ = floor;
  auto rotated = RotateFile();
  if (!rotated) {
    return fail(rotated.error().message());
  }
  MarkDurableLocked();

  utils::StructuredLog().Event(utils::kLogWalReset).Field(utils::kLogFieldFloor, static_cast<int64_t>(floor)).Info();
  return {};
}

bool WriteAheadLog::IsRetained(uint64_t seq) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::any_of(files_.begin(), files_.end(), [seq](const WalFile& f) {
    return f.min_sequence != 0 && f.min_sequence <= seq && seq <= f.max_sequence;
  });
}

void WriteAheadLog::SetRetainBytes(uint64_t bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  retain_bytes_ = bytes;
}

uint64_t WriteAheadLog::RetainBytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return retain_bytes_;
}

WriteAheadLog::PinId WriteAheadLog::Pin(uint64_t from_seq) {
  std::lock_guard<std::mutex> lock(mutex_);
  const PinId id = next_pin_id_++;
  pins_[id] = from_seq;
  return id;
}

void WriteAheadLog::AdvancePin(PinId id, uint64_t from_seq) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto pin = pins_.find(id);
  if (pin != pins_.end()) {
    pin->second = from_seq;
  }
}

void WriteAheadLog::Unpin(PinId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  pins_.erase(id);
}

uint64_t WriteAheadLog::PinnedBytes(PinId id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto pin = pins_.find(id);
  if (pin == pins_.end()) {
    return 0;
  }
  uint64_t total = 0;
  for (const auto& f : files_) {
    if (f.file_number == current_file_number_ || f.max_sequence >= pin->second) {
      total += f.size_bytes;
    }
  }
  return total;
}

std::optional<WriteAheadLog::SegmentLocation> WriteAheadLog::LocateSegment(uint64_t seq) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& f : files_) {
    if (f.min_sequence != 0 && f.min_sequence <= seq && seq <= f.max_sequence) {
      return SegmentLocation{f.path, f.file_number};
    }
  }
  if (current_sequence_ != std::numeric_limits<uint64_t>::max() && seq == current_sequence_ + 1 && !files_.empty() &&
      files_.back().file_number == current_file_number_) {
    return SegmentLocation{files_.back().path, files_.back().file_number};
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Private methods
// ---------------------------------------------------------------------------

Expected<void, Error> WriteAheadLog::RotateFile() {
  // Close current file if open
  if (current_fd_ >= 0) {
    // After a failed fsync the segment's durability is unknown: drop it so a
    // retry cannot succeed against state the kernel may already have discarded.
    const int old_fd = current_fd_;
    current_fd_ = -1;
    if (::fsync(old_fd) != 0) {
      const int saved_errno = errno;
      ::close(old_fd);
      PoisonLocked();
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kWalRotationFailed,
                           "Failed to fsync WAL segment before rotation: " + std::string(std::strerror(saved_errno))));
    }
    MarkDurableLocked();
    if (::close(old_fd) != 0) {
      PoisonLocked();
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kWalRotationFailed,
                           "Failed to close WAL segment before rotation: " + std::string(std::strerror(errno))));
    }
  }

  std::string path;
  int fd = -1;
  do {
    // Fail closed at the widest name the reader recognises. A wider name would
    // be written but never scanned back, so the segment would vanish from
    // recovery and stay unreclaimable by Truncate() — a silent data loss that
    // reports no error at all.
    if (current_file_number_ >= kMaxFileNumber) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kWalRotationFailed, "WAL segment number space exhausted"));
    }
    ++current_file_number_;
    path = MakeFilePath(current_file_number_);
    fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | kWalNoFollowFlag | O_CLOEXEC, 0600);
  } while (fd < 0 && errno == EEXIST);

  if (fd < 0) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kWalRotationFailed, "Failed to create WAL file: " + std::string(std::strerror(errno)), path));
  }

  current_fd_ = fd;
  current_file_size_ = 0;

  auto abandon_new_segment = [&](Error error) {
    ::close(current_fd_);
    current_fd_ = -1;
    ::unlink(path.c_str());
    return utils::MakeUnexpected(std::move(error));
  };

  auto result = WriteFileHeader();
  if (!result) {
    return abandon_new_segment(result.error());
  }
  if (::fsync(current_fd_) != 0) {
    const int saved_errno = errno;
    return abandon_new_segment(
        utils::MakeError(utils::ErrorCode::kWalRotationFailed,
                         "Failed to fsync new WAL segment: " + std::string(std::strerror(saved_errno))));
  }
  if (!fd_io::FsyncDirectory(config_.dir)) {
    const int saved_errno = errno;
    return abandon_new_segment(
        utils::MakeError(utils::ErrorCode::kWalRotationFailed,
                         "Failed to fsync WAL directory: " + std::string(std::strerror(saved_errno))));
  }

  // Add file to the list
  WalFile wf;
  wf.path = path;
  wf.file_number = current_file_number_;
  wf.size_bytes = current_file_size_;
  files_.push_back(std::move(wf));

  return {};
}

Expected<void, Error> WriteAheadLog::WriteFileHeader() {
  uint8_t header[kWalFileHeaderSize];
  fd_io::WriteU32(header, kWalMagic);
  fd_io::WriteU32(header + 4, kWalVersion);

  if (!fd_io::WriteAll(current_fd_, header, sizeof(header))) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalWriteError, "Failed to write WAL file header"));
  }

  current_file_size_ = kWalFileHeaderSize;
  return {};
}

Expected<void, Error> WriteAheadLog::ScanExistingFiles() {
  files_.clear();
  current_sequence_ = 0;
  current_file_number_ = 0;

  DIR* dir = ::opendir(config_.dir.c_str());
  if (dir == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalReadError,
                                                  "Failed to open WAL directory: " + std::string(std::strerror(errno)),
                                                  config_.dir));
  }

  std::vector<uint32_t> file_numbers;
  struct dirent* entry = nullptr;
  while ((entry = ::readdir(dir)) != nullptr) {
    std::string name(entry->d_name);
    // Match wal-NNNNNN.log
    if (name.size() == kFileNameLength && name.compare(0, kSegmentPrefix.size(), kSegmentPrefix) == 0 &&
        name.compare(kSegmentPrefix.size() + kFileNumberDigits, kSegmentSuffix.size(), kSegmentSuffix) == 0) {
      std::string num_str = name.substr(kSegmentPrefix.size(), kFileNumberDigits);
      if (!std::all_of(num_str.begin(), num_str.end(),
                       [](unsigned char character) { return std::isdigit(character) != 0; })) {
        continue;
      }
      file_numbers.push_back(static_cast<uint32_t>(std::stoul(num_str)));
    }
  }
  ::closedir(dir);

  // Sort by file number
  std::sort(file_numbers.begin(), file_numbers.end());
  if (std::adjacent_find(file_numbers.begin(), file_numbers.end()) != file_numbers.end()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kWalCorrupted, "Duplicate WAL segment number"));
  }

  // Scan each file to find sequence ranges
  std::optional<uint64_t> previous_sequence;
  for (size_t file_index = 0; file_index < file_numbers.size(); ++file_index) {
    const uint32_t num = file_numbers[file_index];
    const bool latest_segment = file_index + 1 == file_numbers.size();
    std::string path = MakeFilePath(num);
    off_t initial_size = 0;
    auto opened = OpenSegment(path, latest_segment ? O_RDWR : O_RDONLY, &initial_size);
    if (!opened) {
      return utils::MakeUnexpected(opened.error());
    }
    const int fd = *opened;

    WalFile wf;
    wf.path = path;
    wf.file_number = num;

    // A crash during rotation can leave the newest segment with a partial file
    // header. It holds no record, so it is reported empty and Open removes it.
    if (latest_segment && static_cast<uint64_t>(initial_size) < kWalFileHeaderSize) {
      ::close(fd);
      current_file_number_ = std::max(current_file_number_, num);
      files_.push_back(std::move(wf));
      continue;
    }

    auto header_result = ValidateSegmentHeader(fd, path);
    if (!header_result) {
      ::close(fd);
      return utils::MakeUnexpected(header_result.error());
    }
    off_t last_valid_offset = kWalFileHeaderSize;

    // Scan records to find the max sequence
    while (true) {
      SegmentRecord segment_record;
      auto next = ReadNextRecord(fd, initial_size, path, previous_sequence, segment_record);
      if (!next) {
        ::close(fd);
        return utils::MakeUnexpected(next.error());
      }
      if (*next == NextRecord::kEnd) {
        break;
      }
      if (*next != NextRecord::kRecord) {
        auto repaired = RepairTornTail(latest_segment, fd, last_valid_offset, path, TornTailDescription(*next));
        if (!repaired) {
          ::close(fd);
          return utils::MakeUnexpected(repaired.error());
        }
        break;
      }
      if (wf.min_sequence == 0) {
        wf.min_sequence = segment_record.sequence;
      }
      wf.max_sequence = std::max(wf.max_sequence, segment_record.sequence);
      last_valid_offset = segment_record.end_offset;
    }

    ::close(fd);
    wf.size_bytes = static_cast<uint64_t>(last_valid_offset);

    if (wf.max_sequence > current_sequence_) {
      current_sequence_ = wf.max_sequence;
    }
    if (num > current_file_number_) {
      current_file_number_ = num;
    }

    files_.push_back(std::move(wf));
  }

  return {};
}

std::string WriteAheadLog::MakeFilePath(uint32_t file_number) const {
  char digits[32];
  std::snprintf(digits, sizeof(digits), "%0*u", kFileNumberDigits, file_number);
  return config_.dir + "/" + std::string(kSegmentPrefix) + digits + std::string(kSegmentSuffix);
}

void WriteAheadLog::SyncLoop() {
  while (sync_running_.load()) {
    {
      std::unique_lock<std::mutex> lock(sync_mutex_);
      sync_cv_.wait_for(lock, std::chrono::milliseconds(config_.sync_interval_ms),
                        [this] { return !sync_running_.load(); });
    }

    if (!sync_running_.load())
      break;

    if (needs_sync_.exchange(false)) {
      std::lock_guard<std::mutex> wal_lock(mutex_);
      if (current_fd_ >= 0) {
        if (::fsync(current_fd_) != 0) {
          const std::string message = "Asynchronous WAL fsync failed: " + std::string(std::strerror(errno));
          PoisonLocked();
          utils::StructuredLog().Event(utils::kLogWalAsyncFsyncFailed).Field(utils::kLogFieldError, message).Error();
        } else {
          MarkDurableLocked();
        }
      }
    }
  }
}

}  // namespace nvecd::storage
