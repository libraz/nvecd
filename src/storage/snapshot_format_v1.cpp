/**
 * @file snapshot_format_v1.cpp
 * @brief Snapshot file format Version 1 implementation
 */

#include "storage/snapshot_format_v1.h"

#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_set>
#include <vector>

#include "events/index_ingest.h"
#include "storage/snapshot_section_codec.h"
#include "utils/path_utils.h"
#include "utils/structured_log.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nvecd::storage::snapshot_v1 {

using namespace utils;
using namespace detail;

namespace {

/// Store section names as they appear on disk.
constexpr const char* kEventsStoreName = "events";
constexpr const char* kCoOccurrenceStoreName = "co_occurrence";
constexpr const char* kVectorsStoreName = "vectors";
constexpr const char* kMetadataStoreName = "metadata";
constexpr const char* kDeletedItemsStoreName = "deleted_items";
constexpr const char* kItemScoresStoreName = "item_scores";

/// Every store section of a version 2 snapshot, in the order it must appear.
constexpr std::array<const char*, 6> kVersion2StoreOrder = {kEventsStoreName,       kCoOccurrenceStoreName,
                                                            kVectorsStoreName,      kMetadataStoreName,
                                                            kDeletedItemsStoreName, kItemScoresStoreName};

/// Format version whose snapshots hold only the first kVersion1StoreCount stores, in any order.
constexpr uint32_t kVersion1 = 1;
constexpr size_t kVersion1StoreCount = 4;

/// Whether @p name is one of the first @p store_count entries of kVersion2StoreOrder.
bool IsKnownStore(const std::string& name, size_t store_count) {
  const auto end = kVersion2StoreOrder.begin() + static_cast<std::ptrdiff_t>(store_count);
  return std::find(kVersion2StoreOrder.begin(), end, name) != end;
}

/// @brief Absolute file offset of the file_crc32 field in the V1 header.
/// kFixedHeaderSize (8) + header_size(4) + flags(4) + snapshot_timestamp(8) + total_file_size(8) = 32
constexpr size_t kFileCRC32Offset = snapshot_format::kFixedHeaderSize + 24;

/**
 * @brief Running whole-file CRC32 built from the bytes as they are written or read
 *
 * The file CRC32 covers the file with its own field zeroed, so both directions
 * can fold bytes in file order and compare once at the end instead of making a
 * separate pass over the finished file.
 */
class FileCrc {
 public:
  void Fold(const void* data, size_t length) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* cursor = reinterpret_cast<const Bytef*>(data);
    size_t remaining = length;
    while (remaining > 0) {
      // zlib takes a uInt length, which is narrower than a section can be.
      const auto chunk = static_cast<uInt>(std::min<size_t>(remaining, kFoldChunkBytes));
      crc_ = crc32(crc_, cursor, chunk);
      cursor += chunk;
      remaining -= chunk;
    }
    length_ += length;
  }

  /// Append a run whose CRC32 and length are already known.
  void FoldRun(uint32_t run_crc, uint64_t run_length) {
    crc_ = crc32_combine(crc_, run_crc, static_cast<z_off_t>(run_length));
    length_ += run_length;
  }

  [[nodiscard]] uint32_t Value() const { return static_cast<uint32_t>(crc_); }
  [[nodiscard]] uint64_t Length() const { return length_; }

 private:
  static constexpr size_t kFoldChunkBytes = 1U << 20;

  uLong crc_ = crc32(0L, Z_NULL, 0);
  uint64_t length_ = 0;
};

Expected<uint32_t, Error> CalculateFileCRC32Streaming(std::istream& input_stream, uint64_t file_size) {
  input_stream.clear();
  input_stream.seekg(0, std::ios::beg);
  if (!input_stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to seek snapshot for CRC32"));
  }

  std::array<char, 64 * 1024> buffer{};
  uint64_t offset = 0;
  uLong crc = crc32(0L, Z_NULL, 0);
  while (offset < file_size) {
    const size_t chunk_size = static_cast<size_t>(std::min<uint64_t>(buffer.size(), file_size - offset));
    input_stream.read(buffer.data(), static_cast<std::streamsize>(chunk_size));
    if (input_stream.gcount() != static_cast<std::streamsize>(chunk_size)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to stream snapshot CRC32"));
    }
    const uint64_t crc_begin = kFileCRC32Offset;
    const uint64_t crc_end = crc_begin + sizeof(uint32_t);
    const uint64_t chunk_end = offset + chunk_size;
    if (offset < crc_end && chunk_end > crc_begin) {
      const size_t zero_begin = static_cast<size_t>(std::max<uint64_t>(offset, crc_begin) - offset);
      const size_t zero_end = static_cast<size_t>(std::min<uint64_t>(chunk_end, crc_end) - offset);
      std::fill(buffer.begin() + static_cast<ptrdiff_t>(zero_begin), buffer.begin() + static_cast<ptrdiff_t>(zero_end),
                '\0');
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    crc = crc32(crc, reinterpret_cast<const Bytef*>(buffer.data()), static_cast<uInt>(chunk_size));
    offset = chunk_end;
  }
  return static_cast<uint32_t>(crc);
}

/// Bytes between the read position and the end of the stream; 0 when either cannot be determined.
uint64_t RemainingBytes(std::istream& input_stream) {
  return QueryRemainingBytes(input_stream).value_or(0);
}

/// Whether sections of @p version carry uint64 length fields.
bool HasWideSectionLengths(uint32_t version) {
  return version >= snapshot_format::kFirstWideSectionLengthVersion;
}

/// Write a section length field as the current version lays it out.
bool WriteSectionLength(std::ostream& output_stream, uint64_t length) {
  std::vector<uint8_t> encoded;
  snapshot_format::EncodeSectionLength(length, encoded);
  return WriteRawBytes(output_stream, encoded.data(), encoded.size());
}

/// Write the magic number and version; false when the magic number did not reach the stream.
bool WriteFixedHeader(std::ostream& output_stream, uint32_t version) {
  output_stream.write(snapshot_format::kMagicNumber.data(), snapshot_format::kMagicNumber.size());
  if (!output_stream.good()) {
    return false;
  }
  WriteBinary(output_stream, version);
  return true;
}

Expected<void, Error> WriteSizedPayload(std::ostream& output_stream, const std::string& data, uint32_t limit,
                                        const std::string& label) {
  if (data.size() > limit) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpWriteError, label + " size exceeds maximum: " + std::to_string(data.size())));
  }
  const uint32_t crc = CalculateCRC32(data);
  if (!WriteSectionLength(output_stream, data.size()) || !WriteBinary(output_stream, crc)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write " + label + " header"));
  }
  if (!WriteRawBytes(output_stream, data.data(), data.size())) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write " + label + " data"));
  }
  return {};
}

