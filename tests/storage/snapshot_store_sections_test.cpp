/**
 * @file snapshot_store_sections_test.cpp
 * @brief Tests for snapshot store sections and their validation
 */

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "snapshot_format_v1_fixture.h"
#include "storage/snapshot_format.h"
#include "storage/snapshot_format_v1.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace fs = std::filesystem;

using namespace nvecd;
using namespace nvecd::storage;
using namespace nvecd::storage::snapshot_v1;

using nvecd::test::kFileCrcOffset;
using nvecd::test::kFileSizeOffset;
using nvecd::test::kReservedStringOffset;
using nvecd::test::LoadedStores;
using nvecd::test::SnapshotFormatV1Test;

// ---------------------------------------------------------------------------
// Version 2: deleted item ids and item popularity scores.
//
// Malformed files are assembled byte by byte with valid section and file
// CRC32s, so each rejection below comes from the reader's semantic checks and
// not from integrity verification. The store payloads reuse the public section
// serializers; the two version 2 sections are encoded by hand so the tests pin
// their layout independently of the writer.
// ---------------------------------------------------------------------------

namespace {

/// One store section of a hand-assembled snapshot.
struct CraftedStore {
  std::string name;
  std::string payload;
};

void AppendU32(std::string& out, uint32_t value) {
  out.append(reinterpret_cast<const char*>(&value), sizeof(value));  // NOLINT
}

void AppendString(std::string& out, const std::string& text) {
  AppendU32(out, static_cast<uint32_t>(text.size()));
  out += text;
}

std::string EncodeDeletedItems(const std::vector<std::string>& ids) {
  std::string out;
  AppendU32(out, static_cast<uint32_t>(ids.size()));
  for (const auto& id : ids) {
    AppendString(out, id);
  }
  return out;
}

std::string EncodeItemScores(const std::vector<std::pair<std::string, double>>& scores) {
  std::string out;
  AppendU32(out, static_cast<uint32_t>(scores.size()));
  for (const auto& [id, score] : scores) {
    AppendString(out, id);
    out.append(reinterpret_cast<const char*>(&score), sizeof(score));  // NOLINT
  }
  return out;
}

/// Store contents a crafted snapshot is built from; every field defaults to empty.
struct CraftedContents {
  std::vector<std::pair<std::string, std::string>> events;  ///< (context, item) ADD events
  std::vector<std::pair<std::string, std::string>> edges;   ///< co-occurrence edges, score 1
  std::vector<std::string> vectors;                         ///< ids given a 2-dimensional vector
  std::vector<std::string> metadata;                        ///< ids given one metadata field
  std::vector<std::string> deleted;
  std::vector<std::pair<std::string, double>> scores;
};

/// The six version 2 sections, in writer order, holding @p contents.
std::vector<CraftedStore> Version2Stores(const CraftedContents& contents) {
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore event_store(events_cfg);
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_cfg);
  vectors::MetadataStore metadata_store;
  uint64_t timestamp = 1'700'000'000;
  for (const auto& [ctx, item] : contents.events) {
    EXPECT_TRUE(event_store.RestoreEvent(ctx, events::Event(item, 1, timestamp++, events::EventType::ADD)).has_value());
  }
  for (const auto& [item1, item2] : contents.edges) {
    EXPECT_TRUE(co_index.SetScore(item1, item2, 1.0F).has_value());
  }
  for (const auto& id : contents.vectors) {
    EXPECT_TRUE(vector_store.SetVector(id, {1.0F, 0.0F}, false).has_value());
  }
  for (const auto& id : contents.metadata) {
    metadata_store.Set(id, {{"genre", std::string("jazz")}});
  }

  std::ostringstream events_out(std::ios::binary);
  std::ostringstream co_out(std::ios::binary);
  std::ostringstream vectors_out(std::ios::binary);
  std::ostringstream metadata_out(std::ios::binary);
  EXPECT_TRUE(SerializeEventStore(events_out, event_store).has_value());
  EXPECT_TRUE(SerializeCoOccurrenceIndex(co_out, co_index).has_value());
  EXPECT_TRUE(SerializeVectorStore(vectors_out, vector_store).has_value());
  EXPECT_TRUE(SerializeMetadataStore(metadata_out, metadata_store).has_value());
  return {
      {"events", events_out.str()},
      {"co_occurrence", co_out.str()},
      {"vectors", vectors_out.str()},
      {"metadata", metadata_out.str()},
      {"deleted_items", EncodeDeletedItems(contents.deleted)},
      {"item_scores", EncodeItemScores(contents.scores)},
  };
}

