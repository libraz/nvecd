/**
 * @file wal.h
 * @brief Lightweight Write-Ahead Log for crash recovery
 *
 * Records operation logs (VECSET, EVENT, META) to enable recovery of
 * operations lost between snapshots. Vector bodies are optionally included.
 *
 * File format (per record):
 *   [length:u32] [crc32:u32] [sequence:u64] [timestamp_us:u64] [op:u8] [payload...]
 *
 * File naming: wal-NNNNNN.log (6-digit zero-padded sequence)
 * Rotation: at max_file_size_bytes per file
 */

#pragma once

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "config/config.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::storage {

using utils::Error;
using utils::Expected;

/// WAL record header size: sequence(8) + timestamp_us(8) + op(1) = 17 bytes
static constexpr uint32_t kWalRecordHeaderSize = 17;

/// WAL file header: magic "NWAL" (4) + version (4) = 8 bytes
static constexpr uint32_t kWalFileHeaderSize = 8;

/// Hard cap for a single record body while reading untrusted WAL files.
/// This matches the default segment size and prevents a corrupt length field
/// from allocating arbitrary memory during recovery.
static constexpr uint32_t kMaxWalRecordBodySize = 64U * 1024U * 1024U;

/// WAL magic number
static constexpr uint32_t kWalMagic = 0x4C41574E;  // "NWAL" in little-endian

/// WAL format version
static constexpr uint32_t kWalVersion = 1;

/**
 * @brief WAL operation types
 */
enum class WalOpType : uint8_t {
  kVecSet = 1,                   ///< Vector registration
  kVecDel = 2,                   ///< Vector deletion
  kEventAdd = 3,                 ///< Event addition
  kEventDel = 4,                 ///< Event deletion
  kMetaSet = 5,                  ///< Metadata set
  kMetaDel = 6,                  ///< Metadata deletion
  kCoOccurrenceMaintenance = 7,  ///< Durable decay/prune epoch
  kItemDel = 8,                  ///< Permanent item deletion
  kCtxDel = 9,                   ///< Context removal
};

/**
 * @brief WAL record (deserialized)
 */
struct WalRecord {
  uint64_t sequence = 0;      ///< Monotonically increasing sequence number
  uint64_t timestamp_us = 0;  ///< Microsecond timestamp
  WalOpType op = WalOpType::kVecSet;
  std::vector<uint8_t> payload;  ///< Variable-length payload
};

class WalReader;

/// Segment-level record decoding shared by recovery, replay and WalReader.
namespace wal_detail {

/// One record read from a segment; `body` is the full record body (header + payload).
struct SegmentRecord {
  uint64_t sequence = 0;
  uint64_t timestamp_us = 0;
  WalOpType op = WalOpType::kVecSet;
  std::vector<uint8_t> body;
  uint32_t crc32 = 0;    ///< CRC stored in the record frame
  off_t end_offset = 0;  ///< File offset just past this record
};

enum class NextRecord : uint8_t {
  kRecord,      ///< `record` holds a fully validated record
  kEnd,         ///< Clean end of the segment
  kTornHeader,  ///< Record frame header cut short by EOF
  kTornBody,    ///< Record body cut short by EOF
};

/// Length(4) + crc32(4) frame preceding every record body.
constexpr size_t kRecordFrameSize = 8;

/**
 * Read and validate the record at the descriptor's offset.
 *
 * A torn tail is not an error: the caller decides whether it is recoverable or
 * simply not written yet. `previous_sequence` carries contiguity across segments.
 */
Expected<NextRecord, Error> ReadNextRecord(int fd, off_t file_size, const std::string& path,
                                           std::optional<uint64_t>& previous_sequence, SegmentRecord& record);

/**
 * Decode one framed record `[length u32][crc u32][body]` at @p data.
 *
 * Applies ReadNextRecord's length, CRC and sequence-zero checks with the same
 * error codes; sequence contiguity is the caller's. A buffer shorter than the
 * frame header or the declared body is kWalCorrupted, not a torn tail. On
 * success `record.end_offset` equals the returned byte count.
 */
Expected<size_t, Error> DecodeRecordAt(const uint8_t* data, size_t size, SegmentRecord& record);

/// Open a segment without following links or blocking on special files.
Expected<int, Error> OpenSegment(const std::string& path, int access_flags, off_t* file_size);

/// Read and validate the segment file header at the descriptor's offset.
Expected<void, Error> ValidateSegmentHeader(int fd, const std::string& path);

}  // namespace wal_detail

