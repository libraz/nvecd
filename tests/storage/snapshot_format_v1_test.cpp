/**
 * @file snapshot_format_v1_test.cpp
 * @brief Unit tests for snapshot format V1 serialization/deserialization
 *
 * Tests the core snapshot format functions in isolation without requiring
 * a running server. Covers round-trip, integrity verification, metadata
 * retrieval, error cases, and edge cases.
 */

#include "storage/snapshot_format_v1.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "storage/snapshot_format.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace fs = std::filesystem;

using namespace nvecd;
using namespace nvecd::storage;
using namespace nvecd::storage::snapshot_v1;

class SnapshotFormatV1Test : public ::testing::Test {
 protected:
  void SetUp() override {
    // Create a unique temp directory for each test
    test_dir_ = fs::temp_directory_path() /
                ("nvecd_snapshot_v1_test_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
                 std::to_string(::getpid()));
    fs::create_directories(test_dir_);

    // Create stores with default configs
    config::EventsConfig events_cfg;
    config::VectorsConfig vectors_cfg;
    event_store_ = std::make_unique<events::EventStore>(events_cfg);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(vectors_cfg);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
  }

  void TearDown() override {
    if (fs::exists(test_dir_)) {
      fs::remove_all(test_dir_);
    }
  }

  std::string TestFilePath(const std::string& name) { return (test_dir_ / name).string(); }

  /// @brief Populate stores with test data for round-trip verification
  void PopulateStores() {
    // Add events to two contexts
    auto r1 = event_store_->AddEvent("ctx1", "item1", 100, events::EventType::ADD);
    ASSERT_TRUE(r1.has_value()) << "AddEvent ctx1/item1 failed";
    auto r2 = event_store_->AddEvent("ctx1", "item2", 80, events::EventType::ADD);
    ASSERT_TRUE(r2.has_value()) << "AddEvent ctx1/item2 failed";
    auto r3 = event_store_->AddEvent("ctx2", "item2", 90, events::EventType::ADD);
    ASSERT_TRUE(r3.has_value()) << "AddEvent ctx2/item2 failed";
    auto r4 = event_store_->AddEvent("ctx2", "item3", 70, events::EventType::ADD);
    ASSERT_TRUE(r4.has_value()) << "AddEvent ctx2/item3 failed";

    // Build co-occurrence from events
    auto events_ctx1 = event_store_->GetEvents("ctx1");
    co_index_->UpdateFromEvents("ctx1", events_ctx1);
    auto events_ctx2 = event_store_->GetEvents("ctx2");
    co_index_->UpdateFromEvents("ctx2", events_ctx2);

    // Add vectors (3-dimensional for simplicity)
    auto v1 = vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});
    ASSERT_TRUE(v1.has_value()) << "SetVector item1 failed";
    auto v2 = vector_store_->SetVector("item2", {0.4f, 0.5f, 0.6f});
    ASSERT_TRUE(v2.has_value()) << "SetVector item2 failed";
    auto v3 = vector_store_->SetVector("item3", {0.7f, 0.8f, 0.9f});
    ASSERT_TRUE(v3.has_value()) << "SetVector item3 failed";
  }

  fs::path test_dir_;
  config::Config config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
};

// ---------------------------------------------------------------------------
// 0. On-disk compatibility with snapshots written by an earlier build.
//
// A round trip through the current writer cannot test this: it would stay green
// even if every previously stored snapshot had become unreadable. Each fixture
// is a byte-for-byte capture of a real snapshot, committed to the repository,
// so any change to the layout shows up here as a failure to open stored data
// rather than as a silent incompatibility discovered by an operator.
//
// The version 1 fixture cannot be regenerated: the writer only produces
// version 2. Regenerate the version 2 fixture deliberately, never as a way to
// make a test pass:
//   ./bin/snapshot_format_v1_test \
//       --gtest_also_run_disabled_tests \
//       --gtest_filter='*RegenerateVersion2Fixture'
// ---------------------------------------------------------------------------

TEST_F(SnapshotFormatV1Test, LoadsASnapshotWrittenByAnEarlierBuild) {
  ASSERT_TRUE(fs::exists(NVECD_SNAPSHOT_V1_FIXTURE)) << "compatibility fixture is missing";

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(NVECD_SNAPSHOT_V1_FIXTURE, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "stored snapshot no longer opens: " << read_result.error().message();

  // Contents, not just "it parsed". A layout change that shifted a field could
  // still parse and yield different data.
  auto events = loaded_events.GetEvents("ctx_a");
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].item_id, "alpha");
  EXPECT_EQ(events[0].score, 100);
  EXPECT_EQ(events[1].item_id, "beta");
  EXPECT_EQ(events[1].score, 50);

  EXPECT_GT(loaded_co.GetScore("alpha", "beta"), 0.0F);

  EXPECT_EQ(loaded_vectors.GetDimension(), 3U);
  EXPECT_EQ(loaded_vectors.GetVectorCount(), 2U);
  auto alpha = loaded_vectors.GetVector("alpha");
  ASSERT_TRUE(alpha.has_value());
  ASSERT_EQ(alpha->data.size(), 3U);
  EXPECT_FLOAT_EQ(alpha->data[0], 0.25F);
  EXPECT_FLOAT_EQ(alpha->data[1], 0.5F);
  EXPECT_FLOAT_EQ(alpha->data[2], 0.75F);

  // The whole-file CRC is part of the stored bytes, so verification must also
  // still accept the fixture.
  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(NVECD_SNAPSHOT_V1_FIXTURE, integrity_error);
  EXPECT_TRUE(verified.has_value()) << integrity_error.message;
}

// ---------------------------------------------------------------------------
// 0b. A store section is bounded by the file, not by a second smaller limit.
//
// The defect was a per-section constant that a documented corpus could reach
// while the file limit still had room, with no configuration able to raise it.
// Asserting the relationship rather than a magic number keeps this meaningful
// if either limit is ever retuned.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, NoStoreSectionLimitBelowTheFileLimit) {
  EXPECT_EQ(kMaxStoreDataSize, static_cast<uint32_t>(kMaxSnapshotFileSize));

  // The write-side defaults must not reintroduce the smaller bound either.
  const SnapshotWriteLimits defaults;
  EXPECT_EQ(defaults.max_store_data_size, kMaxStoreDataSize);
}

