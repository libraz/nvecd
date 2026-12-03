/**
 * @file snapshot_vectors_codec.cpp
 * @brief Snapshot sections of the vectors layer: vectors, metadata
 */

#include <limits>
#include <variant>

#include "storage/snapshot_section_codec.h"

namespace nvecd::storage::snapshot_v1 {

using namespace utils;
using namespace detail;

namespace {

/// Reader-side dimension bound. Shares the store's single limit so a snapshot
/// can never carry a dimension the live store would refuse.
constexpr uint64_t kMaxVectorDimension = vectors::VectorStore::kMaxDimension;

enum class MetadataValueType : uint8_t {
  kString = 1,
  kInt64 = 2,
  kDouble = 3,
  kBool = 4,
};

/// Smallest serialized record of each kind, so an impossible count is rejected before iterating.
constexpr uint64_t kMinSerializedMetadataItemSize = sizeof(uint32_t) * 2;
constexpr uint64_t kMinSerializedMetadataFieldSize = sizeof(uint32_t) + sizeof(uint8_t) + sizeof(bool);

}  // namespace

// ============================================================================
// VectorStore Serialization
// ============================================================================

Expected<void, Error> SerializeVectorStore(std::ostream& output_stream, const vectors::VectorStore& vector_store) {
  // Write dimension as a fixed-width integer so snapshots are portable across
  // 32/64-bit builds (a bare size_t is 8 bytes on LP64, 4 on ILP32, which would
  // desync the vectors section on a cross-bit load).
  // The snapshot is taken first so the dimension and the rows cannot diverge; it
  // is held for the whole section so rows are read in place, not copied per id.
  auto snap = vector_store.GetCompactSnapshot();
  auto dimension = static_cast<uint64_t>(vector_store.GetDimension());
  if (!WriteBinary(output_stream, dimension)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write dimension"));
  }
  const size_t live_count = snap.Empty() ? 0 : snap.id_to_idx->size();

  // Write vector count
  if (auto written = WriteCount(output_stream, live_count, "vector count", "Failed to write vector count"); !written) {
    return written;
  }

  // Write each live row, skipping tombstones
  const size_t vector_bytes = snap.dim * sizeof(float);
  for (size_t row = 0; row < snap.count; ++row) {
    if (snap.IsDeleted(row)) {
      continue;
    }
    const std::string& vector_id = (*snap.idx_to_id)[row];
    if (!WriteString(output_stream, vector_id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write vector ID: " + vector_id));
    }
    if (!WriteRawBytes(output_stream, snap.matrix + row * snap.dim, vector_bytes)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write vector data"));
    }
  }

  return {};
}

Expected<void, Error> DeserializeVectorStore(std::istream& input_stream, vectors::VectorStore& vector_store) {
  // Clear existing data
  vector_store.Clear();

  // Read dimension (fixed-width uint64_t; see SerializeVectorStore).
  uint64_t dimension = 0;
  if (!ReadBinary(input_stream, dimension)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read dimension"));
  }
  if (dimension > kMaxVectorDimension || dimension > std::numeric_limits<size_t>::max() / sizeof(float)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, "Vector dimension exceeds maximum: " + std::to_string(dimension)));
  }

  // Read vector count
  uint32_t vector_count = 0;
  if (!ReadBinary(input_stream, vector_count)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read vector count"));
  }
  if (vector_count > 0 && dimension == 0) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Non-empty vector store has zero dimension"));
  }
  const uint64_t vector_bytes = dimension * sizeof(float);
  const uint64_t min_vector_size = sizeof(uint32_t) + dimension * sizeof(float);
  if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(vector_count) * min_vector_size)) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Vector count exceeds remaining store data"));
  }

  // Read each vector
  std::vector<float> data(static_cast<size_t>(dimension));
  for (uint32_t vec_idx = 0; vec_idx < vector_count; ++vec_idx) {
    // Read vector ID
    std::string vector_id;
    if (!ReadString(input_stream, vector_id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read vector ID"));
    }
    if (vector_store.HasVector(vector_id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Duplicate vector ID: " + vector_id));
    }

    // Read vector data
    if (!HasRemainingBytes(input_stream, vector_bytes)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Vector exceeds remaining store data"));
    }
    if (!ReadRawBytes(input_stream, data.data(), static_cast<size_t>(vector_bytes))) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read vector data"));
    }

    // Add vector to store. Vectors are persisted verbatim (already in their
    // stored form), so no re-normalization is applied on load.
    auto result = vector_store.SetVector(vector_id, data, false);
    if (!result) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Failed to add vector: " + result.error().message()));
    }
  }

  // A corpus that was emptied before it was persisted still carries the
  // dimension it was built for. Without restoring it here the reloaded store
  // has no dimension at all and accepts the next vector at any size, so a
  // mismatched embedding model is admitted instead of rejected.
  if (vector_count == 0 && dimension > 0) {
    auto restored = vector_store.RestoreDimension(static_cast<size_t>(dimension));
    if (!restored) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                      "Failed to restore vector dimension: " + restored.error().message()));
    }
  }

  return {};
}

