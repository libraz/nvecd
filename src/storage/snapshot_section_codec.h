/**
 * @file snapshot_section_codec.h
 * @brief Payload encoding primitives shared by the snapshot frame and the section codecs
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <istream>
#include <limits>
#include <optional>
#include <ostream>
#include <streambuf>
#include <string>

#include "storage/snapshot_format_v1.h"
#include "utils/structured_log.h"

namespace nvecd::storage::snapshot_v1::detail {

using utils::ErrorCode;
using utils::LogStorageError;
using utils::MakeError;
using utils::MakeUnexpected;

/**
 * @brief Read-only stream view over an existing buffer
 *
 * std::istringstream copies the string it is handed, so parsing a section that
 * had already been read into memory cost a second copy of it. This exposes the
 * bytes that are already there instead. Seeking is supported because the
 * section readers locate their own end through seekg/tellg.
 */
class BufferViewStreambuf : public std::streambuf {
 public:
  BufferViewStreambuf(char* data, size_t size) { setg(data, data, data + size); }

  /// Bytes between the get pointer and the end of the view.
  uint64_t Remaining() const { return static_cast<uint64_t>(egptr() - gptr()); }

 protected:
  pos_type seekoff(off_type offset, std::ios_base::seekdir direction, std::ios_base::openmode which) override {
    if ((which & std::ios_base::in) == 0) {
      return pos_type(off_type(-1));
    }
    off_type target = offset;
    if (direction == std::ios_base::cur) {
      target += gptr() - eback();
    } else if (direction == std::ios_base::end) {
      target += egptr() - eback();
    }
    if (target < 0 || target > egptr() - eback()) {
      return pos_type(off_type(-1));
    }
    setg(eback(), eback() + target, egptr());
    return pos_type(target);
  }

  pos_type seekpos(pos_type position, std::ios_base::openmode which) override {
    return seekoff(off_type(position), std::ios_base::beg, which);
  }
};

namespace {

constexpr uint32_t kMaxStringLength = 256 * 1024 * 1024;  // 256MB max for length-prefixed strings

/**
 * @brief Write binary data to stream
 */
template <typename T>
bool WriteBinary(std::ostream& output_stream, const T& value) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  output_stream.write(reinterpret_cast<const char*>(&value), sizeof(T));
  return output_stream.good();
}

/**
 * @brief Read binary data from stream
 */
template <typename T>
bool ReadBinary(std::istream& input_stream, T& value) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  input_stream.read(reinterpret_cast<char*>(&value), sizeof(T));
  return input_stream.good();
}

inline bool WriteRawBytes(std::ostream& output_stream, const void* data, size_t size) {
  if (static_cast<std::uintmax_t>(size) > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
    return false;
  }
  if (size > 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    output_stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  }
  return output_stream.good();
}

inline bool ReadRawBytes(std::istream& input_stream, void* data, size_t size) {
  if (static_cast<std::uintmax_t>(size) > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
    return false;
  }
  if (size > 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    input_stream.read(reinterpret_cast<char*>(data), static_cast<std::streamsize>(size));
  }
  return input_stream.good();
}

/// Bytes between the read position and the end of the stream; nullopt when either cannot be determined.
inline std::optional<uint64_t> QueryRemainingBytes(std::istream& input_stream) {
  // A good stream over a buffer view always seeks successfully, so the answer is the buffer's own count.
  if (input_stream.good()) {
    if (const auto* view = dynamic_cast<const BufferViewStreambuf*>(input_stream.rdbuf())) {
      return view->Remaining();
    }
  }
  const auto current = input_stream.tellg();
  if (current == std::istream::pos_type(-1)) {
    return std::nullopt;
  }
  input_stream.seekg(0, std::ios::end);
  const auto end = input_stream.tellg();
  input_stream.seekg(current, std::ios::beg);
  if (end == std::istream::pos_type(-1) || end < current) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(end - current);
}

inline bool HasRemainingBytes(std::istream& input_stream, uint64_t required) {
  const auto remaining = QueryRemainingBytes(input_stream);
  return remaining.has_value() && *remaining >= required;
}

/**
 * @brief Write string to stream (length-prefixed)
 */
inline bool WriteString(std::ostream& output_stream, const std::string& str) {
  if (str.size() > kMaxStringLength) {
    return false;
  }
  auto len = static_cast<uint32_t>(str.size());
  if (!WriteBinary(output_stream, len)) {
    return false;
  }
  if (len > 0) {
    output_stream.write(str.data(), len);
  }
  return output_stream.good();
}

/**
 * @brief Read string from stream (length-prefixed)
 */