// ---------------------------------------------------------------------------
// 0c. Acceptance run for the section cap, kept out of the default suite.
//
// Builds a vectors section larger than the old 512MB per-section cap, which
// takes tens of seconds and about a gigabyte of memory — too heavy for every
// run, but this is the scenario the cap made impossible, so it is worth being
// able to reproduce on demand:
//   ./bin/snapshot_format_v1_test --gtest_also_run_disabled_tests \
//       --gtest_filter='*SectionAboveTheOldPerSectionCap'
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, DISABLED_WritesAndReadsASectionAboveTheOldPerSectionCap) {
  constexpr size_t kDimension = 384;
  constexpr size_t kVectors = 400000;  // 400k * 384 * 4B ~= 590MB, past the old 512MB cap
  constexpr uint32_t kOldPerSectionCap = 512U * 1024U * 1024U;

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore event_store(events_cfg);
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_cfg);

  std::vector<float> embedding(kDimension, 0.125F);
  for (size_t index = 0; index < kVectors; ++index) {
    embedding[index % kDimension] = static_cast<float>(index % 97) / 97.0F;
    ASSERT_TRUE(vector_store.SetVector("v" + std::to_string(index), embedding).has_value());
  }
  ASSERT_EQ(vector_store.GetVectorCount(), kVectors);

  const std::string path = TestFilePath("large_section.dmp");
  config::Config large_config;
  auto written = WriteSnapshotV1(path, large_config, event_store, co_index, vector_store);
  ASSERT_TRUE(written.has_value()) << written.error().message();

  const auto file_size = fs::file_size(path);
  EXPECT_GT(file_size, kOldPerSectionCap) << "the run must actually exceed the old cap to mean anything";

  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;
  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();
  EXPECT_EQ(loaded_vectors.GetVectorCount(), kVectors);
  EXPECT_EQ(loaded_vectors.GetDimension(), kDimension);
}

TEST_F(SnapshotFormatV1Test, VectorStoreRoundTripOmitsTombstones) {
  for (const char* id : {"keep_a", "dropped", "keep_b"}) {
    ASSERT_TRUE(vector_store_->SetVector(id, {1.0F, 2.0F, 3.0F}).has_value());
  }
  ASSERT_TRUE(vector_store_->DeleteVector("dropped"));

  std::ostringstream encoded(std::ios::binary | std::ios::out);
  ASSERT_TRUE(SerializeVectorStore(encoded, *vector_store_).has_value());

  config::VectorsConfig vectors_cfg;
  vectors::VectorStore loaded(vectors_cfg);
  std::istringstream input(encoded.str(), std::ios::binary);
  auto decoded = DeserializeVectorStore(input, loaded);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message();

  EXPECT_EQ(loaded.GetVectorCount(), 2U);
  EXPECT_TRUE(loaded.HasVector("keep_a"));
  EXPECT_TRUE(loaded.HasVector("keep_b"));
  EXPECT_FALSE(loaded.HasVector("dropped"));
  auto kept = loaded.GetVector("keep_b");
  auto original = vector_store_->GetVector("keep_b");
  ASSERT_TRUE(kept.has_value());
  ASSERT_TRUE(original.has_value());
  EXPECT_EQ(kept->data, original->data);
}

// ---------------------------------------------------------------------------
// 1. WriteAndRead_RoundTrip
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, WriteAndRead_RoundTrip) {
  PopulateStores();

  const std::string path = TestFilePath("round_trip.dmp");

  // Write snapshot
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  // Create fresh stores for reading
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  // Verify event store round-trip
  EXPECT_EQ(loaded_events.GetContextCount(), event_store_->GetContextCount());

  auto orig_ctx1 = event_store_->GetEvents("ctx1");
  auto loaded_ctx1 = loaded_events.GetEvents("ctx1");
  ASSERT_EQ(loaded_ctx1.size(), orig_ctx1.size());
  for (size_t i = 0; i < orig_ctx1.size(); ++i) {
    EXPECT_EQ(loaded_ctx1[i].item_id, orig_ctx1[i].item_id);
    EXPECT_EQ(loaded_ctx1[i].score, orig_ctx1[i].score);
  }

  auto orig_ctx2 = event_store_->GetEvents("ctx2");
  auto loaded_ctx2 = loaded_events.GetEvents("ctx2");
  ASSERT_EQ(loaded_ctx2.size(), orig_ctx2.size());

  // Verify co-occurrence round-trip
  EXPECT_EQ(loaded_co.GetItemCount(), co_index_->GetItemCount());
  // Check a known co-occurrence score
  float orig_score = co_index_->GetScore("item1", "item2");
  float loaded_score = loaded_co.GetScore("item1", "item2");
  EXPECT_FLOAT_EQ(loaded_score, orig_score);

  float orig_score2 = co_index_->GetScore("item2", "item3");
  float loaded_score2 = loaded_co.GetScore("item2", "item3");
  EXPECT_FLOAT_EQ(loaded_score2, orig_score2);

  // Verify vector store round-trip
  EXPECT_EQ(loaded_vectors.GetVectorCount(), vector_store_->GetVectorCount());

  auto orig_vec1 = vector_store_->GetVector("item1");
  auto loaded_vec1 = loaded_vectors.GetVector("item1");
  ASSERT_TRUE(orig_vec1.has_value());
  ASSERT_TRUE(loaded_vec1.has_value());
  ASSERT_EQ(loaded_vec1->data.size(), orig_vec1->data.size());
  for (size_t i = 0; i < orig_vec1->data.size(); ++i) {
    EXPECT_FLOAT_EQ(loaded_vec1->data[i], orig_vec1->data[i]);
  }
}