/**
 * @brief Lightweight Write-Ahead Log
 *
 * Provides crash recovery by recording operations to disk before execution.
 * Supports file rotation, CRC32 integrity checking, and configurable fsync.
 */
class WriteAheadLog {
 public:
  struct Config {
    std::string dir;
    uint64_t max_file_size_bytes = config::defaults::kDefaultWalSegmentBytes;  ///< 64MB per file
    bool sync_on_write = false;                                                ///< fsync every write (high durability)
    uint32_t sync_interval_ms = 100;                                           ///< Batch fsync interval
  };

  WriteAheadLog() = default;
  ~WriteAheadLog();

  // Non-copyable, non-movable
  WriteAheadLog(const WriteAheadLog&) = delete;
  WriteAheadLog& operator=(const WriteAheadLog&) = delete;
  WriteAheadLog(WriteAheadLog&&) = delete;
  WriteAheadLog& operator=(WriteAheadLog&&) = delete;

  /**
   * @brief Open WAL directory, recover state from existing files
   *
   * The sequence floor is the checkpoint of the snapshot recovery loaded. Every
   * sequence Append assigns afterwards is strictly greater than it, even when
   * truncation and empty-segment cleanup left no record on disk. A surviving
   * record that ends below the floor means the log and the snapshot disagree,
   * and Open fails rather than reissue sequences the checkpoint already covers.
   *
   * @param config WAL configuration
   * @param sequence_floor Highest sequence already absorbed by the loaded snapshot
   * @return Success or error
   */
  Expected<void, Error> Open(const Config& config, uint64_t sequence_floor = 0);

  /**
   * @brief Close WAL, flush pending writes, stop sync thread
   */
  void Close();

  /**
   * @brief Append an operation record to the WAL
   * @param op Operation type
   * @param payload Serialized payload
   * @param payload_size Payload size in bytes
   * @return Sequence number of the appended record, or error
   */
  Expected<uint64_t, Error> Append(WalOpType op, const void* payload, uint32_t payload_size);

  /**
   * @brief Replay records from a given sequence number
   * @param from_sequence Replay records with sequence >= this value
   * @param callback Called for each replayed record
   * @return Number of records replayed, or error
   */
  template <typename Callback>
  Expected<uint64_t, Error> Replay(uint64_t from_sequence, Callback&& callback) const {
    std::function<Expected<void, Error>(const WalRecord&)> wrapped =
        [callback = std::forward<Callback>(callback)](const WalRecord& record) mutable -> Expected<void, Error> {
      if constexpr (std::is_void_v<std::invoke_result_t<Callback&, const WalRecord&>>) {
        callback(record);
        return {};
      } else {
        return callback(record);
      }
    };
    return ReplayValidated(from_sequence, wrapped);
  }

  /**
   * @brief Append a record that already carries its sequence and timestamp
   *
   * Used by a replica to write the primary's records under the primary's
   * numbering, so both logs hold byte-identical records.
   *
   * @return kWalSequenceGap unless seq == CurrentSequence() + 1
   */
  Expected<void, Error> AppendReplicated(uint64_t seq, uint64_t timestamp_us, WalOpType op, const uint8_t* payload,
                                         size_t size);

  /**
   * @brief Delete WAL segments that only hold records up to the given sequence
   *
   * A segment is kept while it is the segment being written, while a pin covers
   * any of its records, or while the retention budget (SetRetainBytes) still
   * has room for it, counted newest first in whole segments.
   *
   * @param up_to_sequence Segments whose max sequence <= this value are candidates
   * @return Success or error
   */
  Expected<void, Error> Truncate(uint64_t up_to_sequence);

  /**
   * @brief Delete every segment and restart numbering after `floor`
   *
   * The next appended sequence is floor + 1. The floor lives only in memory, so
   * the caller binds a snapshot sidecar at `floor` before the next restart. Any
   * failure leaves the log closed.
   */
  Expected<void, Error> Reset(uint64_t floor);

  /**
   * @brief Get the current (latest) sequence number
   */
  uint64_t CurrentSequence() const;

  /**
   * @brief Highest sequence known to be on stable storage
   *
   * Advanced by every fsync of the active segment: the periodic sync, per-write
   * sync, rotation, Close and SyncNow.
   */
  uint64_t DurableSequence() const;