/// Write a snapshot with the given version and sections, with correct CRC32s throughout.
void WriteCraftedSnapshot(const std::string& path, uint32_t version, const std::vector<CraftedStore>& stores,
                          uint32_t store_count) {
  std::string bytes(snapshot_format::kMagicNumber.data(), snapshot_format::kMagicNumber.size());
  AppendU32(bytes, version);
  constexpr uint32_t kHeaderSize = 32;
  AppendU32(bytes, kHeaderSize);
  AppendU32(bytes, snapshot_format::flags_v1::kWithCRC);
  const uint64_t timestamp = 1'700'000'000;
  const uint64_t placeholder_size = 0;
  bytes.append(reinterpret_cast<const char*>(&timestamp), sizeof(timestamp));                // NOLINT
  bytes.append(reinterpret_cast<const char*>(&placeholder_size), sizeof(placeholder_size));  // NOLINT
  AppendU32(bytes, 0);  // file CRC32, patched below
  AppendString(bytes, "");

  std::ostringstream config_out(std::ios::binary);
  ASSERT_TRUE(SerializeConfig(config_out, config::Config{}).has_value());
  const std::string config_data = config_out.str();
  AppendU32(bytes, static_cast<uint32_t>(config_data.size()));
  AppendU32(bytes, CalculateCRC32(config_data));
  bytes += config_data;

  AppendU32(bytes, store_count);
  for (const auto& store : stores) {
    AppendString(bytes, store.name);
    AppendU32(bytes, 0);  // no store statistics
    AppendU32(bytes, static_cast<uint32_t>(store.payload.size()));
    AppendU32(bytes, CalculateCRC32(store.payload));
    bytes += store.payload;
  }

  const size_t size_offset = snapshot_format::kFixedHeaderSize + kFileSizeOffset;
  const size_t crc_offset = snapshot_format::kFixedHeaderSize + kFileCrcOffset;
  const uint64_t total_size = bytes.size();
  std::memcpy(bytes.data() + size_offset, &total_size, sizeof(total_size));
  const uint32_t file_crc = CalculateCRC32(bytes);
  std::memcpy(bytes.data() + crc_offset, &file_crc, sizeof(file_crc));

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open());
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(out.good());
  out.close();
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
}

void WriteCraftedSnapshot(const std::string& path, uint32_t version, const std::vector<CraftedStore>& stores) {
  WriteCraftedSnapshot(path, version, stores, static_cast<uint32_t>(stores.size()));
}

/// Load @p path into fresh stores, including a metadata store.
utils::Expected<void, utils::Error> LoadSnapshot(const std::string& path) {
  LoadedStores loaded;
  return loaded.LoadWithMetadata(path);
}

/// The message of a load that must fail with kStorageDumpReadError, or a marker when it loaded.
std::string LoadError(const std::string& path) {
  auto result = LoadSnapshot(path);
  if (result.has_value()) {
    return "<loaded>";
  }
  EXPECT_EQ(result.error().code(), utils::ErrorCode::kStorageDumpReadError) << result.error().message();
  return result.error().message();
}