TEST_F(SnapshotFormatV1Test, WriteSnapshotDoesNotFollowLegacyPredictableTempSymlink) {
  PopulateStores();

  const std::string path = TestFilePath("safe_temp.dmp");
  const std::string victim_path = TestFilePath("victim.txt");
  const std::string legacy_temp_path = path + ".tmp";
  {
    std::ofstream victim(victim_path);
    ASSERT_TRUE(victim);
    victim << "unchanged";
  }
  std::error_code symlink_ec;
  fs::create_symlink(victim_path, legacy_temp_path, symlink_ec);
  ASSERT_FALSE(symlink_ec) << symlink_ec.message();

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << write_result.error().message();

  std::ifstream victim(victim_path);
  std::string victim_contents;
  victim >> victim_contents;
  EXPECT_EQ(victim_contents, "unchanged");

  struct stat info {};
  ASSERT_EQ(::stat(path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & (S_IRWXG | S_IRWXO), 0);
}

TEST_F(SnapshotFormatV1Test, WriteSnapshotReplacesDestinationSymlinkWithoutTouchingVictim) {
  PopulateStores();

  const std::string path = TestFilePath("destination_link.dmp");
  const std::string victim_path = TestFilePath("destination_victim.txt");
  {
    std::ofstream victim(victim_path);
    ASSERT_TRUE(victim);
    victim << "unchanged";
  }
  std::error_code symlink_error;
  fs::create_symlink(victim_path, path, symlink_error);
  ASSERT_FALSE(symlink_error) << symlink_error.message();

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << write_result.error().message();

  std::ifstream victim(victim_path);
  std::string contents;
  victim >> contents;
  EXPECT_EQ(contents, "unchanged");
  EXPECT_FALSE(fs::is_symlink(path));
  EXPECT_TRUE(fs::is_regular_file(path));
}

TEST_F(SnapshotFormatV1Test, SnapshotReadersRejectSymlinkTargets) {
  PopulateStores();
  const std::string real_path = TestFilePath("real_snapshot.dmp");
  const std::string link_path = TestFilePath("snapshot_link.dmp");
  ASSERT_TRUE(WriteSnapshotV1(real_path, config_, *event_store_, *co_index_, *vector_store_).has_value());
  std::error_code symlink_error;
  fs::create_symlink(real_path, link_path, symlink_error);
  ASSERT_FALSE(symlink_error) << symlink_error.message();

  config::EventsConfig events_config;
  config::VectorsConfig vectors_config;
  events::EventStore loaded_events(events_config);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_config);
  config::Config loaded_config;
  EXPECT_FALSE(ReadSnapshotV1(link_path, loaded_config, loaded_events, loaded_co, loaded_vectors).has_value());

  snapshot_format::IntegrityError integrity_error;
  EXPECT_FALSE(VerifySnapshotIntegrity(link_path, integrity_error).has_value());
  SnapshotInfo info;
  EXPECT_FALSE(GetSnapshotInfo(link_path, info).has_value());
}

TEST_F(SnapshotFormatV1Test, WriterRejectsSectionAboveConfiguredTestLimitBeforePublish) {
  PopulateStores();
  const std::string path = TestFilePath("bounded_write.dmp");
  SnapshotWriteLimits limits;
  limits.max_store_data_size = 1;

  auto result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_, nullptr, nullptr, nullptr,
                                false, &limits);

  ASSERT_FALSE(result.has_value());
  EXPECT_FALSE(fs::exists(path));
  for (const auto& entry : fs::directory_iterator(test_dir_)) {
    EXPECT_EQ(entry.path().filename().string().find("bounded_write.dmp.tmp."), std::string::npos);
  }
}

TEST_F(SnapshotFormatV1Test, WriteAndRead_MetadataRoundTrip) {
  PopulateStores();

  metadata_store_->Set(
      "item2", {{"category", std::string("electronics")}, {"active", true}, {"rank", int64_t{10}}, {"score", 0.75}});
  metadata_store_->Set("empty", {});

  const std::string path = TestFilePath("metadata_round_trip.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_, nullptr, nullptr,
                                      metadata_store_.get());
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  vectors::MetadataStore loaded_metadata;
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr,
                                    nullptr, &loaded_metadata);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  const auto metadata = loaded_metadata.Get("item2");
  ASSERT_TRUE(metadata.has_value());
  EXPECT_EQ(std::get<std::string>(metadata->at("category")), "electronics");
  EXPECT_EQ(std::get<bool>(metadata->at("active")), true);
  EXPECT_EQ(std::get<int64_t>(metadata->at("rank")), 10);
  EXPECT_DOUBLE_EQ(std::get<double>(metadata->at("score")), 0.75);
  EXPECT_FALSE(loaded_metadata.Get("empty").has_value()) << "empty metadata entries are omitted from the V1 section";

  std::ostringstream encoded_metadata(std::ios::binary | std::ios::out);
  auto serialized_metadata = SerializeMetadataStore(encoded_metadata, *metadata_store_);
  ASSERT_TRUE(serialized_metadata.has_value()) << serialized_metadata.error().message();
  uint32_t serialized_item_count = 0;
  ASSERT_GE(encoded_metadata.str().size(), sizeof(serialized_item_count));
  std::memcpy(&serialized_item_count, encoded_metadata.str().data(), sizeof(serialized_item_count));
  EXPECT_EQ(serialized_item_count, 1U);

  SnapshotInfo info;
  auto info_result = GetSnapshotInfo(path, info);
  ASSERT_TRUE(info_result.has_value());
  EXPECT_EQ(info.store_count, 6u);
}

TEST_F(SnapshotFormatV1Test, RoundTripsVectorlessMetadata) {
  PopulateStores();
  metadata_store_->Set("no-vector", {{"category", std::string("books")}});
  ASSERT_FALSE(vector_store_->HasVector("no-vector"));

  const std::string path = TestFilePath("vectorless_metadata.dmp");
  ASSERT_TRUE(
      WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_, nullptr, nullptr, metadata_store_.get())
          .has_value());

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  vectors::MetadataStore loaded_metadata;
  config::Config loaded_config;

  auto result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr, nullptr,
                               &loaded_metadata);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_FALSE(loaded_vectors.HasVector("no-vector"));
  const auto metadata = loaded_metadata.Get("no-vector");
  ASSERT_TRUE(metadata.has_value());
  EXPECT_EQ(std::get<std::string>(metadata->at("category")), "books");
}

TEST_F(SnapshotFormatV1Test, ReadConsumesOptionalSectionsWhenOutputsAreOmitted) {
  PopulateStores();
  metadata_store_->Set("item1", {{"category", std::string("test")}});
  SnapshotStatistics statistics;
  std::unordered_map<std::string, StoreStatistics> store_statistics;
  store_statistics["events"] = StoreStatistics{};

  const std::string path = TestFilePath("optional_outputs_omitted.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_, &statistics, &store_statistics,
                              metadata_store_.get())
                  .has_value());

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_TRUE(loaded_vectors.HasVector("item1"));
}