bool IsFullyConsumed(std::istream& input_stream) {
  return input_stream.peek() == std::char_traits<char>::eof();
}

/**
 * @brief Output filter that forwards bytes onward and accumulates their CRC32
 *
 * Store sections are written straight into the snapshot file rather than being
 * built in memory first, so peak memory stays a constant buffer plus the store
 * itself instead of twice the serialized section. The size and CRC32 that
 * precede a section are only known once it ends, so they are written as
 * placeholders and patched afterwards; this filter supplies the CRC without a
 * second pass over the bytes.
 */
class CrcTeeStreambuf : public std::streambuf {
 public:
  explicit CrcTeeStreambuf(std::ostream& sink) : sink_(sink) {}

  [[nodiscard]] FileCrc& Tracker() { return crc_; }
  [[nodiscard]] uint32_t Crc() const { return crc_.Value(); }

 protected:
  std::streamsize xsputn(const char* data, std::streamsize count) override {
    sink_.write(data, count);
    if (!sink_.good()) {
      return 0;
    }
    crc_.Fold(data, static_cast<size_t>(count));
    return count;
  }

  int_type overflow(int_type ch) override {
    if (ch == traits_type::eof()) {
      return traits_type::not_eof(ch);
    }
    const char byte = static_cast<char>(ch);
    return xsputn(&byte, 1) == 1 ? ch : traits_type::eof();
  }

 private:
  std::ostream& sink_;
  FileCrc crc_;
};

/**
 * @brief Write a section as [size:u64][crc32:u32][payload], streaming the payload
 *
 * The bytes are identical to those produced by materializing the section first.
 *
 * @param output_stream Seekable destination
 * @param file_crc Whole-file checksum that receives the finished section in file order
 * @param label Section name used in error messages
 * @param serialize Callable invoked with the payload stream
 * @return Success, or the serializer's error / a kStorageDumpWriteError
 */
template <typename SerializeFn>
Expected<void, Error> WriteStreamedSection(std::ostream& output_stream, FileCrc& file_crc, const std::string& label,
                                           SerializeFn&& serialize) {
  const std::streampos header_pos = output_stream.tellp();
  if (header_pos == std::streampos(-1)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Cannot locate " + label + " header"));
  }
  const uint32_t placeholder_crc = 0;
  if (!WriteSectionLength(output_stream, 0) || !WriteBinary(output_stream, placeholder_crc)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write " + label + " header"));
  }
  const std::streampos data_pos = output_stream.tellp();

  uint32_t crc = 0;
  {
    CrcTeeStreambuf tee(output_stream);
    std::ostream tee_stream(&tee);
    auto serialized = serialize(tee_stream);
    if (!serialized) {
      return serialized;
    }
    tee_stream.flush();
    crc = tee.Crc();
  }
  if (!output_stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write " + label + " data"));
  }

  const std::streampos end_pos = output_stream.tellp();
  if (end_pos == std::streampos(-1)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Cannot locate the end of " + label));
  }
  const auto size = static_cast<uint64_t>(end_pos - data_pos);
  std::vector<uint8_t> encoded_size;
  snapshot_format::EncodeSectionLength(size, encoded_size);

  output_stream.seekp(header_pos, std::ios::beg);
  if (!WriteRawBytes(output_stream, encoded_size.data(), encoded_size.size()) || !WriteBinary(output_stream, crc)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to patch " + label + " header"));
  }
  file_crc.Fold(encoded_size.data(), encoded_size.size());
  file_crc.Fold(&crc, sizeof(uint32_t));
  file_crc.FoldRun(crc, size);
  output_stream.seekp(end_pos, std::ios::beg);
  if (!output_stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to resume after " + label + " header"));
  }
  return {};
}

Expected<void, Error> FailFileIntegrity(snapshot_format::IntegrityError* integrity_error, const std::string& message,
                                        ErrorCode code = ErrorCode::kStorageDumpReadError) {
  if (integrity_error != nullptr) {
    integrity_error->type = snapshot_format::CRCErrorType::FileCRC;
    integrity_error->message = message;
  }
  return MakeUnexpected(MakeError(code, message));
}

/**
 * @brief Check the header's size and CRC declarations against the file, without reading its bytes
 *
 * Leaves the stream positioned at the end of the file.
 */
Expected<void, Error> CheckFileBounds(std::istream& input_stream, const HeaderV1& header,
                                      snapshot_format::IntegrityError* integrity_error) {
  input_stream.seekg(0, std::ios::end);
  const auto end_position = input_stream.tellg();
  if (end_position < 0) {
    return FailFileIntegrity(integrity_error, "Failed to determine snapshot file size");
  }
  const auto actual_file_size = static_cast<uint64_t>(end_position);
  // The file is the only bound on what it may declare; every section length is checked against it.
  if (actual_file_size != header.total_file_size) {
    return FailFileIntegrity(integrity_error, "File size mismatch: expected " + std::to_string(header.total_file_size) +
                                                  ", got " + std::to_string(actual_file_size));
  }
  if ((header.flags & snapshot_format::flags_v1::kWithCRC) == 0) {
    return FailFileIntegrity(integrity_error, "Snapshot does not declare required CRC32 protection");
  }
  return {};
}

Expected<void, Error> CheckFileCrc(uint32_t actual_crc, const HeaderV1& header,
                                   snapshot_format::IntegrityError* integrity_error) {
  if (actual_crc != header.file_crc32) {
    return FailFileIntegrity(
        integrity_error,
        "File CRC32 mismatch: expected " + std::to_string(header.file_crc32) + ", got " + std::to_string(actual_crc),
        ErrorCode::kStorageCRCMismatch);
  }
  return {};
}

/**
 * @brief Verify the whole-file size and CRC32 recorded in the V1 header with a pass over the file.
 *
 * Used where the file is checked on its own (DUMP VERIFY) and to classify a
 * failed load, whose single-pass read cannot say whether the file was damaged.
 */
Expected<void, Error> VerifyFileLevelIntegrity(std::istream& input_stream, const HeaderV1& header,
                                               snapshot_format::IntegrityError* integrity_error) {
  auto bounds = CheckFileBounds(input_stream, header, integrity_error);
  if (!bounds) {
    return bounds;
  }
  auto computed_crc = CalculateFileCRC32Streaming(input_stream, header.total_file_size);
  if (!computed_crc) {
    return MakeUnexpected(computed_crc.error());
  }
  return CheckFileCrc(*computed_crc, header, integrity_error);
}

}  // namespace

