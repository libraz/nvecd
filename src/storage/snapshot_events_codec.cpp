/**
 * @file snapshot_events_codec.cpp
 * @brief Snapshot sections of the events layer: events, co-occurrence, deleted items, item scores
 */

#include <cmath>
#include <limits>
#include <unordered_set>

#include "events/id_validation.h"
#include "storage/snapshot_section_codec.h"

namespace nvecd::storage::snapshot_v1 {

using namespace utils;
using namespace detail;

// ============================================================================
// EventStore Serialization
// ============================================================================

namespace {

/// First format version that stores item states, raw rows and decay positions.
constexpr uint32_t kFirstStateVersion = 3;

/// Smallest serialized record of each kind, so an impossible count is rejected before iterating.
constexpr uint64_t kMinSerializedContextSize = sizeof(uint32_t) + sizeof(uint32_t);
constexpr uint64_t kMinSerializedEventSize = sizeof(uint32_t) + sizeof(int32_t) + sizeof(uint8_t) + sizeof(uint64_t);
constexpr uint64_t kMinSerializedStateSize = sizeof(uint32_t) + sizeof(int32_t) + sizeof(uint64_t) + sizeof(double);
constexpr uint64_t kMinSerializedLegacyRowSize = sizeof(uint32_t) + sizeof(uint32_t);
constexpr uint64_t kMinSerializedLegacyNeighborSize = sizeof(uint32_t) + sizeof(float);
constexpr uint64_t kMinSerializedRowSize = sizeof(uint32_t) + sizeof(double) + sizeof(uint32_t);
constexpr uint64_t kMinSerializedNeighborSize = sizeof(uint32_t) + sizeof(double);
constexpr uint64_t kMinSerializedDeletedItemSize = sizeof(uint32_t);
constexpr uint64_t kMinSerializedItemScoreSize = sizeof(uint32_t) + sizeof(double);

/**
 * @brief Decay state a version 1 or 2 snapshot loads with
 *
 * Carried-over edges and popularity sit at the current position 1.0. Carried-over
 * states are stamped 0.0, at the floor, so they contribute and retract nothing.
 */
events::CoOccurrenceIndex::DecayState LegacyDecayState() {
  events::CoOccurrenceIndex::DecayState state;
  state.decay_log = 1.0;
  state.floor_log = 0.0;
  state.last_decay_time = 0;
  state.popularity_base_log = 1.0;
  return state;
}

/// Read one context's states and append them in file order.
Expected<void, Error> DeserializeContextStates(std::istream& input_stream, events::EventStore& event_store,
                                               const std::string& ctx, uint32_t state_count) {
  if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(state_count) * kMinSerializedStateSize)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, "State count exceeds remaining data for context: " + ctx));
  }
  for (uint32_t state_idx = 0; state_idx < state_count; ++state_idx) {
    events::ItemState state;
    int32_t score = 0;
    if (!ReadString(input_stream, state.item_id) || !ReadBinary(input_stream, score) ||
        !ReadBinary(input_stream, state.timestamp) || !ReadBinary(input_stream, state.decay_log)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read state in context: " + ctx));
    }
    state.score = score;
    auto restored = event_store.RestoreState(ctx, state);
    if (!restored) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Failed to restore state: " + restored.error().message()));
    }
  }
  return {};
}

/// Read one context's events, oldest first, and fold them into states.
Expected<void, Error> DeserializeContextEvents(std::istream& input_stream, events::EventStore& event_store,
                                               const std::string& ctx, uint32_t event_count) {
  if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(event_count) * kMinSerializedEventSize)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, "Event count exceeds remaining data for context: " + ctx));
  }
  for (uint32_t ev_idx = 0; ev_idx < event_count; ++ev_idx) {
    std::string item_id;
    int32_t score = 0;
    uint8_t event_type = 0;
    uint64_t timestamp = 0;

    FieldReader fields(input_stream);
    fields(item_id, "Failed to read event id");
    fields(score, "Failed to read event score");
    fields(event_type, "Failed to read event type");
    fields(timestamp, "Failed to read event timestamp");
    if (auto read = fields.Result(); !read) {
      return read;
    }
    if (event_type > static_cast<uint8_t>(events::EventType::DEL)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Invalid event type: " + std::to_string(event_type)));
    }

    events::Event event(item_id, score, timestamp, static_cast<events::EventType>(event_type));
    auto result = event_store.RestoreLegacyEvent(ctx, event);
    if (!result) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Failed to restore event: " + result.error().message()));
    }
  }
  return {};
}