// ---------------------------------------------------------------------------
// 1c. EventTypeAndTimestamp_RoundTrip (H-7)
//
// Events must reload with their ORIGINAL timestamps and types. The old
// deserializer dropped both (collapsing temporal-decay weights and forcing
// every event to ADD), which silently changed rankings and lost DEL/SET
// semantics.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, EventTypeAndTimestamp_RoundTrip) {
  // Use explicit, distinct timestamps and a mix of event types. RestoreEvent
  // (used on load) bypasses dedup, so even a DEL after a SET on the same item
  // is preserved verbatim in insertion order.
  constexpr uint64_t kTs1 = 1'000'000'000;
  constexpr uint64_t kTs2 = 1'000'000'100;
  constexpr uint64_t kTs3 = 1'000'000'200;

  ASSERT_TRUE(event_store_->AddEvent("ctxA", "item1", 50, events::EventType::ADD, kTs1).has_value());
  ASSERT_TRUE(event_store_->AddEvent("ctxA", "item2", 60, events::EventType::SET, kTs2).has_value());
  ASSERT_TRUE(event_store_->AddEvent("ctxA", "item2", 0, events::EventType::DEL, kTs3).has_value());

  const std::string path = TestFilePath("event_type_ts_round_trip.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  auto orig = event_store_->GetEvents("ctxA");
  auto loaded = loaded_events.GetEvents("ctxA");
  ASSERT_EQ(loaded.size(), orig.size());
  ASSERT_EQ(loaded.size(), 3u);

  // Order, item_id, score, type, and timestamp must all match exactly.
  for (size_t i = 0; i < orig.size(); ++i) {
    EXPECT_EQ(loaded[i].item_id, orig[i].item_id) << "at index " << i;
    EXPECT_EQ(loaded[i].score, orig[i].score) << "at index " << i;
    EXPECT_EQ(loaded[i].type, orig[i].type) << "at index " << i;
    EXPECT_EQ(loaded[i].timestamp, orig[i].timestamp) << "at index " << i;
  }

  // Explicitly assert the types/timestamps survived (not defaulted to ADD/now).
  EXPECT_EQ(loaded[0].type, events::EventType::ADD);
  EXPECT_EQ(loaded[1].type, events::EventType::SET);
  EXPECT_EQ(loaded[2].type, events::EventType::DEL);
  EXPECT_EQ(loaded[0].timestamp, kTs1);
  EXPECT_EQ(loaded[1].timestamp, kTs2);
  EXPECT_EQ(loaded[2].timestamp, kTs3);
}

// ---------------------------------------------------------------------------
// 1d. CoOccurrenceNegative_RoundTrip (M-3)
//
// Co-occurrence pairs with zero/negative scores are negative-signal baselines
// and must survive SAVE/LOAD. The old serializer enumerated via GetSimilar()
// which filters score > 0, dropping them on reload.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, CoOccurrenceNegative_RoundTrip) {
  // Set scores directly: one positive, one zero, one negative.
  co_index_->SetScore("a", "pos", 5.0f);
  co_index_->SetScore("a", "zero", 0.0f);
  co_index_->SetScore("a", "neg", -3.0f);

  const std::string path = TestFilePath("cooc_negative_round_trip.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  // All three pairs (including zero and negative) must reload exactly, in both
  // directions (symmetric).
  EXPECT_FLOAT_EQ(loaded_co.GetScore("a", "pos"), 5.0f);
  EXPECT_FLOAT_EQ(loaded_co.GetScore("a", "zero"), 0.0f);
  EXPECT_FLOAT_EQ(loaded_co.GetScore("a", "neg"), -3.0f);
  EXPECT_FLOAT_EQ(loaded_co.GetScore("neg", "a"), -3.0f);
  EXPECT_FLOAT_EQ(loaded_co.GetScore("zero", "a"), 0.0f);

  // GetSimilar still filters to positive scores only (query semantics intact).
  auto similar = loaded_co.GetSimilar("a", 10);
  ASSERT_EQ(similar.size(), 1u);
  EXPECT_EQ(similar[0].first, "pos");
}

// ---------------------------------------------------------------------------
// 1e. VectorDimension_RoundTrip (M-7)
//
// The vector dimension is now serialized as a fixed-width uint64_t. The
// existing round-trip already covers vector data; this asserts the dimension
// itself is preserved across SAVE/LOAD.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, VectorDimension_RoundTrip) {
  PopulateStores();  // 3-dimensional vectors

  const std::string path = TestFilePath("vector_dimension_round_trip.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  EXPECT_EQ(loaded_vectors.GetDimension(), vector_store_->GetDimension());
  EXPECT_EQ(loaded_vectors.GetVectorCount(), vector_store_->GetVectorCount());

  auto loaded_vec = loaded_vectors.GetVector("item1");
  ASSERT_TRUE(loaded_vec.has_value());
  EXPECT_EQ(loaded_vec->data.size(), vector_store_->GetDimension());
}

TEST_F(SnapshotFormatV1Test, VectorSerializationPreservesRawV1Bytes) {
  config::VectorsConfig vectors_cfg;
  vectors::VectorStore vectors(vectors_cfg);
  const std::vector<float> original{0.25F, -0.0F, 3.5F};
  ASSERT_TRUE(vectors.SetVector("raw", original, false).has_value());

  std::ostringstream encoded(std::ios::binary | std::ios::out);
  auto serialized = SerializeVectorStore(encoded, vectors);
  ASSERT_TRUE(serialized.has_value()) << serialized.error().message();

  std::ostringstream expected(std::ios::binary | std::ios::out);
  const uint64_t dimension = original.size();
  const uint32_t vector_count = 1;
  const uint32_t id_length = 3;
  expected.write(reinterpret_cast<const char*>(&dimension), sizeof(dimension));
  expected.write(reinterpret_cast<const char*>(&vector_count), sizeof(vector_count));
  expected.write(reinterpret_cast<const char*>(&id_length), sizeof(id_length));
  expected.write("raw", id_length);
  expected.write(reinterpret_cast<const char*>(original.data()),
                 static_cast<std::streamsize>(original.size() * sizeof(float)));
  ASSERT_TRUE(expected.good());
  EXPECT_EQ(encoded.str(), expected.str());

  std::istringstream input(encoded.str(), std::ios::binary | std::ios::in);
  vectors::VectorStore restored(vectors_cfg);
  auto deserialized = DeserializeVectorStore(input, restored);
  ASSERT_TRUE(deserialized.has_value()) << deserialized.error().message();
  const auto actual = restored.GetVector("raw");
  ASSERT_TRUE(actual.has_value());
  ASSERT_EQ(actual->data.size(), original.size());
  for (size_t index = 0; index < original.size(); ++index) {
    EXPECT_FLOAT_EQ(actual->data[index], original[index]);
  }
}