// ============================================================================
// MetadataStore Serialization
// ============================================================================

Expected<void, Error> SerializeMetadataStore(std::ostream& output_stream,
                                             const vectors::MetadataStore& metadata_store) {
  // Snapshot the id -> metadata map under a read lock so the iteration is
  // consistent with concurrent writers.
  auto read_lock = metadata_store.AcquireReadLock();
  const auto& all = metadata_store.GetAll();
  size_t nonempty_count = 0;
  for (const auto& entry : all) {
    if (!entry.second.empty()) {
      ++nonempty_count;
    }
  }

  if (auto written =
          WriteCount(output_stream, nonempty_count, "metadata item count", "Failed to write metadata item count");
      !written) {
    return written;
  }

  for (const auto& [id, metadata] : all) {
    if (metadata.empty()) {
      continue;
    }
    if (!WriteString(output_stream, id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write metadata item ID: " + id));
    }

    if (auto written =
            WriteCount(output_stream, metadata.size(), "metadata field count", "Failed to write metadata field count");
        !written) {
      return written;
    }

    for (const auto& [key, value] : metadata) {
      if (!WriteString(output_stream, key)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write metadata key"));
      }

      if (std::holds_alternative<std::string>(value)) {
        auto type = static_cast<uint8_t>(MetadataValueType::kString);
        FieldWriter fields(output_stream);
        fields.All("Failed to write string metadata", type, std::get<std::string>(value));
        if (auto written = fields.Result(); !written) {
          return written;
        }
      } else if (std::holds_alternative<int64_t>(value)) {
        auto type = static_cast<uint8_t>(MetadataValueType::kInt64);
        auto data = std::get<int64_t>(value);
        FieldWriter fields(output_stream);
        fields.All("Failed to write integer metadata", type, data);
        if (auto written = fields.Result(); !written) {
          return written;
        }
      } else if (std::holds_alternative<double>(value)) {
        auto type = static_cast<uint8_t>(MetadataValueType::kDouble);
        auto data = std::get<double>(value);
        FieldWriter fields(output_stream);
        fields.All("Failed to write double metadata", type, data);
        if (auto written = fields.Result(); !written) {
          return written;
        }
      } else if (std::holds_alternative<bool>(value)) {
        auto type = static_cast<uint8_t>(MetadataValueType::kBool);
        auto data = std::get<bool>(value);
        FieldWriter fields(output_stream);
        fields.All("Failed to write bool metadata", type, data);
        if (auto written = fields.Result(); !written) {
          return written;
        }
      }
    }
  }

  return {};
}

Expected<void, Error> DeserializeMetadataStore(std::istream& input_stream, vectors::MetadataStore& metadata_store) {
  metadata_store.Clear();

  auto counted_items = ReadCount(input_stream, kMinSerializedMetadataItemSize, "Failed to read metadata item count",
                                 "Metadata item count exceeds remaining data");
  if (!counted_items) {
    return MakeUnexpected(counted_items.error());
  }
  const uint32_t item_count = *counted_items;

  for (uint32_t item_idx = 0; item_idx < item_count; ++item_idx) {
    std::string id;
    if (!ReadString(input_stream, id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read metadata item ID"));
    }

    uint32_t field_count = 0;
    if (!ReadBinary(input_stream, field_count)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read metadata field count"));
    }
    if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(field_count) * kMinSerializedMetadataFieldSize)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Metadata field count exceeds remaining data for: " + id));
    }

    vectors::Metadata metadata;
    for (uint32_t field_idx = 0; field_idx < field_count; ++field_idx) {
      std::string key;
      if (!ReadString(input_stream, key)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read metadata key"));
      }

      uint8_t type = 0;
      if (!ReadBinary(input_stream, type)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read metadata value type"));
      }

      switch (static_cast<MetadataValueType>(type)) {
        case MetadataValueType::kString: {
          std::string value;
          if (!ReadString(input_stream, value)) {
            return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read string metadata"));
          }
          metadata[key] = std::move(value);
          break;
        }
        case MetadataValueType::kInt64: {
          int64_t value = 0;
          if (!ReadBinary(input_stream, value)) {
            return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read integer metadata"));
          }
          metadata[key] = value;
          break;
        }
        case MetadataValueType::kDouble: {
          double value = 0.0;
          if (!ReadBinary(input_stream, value)) {
            return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read double metadata"));
          }
          metadata[key] = value;
          break;
        }
        case MetadataValueType::kBool: {
          bool value = false;
          if (!ReadBinary(input_stream, value)) {
            return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read bool metadata"));
          }
          metadata[key] = value;
          break;
        }
        default:
          return MakeUnexpected(
              MakeError(ErrorCode::kStorageDumpReadError, "Unknown metadata value type: " + std::to_string(type)));
      }
    }

    if (!metadata.empty()) {
      metadata_store.Set(id, std::move(metadata));
    }
  }

  return {};
}

}  // namespace nvecd::storage::snapshot_v1