  /**
   * @brief Wait until DurableSequence() >= seq
   * @return false when the deadline passes or the log closes first
   */
  bool WaitDurable(uint64_t seq, std::chrono::steady_clock::time_point deadline);

  /**
   * @brief fsync the active segment now
   * @return The durable sequence after the sync, or error (the log is then closed)
   */
  Expected<uint64_t, Error> SyncNow();

  /**
   * @brief Whether the segment holding `seq` is still on disk
   */
  bool IsRetained(uint64_t seq) const;

  /**
   * @brief Bytes of checkpointed segments Truncate keeps; 0 keeps none (default)
   */
  void SetRetainBytes(uint64_t bytes);

  /**
   * @brief Retention budget last set by SetRetainBytes
   */
  uint64_t RetainBytes() const;

  using PinId = uint64_t;

  /**
   * @brief Protect records from `from_seq` onward from Truncate
   */
  PinId Pin(uint64_t from_seq);

  /**
   * @brief Move a pin forward (or back) to `from_seq`
   */
  void AdvancePin(PinId id, uint64_t from_seq);

  /**
   * @brief Release a pin; unknown ids are ignored
   */
  void Unpin(PinId id);

  /**
   * @brief Total bytes of segments holding records at or after the pin
   * @return 0 for an unknown id
   */
  uint64_t PinnedBytes(PinId id) const;

  /**
   * @brief Check if WAL is open
   */
  bool IsOpen() const;

 private:
  friend class WalReader;

  Expected<uint64_t, Error> ReplayValidated(
      uint64_t from_sequence, const std::function<Expected<void, Error>(const WalRecord&)>& callback) const;
  /// WAL file metadata
  struct WalFile {
    std::string path;
    uint32_t file_number = 0;
    uint64_t min_sequence = 0;  ///< 0 while the segment holds no record
    uint64_t max_sequence = 0;
    uint64_t size_bytes = 0;  ///< Header plus every complete record
  };

  /// Where a reader finds a sequence on disk.
  struct SegmentLocation {
    std::string path;
    uint32_t file_number = 0;
  };

  /// Segment holding `seq`, or the active segment when `seq` is the next to be
  /// written. std::nullopt when `seq` is truncated away or beyond the next one.
  std::optional<SegmentLocation> LocateSegment(uint64_t seq) const;

  /// kWalNotOpen error unless the active segment is open. Caller holds mutex_.
  Expected<void, Error> RequireOpenLocked() const;

  /// Write one fully formed record at `seq`. Caller holds mutex_.
  Expected<void, Error> AppendLocked(uint64_t seq, uint64_t timestamp_us, WalOpType op, const void* payload,
                                     size_t payload_size);

  /// Record an fsync of the active segment that covered every written record. Caller holds mutex_.
  void MarkDurableLocked();

  /// Drop the active segment after an I/O failure. Caller holds mutex_.
  void PoisonLocked();

  /// Create a new WAL file for writing
  Expected<void, Error> RotateFile();

  /// Write file header to the current fd
  Expected<void, Error> WriteFileHeader();

  /// Scan existing WAL files in the directory
  Expected<void, Error> ScanExistingFiles();

  /// Build the WAL file path from a file number
  std::string MakeFilePath(uint32_t file_number) const;

  /// Background sync thread loop
  void SyncLoop();

  Config config_;
  mutable std::mutex mutex_;
  int current_fd_ = -1;
  uint64_t current_sequence_ = 0;
  uint64_t current_file_size_ = 0;
  uint32_t current_file_number_ = 0;
  std::vector<WalFile> files_;
  bool open_ = false;

  // Durability tracking; written under mutex_, read lock-free.
  std::atomic<uint64_t> durable_sequence_{0};
  std::condition_variable durable_cv_;

  // Retention and reader pins (guarded by mutex_).
  uint64_t retain_bytes_ = 0;
  PinId next_pin_id_ = 1;
  std::map<PinId, uint64_t> pins_;

  // Batch fsync
  std::thread sync_thread_;
  std::atomic<bool> sync_running_{false};
  std::atomic<bool> needs_sync_{false};
  std::condition_variable sync_cv_;
  std::mutex sync_mutex_;
};

}  // namespace nvecd::storage