// ---------------------------------------------------------------------------
// 1f. EmptiedStoreRestoresItsDimension
//
// Pins the wiring, not the store contract. VectorStore's own tests prove that
// RestoreDimension adopts and then enforces a dimension when it is called;
// nothing there can observe whether the reader still calls it. Deleting the
// call in DeserializeVectorStore leaves those tests green while a reloaded
// store silently goes back to accepting any vector size.
//
// The state has to be reached by deletion, not Clear(): Clear() resets the
// dimension to 0, so a cleared store legitimately persists no dimension and
// never reaches the guard. Delete leaves dimension > 0 with zero live vectors,
// which is exactly what the writer records.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, EmptiedStoreRestoresItsDimension) {
  constexpr size_t kDimension = 384;
  const std::vector<float> embedding(kDimension, 0.5F);
  ASSERT_TRUE(vector_store_->SetVector("only", embedding).has_value());
  ASSERT_TRUE(vector_store_->DeleteVector("only"));
  ASSERT_EQ(vector_store_->GetVectorCount(), 0U);
  ASSERT_EQ(vector_store_->GetDimension(), kDimension);

  const std::string path = TestFilePath("emptied_store_dimension.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << write_result.error().message();

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;
  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();

  EXPECT_EQ(loaded_vectors.GetDimension(), kDimension);

  // The user-visible half: a corpus persisted for one embedding model must not
  // come back accepting another one.
  auto wrong_size = loaded_vectors.SetVector("mismatched", std::vector<float>(kDimension / 2, 0.5F));
  ASSERT_FALSE(wrong_size.has_value());
  EXPECT_EQ(wrong_size.error().code(), utils::ErrorCode::kVectorDimensionMismatch);
}

// ---------------------------------------------------------------------------
// 2. WriteAndVerify_IntegrityOk
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, WriteAndVerify_IntegrityOk) {
  PopulateStores();

  const std::string path = TestFilePath("integrity_ok.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  snapshot_format::IntegrityError integrity_error;
  auto verify_result = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_TRUE(verify_result.has_value()) << "VerifySnapshotIntegrity failed: " << verify_result.error().message();
  EXPECT_FALSE(integrity_error.HasError());
  EXPECT_EQ(integrity_error.type, snapshot_format::CRCErrorType::None);
}

// ---------------------------------------------------------------------------
// 3. GetSnapshotInfo_ValidFile
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, GetSnapshotInfo_ValidFile) {
  PopulateStores();

  const std::string path = TestFilePath("info_valid.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  SnapshotInfo info;
  auto info_result = GetSnapshotInfo(path, info);
  ASSERT_TRUE(info_result.has_value()) << "GetSnapshotInfo failed: " << info_result.error().message();

  EXPECT_EQ(info.version, snapshot_format::kCurrentVersion);
  // events, co_occurrence, vectors, metadata, deleted_items, item_scores
  EXPECT_EQ(info.store_count, 6u);
  EXPECT_GT(info.file_size, 0u);
  EXPECT_GT(info.timestamp, 0u);
  // CRC flag should always be set in V1
  EXPECT_TRUE(info.flags & snapshot_format::flags_v1::kWithCRC);
}

// ---------------------------------------------------------------------------
// 4. ReadNonexistent_ReturnsError
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, ReadNonexistent_ReturnsError) {
  const std::string path = TestFilePath("does_not_exist.dmp");

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  EXPECT_FALSE(read_result.has_value());
}

// ---------------------------------------------------------------------------
// 5. VerifyNonexistent_ReturnsError
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, VerifyNonexistent_ReturnsError) {
  const std::string path = TestFilePath("does_not_exist.dmp");

  snapshot_format::IntegrityError integrity_error;
  auto verify_result = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_FALSE(verify_result.has_value());
}

// ---------------------------------------------------------------------------
// 6. VerifyCorrupted_ReturnsError
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, VerifyCorrupted_ReturnsError) {
  PopulateStores();

  const std::string path = TestFilePath("corrupted.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  // Read the file, corrupt a byte in the middle, write it back
  std::string file_data;
  {
    std::ifstream ifs(path, std::ios::binary);
    ASSERT_TRUE(ifs.is_open());
    file_data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }
  ASSERT_GT(file_data.size(), 100u);

  // Flip a byte roughly in the middle of the data section
  size_t corrupt_offset = file_data.size() / 2;
  file_data[corrupt_offset] ^= 0xFF;

  {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(file_data.data(), static_cast<std::streamsize>(file_data.size()));
  }

  snapshot_format::IntegrityError integrity_error;
  auto verify_result = VerifySnapshotIntegrity(path, integrity_error);

  // Either the function returns an error or the integrity_error is set
  EXPECT_TRUE(!verify_result.has_value() || integrity_error.HasError()) << "Corrupted file should fail verification";
}

// ---------------------------------------------------------------------------
// 7. GetSnapshotInfo_NonexistentFile
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, GetSnapshotInfo_NonexistentFile) {
  const std::string path = TestFilePath("nonexistent_info.dmp");

  SnapshotInfo info;
  auto info_result = GetSnapshotInfo(path, info);
  EXPECT_FALSE(info_result.has_value());
}