// ============================================================================
// Header V1 Serialization
// ============================================================================

Expected<void, Error> WriteHeaderV1(std::ostream& output_stream, const HeaderV1& header) {
  FieldWriter fields(output_stream);
  fields(header.header_size, "Failed to write header size");
  fields(header.flags, "Failed to write header flags");
  fields(header.snapshot_timestamp, "Failed to write snapshot timestamp");
  fields(header.total_file_size, "Failed to write total file size");
  fields(header.file_crc32, "Failed to write file CRC32");
  fields(header.reserved, "Failed to write reserved field");
  return fields.Result();
}

Expected<void, Error> ReadHeaderV1(std::istream& input_stream, HeaderV1& header) {
  FieldReader fields(input_stream);
  fields(header.header_size, "Failed to read header size");
  fields(header.flags, "Failed to read header flags");
  fields(header.snapshot_timestamp, "Failed to read snapshot timestamp");
  fields(header.total_file_size, "Failed to read total file size");
  fields(header.file_crc32, "Failed to read file CRC32");
  fields(header.reserved, "Failed to read reserved field");
  return fields.Result();
}

// ============================================================================
// Statistics Serialization
// ============================================================================

Expected<void, Error> SerializeStatistics(std::ostream& output_stream, const SnapshotStatistics& stats) {
  FieldWriter fields(output_stream);
  fields(stats.total_contexts, "Failed to write total_contexts");
  fields(stats.total_events, "Failed to write total_events");
  fields(stats.total_co_occurrences, "Failed to write total_co_occurrences");
  fields(stats.total_vectors, "Failed to write total_vectors");
  fields(stats.total_bytes, "Failed to write total_bytes");
  fields(stats.snapshot_time_ms, "Failed to write snapshot_time_ms");
  return fields.Result();
}

Expected<void, Error> DeserializeStatistics(std::istream& input_stream, SnapshotStatistics& stats) {
  FieldReader fields(input_stream);
  fields(stats.total_contexts, "Failed to read total_contexts");
  fields(stats.total_events, "Failed to read total_events");
  fields(stats.total_co_occurrences, "Failed to read total_co_occurrences");
  fields(stats.total_vectors, "Failed to read total_vectors");
  fields(stats.total_bytes, "Failed to read total_bytes");
  fields(stats.snapshot_time_ms, "Failed to read snapshot_time_ms");
  return fields.Result();
}

Expected<void, Error> SerializeStoreStatistics(std::ostream& output_stream, const StoreStatistics& stats) {
  FieldWriter fields(output_stream);
  fields(stats.item_count, "Failed to write item_count");
  fields(stats.memory_bytes, "Failed to write memory_bytes");
  fields(stats.last_update_time, "Failed to write last_update_time");
  return fields.Result();
}

Expected<void, Error> DeserializeStoreStatistics(std::istream& input_stream, StoreStatistics& stats) {
  FieldReader fields(input_stream);
  fields(stats.item_count, "Failed to read item_count");
  fields(stats.memory_bytes, "Failed to read memory_bytes");
  fields(stats.last_update_time, "Failed to read last_update_time");
  return fields.Result();
}

// ============================================================================
// Config Serialization
// ============================================================================

Expected<void, Error> SerializeConfig(std::ostream& output_stream, const config::Config& config) {
  FieldWriter fields(output_stream);
  // Events config
  fields(config.events.context_buffer_size, "Failed to write context_buffer_size");
  fields(config.events.decay_interval_sec, "Failed to write decay_interval_sec");
  fields(config.events.decay_factor, "Failed to write decay_factor");
  // Vectors config
  fields(config.vectors.index_presize_dimension, "Failed to write index_presize_dimension");
  fields(config.vectors.distance_metric, "Failed to write distance_metric");
  // Similarity config
  fields(config.similarity.default_top_k, "Failed to write default_top_k");
  fields(config.similarity.max_top_k, "Failed to write max_top_k");
  fields(config.similarity.fusion_vector_weight, "Failed to write fusion_vector_weight");
  fields(config.similarity.fusion_event_weight, "Failed to write fusion_event_weight");

  // Note: We only serialize the core configs (events, vectors, similarity)
  // Other configs (network, logging, etc.) are not persisted in snapshots

  return fields.Result();
}

Expected<void, Error> DeserializeConfig(std::istream& input_stream, config::Config& config) {
  FieldReader fields(input_stream);
  // Events config
  fields(config.events.context_buffer_size, "Failed to read context_buffer_size");
  fields(config.events.decay_interval_sec, "Failed to read decay_interval_sec");
  fields(config.events.decay_factor, "Failed to read decay_factor");
  // Vectors config
  fields(config.vectors.index_presize_dimension, "Failed to read index_presize_dimension");
  fields(config.vectors.distance_metric, "Failed to read distance_metric");
  // Similarity config
  fields(config.similarity.default_top_k, "Failed to read default_top_k");
  fields(config.similarity.max_top_k, "Failed to read max_top_k");
  fields(config.similarity.fusion_vector_weight, "Failed to read fusion_vector_weight");
  fields(config.similarity.fusion_event_weight, "Failed to read fusion_event_weight");

  return fields.Result();
}

namespace {

/// Reject a snapshot holding a state stamped at a decay position the index has not reached.
Expected<void, Error> CheckStatesAreNotAheadOfTheIndex(const events::EventStore& event_store,
                                                       const events::CoOccurrenceIndex& co_index) {
  const double index_decay_log = co_index.GetDecayLog();
  for (const auto& ctx : event_store.GetContextsByWriteRecency()) {
    for (const auto& state : event_store.GetStates(ctx)) {
      if (!(state.decay_log <= index_decay_log)) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "State of '" + state.item_id + "' in context '" + ctx +
                                                            "' is ahead of the co-occurrence index decay position"));
      }
    }
  }
  return {};
}

/// Keep the smaller of the current candidate and @p item_id, so the report does not depend on hash order.
void KeepSmallestOffender(const std::string& item_id, std::string& offending) {
  if (offending.empty() || item_id < offending) {
    offending = item_id;
  }
}

/// KeepSmallestOffender() for an id that may or may not be deleted.
void NoteLiveDeletedItem(const std::unordered_set<std::string>& deleted, const std::string& item_id,
                         std::string& offending) {
  if (deleted.count(item_id) != 0) {
    KeepSmallestOffender(item_id, offending);
  }
}

