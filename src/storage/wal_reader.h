/**
 * @file wal_reader.h
 * @brief Tailing reader over a WriteAheadLog's segment files
 *
 * The reader opens segment files through its own descriptors, so reading never
 * blocks Append. Records come back as their on-disk bytes (length, crc32 and
 * body), ready to be written to another log unchanged. A record whose bytes are
 * not completely on disk yet reads as "not yet", never as an error.
 *
 * The reader does not protect what it has still to read from Truncate; the
 * caller holds a WriteAheadLog pin for that.
 */

#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "storage/wal.h"

namespace nvecd::storage {

class WalReader {
 public:
  /**
   * @brief Position a reader at `from_seq`
   * @return kWalSequenceGap if `from_seq` is neither on disk nor the next sequence to be written
   */
  static Expected<WalReader, Error> Open(const WriteAheadLog& wal, uint64_t from_seq);

  WalReader(WalReader&& other) noexcept;
  WalReader& operator=(WalReader&& other) noexcept;
  WalReader(const WalReader&) = delete;
  WalReader& operator=(const WalReader&) = delete;
  ~WalReader();

  /**
   * @brief Read the next records with sequence <= up_to_seq
   *
   * The records' on-disk bytes are concatenated into `raw` (replacing its
   * contents). Reading stops before a record that would take `raw` past
   * `max_bytes`, except that a single record is always returned whole.
   *
   * @param first_seq Set to the sequence of the first returned record
   * @return Number of records; 0 means none are available yet
   */
  Expected<uint32_t, Error> ReadBatch(uint64_t up_to_seq, size_t max_bytes, std::vector<uint8_t>* raw,
                                      uint64_t* first_seq);

 private:
  WalReader(const WriteAheadLog* wal, uint64_t from_seq) : wal_(wal), next_seq_(from_seq) {}

  /// Open the segment holding next_seq_.
  Expected<void, Error> OpenSegmentForNext();
  void CloseSegment();

  const WriteAheadLog* wal_ = nullptr;
  uint64_t next_seq_ = 0;
  int fd_ = -1;
  uint32_t file_number_ = 0;
  std::string path_;
  off_t offset_ = 0;
  std::optional<uint64_t> previous_sequence_;
};

}  // namespace nvecd::storage