/// Read a version 3 co-occurrence section: the decay scalars, then each row verbatim.
Expected<void, Error> DeserializeRawRows(std::istream& input_stream, events::CoOccurrenceIndex& co_index) {
  events::CoOccurrenceIndex::DecayState decay;
  FieldReader decay_fields(input_stream);
  decay_fields.All("Failed to read decay state", decay.decay_log, decay.floor_log, decay.last_decay_time);
  if (auto read = decay_fields.Result(); !read) {
    return read;
  }
  // The item_scores section that follows restores the popularity base.
  decay.popularity_base_log = decay.decay_log;
  auto decay_restored = co_index.RestoreDecayState(decay);
  if (!decay_restored) {
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpReadError, "Invalid decay state: " + decay_restored.error().message()));
  }

  auto counted_items = ReadCount(input_stream, kMinSerializedRowSize, "Failed to read item count",
                                 "Item count exceeds remaining store data");
  if (!counted_items) {
    return MakeUnexpected(counted_items.error());
  }
  const uint32_t item_count = *counted_items;

  for (uint32_t item_idx = 0; item_idx < item_count; ++item_idx) {
    std::string item;
    events::CoOccurrenceIndex::RawRow row;
    uint32_t neighbor_count = 0;
    FieldReader header_fields(input_stream);
    header_fields.All("Failed to read co-occurrence row header", item, row.decay_log, neighbor_count);
    if (auto read = header_fields.Result(); !read) {
      return read;
    }
    if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(neighbor_count) * kMinSerializedNeighborSize)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Neighbor count exceeds remaining data for: " + item));
    }
    row.neighbors.reserve(neighbor_count);
    for (uint32_t co_idx = 0; co_idx < neighbor_count; ++co_idx) {
      std::string neighbor;
      double stored = 0.0;
      FieldReader neighbor_fields(input_stream);
      neighbor_fields.All("Failed to read co-occurrence neighbour", neighbor, stored);
      if (auto read = neighbor_fields.Result(); !read) {
        return read;
      }
      row.neighbors.emplace_back(std::move(neighbor), stored);
    }
    // Restored through the same validation as every other write: a self-edge, a
    // non-finite value or a row ahead of the index rejects the whole snapshot.
    auto restored = co_index.RestoreRawRow(item, row);
    if (!restored) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                      "Failed to restore co-occurrence row: " + restored.error().message()));
    }
  }
  return {};
}

/// Read a version 1 or 2 co-occurrence section: effective edges at the carried-over position.
Expected<void, Error> DeserializeLegacyEdges(std::istream& input_stream, events::CoOccurrenceIndex& co_index) {
  auto decay_restored = co_index.RestoreDecayState(LegacyDecayState());
  if (!decay_restored) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, decay_restored.error().message()));
  }

  auto counted_items = ReadCount(input_stream, kMinSerializedLegacyRowSize, "Failed to read item count",
                                 "Item count exceeds remaining store data");
  if (!counted_items) {
    return MakeUnexpected(counted_items.error());
  }
  const uint32_t item_count = *counted_items;

  for (uint32_t item_idx = 0; item_idx < item_count; ++item_idx) {
    std::string item1;
    if (!ReadString(input_stream, item1)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read item name"));
    }

    uint32_t co_item_count = 0;
    if (!ReadBinary(input_stream, co_item_count)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read co-item count for: " + item1));
    }
    if (!HasRemainingBytes(input_stream, static_cast<uint64_t>(co_item_count) * kMinSerializedLegacyNeighborSize)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Neighbor count exceeds remaining data for: " + item1));
    }

    for (uint32_t co_idx = 0; co_idx < co_item_count; ++co_idx) {
      std::string item2;
      float score = 0.0F;

      FieldReader fields(input_stream);
      fields(item2, "Failed to read co-item name");
      fields(score, "Failed to read co-occurrence score");
      if (auto read = fields.Result(); !read) {
        return read;
      }

      // Restored through the same validation the live path uses: a self-edge or
      // a non-finite score rejects the snapshot rather than being dropped.
      auto restored = co_index.SetScore(item1, item2, static_cast<double>(score));
      if (!restored) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError,
                                        "Failed to restore co-occurrence edge: " + restored.error().message()));
      }
    }
  }
  return {};
}

}  // namespace