/// Reject a snapshot whose deleted ids still appear in any other section.
Expected<void, Error> CheckDeletedItemsHaveNoLiveState(const events::EventStore& event_store,
                                                       const events::CoOccurrenceIndex& co_index,
                                                       const vectors::VectorStore& vector_store,
                                                       const vectors::MetadataStore& metadata_store) {
  const std::vector<std::string> deleted_list = event_store.GetDeletedItems();
  if (deleted_list.empty()) {
    return {};
  }
  const std::unordered_set<std::string> deleted(deleted_list.begin(), deleted_list.end());
  std::string offending;
  for (const auto& ctx : event_store.GetContextsByWriteRecency()) {
    for (const auto& state : event_store.GetStates(ctx)) {
      NoteLiveDeletedItem(deleted, state.item_id, offending);
    }
  }
  // Rows are restored one direction at a time, so neighbours are checked as well as row owners.
  for (const auto& item_id : co_index.GetRowItems()) {
    NoteLiveDeletedItem(deleted, item_id, offending);
    const auto row = co_index.GetRawRow(item_id);
    if (!row.has_value()) {
      continue;
    }
    for (const auto& entry : row->neighbors) {
      NoteLiveDeletedItem(deleted, entry.first, offending);
    }
  }
  for (const auto& entry : co_index.GetStoredItemScores()) {
    NoteLiveDeletedItem(deleted, entry.first, offending);
  }
  {
    auto metadata_lock = metadata_store.AcquireReadLock();
    const auto& all_metadata = metadata_store.GetAll();
    for (const auto& item_id : deleted_list) {
      if (vector_store.HasVector(item_id) || all_metadata.count(item_id) != 0) {
        KeepSmallestOffender(item_id, offending);
      }
    }
  }
  if (!offending.empty()) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, "Deleted item '" + offending + "' has live state"));
  }
  return {};
}

}  // namespace

// ============================================================================
// Main Snapshot Write/Read Functions
// ============================================================================

namespace {

/// Snapshot file stream plus the running checksum of everything written after the header.
struct SnapshotSink {
  explicit SnapshotSink(std::ostream& file_stream) : file(file_stream), tee(file_stream), tracked(&tee) {}

  std::ostream& file;    ///< The seekable file; streamed sections patch their headers here
  CrcTeeStreambuf tee;   ///< Forwards to `file` and folds each byte into the checksum
  std::ostream tracked;  ///< Writes through `tee`
  FileCrc& Crc() { return tee.Tracker(); }
};

/// Write one store section: name, optional statistics, then the streamed payload.
template <typename SerializeFn>
Expected<void, Error> WriteStoreSection(SnapshotSink& sink, const std::string& store_name, const std::string& label,
                                        const std::unordered_map<std::string, StoreStatistics>* store_stats,
                                        uint32_t max_stats_size, SerializeFn&& serialize) {
  WriteString(sink.tracked, store_name);
  if (store_stats != nullptr && store_stats->count(store_name) > 0) {
    std::ostringstream store_stats_ss;
    auto store_stats_result = SerializeStoreStatistics(store_stats_ss, store_stats->at(store_name));
    if (!store_stats_result) {
      return store_stats_result;
    }
    auto stats_write =
        WriteSizedPayload(sink.tracked, store_stats_ss.str(), max_stats_size, label + " store statistics");
    if (!stats_write) {
      return stats_write;
    }
  } else {
    WriteSectionLength(sink.tracked, 0);  // No store stats
  }
  return WriteStreamedSection(sink.file, sink.Crc(), label + " store", std::forward<SerializeFn>(serialize));
}

/// A snapshot opened for reading with its fixed header and V1 header parsed.
struct OpenedSnapshot {
  SecureFileDescriptor fd;  ///< Keeps the validated inode open behind `stream`
  std::ifstream stream;     ///< Positioned at the first section
  uint32_t version = 0;
  HeaderV1 header;
};

Expected<OpenedSnapshot, Error> OpenSnapshotWithHeader(const std::string& filepath) {
  auto storage_target_result = PrivateStorageTarget::Open(filepath);
  if (!storage_target_result) {
    return MakeUnexpected(storage_target_result.error());
  }
  auto storage_target = std::move(storage_target_result.value());
  auto snapshot_fd_result = storage_target.OpenRegularFileReadOnly();
  if (!snapshot_fd_result) {
    return MakeUnexpected(snapshot_fd_result.error());
  }
  OpenedSnapshot opened;
  opened.fd = std::move(snapshot_fd_result.value());
  opened.stream.open(opened.fd.StreamPath(), std::ios::binary);
  if (!opened.stream) {
    return MakeUnexpected(MakeError(
        ErrorCode::kStorageDumpReadError,
        "Failed to open validated snapshot inode for reading: " + filepath + " (" + std::strerror(errno) + ")"));
  }

  // Read and verify fixed header (magic + version)
  std::array<char, 4> magic{};
  opened.stream.read(magic.data(), magic.size());
  if (!opened.stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read magic number"));
  }
  if (magic != snapshot_format::kMagicNumber) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Invalid magic number"));
  }
  if (!ReadBinary(opened.stream, opened.version)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read version"));
  }
  if (opened.version < snapshot_format::kMinSupportedVersion ||
      opened.version > snapshot_format::kMaxSupportedVersion) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageVersionMismatch, "Unsupported version: " + std::to_string(opened.version)));
  }

  auto read_header_result = ReadHeaderV1(opened.stream, opened.header);
  if (!read_header_result) {
    return MakeUnexpected(read_header_result.error());
  }
  return opened;
}

/// CRC error class reported for a mismatch in the named store's data section.
snapshot_format::CRCErrorType StoreDataCrcErrorType(const std::string& store_name) {
  if (store_name == kEventsStoreName) {
    return snapshot_format::CRCErrorType::EventStoreCRC;
  }
  if (store_name == kCoOccurrenceStoreName) {
    return snapshot_format::CRCErrorType::CoOccurrenceCRC;
  }
  if (store_name == kVectorsStoreName) {
    return snapshot_format::CRCErrorType::VectorStoreCRC;
  }
  if (store_name == kMetadataStoreName) {
    return snapshot_format::CRCErrorType::MetadataStoreCRC;
  }
  if (store_name == kDeletedItemsStoreName) {
    return snapshot_format::CRCErrorType::DeletedItemsCRC;
  }
  if (store_name == kItemScoresStoreName) {
    return snapshot_format::CRCErrorType::ItemScoresCRC;
  }
  return snapshot_format::CRCErrorType::FileCRC;
}