/// Store section names and payloads of a snapshot written without statistics, in file order.
std::vector<CraftedStore> ReadStoreSections(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  size_t offset = 0;
  const auto read_u32 = [&]() {
    uint32_t value = 0;
    if (offset + sizeof(value) <= bytes.size()) {
      std::memcpy(&value, bytes.data() + offset, sizeof(value));
    }
    offset += sizeof(value);
    return value;
  };
  const auto read_bytes = [&](uint32_t length) {
    std::string text = offset + length <= bytes.size() ? bytes.substr(offset, length) : std::string();
    offset += length;
    return text;
  };
  offset = snapshot_format::kFixedHeaderSize + kReservedStringOffset;  // header fields before the reserved string
  read_bytes(read_u32());                                              // reserved
  const uint32_t config_size = read_u32();
  read_u32();  // config CRC32
  read_bytes(config_size);

  std::vector<CraftedStore> stores;
  const uint32_t store_count = read_u32();
  for (uint32_t index = 0; index < store_count && offset < bytes.size(); ++index) {
    CraftedStore store;
    store.name = read_bytes(read_u32());
    EXPECT_EQ(read_u32(), 0U) << "unexpected store statistics for " << store.name;
    const uint32_t data_size = read_u32();
    read_u32();  // data CRC32
    store.payload = read_bytes(data_size);
    stores.push_back(store);
  }
  return stores;
}

}  // namespace