Expected<void, Error> SerializeEventStore(std::ostream& output_stream, const events::EventStore& event_store) {
  // Least recently written first, so restoring in file order reproduces the eviction order.
  const std::vector<std::string> contexts = event_store.GetContextsByWriteRecency();

  if (auto written = WriteCount(output_stream, contexts.size(), "event context count", "Failed to write context count");
      !written) {
    return written;
  }

  for (const auto& ctx : contexts) {
    if (!WriteString(output_stream, ctx)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write context name: " + ctx));
    }

    const std::vector<events::ItemState> states = event_store.GetStates(ctx);
    auto state_count = CheckedSizeToU32(states.size(), std::numeric_limits<uint32_t>::max(), "state count");
    if (!state_count) {
      return MakeUnexpected(state_count.error());
    }
    if (!WriteBinary(output_stream, *state_count)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write state count for context: " + ctx));
    }

    for (const auto& state : states) {
      const auto score = static_cast<int32_t>(state.score);
      if (!WriteString(output_stream, state.item_id) || !WriteBinary(output_stream, score) ||
          !WriteBinary(output_stream, state.timestamp) || !WriteBinary(output_stream, state.decay_log)) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write state in context: " + ctx));
      }
    }
  }

  return {};
}

Expected<void, Error> DeserializeEventStore(std::istream& input_stream, events::EventStore& event_store,
                                            uint32_t version) {
  event_store.Clear();

  auto counted_contexts = ReadCount(input_stream, kMinSerializedContextSize, "Failed to read context count",
                                    "Context count exceeds remaining store data");
  if (!counted_contexts) {
    return MakeUnexpected(counted_contexts.error());
  }
  const uint32_t context_count = *counted_contexts;

  for (uint32_t ctx_idx = 0; ctx_idx < context_count; ++ctx_idx) {
    std::string ctx;
    if (!ReadString(input_stream, ctx)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read context name"));
    }
    uint32_t record_count = 0;
    if (!ReadBinary(input_stream, record_count)) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Failed to read record count for context: " + ctx));
    }
    auto restored = version >= kFirstStateVersion
                        ? DeserializeContextStates(input_stream, event_store, ctx, record_count)
                        : DeserializeContextEvents(input_stream, event_store, ctx, record_count);
    if (!restored) {
      return restored;
    }
  }

  return {};
}

Expected<void, Error> SerializeCoOccurrenceIndex(std::ostream& output_stream,
                                                 const events::CoOccurrenceIndex& co_index) {
  const auto decay = co_index.GetDecayState();
  FieldWriter decay_fields(output_stream);
  decay_fields.All("Failed to write decay state", decay.decay_log, decay.floor_log, decay.last_decay_time);
  if (auto written = decay_fields.Result(); !written) {
    return written;
  }

  const std::vector<std::string> items = co_index.GetRowItems();
  if (auto written = WriteCount(output_stream, items.size(), "co-occurrence item count", "Failed to write item count");
      !written) {
    return written;
  }

  for (const auto& item : items) {
    // Stored values with no factor applied, sub-threshold and negative ones included, so the
    // reloaded index is the one that was written. A row the sweeper emptied after the listing
    // is written empty, which restores nothing.
    const auto row = co_index.GetRawRow(item);
    const double row_decay_log = row.has_value() ? row->decay_log : decay.decay_log;
    const size_t neighbor_total = row.has_value() ? row->neighbors.size() : 0;
    auto neighbor_count =
        CheckedSizeToU32(neighbor_total, std::numeric_limits<uint32_t>::max(), "co-occurrence neighbor count");
    if (!neighbor_count) {
      return MakeUnexpected(neighbor_count.error());
    }
    if (!WriteString(output_stream, item) || !WriteBinary(output_stream, row_decay_log) ||
        !WriteBinary(output_stream, *neighbor_count)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write row header for: " + item));
    }
    if (!row.has_value()) {
      continue;
    }
    for (const auto& [neighbor, stored] : row->neighbors) {
      FieldWriter fields(output_stream);
      fields.All("Failed to write co-occurrence score", neighbor, stored);
      if (auto written = fields.Result(); !written) {
        return written;
      }
    }
  }

  return {};
}

Expected<void, Error> DeserializeCoOccurrenceIndex(std::istream& input_stream, events::CoOccurrenceIndex& co_index,
                                                   uint32_t version) {
  co_index.Clear();
  return version >= kFirstStateVersion ? DeserializeRawRows(input_stream, co_index)
                                       : DeserializeLegacyEdges(input_stream, co_index);
}