/// Where a sized section sits in the file, for bounds checks and error reporting.
struct SectionSpec {
  std::string label;  ///< Names the section in error messages
  uint64_t max_size = 0;
  snapshot_format::CRCErrorType crc_error_type = snapshot_format::CRCErrorType::FileCRC;
  std::string store_name;  ///< Empty for sections that belong to no store
};

/// Read a section whose size and CRC32 were already parsed: bound it, read it, verify its CRC32.
Expected<std::string, Error> ReadCheckedSection(std::istream& input_stream, FileCrc& file_crc, uint64_t size,
                                                uint32_t expected_crc, const SectionSpec& spec,
                                                snapshot_format::IntegrityError* integrity_error) {
  if (size > spec.max_size) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, spec.label + " size exceeds maximum: " + std::to_string(size)));
  }
  auto length_valid = snapshot_format::ValidateSectionLength(size, RemainingBytes(input_stream));
  if (!length_valid) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, spec.label + ": " + length_valid.error().message()));
  }
  if (size > static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max())) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, spec.label + " does not fit in memory"));
  }
  std::string data(static_cast<size_t>(size), '\0');
  input_stream.read(data.data(), static_cast<std::streamsize>(size));
  if (!input_stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read " + spec.label));
  }
  const uint32_t actual_crc = CalculateCRC32(data);
  if (actual_crc != expected_crc) {
    const std::string message = "CRC32 mismatch in " + spec.label + ": expected " + std::to_string(expected_crc) +
                                ", got " + std::to_string(actual_crc);
    if (integrity_error != nullptr) {
      integrity_error->type = spec.crc_error_type;
      if (!spec.store_name.empty()) {
        integrity_error->store_name = spec.store_name;
      }
      integrity_error->message = message;
    }
    return MakeUnexpected(MakeError(ErrorCode::kStorageCRCMismatch, message));
  }
  file_crc.FoldRun(actual_crc, size);
  return data;
}

/// Read a fixed-size field and fold its bytes into the file checksum.
template <typename T>
bool ReadFolded(std::istream& input_stream, FileCrc& file_crc, T& value) {
  if (!ReadBinary(input_stream, value)) {
    return false;
  }
  file_crc.Fold(&value, sizeof(T));
  return true;
}

/// Read a section length field as @p version lays it out and fold its bytes into the file checksum.
bool ReadSectionLengthFolded(std::istream& input_stream, FileCrc& file_crc, uint32_t version, uint64_t& length) {
  if (HasWideSectionLengths(version)) {
    return ReadFolded(input_stream, file_crc, length);
  }
  uint32_t narrow = 0;
  if (!ReadFolded(input_stream, file_crc, narrow)) {
    return false;
  }
  length = narrow;
  return true;
}

/// Read a length-prefixed string and fold its bytes into the file checksum.
bool ReadStringFolded(std::istream& input_stream, FileCrc& file_crc, std::string& str) {
  if (!ReadString(input_stream, str)) {
    return false;
  }
  const auto length = static_cast<uint32_t>(str.size());
  file_crc.Fold(&length, sizeof(length));
  file_crc.Fold(str.data(), str.size());
  return true;
}

/// Fold the bytes before the first section into the file checksum, with the CRC field zeroed.
Expected<void, Error> FoldHeaderPrefix(std::istream& input_stream, std::streampos sections_begin, FileCrc& file_crc) {
  std::string prefix(static_cast<size_t>(sections_begin), '\0');
  input_stream.clear();
  input_stream.seekg(0, std::ios::beg);
  input_stream.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
  if (!input_stream.good()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to re-read snapshot header"));
  }
  std::fill_n(prefix.begin() + static_cast<ptrdiff_t>(kFileCRC32Offset), sizeof(uint32_t), '\0');
  file_crc.Fold(prefix.data(), prefix.size());
  return {};
}

}  // namespace