// ---------------------------------------------------------------------------
// 8. WriteEmptyStores
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, WriteEmptyStores) {
  // Do NOT populate stores - test with empty data
  const std::string path = TestFilePath("empty_stores.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  // Verify the file was created
  EXPECT_TRUE(fs::exists(path));

  // Read it back into fresh stores
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  // All stores should be empty
  EXPECT_EQ(loaded_events.GetContextCount(), 0u);
  EXPECT_EQ(loaded_co.GetItemCount(), 0u);
  EXPECT_EQ(loaded_vectors.GetVectorCount(), 0u);

  // Integrity should pass
  snapshot_format::IntegrityError integrity_error;
  auto verify_result = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_TRUE(verify_result.has_value()) << "VerifySnapshotIntegrity failed: " << verify_result.error().message();
  EXPECT_FALSE(integrity_error.HasError());
}

// ---------------------------------------------------------------------------
// 9. ReadCorruptedBody_FailsFileCRC
//
// Regression test: ReadSnapshotV1 must verify the whole-file CRC32 and reject
// a snapshot whose body has been tampered with, rather than loading corrupt
// data silently.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, ReadCorruptedBody_FailsFileCRC) {
  PopulateStores();

  const std::string path = TestFilePath("read_corrupted_body.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  // Read the file, flip a byte in the body, write it back.
  std::string file_data;
  {
    std::ifstream ifs(path, std::ios::binary);
    ASSERT_TRUE(ifs.is_open());
    file_data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }
  ASSERT_GT(file_data.size(), 100u);

  // Flip a byte roughly in the middle of the data section (well past the header).
  size_t corrupt_offset = file_data.size() / 2;
  file_data[corrupt_offset] ^= 0xFF;

  {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(file_data.data(), static_cast<std::streamsize>(file_data.size()));
  }

  // LOAD must fail (not silently succeed).
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;
  snapshot_format::IntegrityError integrity_error;

  auto read_result =
      ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr, &integrity_error);
  EXPECT_FALSE(read_result.has_value()) << "Corrupted snapshot must not load successfully";
  EXPECT_TRUE(integrity_error.HasError());
  EXPECT_EQ(integrity_error.type, snapshot_format::CRCErrorType::FileCRC);
}

// ---------------------------------------------------------------------------
// 10. ReadTruncated_FailsNotSilent
//
// Regression test: a snapshot truncated mid-store-section must be rejected by
// ReadSnapshotV1 (caught by the file size / CRC check), never loaded as an
// empty or partial store.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, ReadTruncated_FailsNotSilent) {
  PopulateStores();

  const std::string path = TestFilePath("read_truncated.dmp");

  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  // Read the full file, then truncate it to roughly 60% to cut into the store
  // data section (after the header, config and store-count fields).
  std::string file_data;
  {
    std::ifstream ifs(path, std::ios::binary);
    ASSERT_TRUE(ifs.is_open());
    file_data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }
  ASSERT_GT(file_data.size(), 100u);

  size_t truncated_size = (file_data.size() * 3) / 5;
  ASSERT_GT(truncated_size, snapshot_format::kFixedHeaderSize);
  file_data.resize(truncated_size);

  {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(file_data.data(), static_cast<std::streamsize>(file_data.size()));
  }

  // LOAD must fail rather than silently succeed with a partial/empty store.
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;
  snapshot_format::IntegrityError integrity_error;

  auto read_result =
      ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr, &integrity_error);
  EXPECT_FALSE(read_result.has_value()) << "Truncated snapshot must not load successfully";
}