namespace detail {

// ============================================================================
// Deleted Items and Item Scores Serialization
// ============================================================================

Expected<void, Error> SerializeDeletedItems(std::ostream& output_stream, const events::EventStore& event_store) {
  const std::vector<std::string> deleted = event_store.GetDeletedItems();
  if (auto written =
          WriteCount(output_stream, deleted.size(), "deleted item count", "Failed to write deleted item count");
      !written) {
    return written;
  }
  for (const auto& item_id : deleted) {
    if (!WriteString(output_stream, item_id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError, "Failed to write deleted item ID"));
    }
  }
  return {};
}

/// Restore deleted ids into a store whose events section was already read.
Expected<void, Error> DeserializeDeletedItems(std::istream& input_stream, events::EventStore& event_store) {
  auto counted_items = ReadCount(input_stream, kMinSerializedDeletedItemSize, "Failed to read deleted item count",
                                 "Deleted item count exceeds remaining store data");
  if (!counted_items) {
    return MakeUnexpected(counted_items.error());
  }
  const uint32_t item_count = *counted_items;
  std::unordered_set<std::string> seen;
  for (uint32_t item_idx = 0; item_idx < item_count; ++item_idx) {
    std::string item_id;
    if (!ReadString(input_stream, item_id)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read deleted item ID"));
    }
    if (!seen.insert(item_id).second) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Duplicate deleted item '" + item_id + "'"));
    }
    auto restored = event_store.RestoreDeletedItem(item_id);
    if (!restored) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, restored.error().message()));
    }
  }
  return {};
}

Expected<void, Error> SerializeItemScores(std::ostream& output_stream, const events::CoOccurrenceIndex& co_index) {
  // Stored values and the position they are expressed at, so reloading reproduces them exactly.
  const double base_log = co_index.GetDecayState().popularity_base_log;
  const auto scores = co_index.GetStoredItemScores();
  auto item_count = CheckedSizeToU32(scores.size(), std::numeric_limits<uint32_t>::max(), "item score count");
  if (!item_count) {
    return MakeUnexpected(item_count.error());
  }
  FieldWriter header_fields(output_stream);
  header_fields.All("Failed to write item score header", base_log, *item_count);
  if (auto written = header_fields.Result(); !written) {
    return written;
  }
  for (const auto& [item_id, score] : scores) {
    FieldWriter fields(output_stream);
    fields.All("Failed to write item score", item_id, score);
    if (auto written = fields.Result(); !written) {
      return written;
    }
  }
  return {};
}

/// Restore popularity scores into an index whose co-occurrence section was already read.
Expected<void, Error> DeserializeItemScores(std::istream& input_stream, events::CoOccurrenceIndex& co_index,
                                            uint32_t version) {
  const bool stored_values = version >= kFirstStateVersion;
  if (stored_values) {
    auto state = co_index.GetDecayState();
    if (!ReadBinary(input_stream, state.popularity_base_log)) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Failed to read popularity base"));
    }
    auto restored = co_index.RestoreDecayState(state);
    if (!restored) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpReadError, "Invalid popularity base: " + restored.error().message()));
    }
  }
  auto counted_items = ReadCount(input_stream, kMinSerializedItemScoreSize, "Failed to read item score count",
                                 "Item score count exceeds remaining store data");
  if (!counted_items) {
    return MakeUnexpected(counted_items.error());
  }
  const uint32_t item_count = *counted_items;
  std::unordered_set<std::string> seen;
  for (uint32_t item_idx = 0; item_idx < item_count; ++item_idx) {
    std::string item_id;
    double score = 0.0;
    FieldReader fields(input_stream);
    fields.All("Failed to read item score", item_id, score);
    if (auto read = fields.Result(); !read) {
      return read;
    }
    if (!seen.insert(item_id).second) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Duplicate item score '" + item_id + "'"));
    }
    if (stored_values) {
      auto restored = co_index.RestoreStoredItemScore(item_id, score);
      if (!restored) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, restored.error().message()));
      }
      continue;
    }
    auto id_valid = events::ValidateIdentifier("ID", item_id);
    if (!id_valid) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, id_valid.error().message()));
    }
    if (!std::isfinite(score) || score <= 0.0) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, "Invalid item score for '" + item_id + "'"));
    }
    co_index.RestoreItemScore(item_id, score);
  }
  return {};
}

}  // namespace detail

}  // namespace nvecd::storage::snapshot_v1