inline bool ReadString(std::istream& input_stream, std::string& str) {
  uint32_t len = 0;
  if (!ReadBinary(input_stream, len)) {
    return false;
  }
  if (len > kMaxStringLength) {
    utils::StructuredLog()
        .Event(utils::kLogStorageError)
        .Operation(utils::kLogOpSnapshotRead)
        .Field(utils::kLogFieldError, "String length " + std::to_string(len) + " exceeds limit")
        .Error();
    return false;
  }
  if (!HasRemainingBytes(input_stream, len)) {
    return false;
  }
  if (len > 0) {
    str.resize(len);
    input_stream.read(str.data(), len);
  } else {
    str.clear();
  }
  return input_stream.good();
}

inline Expected<uint32_t, Error> CheckedSizeToU32(size_t size, uint32_t limit, const std::string& label) {
  if (size > limit || size > std::numeric_limits<uint32_t>::max()) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpWriteError, label + " size exceeds maximum: " + std::to_string(size)));
  }
  return static_cast<uint32_t>(size);
}

/// Write a collection size as a uint32 count, rejecting sizes that do not fit.
inline Expected<void, Error> WriteCount(std::ostream& output_stream, size_t size, const std::string& label,
                                        const char* write_failure) {
  auto count = CheckedSizeToU32(size, std::numeric_limits<uint32_t>::max(), label);
  if (!count) {
    return MakeUnexpected(count.error());
  }
  if (!WriteBinary(output_stream, *count)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, write_failure));
  }
  return {};
}

/// Read a uint32 count and reject one that cannot fit in the bytes left at @p min_record_size each.
inline Expected<uint32_t, Error> ReadCount(std::istream& input_stream, uint64_t min_record_size,
                                           const char* read_failure, const char* remaining_failure) {
  uint32_t count = 0;
  if (!ReadBinary(input_stream, count)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, read_failure));
  }
  if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(count) * min_record_size)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, remaining_failure));
  }
  return count;
}

/// Writes fields in call order; after the first failure the rest are skipped and that failure is kept.
class FieldWriter {
 public:
  explicit FieldWriter(std::ostream& output_stream) : output_stream_(output_stream) {}

  template <typename T>
  FieldWriter& operator()(const T& value, const char* failure) {
    if (!error_ && !WriteBinary(output_stream_, value)) {
      error_ = MakeError(ErrorCode::kStorageDumpWriteError, failure);
    }
    return *this;
  }

  FieldWriter& operator()(const std::string& value, const char* failure) {
    if (!error_ && !WriteString(output_stream_, value)) {
      error_ = MakeError(ErrorCode::kStorageDumpWriteError, failure);
    }
    return *this;
  }

  /// Writes every value under one failure message.
  template <typename... Ts>
  FieldWriter& All(const char* failure, const Ts&... values) {
    ((*this)(values, failure), ...);
    return *this;
  }

  Expected<void, Error> Result() const {
    if (error_) {
      return MakeUnexpected(*error_);
    }
    return {};
  }

 private:
  std::ostream& output_stream_;
  std::optional<Error> error_;
};

/// Reads fields in call order; after the first failure the rest are skipped and that failure is kept.
class FieldReader {
 public:
  explicit FieldReader(std::istream& input_stream) : input_stream_(input_stream) {}

  template <typename T>
  FieldReader& operator()(T& value, const char* failure) {
    if (!error_ && !ReadBinary(input_stream_, value)) {
      error_ = MakeError(ErrorCode::kStorageDumpReadError, failure);
    }
    return *this;
  }

  FieldReader& operator()(std::string& value, const char* failure) {
    if (!error_ && !ReadString(input_stream_, value)) {
      error_ = MakeError(ErrorCode::kStorageDumpReadError, failure);
    }
    return *this;
  }

  /// Reads every value under one failure message.
  template <typename... Ts>
  FieldReader& All(const char* failure, Ts&... values) {
    ((*this)(values, failure), ...);
    return *this;
  }

  Expected<void, Error> Result() const {
    if (error_) {
      return MakeUnexpected(*error_);
    }
    return {};
  }

 private:
  std::istream& input_stream_;
  std::optional<Error> error_;
};

}  // namespace

Expected<void, Error> SerializeDeletedItems(std::ostream& output_stream, const events::EventStore& event_store);
Expected<void, Error> DeserializeDeletedItems(std::istream& input_stream, events::EventStore& event_store);
Expected<void, Error> SerializeItemScores(std::ostream& output_stream, const events::CoOccurrenceIndex& co_index);
Expected<void, Error> DeserializeItemScores(std::istream& input_stream, events::CoOccurrenceIndex& co_index,
                                            uint32_t version);

}  // namespace nvecd::storage::snapshot_v1::detail