Expected<void, Error> WriteSnapshotV1(const std::string& filepath, const config::Config& config,
                                      const events::EventStore& event_store, const events::CoOccurrenceIndex& co_index,
                                      const vectors::VectorStore& vector_store, const SnapshotStatistics* stats,
                                      const std::unordered_map<std::string, StoreStatistics>* store_stats,
                                      const vectors::MetadataStore* metadata_store, bool suppress_logging,
                                      const SnapshotWriteLimits* limits) {
  const SnapshotWriteLimits default_limits;
  const auto& write_limits = limits != nullptr ? *limits : default_limits;
  const uint32_t max_config_size = std::min(kMaxConfigSize, write_limits.max_config_size);
  const uint32_t max_stats_size = std::min(kMaxStatsSize, write_limits.max_stats_size);
  const uint32_t max_store_stats_size = std::min(kMaxStoreStatsSize, write_limits.max_store_stats_size);
  auto storage_target_result = PrivateStorageTarget::Open(filepath);
  if (!storage_target_result) {
    return MakeUnexpected(storage_target_result.error());
  }
  auto storage_target = std::move(storage_target_result.value());
  const std::string resolved_filepath = storage_target.DisplayPath();

  auto temp_file_result = storage_target.CreateTemporaryFile();
  if (!temp_file_result) {
    return MakeUnexpected(temp_file_result.error());
  }
  auto temp_file = std::move(temp_file_result.value());
  const std::string temp_stream_path = temp_file.StreamPath();

  // The /dev/fd path refers to the already validated open inode. It cannot be
  // redirected by replacing the temporary directory entry.
  std::ofstream output_stream(temp_stream_path, std::ios::binary | std::ios::trunc);
  if (!output_stream) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpWriteError,
                  "Failed to open secure temporary snapshot stream (" + std::string(std::strerror(errno)) + ")"));
  }

  // Write fixed header (magic + version)
  const uint32_t version = snapshot_format::kCurrentVersion;
  if (!WriteFixedHeader(output_stream, version)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write magic number"));
  }

  // Prepare V1 header (we'll update CRC32 and file size later)
  HeaderV1 header;
  header.flags = snapshot_format::flags_v1::kWithCRC;
  if (stats != nullptr) {
    header.flags |= snapshot_format::flags_v1::kWithStatistics;
  }
  header.snapshot_timestamp = static_cast<uint64_t>(std::time(nullptr));

  // Calculate header size
  std::ostringstream header_ss;
  auto header_result = WriteHeaderV1(header_ss, header);
  if (!header_result) {
    return header_result;
  }
  auto header_size = CheckedSizeToU32(header_ss.str().size(), kMaxConfigSize, "snapshot header");
  if (!header_size) {
    return MakeUnexpected(header_size.error());
  }
  header.header_size = *header_size;

  // Write V1 header (with placeholder values)
  auto write_header_result = WriteHeaderV1(output_stream, header);
  if (!write_header_result) {
    return write_header_result;
  }

  // Everything past the header is folded into the file checksum as it is written.
  SnapshotSink sink(output_stream);

  // Write config section
  std::ostringstream config_ss;
  auto config_result = SerializeConfig(config_ss, config);
  if (!config_result) {
    return config_result;
  }
  std::string config_data = config_ss.str();
  auto config_write = WriteSizedPayload(sink.tracked, config_data, max_config_size, "config section");
  if (!config_write) {
    return config_write;
  }

  // Write statistics section (if provided)
  if (stats != nullptr) {
    std::ostringstream stats_ss;
    auto stats_result = SerializeStatistics(stats_ss, *stats);
    if (!stats_result) {
      return stats_result;
    }
    std::string stats_data = stats_ss.str();
    auto stats_write = WriteSizedPayload(sink.tracked, stats_data, max_stats_size, "statistics section");
    if (!stats_write) {
      return stats_write;
    }
  }

  // Write store data section: every store, in kVersion2StoreOrder
  auto store_count = static_cast<uint32_t>(kVersion2StoreOrder.size());
  WriteBinary(sink.tracked, store_count);

  auto events_write =
      WriteStoreSection(sink, kEventsStoreName, "events", store_stats, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeEventStore(section, event_store); });
  if (!events_write) {
    return events_write;
  }

  auto co_occurrence_write =
      WriteStoreSection(sink, kCoOccurrenceStoreName, "co-occurrence", store_stats, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeCoOccurrenceIndex(section, co_index); });
  if (!co_occurrence_write) {
    return co_occurrence_write;
  }

  auto vectors_write =
      WriteStoreSection(sink, kVectorsStoreName, "vectors", store_stats, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeVectorStore(section, vector_store); });
  if (!vectors_write) {
    return vectors_write;
  }

  vectors::MetadataStore empty_metadata_store;
  const auto& written_metadata = metadata_store != nullptr ? *metadata_store : empty_metadata_store;
  auto metadata_write =
      WriteStoreSection(sink, kMetadataStoreName, "metadata", nullptr, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeMetadataStore(section, written_metadata); });
  if (!metadata_write) {
    return metadata_write;
  }

  auto deleted_items_write =
      WriteStoreSection(sink, kDeletedItemsStoreName, "deleted items", store_stats, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeDeletedItems(section, event_store); });
  if (!deleted_items_write) {
    return deleted_items_write;
  }

  auto item_scores_write =
      WriteStoreSection(sink, kItemScoresStoreName, "item scores", store_stats, max_store_stats_size,
                        [&](std::ostream& section) { return SerializeItemScores(section, co_index); });
  if (!item_scores_write) {
    return item_scores_write;
  }

  // Check stream state after all store writes
  if (!output_stream.good()) {
    output_stream.close();
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Stream error during snapshot write"));
  }

  // Calculate total file size
  header.total_file_size = static_cast<uint64_t>(output_stream.tellp());

  // Rewrite the header with the final total_file_size (file_crc32 still 0 as placeholder)
  output_stream.seekp(snapshot_format::kFixedHeaderSize, std::ios::beg);
  auto rewrite_header_result = WriteHeaderV1(output_stream, header);
  if (!rewrite_header_result) {
    return rewrite_header_result;
  }

  // The file CRC32 is the checksum of the final prefix followed by the body folded above.
  std::ostringstream prefix_ss;
  WriteFixedHeader(prefix_ss, version);
  auto prefix_result = WriteHeaderV1(prefix_ss, header);
  if (!prefix_result) {
    return prefix_result;
  }
  const std::string prefix = prefix_ss.str();
  FileCrc prefix_crc;
  prefix_crc.Fold(prefix.data(), prefix.size());
  prefix_crc.FoldRun(sink.Crc().Value(), sink.Crc().Length());
  header.file_crc32 = prefix_crc.Value();

  output_stream.seekp(static_cast<std::streamoff>(kFileCRC32Offset), std::ios::beg);
  if (!WriteBinary(output_stream, header.file_crc32)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write snapshot file CRC32"));
  }

  // Close file to flush all data and surface buffered write failures.
  output_stream.close();
  if (output_stream.fail()) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to close snapshot temp file"));
  }

#ifndef _WIN32
  // Persist the same opened inode that was written.
  if (::fsync(temp_file.Get()) != 0) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError,
                                    "Failed to fsync snapshot temp file: " + std::string(std::strerror(errno))));
  }
#endif

  auto publish_result = storage_target.Publish(temp_file);
  if (!publish_result) {
    return publish_result;
  }

#ifndef _WIN32
  auto directory_sync_result = storage_target.FsyncDirectory();
  if (!directory_sync_result) {
    return directory_sync_result;
  }
#endif

  // Skip spdlog when running on a post-fork child path, where the logger is
  // not safe to touch (see suppress_logging in WriteSnapshotV1's docs).
  if (!suppress_logging) {
    LogStorageInfo(utils::kLogOpSnapshotWrite, "Snapshot written successfully to " + resolved_filepath);
  }
  return {};
}