TEST_F(SnapshotFormatV1Test, WritesVersion2WithSixStores) {
  PopulateStores();
  ASSERT_TRUE(event_store_->RestoreDeletedItem("gone").has_value());
  co_index_->RestoreItemScore("item1", 2.5);

  // No metadata store is passed: the metadata section is still written, empty.
  const std::string path = TestFilePath("version2_layout.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << write_result.error().message();

  SnapshotInfo info;
  ASSERT_TRUE(GetSnapshotInfo(path, info).has_value());
  EXPECT_EQ(info.version, 2U);
  EXPECT_EQ(info.store_count, 6U);

  const auto stores = ReadStoreSections(path);
  std::vector<std::string> names;
  for (const auto& store : stores) {
    names.push_back(store.name);
  }
  EXPECT_EQ(names, (std::vector<std::string>{"events", "co_occurrence", "vectors", "metadata", "deleted_items",
                                             "item_scores"}));
  ASSERT_EQ(stores.size(), 6U);
  EXPECT_EQ(stores[3].payload, std::string(4, '\0')) << "empty metadata section is a zero count";
  EXPECT_EQ(stores[4].payload, EncodeDeletedItems({"gone"}));
  EXPECT_EQ(stores[5].payload, EncodeItemScores({{"item1", 2.5}}));

  // The two new sections are present even when they have nothing to hold.
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore empty_events(events_cfg);
  events::CoOccurrenceIndex empty_co;
  vectors::VectorStore empty_vectors(vectors_cfg);
  const std::string empty_path = TestFilePath("version2_empty.dmp");
  ASSERT_TRUE(WriteSnapshotV1(empty_path, config_, empty_events, empty_co, empty_vectors).has_value());
  const auto empty_stores = ReadStoreSections(empty_path);
  ASSERT_EQ(empty_stores.size(), 6U);
  EXPECT_EQ(empty_stores[4].name, "deleted_items");
  EXPECT_EQ(empty_stores[4].payload, EncodeDeletedItems({}));
  EXPECT_EQ(empty_stores[5].name, "item_scores");
  EXPECT_EQ(empty_stores[5].payload, EncodeItemScores({}));
}

TEST_F(SnapshotFormatV1Test, RoundTripsDeletedItemsAndItemScores) {
  PopulateStores();
  event_store_->DeleteItem("retired");
  event_store_->DeleteItem("banned");
  // Values whose bits a lossy encoding would change.
  const double third = 1.0 / 3.0;
  const double tiny = std::numeric_limits<double>::denorm_min();
  co_index_->RestoreItemScore("item1", third);
  co_index_->RestoreItemScore("item2", 1e300);
  co_index_->RestoreItemScore("item3", tiny);

  const std::string path = TestFilePath("deleted_and_scores_round_trip.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  LoadedStores loaded;
  // State already in the target is replaced, not merged.
  ASSERT_TRUE(loaded.loaded_events.RestoreDeletedItem("stale").has_value());
  loaded.loaded_co.RestoreItemScore("stale", 9.0);

  auto read_result = loaded.Load(path);
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();

  EXPECT_EQ(loaded.loaded_events.GetDeletedItems(), (std::vector<std::string>{"banned", "retired"}));
  EXPECT_TRUE(loaded.loaded_events.IsItemDeleted("retired"));
  EXPECT_FALSE(loaded.loaded_events.IsItemDeleted("stale"));

  const auto scores = loaded.loaded_co.GetAllItemScores();
  ASSERT_EQ(scores.size(), 3U);
  EXPECT_EQ(scores[0].first, "item1");
  EXPECT_EQ(std::memcmp(&scores[0].second, &third, sizeof(double)), 0);
  EXPECT_EQ(scores[1].first, "item2");
  EXPECT_EQ(scores[1].second, 1e300);
  EXPECT_EQ(scores[2].first, "item3");
  EXPECT_EQ(std::memcmp(&scores[2].second, &tiny, sizeof(double)), 0);
  EXPECT_EQ(loaded.loaded_co.GetItemScoreCount(), 3U);
}

TEST_F(SnapshotFormatV1Test, RejectsNonFiniteItemScore) {
  const std::string path = TestFilePath("item_score_values.dmp");

  // Control: the same file with a valid score loads, so the rejections below
  // are about the value and not about the crafted encoding.
  CraftedContents valid;
  valid.scores = {{"item1", 2.0}};
  WriteCraftedSnapshot(path, 2, Version2Stores(valid));
  EXPECT_EQ(LoadError(path), "<loaded>");

  for (const double bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                           -std::numeric_limits<double>::infinity(), 0.0, -0.0, -1.5}) {
    CraftedContents contents;
    contents.scores = {{"item1", bad}};
    WriteCraftedSnapshot(path, 2, Version2Stores(contents));
    EXPECT_EQ(LoadError(path), "Invalid item score for 'item1'") << "score " << bad;
  }

  // The id goes through the same rule as an event id.
  CraftedContents empty_id;
  empty_id.scores = {{"", 1.0}};
  WriteCraftedSnapshot(path, 2, Version2Stores(empty_id));
  EXPECT_EQ(LoadError(path), "ID cannot be empty");

  CraftedContents spaced_id;
  spaced_id.scores = {{"bad id", 1.0}};
  WriteCraftedSnapshot(path, 2, Version2Stores(spaced_id));
  EXPECT_EQ(LoadError(path), "ID must not contain whitespace or control characters");
}

TEST_F(SnapshotFormatV1Test, Version2RejectsWrongStoreCountOrOrder) {
  const std::string path = TestFilePath("version2_store_layout.dmp");
  const auto stores = Version2Stores({});

  WriteCraftedSnapshot(path, 2, stores);
  EXPECT_EQ(LoadError(path), "<loaded>") << "the crafted six-store layout itself is valid";

  for (const size_t count : {size_t{3}, size_t{4}, size_t{5}}) {
    const std::vector<CraftedStore> prefix(stores.begin(), stores.begin() + static_cast<std::ptrdiff_t>(count));
    WriteCraftedSnapshot(path, 2, prefix);
    EXPECT_EQ(LoadError(path), "Snapshot store count must be 6 for version 2") << count << " stores";
  }
  auto seven = stores;
  seven.push_back({"item_scores", EncodeItemScores({})});
  WriteCraftedSnapshot(path, 2, seven);
  EXPECT_EQ(LoadError(path), "Snapshot store count must be 6 for version 2") << "7 stores";

  // deleted_items ahead of events would be erased when events clears its store.
  auto deleted_first = stores;
  std::swap(deleted_first[0], deleted_first[4]);
  WriteCraftedSnapshot(path, 2, deleted_first);
  EXPECT_EQ(LoadError(path), "Snapshot store 'deleted_items' is out of order");

  // item_scores ahead of co_occurrence would be erased the same way.
  auto scores_first = stores;
  std::swap(scores_first[1], scores_first[5]);
  WriteCraftedSnapshot(path, 2, scores_first);
  EXPECT_EQ(LoadError(path), "Snapshot store 'item_scores' is out of order");

  // Even an order that loses nothing is refused: version 2 has one layout.
  auto vectors_first = stores;
  std::swap(vectors_first[0], vectors_first[2]);
  WriteCraftedSnapshot(path, 2, vectors_first);
  EXPECT_EQ(LoadError(path), "Snapshot store 'vectors' is out of order");
}

TEST_F(SnapshotFormatV1Test, Version2RejectsDuplicateOrLiveDeletedItems) {
  const std::string path = TestFilePath("version2_deleted_items.dmp");

  // Control: a deleted id that appears nowhere else loads and stays deleted.
  CraftedContents isolated;
  isolated.events = {{"ctx", "alive"}};
  isolated.vectors = {"alive"};
  isolated.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(isolated));
  {
    LoadedStores loaded;
    auto read_result = loaded.Load(path);
    ASSERT_TRUE(read_result.has_value()) << read_result.error().message();
    EXPECT_TRUE(loaded.loaded_events.IsItemDeleted("gone"));
  }

  CraftedContents duplicate_deleted;
  duplicate_deleted.deleted = {"gone", "gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(duplicate_deleted));
  EXPECT_EQ(LoadError(path), "Duplicate deleted item 'gone'");

  CraftedContents duplicate_score;
  duplicate_score.scores = {{"hit", 1.0}, {"hit", 2.0}};
  WriteCraftedSnapshot(path, 2, Version2Stores(duplicate_score));
  EXPECT_EQ(LoadError(path), "Duplicate item score 'hit'");

  CraftedContents invalid_deleted;
  invalid_deleted.deleted = {""};
  WriteCraftedSnapshot(path, 2, Version2Stores(invalid_deleted));
  EXPECT_EQ(LoadError(path), "ID cannot be empty");

  CraftedContents in_events;
  in_events.events = {{"ctx", "gone"}};
  in_events.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(in_events));
  EXPECT_EQ(LoadError(path), "Deleted item 'gone' has live state") << "event buffer";

  CraftedContents in_edges;
  in_edges.edges = {{"other", "gone"}};
  in_edges.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(in_edges));
  EXPECT_EQ(LoadError(path), "Deleted item 'gone' has live state") << "co-occurrence";

  CraftedContents in_vectors;
  in_vectors.vectors = {"gone"};
  in_vectors.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(in_vectors));
  EXPECT_EQ(LoadError(path), "Deleted item 'gone' has live state") << "vectors";

  CraftedContents in_metadata;
  in_metadata.metadata = {"gone"};
  in_metadata.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(in_metadata));
  EXPECT_EQ(LoadError(path), "Deleted item 'gone' has live state") << "metadata";

  CraftedContents in_scores;
  in_scores.scores = {{"gone", 4.0}};
  in_scores.deleted = {"gone"};
  WriteCraftedSnapshot(path, 2, Version2Stores(in_scores));
  EXPECT_EQ(LoadError(path), "Deleted item 'gone' has live state") << "item scores";
}