TEST_F(SnapshotFormatV1Test, RequiredWholeFileCrcCannotBeZero) {
  PopulateStores();
  const std::string path = TestFilePath("zero_file_crc.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  // Fixed header (8) + HeaderV1 file_crc32 offset (24).
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  ASSERT_TRUE(file.is_open());
  file.seekp(static_cast<std::streamoff>(snapshot_format::kFixedHeaderSize + 24));
  const uint32_t zero = 0;
  file.write(reinterpret_cast<const char*>(&zero), sizeof(zero));
  file.close();

  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_FALSE(verified.has_value());
  EXPECT_EQ(integrity_error.type, snapshot_format::CRCErrorType::FileCRC);
}

TEST_F(SnapshotFormatV1Test, SnapshotWhoseWholeFileCrcIsZeroLoads) {
  PopulateStores();
  const std::string path = TestFilePath("crc_zero.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  std::vector<uint8_t> bytes;
  {
    std::ifstream input(path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  // The CRC is computed with its own field zeroed; snapshot_timestamp (header
  // offset 8) is free to change, so four of its bytes are solved to force 0.
  const size_t crc_offset = snapshot_format::kFixedHeaderSize + 24;
  const size_t patch_offset = snapshot_format::kFixedHeaderSize + 8;
  std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(crc_offset), 4, 0);
  const auto crc_of = [&bytes] { return static_cast<uint32_t>(crc32(0L, bytes.data(), bytes.size())); };

  // CRC32 is affine in the message bits, so flipping patch bit j XORs a fixed
  // column into the result; solve the 32x32 system over GF(2) for the CRC.
  const uint32_t base = crc_of();
  std::array<uint32_t, 32> columns{};
  for (size_t bit = 0; bit < 32; ++bit) {
    bytes[patch_offset + bit / 8] ^= static_cast<uint8_t>(1U << (bit % 8));
    columns[bit] = crc_of() ^ base;
    bytes[patch_offset + bit / 8] ^= static_cast<uint8_t>(1U << (bit % 8));
  }
  // Row r holds the coefficient bits of CRC bit r, with the target in bit 32.
  std::array<uint64_t, 32> augmented{};
  for (size_t row = 0; row < 32; ++row) {
    uint64_t value = 0;
    for (size_t bit = 0; bit < 32; ++bit) {
      value |= static_cast<uint64_t>((columns[bit] >> row) & 1U) << bit;
    }
    augmented[row] = value | (static_cast<uint64_t>((base >> row) & 1U) << 32);
  }
  size_t pivot_row = 0;
  std::array<int, 32> pivot_of_column{};
  pivot_of_column.fill(-1);
  for (size_t column = 0; column < 32 && pivot_row < 32; ++column) {
    size_t found = pivot_row;
    while (found < 32 && ((augmented[found] >> column) & 1U) == 0) {
      ++found;
    }
    if (found == 32) {
      continue;
    }
    std::swap(augmented[pivot_row], augmented[found]);
    for (size_t other = 0; other < 32; ++other) {
      if (other != pivot_row && ((augmented[other] >> column) & 1U) != 0) {
        augmented[other] ^= augmented[pivot_row];
      }
    }
    pivot_of_column[column] = static_cast<int>(pivot_row);
    ++pivot_row;
  }
  for (size_t column = 0; column < 32; ++column) {
    if (pivot_of_column[column] >= 0 && ((augmented[static_cast<size_t>(pivot_of_column[column])] >> 32) & 1U) != 0) {
      bytes[patch_offset + column / 8] ^= static_cast<uint8_t>(1U << (column % 8));
    }
  }
  ASSERT_EQ(crc_of(), 0U);
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_TRUE(verified.has_value()) << integrity_error.message;

  config::Config loaded_config;
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  auto loaded = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  EXPECT_TRUE(loaded.has_value()) << loaded.error().message();
  EXPECT_EQ(loaded_vectors.GetVectorCount(), vector_store_->GetVectorCount());
}

TEST_F(SnapshotFormatV1Test, DeclaredFileAboveTotalCapIsRejected) {
  PopulateStores();
  const std::string path = TestFilePath("oversized_declared_file.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  // Fixed header (8) + HeaderV1 total_file_size offset (16).
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  ASSERT_TRUE(file.is_open());
  file.seekp(static_cast<std::streamoff>(snapshot_format::kFixedHeaderSize + 16));
  const uint64_t oversized = 4ULL * 1024ULL * 1024ULL * 1024ULL;
  file.write(reinterpret_cast<const char*>(&oversized), sizeof(oversized));
  file.close();

  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(path, integrity_error);
  EXPECT_FALSE(verified.has_value());
  EXPECT_TRUE(integrity_error.HasError());
}

TEST_F(SnapshotFormatV1Test, HugeVectorDimensionIsRejectedBeforeAllocation) {
  std::ostringstream encoded(std::ios::binary);
  const uint64_t dimension = std::numeric_limits<uint64_t>::max();
  const uint32_t vector_count = 1;
  encoded.write(reinterpret_cast<const char*>(&dimension), sizeof(dimension));
  encoded.write(reinterpret_cast<const char*>(&vector_count), sizeof(vector_count));
  std::istringstream input(encoded.str(), std::ios::binary);

  config::VectorsConfig vectors_config;
  vectors::VectorStore vectors(vectors_config);
  auto result = DeserializeVectorStore(input, vectors);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(vectors.GetVectorCount(), 0U);
}

// ---------------------------------------------------------------------------
// Restore-path validation is wired, not just available.
//
// CoOccurrenceIndex::SetScore validates; its own tests prove that. They cannot
// observe whether the reader still honours the result. Discarding it here lets
// a tampered snapshot load "successfully" while quietly dropping edges, so the
// restored index differs from the one that was written.
//
// The section bytes are built by hand because no writer can produce this state
// any more: every ingestion path validates, so a self-edge can only arrive from
// an untrusted file.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, RestoreRejectsASnapshotCarryingASelfEdge) {
  const auto encode_section = [](const std::string& item1, const std::string& item2, float score) {
    std::ostringstream encoded(std::ios::binary);
    const auto write_u32 = [&encoded](uint32_t value) {
      encoded.write(reinterpret_cast<const char*>(&value), sizeof(value));  // NOLINT
    };
    const auto write_string = [&](const std::string& text) {
      write_u32(static_cast<uint32_t>(text.size()));
      encoded.write(text.data(), static_cast<std::streamsize>(text.size()));
    };
    write_u32(1);  // one outer item
    write_string(item1);
    write_u32(1);  // one neighbour
    write_string(item2);
    encoded.write(reinterpret_cast<const char*>(&score), sizeof(score));  // NOLINT
    return encoded.str();
  };

  // Control: the same shape with two distinct items restores cleanly, so the
  // rejection below is about the edge and not about the encoding.
  {
    std::istringstream input(encode_section("aaa", "bbb", 1.5F), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FLOAT_EQ(co_index.GetScore("aaa", "bbb"), 1.5F);
  }

  {
    std::istringstream input(encode_section("aaa", "aaa", 1.5F), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index);
    EXPECT_FALSE(result.has_value()) << "a self-edge must not load";
    EXPECT_EQ(co_index.GetScore("aaa", "aaa"), 0.0F);
  }

  {
    std::istringstream input(encode_section("aaa", "bbb", std::numeric_limits<float>::quiet_NaN()), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index);
    EXPECT_FALSE(result.has_value()) << "a non-finite score must not load";
  }
}

TEST_F(SnapshotFormatV1Test, ImpossibleRecordCountsAreRejectedBeforeIteration) {
  const uint32_t impossible_count = std::numeric_limits<uint32_t>::max();

  std::string count_only(reinterpret_cast<const char*>(&impossible_count), sizeof(impossible_count));
  std::istringstream event_input(count_only, std::ios::binary);
  config::EventsConfig events_config;
  events::EventStore events(events_config);
  EXPECT_FALSE(DeserializeEventStore(event_input, events).has_value());

  std::istringstream co_input(count_only, std::ios::binary);
  events::CoOccurrenceIndex co_index;
  EXPECT_FALSE(DeserializeCoOccurrenceIndex(co_input, co_index).has_value());

  std::istringstream metadata_input(count_only, std::ios::binary);
  vectors::MetadataStore metadata;
  EXPECT_FALSE(DeserializeMetadataStore(metadata_input, metadata).has_value());
}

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

  const size_t size_offset = snapshot_format::kFixedHeaderSize + 16;
  const size_t crc_offset = snapshot_format::kFixedHeaderSize + 24;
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
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  vectors::MetadataStore loaded_metadata;
  config::Config loaded_config;
  return ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr, nullptr,
                        &loaded_metadata);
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
  offset = snapshot_format::kFixedHeaderSize + 28;  // header fields before the reserved string
  read_bytes(read_u32());                           // reserved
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

/// Deterministic contents captured by the version 2 compatibility fixture.
void PopulateVersion2FixtureStores(events::EventStore& event_store, events::CoOccurrenceIndex& co_index,
                                   vectors::VectorStore& vector_store, vectors::MetadataStore& metadata_store) {
  ASSERT_TRUE(event_store.AddEvent("ctx_a", "alpha", 100, events::EventType::ADD, 1'700'000'000).has_value());
  ASSERT_TRUE(event_store.AddEvent("ctx_a", "beta", 50, events::EventType::ADD, 1'700'000'060).has_value());
  ASSERT_TRUE(event_store.AddEvent("ctx_b", "beta", 30, events::EventType::SET, 1'700'000'120).has_value());
  ASSERT_TRUE(co_index.SetScore("alpha", "beta", 1.5F).has_value());
  ASSERT_TRUE(vector_store.SetVector("alpha", {0.25F, 0.5F, 0.75F}, false).has_value());
  ASSERT_TRUE(vector_store.SetVector("beta", {1.0F, 0.0F, 0.0F}, false).has_value());
  metadata_store.Set("alpha", {{"genre", std::string("jazz")}, {"year", int64_t{1999}}});
  event_store.DeleteItem("gamma");
  event_store.DeleteItem("delta");
  co_index.RestoreItemScore("alpha", 150.0);
  co_index.RestoreItemScore("beta", 80.5);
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

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;
  // State already in the target is replaced, not merged.
  ASSERT_TRUE(loaded_events.RestoreDeletedItem("stale").has_value());
  loaded_co.RestoreItemScore("stale", 9.0);

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();

  EXPECT_EQ(loaded_events.GetDeletedItems(), (std::vector<std::string>{"banned", "retired"}));
  EXPECT_TRUE(loaded_events.IsItemDeleted("retired"));
  EXPECT_FALSE(loaded_events.IsItemDeleted("stale"));

  const auto scores = loaded_co.GetAllItemScores();
  ASSERT_EQ(scores.size(), 3U);
  EXPECT_EQ(scores[0].first, "item1");
  EXPECT_EQ(std::memcmp(&scores[0].second, &third, sizeof(double)), 0);
  EXPECT_EQ(scores[1].first, "item2");
  EXPECT_EQ(scores[1].second, 1e300);
  EXPECT_EQ(scores[2].first, "item3");
  EXPECT_EQ(std::memcmp(&scores[2].second, &tiny, sizeof(double)), 0);
  EXPECT_EQ(loaded_co.GetItemScoreCount(), 3U);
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
    config::EventsConfig events_cfg;
    config::VectorsConfig vectors_cfg;
    events::EventStore loaded_events(events_cfg);
    events::CoOccurrenceIndex loaded_co;
    vectors::VectorStore loaded_vectors(vectors_cfg);
    config::Config loaded_config;
    auto loaded = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
    EXPECT_TRUE(loaded_events.IsItemDeleted("gone"));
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

TEST_F(SnapshotFormatV1Test, DISABLED_RegenerateVersion2Fixture) {
  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore event_store(events_cfg);
  events::CoOccurrenceIndex co_index;
  vectors::VectorStore vector_store(vectors_cfg);
  vectors::MetadataStore metadata_store;
  PopulateVersion2FixtureStores(event_store, co_index, vector_store, metadata_store);

  const std::string staged = TestFilePath("regenerated_v2_fixture.dmp");
  config::Config fixture_config;
  auto written =
      WriteSnapshotV1(staged, fixture_config, event_store, co_index, vector_store, nullptr, nullptr, &metadata_store);
  ASSERT_TRUE(written.has_value()) << written.error().message();

  std::error_code copy_error;
  fs::copy_file(staged, NVECD_SNAPSHOT_V2_FIXTURE, fs::copy_options::overwrite_existing, copy_error);
  ASSERT_FALSE(copy_error) << copy_error.message();
}

TEST_F(SnapshotFormatV1Test, LoadsAVersion2Fixture) {
  ASSERT_TRUE(fs::exists(NVECD_SNAPSHOT_V2_FIXTURE)) << "version 2 compatibility fixture is missing";

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  vectors::MetadataStore loaded_metadata;
  config::Config loaded_config;
  auto read_result = ReadSnapshotV1(NVECD_SNAPSHOT_V2_FIXTURE, loaded_config, loaded_events, loaded_co, loaded_vectors,
                                    nullptr, nullptr, nullptr, &loaded_metadata);
  ASSERT_TRUE(read_result.has_value()) << "stored snapshot no longer opens: " << read_result.error().message();

  const auto ctx_a = loaded_events.GetEvents("ctx_a");
  ASSERT_EQ(ctx_a.size(), 2U);
  EXPECT_EQ(ctx_a[0].item_id, "alpha");
  EXPECT_EQ(ctx_a[0].score, 100);
  EXPECT_EQ(ctx_a[0].type, events::EventType::ADD);
  EXPECT_EQ(ctx_a[0].timestamp, 1'700'000'000U);
  EXPECT_EQ(ctx_a[1].item_id, "beta");
  EXPECT_EQ(ctx_a[1].score, 50);
  EXPECT_EQ(ctx_a[1].timestamp, 1'700'000'060U);
  const auto ctx_b = loaded_events.GetEvents("ctx_b");
  ASSERT_EQ(ctx_b.size(), 1U);
  EXPECT_EQ(ctx_b[0].item_id, "beta");
  EXPECT_EQ(ctx_b[0].score, 30);
  EXPECT_EQ(ctx_b[0].type, events::EventType::SET);
  EXPECT_EQ(ctx_b[0].timestamp, 1'700'000'120U);

  EXPECT_EQ(loaded_co.GetScore("alpha", "beta"), 1.5F);
  EXPECT_EQ(loaded_co.GetScore("beta", "alpha"), 1.5F);

  EXPECT_EQ(loaded_vectors.GetDimension(), 3U);
  EXPECT_EQ(loaded_vectors.GetVectorCount(), 2U);
  const auto alpha = loaded_vectors.GetVector("alpha");
  ASSERT_TRUE(alpha.has_value());
  EXPECT_EQ(alpha->data, (std::vector<float>{0.25F, 0.5F, 0.75F}));
  const auto beta = loaded_vectors.GetVector("beta");
  ASSERT_TRUE(beta.has_value());
  EXPECT_EQ(beta->data, (std::vector<float>{1.0F, 0.0F, 0.0F}));

  const auto metadata = loaded_metadata.Get("alpha");
  ASSERT_TRUE(metadata.has_value());
  ASSERT_EQ(metadata->size(), 2U);
  EXPECT_EQ(std::get<std::string>(metadata->at("genre")), "jazz");
  EXPECT_EQ(std::get<int64_t>(metadata->at("year")), 1999);

  EXPECT_EQ(loaded_events.GetDeletedItems(), (std::vector<std::string>{"delta", "gamma"}));
  EXPECT_EQ(loaded_co.GetAllItemScores(),
            (std::vector<std::pair<std::string, double>>{{"alpha", 150.0}, {"beta", 80.5}}));

  SnapshotInfo info;
  ASSERT_TRUE(GetSnapshotInfo(NVECD_SNAPSHOT_V2_FIXTURE, info).has_value());
  EXPECT_EQ(info.version, 2U);
  EXPECT_EQ(info.store_count, 6U);

  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(NVECD_SNAPSHOT_V2_FIXTURE, integrity_error);
  EXPECT_TRUE(verified.has_value()) << integrity_error.message;
}