namespace {

/// Drop what the store's limits no longer admit and retract what the store reports for it.
void EnforceStoreLimits(events::EventStore& event_store, events::CoOccurrenceIndex& co_index) {
  const auto before = event_store.GetStatistics();
  const auto started = std::chrono::steady_clock::now();

  auto evicted = event_store.EnforceLimits();
  const auto options = events::MakeIngestOptions(event_store.GetConfig());
  for (auto& group : evicted) {
    co_index.RetractLeadingStates(std::move(group.states), group.dropped, options);
  }

  const auto after = event_store.GetStatistics();
  const uint64_t contexts = after.contexts_evicted - before.contexts_evicted;
  const uint64_t states = after.states_evicted - before.states_evicted;
  if (contexts == 0 && states == 0) {
    return;
  }
  const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - started;
  StructuredLog()
      .Event(kLogSnapshotLimitsEnforced)
      .Field(utils::kLogFieldContexts, contexts)
      .Field(utils::kLogFieldStates, states)
      .Field(utils::kLogFieldElapsedMs, elapsed.count())
      .Info();
}

/// Parse every section of an opened snapshot, folding the bytes read into the file checksum.
Expected<void, Error> ReadSnapshotSections(OpenedSnapshot& opened, const std::string& filepath, config::Config& config,
                                           events::EventStore& event_store, events::CoOccurrenceIndex& co_index,
                                           vectors::VectorStore& vector_store, SnapshotStatistics* stats,
                                           std::unordered_map<std::string, StoreStatistics>* store_stats,
                                           snapshot_format::IntegrityError* integrity_error,
                                           vectors::MetadataStore* metadata_store) {
  std::ifstream& input_stream = opened.stream;
  const HeaderV1& header = opened.header;

  {
    // The size and CRC declarations are checked up front; the CRC value itself
    // is checked once every section has been read, so the file is read once.
    const auto sections_begin = input_stream.tellg();
    auto bounds_result = CheckFileBounds(input_stream, header, integrity_error);
    if (!bounds_result) {
      return bounds_result;
    }
    FileCrc file_crc;
    auto prefix_result = FoldHeaderPrefix(input_stream, sections_begin, file_crc);
    if (!prefix_result) {
      return prefix_result;
    }

    // Read config section
    uint64_t config_size = 0;
    uint32_t config_crc = 0;
    if (!ReadSectionLengthFolded(input_stream, file_crc, opened.version, config_size)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read config size"));
    }
    if (!ReadFolded(input_stream, file_crc, config_crc)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read config CRC"));
    }
    auto config_data = ReadCheckedSection(
        input_stream, file_crc, config_size, config_crc,
        {"config section", kMaxConfigSize, snapshot_format::CRCErrorType::ConfigCRC, ""}, integrity_error);
    if (!config_data) {
      return MakeUnexpected(config_data.error());
    }
    std::istringstream config_ss(*config_data);
    auto deserialize_config_result = DeserializeConfig(config_ss, config);
    if (!deserialize_config_result) {
      return deserialize_config_result;
    }
    if (!IsFullyConsumed(config_ss)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Trailing bytes in config section"));
    }

    // Read statistics section (if present)
    if ((header.flags & snapshot_format::flags_v1::kWithStatistics) != 0) {
      uint64_t stats_size = 0;
      uint32_t stats_crc = 0;
      if (!ReadSectionLengthFolded(input_stream, file_crc, opened.version, stats_size)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read statistics size"));
      }
      if (!ReadFolded(input_stream, file_crc, stats_crc)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read statistics CRC"));
      }
      auto stats_data = ReadCheckedSection(
          input_stream, file_crc, stats_size, stats_crc,
          {"statistics section", kMaxStatsSize, snapshot_format::CRCErrorType::StatsCRC, ""}, integrity_error);
      if (!stats_data) {
        return MakeUnexpected(stats_data.error());
      }
      if (stats != nullptr) {
        std::istringstream stats_ss(*stats_data);
        auto deserialize_stats_result = DeserializeStatistics(stats_ss, *stats);
        if (!deserialize_stats_result) {
          return deserialize_stats_result;
        }
        if (!IsFullyConsumed(stats_ss)) {
          return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Trailing bytes in statistics section"));
        }
      }
    }

    // Read store data section
    uint32_t store_count = 0;
    if (!ReadFolded(input_stream, file_crc, store_count)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read store count"));
    }
    const bool is_version1 = opened.version == kVersion1;
    if (is_version1 && (store_count < 3 || store_count > kVersion1StoreCount)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Snapshot store count must be between 3 and " +
                                                                            std::to_string(kVersion1StoreCount)));
    }
    if (!is_version1 && store_count != kVersion2StoreOrder.size()) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                      "Snapshot store count must be " + std::to_string(kVersion2StoreOrder.size()) +
                                          " for version " + std::to_string(opened.version)));
    }

    std::unordered_set<std::string> seen_stores;
    vectors::MetadataStore discarded_metadata_store;
    for (uint32_t store_idx = 0; store_idx < store_count; ++store_idx) {
      // Read store name
      std::string store_name;
      if (!ReadStringFolded(input_stream, file_crc, store_name)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read store name"));
      }
      if (!IsKnownStore(store_name, is_version1 ? kVersion1StoreCount : kVersion2StoreOrder.size())) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Unknown store name: '" + store_name + "'"));
      }
      // Each reader clears its own store, so a later events or co_occurrence
      // section would erase deleted ids or item scores read before it.
      if (!is_version1 && store_name != kVersion2StoreOrder[store_idx]) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Snapshot store '" + store_name + "' is out of order"));
      }
      if (!seen_stores.insert(store_name).second) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Duplicate store section: '" + store_name + "'"));
      }

      // Read store statistics (if present)
      uint64_t store_stats_size = 0;
      if (!ReadSectionLengthFolded(input_stream, file_crc, opened.version, store_stats_size)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                        "Failed to read store statistics size for '" + store_name + "'"));
      }
      if (store_stats_size > 0) {
        uint32_t store_stats_crc = 0;
        if (!ReadFolded(input_stream, file_crc, store_stats_crc)) {
          return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                          "Failed to read store statistics CRC for '" + store_name + "'"));
        }
        auto store_stats_data = ReadCheckedSection(input_stream, file_crc, store_stats_size, store_stats_crc,
                                                   {"store statistics for '" + store_name + "'", kMaxStoreStatsSize,
                                                    snapshot_format::CRCErrorType::StoreStatsCRC, store_name},
                                                   integrity_error);
        if (!store_stats_data) {
          return MakeUnexpected(store_stats_data.error());
        }
        if (store_stats != nullptr) {
          std::istringstream store_stats_ss(*store_stats_data);
          StoreStatistics parsed_stats;
          auto deserialize_store_stats_result = DeserializeStoreStatistics(store_stats_ss, parsed_stats);
          if (!deserialize_store_stats_result) {
            return deserialize_store_stats_result;
          }
          if (!IsFullyConsumed(store_stats_ss)) {
            return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                            "Trailing bytes in store statistics for '" + store_name + "'"));
          }
          (*store_stats)[store_name] = parsed_stats;
        }
      }

      // Read store data
      uint64_t store_data_size = 0;
      uint32_t store_data_crc = 0;
      if (!ReadSectionLengthFolded(input_stream, file_crc, opened.version, store_data_size)) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Failed to read store data size for '" + store_name + "'"));
      }
      if (!ReadFolded(input_stream, file_crc, store_data_crc)) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Failed to read store data CRC for '" + store_name + "'"));
      }
      auto store_data = ReadCheckedSection(input_stream, file_crc, store_data_size, store_data_crc,
                                           {"store data for '" + store_name + "'", std::numeric_limits<uint64_t>::max(),
                                            StoreDataCrcErrorType(store_name), store_name},
                                           integrity_error);
      if (!store_data) {
        return MakeUnexpected(store_data.error());
      }

      // Parse the bytes that were already read rather than handing them to an
      // istringstream, which would copy the whole section a second time.
      BufferViewStreambuf store_data_buffer(store_data->data(), store_data->size());
      std::istream store_data_ss(&store_data_buffer);

      // Deserialize based on store name
      if (store_name == kEventsStoreName) {
        auto deserialize_result = DeserializeEventStore(store_data_ss, event_store, opened.version);
        if (!deserialize_result) {
          return deserialize_result;
        }
      } else if (store_name == kCoOccurrenceStoreName) {
        auto deserialize_result = DeserializeCoOccurrenceIndex(store_data_ss, co_index, opened.version);
        if (!deserialize_result) {
          return deserialize_result;
        }
      } else if (store_name == kVectorsStoreName) {
        auto deserialize_result = DeserializeVectorStore(store_data_ss, vector_store);
        if (!deserialize_result) {
          return deserialize_result;
        }
      } else if (store_name == kMetadataStoreName) {
        auto& metadata_target = metadata_store != nullptr ? *metadata_store : discarded_metadata_store;
        auto deserialize_result = DeserializeMetadataStore(store_data_ss, metadata_target);
        if (!deserialize_result) {
          return deserialize_result;
        }
      } else if (store_name == kDeletedItemsStoreName) {
        auto deserialize_result = DeserializeDeletedItems(store_data_ss, event_store);
        if (!deserialize_result) {
          return deserialize_result;
        }
      } else if (store_name == kItemScoresStoreName) {
        auto deserialize_result = DeserializeItemScores(store_data_ss, co_index, opened.version);
        if (!deserialize_result) {
          return deserialize_result;
        }
      }
      if (!IsFullyConsumed(store_data_ss)) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Trailing bytes in store data for '" + store_name + "'"));
      }
    }

    for (const std::string required_store : {kEventsStoreName, kCoOccurrenceStoreName, kVectorsStoreName}) {
      if (seen_stores.count(required_store) == 0) {
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpReadError, "Missing required store: '" + required_store + "'"));
      }
    }
    auto live_state_result = CheckDeletedItemsHaveNoLiveState(
        event_store, co_index, vector_store, metadata_store != nullptr ? *metadata_store : discarded_metadata_store);
    if (!live_state_result) {
      return live_state_result;
    }
    auto state_position_result = CheckStatesAreNotAheadOfTheIndex(event_store, co_index);
    if (!state_position_result) {
      return state_position_result;
    }
    if (!IsFullyConsumed(input_stream)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Trailing bytes after final store section"));
    }

    auto crc_result = CheckFileCrc(file_crc.Value(), header, integrity_error);
    if (!crc_result) {
      return crc_result;
    }

    EnforceStoreLimits(event_store, co_index);

    // Edges and popularity values that fell below the retention bounds are dropped, whatever the version.
    co_index.Prune();

    LogStorageInfo(utils::kLogOpSnapshotRead, "Snapshot loaded successfully from " + filepath);
    return {};
  }
}

}  // namespace