TEST_F(SnapshotFormatV1Test, Version1RejectsVersion2Sections) {
  const std::string path = TestFilePath("version1_with_version2_sections.dmp");
  const auto stores = Version2Stores({});
  const std::vector<CraftedStore> events_co_vectors(stores.begin(), stores.begin() + 3);

  // Control: version 1 keeps accepting its sections in any order.
  WriteCraftedSnapshot(path, 1, {stores[2], stores[0], stores[1]});
  EXPECT_EQ(LoadError(path), "<loaded>");
  WriteCraftedSnapshot(path, 1, {stores[3], stores[0], stores[1], stores[2]});
  EXPECT_EQ(LoadError(path), "<loaded>");

  auto with_deleted = events_co_vectors;
  with_deleted.push_back(stores[4]);
  WriteCraftedSnapshot(path, 1, with_deleted);
  EXPECT_EQ(LoadError(path), "Unknown store name: 'deleted_items'");

  auto with_scores = events_co_vectors;
  with_scores.push_back(stores[5]);
  WriteCraftedSnapshot(path, 1, with_scores);
  EXPECT_EQ(LoadError(path), "Unknown store name: 'item_scores'");

  const std::vector<CraftedStore> five(stores.begin(), stores.begin() + 5);
  WriteCraftedSnapshot(path, 1, five);
  EXPECT_EQ(LoadError(path), "Snapshot store count must be between 3 and 4");

  WriteCraftedSnapshot(path, 1, stores);
  EXPECT_EQ(LoadError(path), "Snapshot store count must be between 3 and 4");
}