Expected<void, Error> ReadSnapshotV1(const std::string& filepath, config::Config& config,
                                     events::EventStore& event_store, events::CoOccurrenceIndex& co_index,
                                     vectors::VectorStore& vector_store, SnapshotStatistics* stats,
                                     std::unordered_map<std::string, StoreStatistics>* store_stats,
                                     snapshot_format::IntegrityError* integrity_error,
                                     vectors::MetadataStore* metadata_store) {
  auto opened = OpenSnapshotWithHeader(filepath);
  if (!opened) {
    return MakeUnexpected(opened.error());
  }
  auto sections = ReadSnapshotSections(*opened, filepath, config, event_store, co_index, vector_store, stats,
                                       store_stats, integrity_error, metadata_store);
  if (sections) {
    return sections;
  }

  // The single pass cannot tell damage from a semantically invalid file, and a
  // damaged file is reported as such ahead of whatever the parse tripped over.
  opened->stream.clear();
  auto integrity = VerifyFileLevelIntegrity(opened->stream, opened->header, integrity_error);
  if (!integrity) {
    return integrity;
  }
  return sections;
}

Expected<void, Error> VerifySnapshotIntegrity(const std::string& filepath,
                                              snapshot_format::IntegrityError& integrity_error) {
  auto opened = OpenSnapshotWithHeader(filepath);
  if (!opened) {
    integrity_error.type = snapshot_format::CRCErrorType::FileCRC;
    integrity_error.message = opened.error().message();
    return MakeUnexpected(opened.error());
  }

  // Verify whole-file size and CRC32 via the shared helper.
  auto file_integrity_result = VerifyFileLevelIntegrity(opened->stream, opened->header, &integrity_error);
  if (!file_integrity_result) {
    return file_integrity_result;
  }

  LogStorageInfo(utils::kLogOpSnapshotVerify, "Snapshot integrity verified: " + filepath);
  return {};
}

Expected<void, Error> GetSnapshotInfo(const std::string& filepath, SnapshotInfo& info) {
  auto opened = OpenSnapshotWithHeader(filepath);
  if (!opened) {
    return MakeUnexpected(opened.error());
  }
  std::ifstream& input_stream = opened->stream;
  const HeaderV1& header = opened->header;

  info.version = opened->version;
  info.flags = header.flags;
  info.timestamp = header.snapshot_timestamp;
  info.file_size = header.total_file_size;
  info.has_statistics = (header.flags & snapshot_format::flags_v1::kWithStatistics) != 0;

  // Only the lengths matter here, so the checksum the reads fold into is discarded.
  FileCrc unused_crc;
  uint64_t config_size = 0;
  uint32_t config_crc = 0;
  if (!ReadSectionLengthFolded(input_stream, unused_crc, opened->version, config_size) ||
      !ReadBinary(input_stream, config_crc)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read config section header"));
  }
  auto config_length = snapshot_format::ValidateSectionLength(config_size, RemainingBytes(input_stream));
  if (!config_length) {
    return MakeUnexpected(config_length.error());
  }
  input_stream.seekg(static_cast<std::streamoff>(config_size), std::ios::cur);

  if (info.has_statistics) {
    uint64_t stats_size = 0;
    uint32_t stats_crc = 0;
    if (!ReadSectionLengthFolded(input_stream, unused_crc, opened->version, stats_size) ||
        !ReadBinary(input_stream, stats_crc)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read statistics section header"));
    }
    auto stats_length = snapshot_format::ValidateSectionLength(stats_size, RemainingBytes(input_stream));
    if (!stats_length) {
      return MakeUnexpected(stats_length.error());
    }
    input_stream.seekg(static_cast<std::streamoff>(stats_size), std::ios::cur);
  }

  if (!ReadBinary(input_stream, info.store_count)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read store count"));
  }

  return {};
}

}  // namespace nvecd::storage::snapshot_v1
