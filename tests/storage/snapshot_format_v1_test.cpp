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
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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
#include <variant>
#include <vector>

#include "../utils/item_store_probes.h"
#include "../utils/state_oracle.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/index_ingest.h"
#include "events/item_state.h"
#include "snapshot_format_v1_fixture.h"
#include "storage/snapshot_format.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace fs = std::filesystem;

using namespace nvecd;
using namespace nvecd::storage;
using namespace nvecd::storage::snapshot_v1;

using nvecd::test::kFileCrcOffset;
using nvecd::test::kFileSizeOffset;
using nvecd::test::kSnapshotTimestampOffset;
using nvecd::test::LoadedStores;
using nvecd::test::SnapshotFormatV1Test;

// ---------------------------------------------------------------------------
// 0. On-disk compatibility with snapshots written by an earlier build.
//
// A round trip through the current writer cannot test this: it would stay green
// even if every previously stored snapshot had become unreadable. Each fixture
// is a byte-for-byte capture of a real snapshot, committed to the repository,
// so any change to the layout shows up here as a failure to open stored data
// rather than as a silent incompatibility discovered by an operator.
//
// Neither fixture can be regenerated: the writer only produces the current
// version, and a fixture is only worth something while its bytes stay fixed.
// ---------------------------------------------------------------------------

TEST_F(SnapshotFormatV1Test, LoadsASnapshotWrittenByAnEarlierBuild) {
  ASSERT_TRUE(fs::exists(NVECD_SNAPSHOT_V1_FIXTURE)) << "compatibility fixture is missing";

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(PrivateFixtureCopy(NVECD_SNAPSHOT_V1_FIXTURE), loaded_config, loaded_events,
                                    loaded_co, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << "stored snapshot no longer opens: " << read_result.error().message();

  // Contents, not just "it parsed". A layout change that shifted a field could
  // still parse and yield different data. The stored events fold into states.
  auto states = loaded_events.GetStates("ctx_a");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[0].item_id, "alpha");
  EXPECT_EQ(states[0].score, 100);
  EXPECT_EQ(states[1].item_id, "beta");
  EXPECT_EQ(states[1].score, 50);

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
  auto verified = VerifySnapshotIntegrity(PrivateFixtureCopy(NVECD_SNAPSHOT_V1_FIXTURE), integrity_error);
  EXPECT_TRUE(verified.has_value()) << integrity_error.message;
}

// ---------------------------------------------------------------------------
// 0b. Acceptance run for the section cap, kept out of the default suite.
//
// Builds a vectors section larger than the old 512MB per-section cap, which
// takes tens of seconds and about a gigabyte of memory — too heavy for every
// run, but this is the scenario the cap made impossible, so it is worth being
// able to reproduce on demand:
//   ./bin/snapshot_format_v1_test --gtest_also_run_disabled_tests --gtest_filter='*SectionAboveTheOldPerSectionCap'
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

  auto orig_ctx1 = event_store_->GetStates("ctx1");
  auto loaded_ctx1 = loaded_events.GetStates("ctx1");
  ASSERT_EQ(loaded_ctx1.size(), orig_ctx1.size());
  for (size_t i = 0; i < orig_ctx1.size(); ++i) {
    EXPECT_EQ(loaded_ctx1[i].item_id, orig_ctx1[i].item_id);
    EXPECT_EQ(loaded_ctx1[i].score, orig_ctx1[i].score);
  }

  auto orig_ctx2 = event_store_->GetStates("ctx2");
  auto loaded_ctx2 = loaded_events.GetStates("ctx2");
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
  limits.max_config_size = 1;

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

  LoadedStores loaded;
  auto result = loaded.LoadWithMetadata(path);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_FALSE(loaded.loaded_vectors.HasVector("no-vector"));
  const auto metadata = loaded.loaded_metadata.Get("no-vector");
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
// 1c. StateTimestamp_RoundTrip
//
// States must reload with their own timestamps and decay positions, in the
// order the context holds them; temporal weighting depends on both.
// ---------------------------------------------------------------------------
TEST_F(SnapshotFormatV1Test, StateTimestamp_RoundTrip) {
  constexpr uint64_t kTs1 = 1'000'000'000;
  constexpr uint64_t kTs2 = 1'000'000'100;
  constexpr uint64_t kTs3 = 1'000'000'200;

  ApplyEvent("ctxA", "item1", 50, events::EventType::ADD, kTs1);
  ApplyEvent("ctxA", "item2", 60, events::EventType::SET, kTs2);
  ApplyEvent("ctxA", "item3", 70, events::EventType::SET, kTs3);
  ApplyEvent("ctxA", "item2", 0, events::EventType::DEL, kTs3);

  const std::string path = TestFilePath("state_ts_round_trip.dmp");
  auto write_result = WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result.has_value()) << "WriteSnapshotV1 failed: " << write_result.error().message();

  LoadedStores loaded;
  auto read_result = loaded.Load(path);
  ASSERT_TRUE(read_result.has_value()) << "ReadSnapshotV1 failed: " << read_result.error().message();

  const auto orig = event_store_->GetStates("ctxA");
  const auto states = loaded.loaded_events.GetStates("ctxA");
  ASSERT_FALSE(orig.empty());
  ASSERT_EQ(states.size(), orig.size());
  for (size_t i = 0; i < orig.size(); ++i) {
    EXPECT_EQ(states[i].item_id, orig[i].item_id) << "at index " << i;
    EXPECT_EQ(states[i].score, orig[i].score) << "at index " << i;
    EXPECT_EQ(states[i].timestamp, orig[i].timestamp) << "at index " << i;
    EXPECT_EQ(states[i].decay_log, orig[i].decay_log) << "at index " << i;
  }
  EXPECT_EQ(states[0].item_id, "item1");
  EXPECT_EQ(states[0].timestamp, kTs1);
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
  EXPECT_EQ(read_result.error().code(), utils::ErrorCode::kStorageCRCMismatch);
}

TEST_F(SnapshotFormatV1Test, ReadUnsupportedVersion_FailsWithVersionMismatch) {
  PopulateStores();
  const std::string path = TestFilePath("read_unsupported_version.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  // The version follows the 4-byte magic number.
  const uint32_t unsupported_version = snapshot_format::kMaxSupportedVersion + 1;
  {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file.is_open());
    file.seekp(sizeof(uint32_t));
    file.write(reinterpret_cast<const char*>(&unsupported_version), sizeof(unsupported_version));
  }

  config::EventsConfig events_cfg;
  config::VectorsConfig vectors_cfg;
  events::EventStore loaded_events(events_cfg);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  config::Config loaded_config;

  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors);
  ASSERT_FALSE(read_result.has_value());
  EXPECT_EQ(read_result.error().code(), utils::ErrorCode::kStorageVersionMismatch);
  EXPECT_EQ(read_result.error().message(), "Unsupported version: " + std::to_string(unsupported_version));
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
  file.seekp(static_cast<std::streamoff>(snapshot_format::kFixedHeaderSize + kFileCrcOffset));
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
  const size_t crc_offset = snapshot_format::kFixedHeaderSize + kFileCrcOffset;
  const size_t patch_offset = snapshot_format::kFixedHeaderSize + kSnapshotTimestampOffset;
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

TEST_F(SnapshotFormatV1Test, DeclaredFileSizeAboveTheActualSizeIsRejected) {
  PopulateStores();
  const std::string path = TestFilePath("oversized_declared_file.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());

  // Fixed header (8) + HeaderV1 total_file_size offset (16).
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  ASSERT_TRUE(file.is_open());
  file.seekp(static_cast<std::streamoff>(snapshot_format::kFixedHeaderSize + kFileSizeOffset));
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
// an untrusted file. The layout is the version 2 one, whose edges are floats.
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
    auto result = DeserializeCoOccurrenceIndex(input, co_index, 2);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FLOAT_EQ(co_index.GetScore("aaa", "bbb"), 1.5F);
  }

  {
    std::istringstream input(encode_section("aaa", "aaa", 1.5F), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index, 2);
    EXPECT_FALSE(result.has_value()) << "a self-edge must not load";
    EXPECT_EQ(co_index.GetScore("aaa", "aaa"), 0.0F);
  }

  {
    std::istringstream input(encode_section("aaa", "bbb", std::numeric_limits<float>::quiet_NaN()), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index, 2);
    EXPECT_FALSE(result.has_value()) << "a non-finite score must not load";
  }

  // The current layout carries rows verbatim and goes through the same validation.
  {
    std::ostringstream encoded(std::ios::binary);
    const auto write_raw = [&encoded](const auto& value) {
      encoded.write(reinterpret_cast<const char*>(&value), sizeof(value));  // NOLINT
    };
    const auto write_string = [&](const std::string& text) {
      write_raw(static_cast<uint32_t>(text.size()));
      encoded.write(text.data(), static_cast<std::streamsize>(text.size()));
    };
    write_raw(0.0);          // decay_log
    write_raw(-1.0);         // floor_log
    write_raw(uint64_t{0});  // last_decay_time
    write_raw(uint32_t{1});  // one row
    write_string("aaa");
    write_raw(0.0);          // row decay_log
    write_raw(uint32_t{1});  // one neighbour
    write_string("aaa");
    write_raw(1.5);
    std::istringstream input(encoded.str(), std::ios::binary);
    events::CoOccurrenceIndex co_index;
    auto result = DeserializeCoOccurrenceIndex(input, co_index, snapshot_format::kCurrentVersion);
    EXPECT_FALSE(result.has_value()) << "a self-edge row must not load";
  }
}

TEST_F(SnapshotFormatV1Test, ImpossibleRecordCountsAreRejectedBeforeIteration) {
  const uint32_t impossible_count = std::numeric_limits<uint32_t>::max();

  std::string count_only(reinterpret_cast<const char*>(&impossible_count), sizeof(impossible_count));
  for (const uint32_t version : {2U, snapshot_format::kCurrentVersion}) {
    std::istringstream event_input(count_only, std::ios::binary);
    config::EventsConfig events_config;
    events::EventStore events(events_config);
    EXPECT_FALSE(DeserializeEventStore(event_input, events, version).has_value()) << "version " << version;
  }

  std::istringstream co_input(count_only, std::ios::binary);
  events::CoOccurrenceIndex co_index;
  EXPECT_FALSE(DeserializeCoOccurrenceIndex(co_input, co_index, 2).has_value());

  // The current co-occurrence layout puts the decay state ahead of the count.
  std::string decay_then_count;
  for (const double value : {0.0, -1.0}) {
    decay_then_count.append(reinterpret_cast<const char*>(&value), sizeof(value));  // NOLINT
  }
  const uint64_t last_decay_time = 0;
  decay_then_count.append(reinterpret_cast<const char*>(&last_decay_time), sizeof(last_decay_time));  // NOLINT
  decay_then_count += count_only;
  std::istringstream rows_input(decay_then_count, std::ios::binary);
  events::CoOccurrenceIndex rows_index;
  EXPECT_FALSE(DeserializeCoOccurrenceIndex(rows_input, rows_index, snapshot_format::kCurrentVersion).has_value());

  std::istringstream metadata_input(count_only, std::ios::binary);
  vectors::MetadataStore metadata;
  EXPECT_FALSE(DeserializeMetadataStore(metadata_input, metadata).has_value());
}

TEST_F(SnapshotFormatV1Test, LoadsAVersion2Fixture) {
  ASSERT_TRUE(fs::exists(NVECD_SNAPSHOT_V2_FIXTURE)) << "version 2 compatibility fixture is missing";

  LoadedStores loaded;
  auto read_result = loaded.LoadWithMetadata(PrivateFixtureCopy(NVECD_SNAPSHOT_V2_FIXTURE));
  ASSERT_TRUE(read_result.has_value()) << "stored snapshot no longer opens: " << read_result.error().message();

  const auto ctx_a = loaded.loaded_events.GetStates("ctx_a");
  ASSERT_EQ(ctx_a.size(), 2U);
  EXPECT_EQ(ctx_a[0].item_id, "alpha");
  EXPECT_EQ(ctx_a[0].score, 100);
  EXPECT_EQ(ctx_a[0].timestamp, 1'700'000'000U);
  EXPECT_EQ(ctx_a[1].item_id, "beta");
  EXPECT_EQ(ctx_a[1].score, 50);
  EXPECT_EQ(ctx_a[1].timestamp, 1'700'000'060U);
  const auto ctx_b = loaded.loaded_events.GetStates("ctx_b");
  ASSERT_EQ(ctx_b.size(), 1U);
  EXPECT_EQ(ctx_b[0].item_id, "beta");
  EXPECT_EQ(ctx_b[0].score, 30);
  EXPECT_EQ(ctx_b[0].timestamp, 1'700'000'120U);

  EXPECT_EQ(loaded.loaded_co.GetScore("alpha", "beta"), 1.5F);
  EXPECT_EQ(loaded.loaded_co.GetScore("beta", "alpha"), 1.5F);

  EXPECT_EQ(loaded.loaded_vectors.GetDimension(), 3U);
  EXPECT_EQ(loaded.loaded_vectors.GetVectorCount(), 2U);
  const auto alpha = loaded.loaded_vectors.GetVector("alpha");
  ASSERT_TRUE(alpha.has_value());
  EXPECT_EQ(alpha->data, (std::vector<float>{0.25F, 0.5F, 0.75F}));
  const auto beta = loaded.loaded_vectors.GetVector("beta");
  ASSERT_TRUE(beta.has_value());
  EXPECT_EQ(beta->data, (std::vector<float>{1.0F, 0.0F, 0.0F}));

  const auto metadata = loaded.loaded_metadata.Get("alpha");
  ASSERT_TRUE(metadata.has_value());
  ASSERT_EQ(metadata->size(), 2U);
  EXPECT_EQ(std::get<std::string>(metadata->at("genre")), "jazz");
  EXPECT_EQ(std::get<int64_t>(metadata->at("year")), 1999);

  EXPECT_EQ(loaded.loaded_events.GetDeletedItems(), (std::vector<std::string>{"delta", "gamma"}));
  EXPECT_EQ(loaded.loaded_co.GetAllItemScores(),
            (std::vector<std::pair<std::string, double>>{{"alpha", 150.0}, {"beta", 80.5}}));

  SnapshotInfo info;
  ASSERT_TRUE(GetSnapshotInfo(PrivateFixtureCopy(NVECD_SNAPSHOT_V2_FIXTURE), info).has_value());
  EXPECT_EQ(info.version, 2U);
  EXPECT_EQ(info.store_count, 6U);

  snapshot_format::IntegrityError integrity_error;
  auto verified = VerifySnapshotIntegrity(PrivateFixtureCopy(NVECD_SNAPSHOT_V2_FIXTURE), integrity_error);
  EXPECT_TRUE(verified.has_value()) << integrity_error.message;
}

// ---------------------------------------------------------------------------
// Current format: wide section lengths, states, raw rows and decay positions.
// ---------------------------------------------------------------------------

namespace {

class SnapshotFormatV3Test : public SnapshotFormatV1Test {};

/// Every state of every context, in recency order and in context order, matches.
void ExpectSameStates(const events::EventStore& expected, const events::EventStore& actual) {
  const auto contexts = expected.GetContextsByWriteRecency();
  ASSERT_EQ(actual.GetContextsByWriteRecency(), contexts);
  for (const auto& ctx : contexts) {
    const auto want = expected.GetStates(ctx);
    const auto got = actual.GetStates(ctx);
    ASSERT_EQ(got.size(), want.size()) << ctx;
    for (size_t i = 0; i < want.size(); ++i) {
      EXPECT_EQ(got[i].item_id, want[i].item_id) << ctx << " #" << i;
      EXPECT_EQ(got[i].score, want[i].score) << ctx << " #" << i;
      EXPECT_EQ(got[i].timestamp, want[i].timestamp) << ctx << " #" << i;
      EXPECT_EQ(got[i].decay_log, want[i].decay_log) << ctx << " #" << i;
    }
  }
}

/// Decay scalars, every raw row with its position, and every stored popularity value match exactly.
void ExpectSameIndex(const events::CoOccurrenceIndex& expected, const events::CoOccurrenceIndex& actual) {
  const auto want_decay = expected.GetDecayState();
  const auto got_decay = actual.GetDecayState();
  EXPECT_EQ(got_decay.decay_log, want_decay.decay_log);
  EXPECT_EQ(got_decay.floor_log, want_decay.floor_log);
  EXPECT_EQ(got_decay.last_decay_time, want_decay.last_decay_time);
  EXPECT_EQ(got_decay.popularity_base_log, want_decay.popularity_base_log);

  auto rows = expected.GetRowItems();
  auto loaded_rows = actual.GetRowItems();
  std::sort(rows.begin(), rows.end());
  std::sort(loaded_rows.begin(), loaded_rows.end());
  ASSERT_EQ(loaded_rows, rows);
  for (const auto& item : rows) {
    const auto want = expected.GetRawRow(item);
    const auto got = actual.GetRawRow(item);
    ASSERT_TRUE(want.has_value()) << item;
    ASSERT_TRUE(got.has_value()) << item;
    EXPECT_EQ(got->decay_log, want->decay_log) << item;
    EXPECT_EQ(got->neighbors, want->neighbors) << item;
  }
  EXPECT_EQ(actual.GetStoredItemScores(), expected.GetStoredItemScores());
}

/// Run the sweeper until it completes one full pass.
void SweepOnePass(events::CoOccurrenceIndex& index) {
  const uint64_t passes = index.GetStatistics().sweep_passes;
  for (int slice = 0; slice < 10000 && index.GetStatistics().sweep_passes == passes; ++slice) {
    index.SweepSlice(std::chrono::milliseconds(10));
  }
  ASSERT_GT(index.GetStatistics().sweep_passes, passes) << "the sweeper never finished a pass";
}

}  // namespace

TEST_F(SnapshotFormatV3Test, SectionLengthBeyondFourGibRoundTrips) {
  const uint64_t five_gib = 5ULL * 1024ULL * 1024ULL * 1024ULL;
  std::vector<uint8_t> encoded;
  snapshot_format::EncodeSectionLength(five_gib, encoded);
  ASSERT_EQ(encoded.size(), snapshot_format::kSectionLengthSize);
  uint64_t decoded = 0;
  for (size_t byte = 0; byte < encoded.size(); ++byte) {
    decoded |= static_cast<uint64_t>(encoded[byte]) << (8U * byte);
  }
  EXPECT_EQ(decoded, five_gib);

  EXPECT_TRUE(snapshot_format::ValidateSectionLength(five_gib, five_gib).has_value());
  EXPECT_TRUE(snapshot_format::ValidateSectionLength(five_gib, five_gib + 1).has_value());
  const auto beyond = snapshot_format::ValidateSectionLength(five_gib + 1, five_gib);
  ASSERT_FALSE(beyond.has_value());
  EXPECT_EQ(beyond.error().code(), utils::ErrorCode::kStorageDumpReadError);
  EXPECT_FALSE(snapshot_format::ValidateSectionLength(std::numeric_limits<uint64_t>::max(), five_gib).has_value());
}

TEST_F(SnapshotFormatV3Test, LoadsVersionTwoAndFoldsEventsIntoStates) {
  LoadedStores loaded;
  auto read_result = loaded.LoadWithMetadata(PrivateFixtureCopy(NVECD_SNAPSHOT_V2_FIXTURE));
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();

  // Carried-over edges and popularity sit at position 1; carried-over states at the floor 0.
  const auto decay = loaded.loaded_co.GetDecayState();
  EXPECT_EQ(decay.decay_log, 1.0);
  EXPECT_EQ(decay.floor_log, 0.0);
  EXPECT_EQ(decay.last_decay_time, 0U);
  EXPECT_EQ(decay.popularity_base_log, 1.0);

  const auto ctx_a = loaded.loaded_events.GetStates("ctx_a");
  ASSERT_EQ(ctx_a.size(), 2U);
  EXPECT_EQ(ctx_a[0].item_id, "alpha");
  EXPECT_EQ(ctx_a[0].score, 100);
  EXPECT_EQ(ctx_a[0].timestamp, 1'700'000'000U);
  EXPECT_EQ(ctx_a[0].decay_log, 0.0);
  EXPECT_EQ(ctx_a[1].item_id, "beta");
  EXPECT_EQ(ctx_a[1].score, 50);
  EXPECT_EQ(ctx_a[1].timestamp, 1'700'000'060U);
  EXPECT_EQ(ctx_a[1].decay_log, 0.0);
  const auto ctx_b = loaded.loaded_events.GetStates("ctx_b");
  ASSERT_EQ(ctx_b.size(), 1U);
  EXPECT_EQ(ctx_b[0].item_id, "beta");
  EXPECT_EQ(ctx_b[0].score, 30);
  EXPECT_EQ(ctx_b[0].timestamp, 1'700'000'120U);
  EXPECT_EQ(ctx_b[0].decay_log, 0.0);

  EXPECT_EQ(loaded.loaded_co.GetScore("alpha", "beta"), 1.5F);
  EXPECT_EQ(loaded.loaded_co.GetAllItemScores(),
            (std::vector<std::pair<std::string, double>>{{"alpha", 150.0}, {"beta", 80.5}}));

  // Saving again writes the current version, which reloads to the same stores.
  const std::string path = TestFilePath("upgraded_from_v2.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, loaded.loaded_config, loaded.loaded_events, loaded.loaded_co, loaded.loaded_vectors,
                              nullptr, nullptr, &loaded.loaded_metadata)
                  .has_value());
  SnapshotInfo info;
  ASSERT_TRUE(GetSnapshotInfo(path, info).has_value());
  EXPECT_EQ(info.version, snapshot_format::kCurrentVersion);

  LoadedStores reloaded;
  auto reread = reloaded.LoadWithMetadata(path);
  ASSERT_TRUE(reread.has_value()) << reread.error().message();
  ExpectSameStates(loaded.loaded_events, reloaded.loaded_events);
  ExpectSameIndex(loaded.loaded_co, reloaded.loaded_co);
  EXPECT_EQ(reloaded.loaded_events.GetDeletedItems(), (std::vector<std::string>{"delta", "gamma"}));
}

TEST_F(SnapshotFormatV3Test, LegacyStatesRetractNothing) {
  LoadedStores loaded;
  auto read_result = loaded.Load(PrivateFixtureCopy(NVECD_SNAPSHOT_V2_FIXTURE));
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();
  auto& store = loaded.loaded_events;
  auto& index = loaded.loaded_co;

  // Replacing a carried-over state subtracts nothing it never contributed.
  auto deleted = store.ApplyEvent("ctx_a", "beta", 0, events::EventType::DEL, 1'700'000'200, index.GetDecayLog());
  ASSERT_TRUE(deleted.has_value()) << deleted.error().message();
  if (deleted->transition.has_value()) {
    index.ApplyTransition(*deleted->transition, {});
  }
  EXPECT_EQ(index.GetScore("alpha", "beta"), 1.5F);

  // Neither does removing a context made of carried-over states.
  auto removed = store.RemoveContext("ctx_a");
  ASSERT_TRUE(removed.has_value());
  index.RetractContext(std::move(*removed), {});
  EXPECT_EQ(index.GetScore("alpha", "beta"), 1.5F);
  EXPECT_EQ(index.GetScore("beta", "alpha"), 1.5F);
  EXPECT_EQ(index.GetAllItemScores(), (std::vector<std::pair<std::string, double>>{{"alpha", 150.0}, {"beta", 80.5}}));
}

TEST_F(SnapshotFormatV3Test, RoundTripPreservesRowsStatesAndDecayState) {
  events::CoOccurrenceIndex::Config index_config;
  index_config.min_support = 5.0F;
  test::EventFeed feed(index_config);

  feed.Apply("u1", "a", 100, events::EventType::SET, 1000);
  feed.Apply("u1", "b", 100, events::EventType::SET, 1000);
  feed.Apply("u2", "c", 3, events::EventType::SET, 1100);
  feed.Apply("u2", "d", 3, events::EventType::SET, 1100);
  // c-d falls to 4.5, below min_support, and is left for the sweeper.
  feed.index.ApplyDecay(0.5, 2000);
  feed.Apply("u3", "a", 10, events::EventType::SET, 2100);
  feed.Apply("u3", "e", 20, events::EventType::SET, 2100);
  feed.index.ApplyDecay(0.9, 3000);
  feed.Apply("u1", "b", 50, events::EventType::SET, 3100);

  SweepOnePass(feed.index);
  EXPECT_GT(feed.index.GetStatistics().sweep_removed, 0U);
  EXPECT_EQ(feed.index.GetScore("c", "d"), 0.0F);

  const std::string path = TestFilePath("states_rows_decay.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, feed.store, feed.index, *vector_store_).has_value());

  config::Config loaded_config;
  events::EventStore loaded_store(test::FeedEventsConfig());
  events::CoOccurrenceIndex loaded_index(index_config);
  config::VectorsConfig vectors_cfg;
  vectors::VectorStore loaded_vectors(vectors_cfg);
  auto read_result = ReadSnapshotV1(path, loaded_config, loaded_store, loaded_index, loaded_vectors);
  ASSERT_TRUE(read_result.has_value()) << read_result.error().message();

  // u1 was written last, so it is the most recently written context.
  EXPECT_EQ(loaded_store.GetContextsByWriteRecency(), (std::vector<std::string>{"u2", "u3", "u1"}));
  ExpectSameStates(feed.store, loaded_store);
  ExpectSameIndex(feed.index, loaded_index);
  EXPECT_EQ(loaded_index.GetDecayLog(), feed.index.GetDecayLog());
  EXPECT_EQ(loaded_index.GetLastDecayTime(), 3000U);
  EXPECT_EQ(loaded_index.GetScore("a", "b"), feed.index.GetScore("a", "b"));
  EXPECT_EQ(loaded_index.GetScore("a", "e"), feed.index.GetScore("a", "e"));
}

TEST_F(SnapshotFormatV3Test, RejectsStatePositionAboveTheIndex) {
  events::ItemState state;
  state.item_id = "x";
  state.score = 10;
  state.timestamp = 1000;

  // Control: a state at the index's own position loads.
  state.decay_log = co_index_->GetDecayLog();
  ASSERT_TRUE(event_store_->RestoreState("ctx", state).has_value());
  const std::string path = TestFilePath("state_position.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());
  {
    LoadedStores loaded;
    auto read_result = loaded.Load(path);
    EXPECT_TRUE(read_result.has_value()) << read_result.error().message();
  }

  // A state stamped past the index claims a decay the index never applied.
  state.item_id = "y";
  state.decay_log = co_index_->GetDecayLog() + 1.0;
  ASSERT_TRUE(event_store_->RestoreState("ctx", state).has_value());
  ASSERT_TRUE(WriteSnapshotV1(path, config_, *event_store_, *co_index_, *vector_store_).has_value());
  LoadedStores loaded;
  auto read_result = loaded.Load(path);
  ASSERT_FALSE(read_result.has_value());
  EXPECT_EQ(read_result.error().code(), utils::ErrorCode::kStorageDumpReadError);
}

// ---------------------------------------------------------------------------
// Limits enforced after a load, and retraction of what the caps drop.
// ---------------------------------------------------------------------------

namespace {

using nvecd::test::EdgeKey;
using nvecd::test::ReadIndex;
using nvecd::test::RecomputeFromStates;
using nvecd::test::Reference;
using nvecd::test::Tolerance;

/// A store, index and vector store to read a snapshot into.
struct LoadedFeed {
  LoadedFeed(const config::EventsConfig& events_config, const events::CoOccurrenceIndex::Config& index_config)
      : store(events_config), index(index_config), vectors(vectors_config) {}

  void Load(const std::string& path) {
    auto read_result = ReadSnapshotV1(path, loaded_config, store, index, vectors);
    ASSERT_TRUE(read_result.has_value()) << read_result.error().message();
  }

  config::Config loaded_config;
  config::VectorsConfig vectors_config;
  events::EventStore store;
  events::CoOccurrenceIndex index;
  vectors::VectorStore vectors;
};

void ExpectStatesEqual(const std::vector<events::ItemState>& want, const std::vector<events::ItemState>& got,
                       const std::string& ctx) {
  ASSERT_EQ(got.size(), want.size()) << ctx;
  for (size_t i = 0; i < want.size(); ++i) {
    EXPECT_EQ(got[i].item_id, want[i].item_id) << ctx << " #" << i;
    EXPECT_EQ(got[i].score, want[i].score) << ctx << " #" << i;
    EXPECT_EQ(got[i].timestamp, want[i].timestamp) << ctx << " #" << i;
    EXPECT_EQ(got[i].decay_log, want[i].decay_log) << ctx << " #" << i;
  }
}

void ExpectNoNegativeEntries(const events::CoOccurrenceIndex& index) {
  const Reference actual = ReadIndex(index);
  for (const auto& [key, value] : actual.edges) {
    EXPECT_GE(value, 0.0) << "edge " << key.first << " -> " << key.second;
  }
  for (const auto& [item, value] : actual.popularity) {
    EXPECT_GE(value, 0.0) << "popularity " << item;
  }
}

// Eviction matrix: pairwise over the flag, the kind of drop, the write that causes it, the score of
// what is dropped, temporal weighting, the neighbour cap and a decay before the drop.

enum class Eviction { kStateOverflow, kContextLru, kLoadTrimStates, kLoadTrimContexts };
enum class EvictingWrite { kAdd, kSet, kDelOfNewItem, kNone };
enum class VictimScore { kPositive, kZero, kLegacyUntracked };

struct EvictionRow {
  bool retract_on_evict;
  Eviction eviction;
  EvictingWrite write;
  VictimScore victim;
  bool temporal;
  bool prunes;
  bool decay_tick;
};

constexpr EvictionRow kEvictionRows[] = {
    {true, Eviction::kStateOverflow, EvictingWrite::kDelOfNewItem, VictimScore::kPositive, true, true, false},
    {true, Eviction::kContextLru, EvictingWrite::kSet, VictimScore::kLegacyUntracked, false, false, true},
    {false, Eviction::kLoadTrimContexts, EvictingWrite::kNone, VictimScore::kPositive, false, false, false},
    {false, Eviction::kLoadTrimStates, EvictingWrite::kNone, VictimScore::kLegacyUntracked, true, true, true},
    {false, Eviction::kStateOverflow, EvictingWrite::kDelOfNewItem, VictimScore::kLegacyUntracked, false, false, true},
    {false, Eviction::kContextLru, EvictingWrite::kAdd, VictimScore::kZero, true, false, true},
    {false, Eviction::kStateOverflow, EvictingWrite::kSet, VictimScore::kZero, true, true, false},
    {false, Eviction::kLoadTrimStates, EvictingWrite::kNone, VictimScore::kZero, false, false, false},
    {true, Eviction::kContextLru, EvictingWrite::kAdd, VictimScore::kLegacyUntracked, false, true, false},
    {true, Eviction::kLoadTrimContexts, EvictingWrite::kNone, VictimScore::kLegacyUntracked, true, true, true},
    {false, Eviction::kStateOverflow, EvictingWrite::kAdd, VictimScore::kLegacyUntracked, false, true, false},
    {true, Eviction::kLoadTrimStates, EvictingWrite::kNone, VictimScore::kLegacyUntracked, true, false, false},
    {false, Eviction::kContextLru, EvictingWrite::kSet, VictimScore::kPositive, true, false, true},
    {true, Eviction::kLoadTrimContexts, EvictingWrite::kNone, VictimScore::kZero, false, false, true},
    {true, Eviction::kContextLru, EvictingWrite::kAdd, VictimScore::kPositive, true, true, false},
    {true, Eviction::kContextLru, EvictingWrite::kDelOfNewItem, VictimScore::kZero, true, false, true},
    {false, Eviction::kLoadTrimStates, EvictingWrite::kNone, VictimScore::kPositive, true, false, false},
};

constexpr const char* kVictimContext = "victim";
constexpr const char* kVictimItem = "v";
constexpr const char* kNewItem = "x";
constexpr uint32_t kPrunedNeighbors = 2;

struct SeedState {
  const char* item;
  int score;
  uint64_t timestamp;
};

// A column drop takes the first state; a context drop takes all four. "w" and "z" are never dropped
// and share items with the victim context, so a wrong retraction shows on edges that must stay.
constexpr SeedState kVictimContextStates[] = {{"v", 10, 1000}, {"p1", 60, 1010}, {"p2", 50, 1020}, {"p3", 40, 1030}};
constexpr SeedState kWitnessStates[] = {{"v", 70, 1100}, {"p1", 20, 1110}, {"q", 30, 1120}};
constexpr SeedState kThirdStates[] = {{"p2", 30, 1200}, {"q", 40, 1210}};

bool IsLoadTrim(Eviction eviction) {
  return eviction == Eviction::kLoadTrimStates || eviction == Eviction::kLoadTrimContexts;
}

bool DropsWholeContext(Eviction eviction) {
  return eviction == Eviction::kContextLru || eviction == Eviction::kLoadTrimContexts;
}

/// Events config of a row; @p capped selects the caps that make the row's drop happen.
config::EventsConfig RowEventsConfig(const EvictionRow& row, bool retract_on_evict, bool capped) {
  config::EventsConfig config = test::FeedEventsConfig();
  config.max_contexts = 0;
  config.retract_on_evict = retract_on_evict;
  config.temporal_cooccurrence = row.temporal;
  config.temporal_half_life_sec = 100.0;
  if (!capped) {
    return config;
  }
  switch (row.eviction) {
    case Eviction::kStateOverflow:
    case Eviction::kContextLru:
      config.context_buffer_size = 4;
      config.max_contexts = 3;
      break;
    case Eviction::kLoadTrimStates:
      config.context_buffer_size = 3;
      break;
    case Eviction::kLoadTrimContexts:
      config.max_contexts = 2;
      break;
  }
  return config;
}

events::CoOccurrenceIndex::Config RowIndexConfig(const EvictionRow& row) {
  events::CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = row.prunes ? kPrunedNeighbors : 0;
  return config;
}

/// Build the victim context first (least recently written), then "w" and "z", then the row's decay.
void BuildRowContexts(test::EventFeed& feed, const EvictionRow& row) {
  const bool legacy = row.victim == VictimScore::kLegacyUntracked;
  if (legacy) {
    // Decay position 1 with floor 0, as an older snapshot version leaves it: position 0 is untracked.
    ASSERT_TRUE(feed.index.RestoreDecayState({1.0, 0.0, 0, 1.0}).has_value());
  }
  for (size_t i = 0; i < std::size(kVictimContextStates); ++i) {
    const SeedState& seed = kVictimContextStates[i];
    const bool dropped = DropsWholeContext(row.eviction) || i == 0;
    if (legacy) {
      // The kept states are carried over too, so no tracked pair links them to the dropped one.
      ASSERT_TRUE(feed.store.RestoreState(kVictimContext, events::ItemState{seed.item, seed.score, seed.timestamp, 0.0})
                      .has_value());
    } else {
      const int score = dropped && row.victim == VictimScore::kZero ? 0 : seed.score;
      feed.Apply(kVictimContext, seed.item, score, events::EventType::SET, seed.timestamp);
    }
  }
  for (const SeedState& seed : kWitnessStates) {
    feed.Apply("w", seed.item, seed.score, events::EventType::SET, seed.timestamp);
  }
  for (const SeedState& seed : kThirdStates) {
    feed.Apply("z", seed.item, seed.score, events::EventType::SET, seed.timestamp);
  }
  ASSERT_EQ(feed.store.GetStates(kVictimContext).size(), std::size(kVictimContextStates));
  ASSERT_EQ(feed.store.GetContextsByWriteRecency(), (std::vector<std::string>{kVictimContext, "w", "z"}));
  if (row.decay_tick) {
    feed.index.ApplyDecay(0.5, 5000);
  }
}

/// Whether the row's write stores nothing: a score-0 state for a new item in a full list without a score-0 state,
/// or a score-0 state that would open a context while the store is at max_contexts.
bool WriteStoresNothing(const EvictionRow& row) {
  if (row.write != EvictingWrite::kDelOfNewItem) {
    return false;
  }
  return row.eviction == Eviction::kContextLru ||
         (row.eviction == Eviction::kStateOverflow && row.victim != VictimScore::kZero);
}

/// The write that overflows the victim context, or opens a fourth context.
void ApplyEvictingWrite(test::EventFeed& feed, const EvictionRow& row) {
  const std::string ctx = row.eviction == Eviction::kStateOverflow ? kVictimContext : "n";
  events::EventStore::IngestResult result;
  switch (row.write) {
    case EvictingWrite::kAdd:
      result = feed.Apply(ctx, kNewItem, 30, events::EventType::ADD, 1300);
      break;
    case EvictingWrite::kSet:
      result = feed.Apply(ctx, kNewItem, 30, events::EventType::SET, 1300);
      break;
    case EvictingWrite::kDelOfNewItem:
      result = feed.Apply(ctx, kNewItem, 0, events::EventType::DEL, 1300);
      break;
    case EvictingWrite::kNone:
      FAIL() << "a live row needs an evicting write";
  }
  if (WriteStoresNothing(row)) {
    EXPECT_TRUE(result.deduped);
    ASSERT_FALSE(result.transition.has_value());
    return;
  }
  ASSERT_TRUE(result.transition.has_value());
}

/// Fail unless exactly the row's drop happened, so no row passes without evicting.
void ExpectOneEviction(const events::EventStore& store, Eviction eviction) {
  const auto stats = store.GetStatistics();
  const bool whole = DropsWholeContext(eviction);
  EXPECT_EQ(stats.contexts_evicted, whole ? 1U : 0U);
  EXPECT_EQ(stats.states_evicted, whole ? 0U : 1U);
}

/// @p actual holds what @p before holds minus the row's drop: the victim context, or its first state.
void ExpectStatesAfterTheDrop(const events::EventStore& before, const events::EventStore& actual, Eviction eviction) {
  std::vector<std::string> contexts;
  for (const auto& ctx : before.GetContextsByWriteRecency()) {
    if (!(DropsWholeContext(eviction) && ctx == kVictimContext)) {
      contexts.push_back(ctx);
    }
  }
  ASSERT_EQ(actual.GetContextsByWriteRecency(), contexts);
  for (const auto& ctx : contexts) {
    auto want = before.GetStates(ctx);
    if (!DropsWholeContext(eviction) && ctx == kVictimContext) {
      ASSERT_FALSE(want.empty());
      EXPECT_EQ(want.front().item_id, kVictimItem);
      want.erase(want.begin());
    }
    ExpectStatesEqual(want, actual.GetStates(ctx), ctx);
  }
}

/// Fail unless the neighbour cap removed an edge the states define, so the pruned rows are not vacuous.
void ExpectNeighbourCapFired(const test::EventFeed& feed) {
  const Reference defined = RecomputeFromStates(feed.store, feed.index.GetDecayState(), feed.options);
  EXPECT_LT(ReadIndex(feed.index).edges.size(), defined.edges.size()) << "the neighbour cap pruned nothing";
}

/// What a retracting store leaves: popularity as the kept states define it, edges bounded by (or equal to) them.
void ExpectIndexFollowsTheKeptStates(const events::EventStore& store, const events::CoOccurrenceIndex& index,
                                     const events::CoOccurrenceIndex::IngestOptions& options, const EvictionRow& row) {
  const Reference expected = RecomputeFromStates(store, index.GetDecayState(), options);
  const Reference actual = ReadIndex(index);
  test::ExpectValuesMatch(expected.popularity, actual.popularity, Tolerance::kRelative, "popularity");
  if (row.prunes) {
    // A retraction that meets a pruned edge stops at zero.
    for (const auto& [key, value] : actual.edges) {
      const auto it = expected.edges.find(key);
      const double bound = it != expected.edges.end() ? it->second : 0.0;
      EXPECT_LE(value, bound + 1e-9 * std::max(1.0, std::abs(bound))) << "edge " << key.first << " -> " << key.second;
    }
  } else if (row.victim == VictimScore::kPositive) {
    test::ExpectReferencesMatch(expected, actual, Tolerance::kRelative);
  }
}

std::string EvictionRowName(const ::testing::TestParamInfo<EvictionRow>& info) {
  static const char* const kEvictions[] = {"StateOverflow", "ContextLru", "LoadTrimStates", "LoadTrimContexts"};
  static const char* const kWrites[] = {"Add", "Set", "DelOfNewItem", ""};
  static const char* const kVictims[] = {"Positive", "Zero", "Legacy"};
  const EvictionRow& row = info.param;
  std::string name = row.retract_on_evict ? "Retract" : "Keep";
  name += std::string("_") + kEvictions[static_cast<int>(row.eviction)];
  if (row.write != EvictingWrite::kNone) {
    name += std::string("_") + kWrites[static_cast<int>(row.write)];
  }
  name += std::string("_") + kVictims[static_cast<int>(row.victim)];
  if (row.temporal) {
    name += "_Temporal";
  }
  if (row.prunes) {
    name += "_Pruned";
  }
  if (row.decay_tick) {
    name += "_Decayed";
  }
  return name;
}

class EvictionRetractionMatrixTest : public SnapshotFormatV1Test, public ::testing::WithParamInterface<EvictionRow> {
 protected:
  /// A write drops a state or a context; compared with the same run under the other flag and without caps.
  void RunLiveRow(const EvictionRow& row) {
    const auto index_config = RowIndexConfig(row);
    const auto events_config = RowEventsConfig(row, row.retract_on_evict, true);
    const auto options = events::MakeIngestOptions(events_config);
    test::EventFeed capped(index_config, options, events_config);
    test::EventFeed flipped(index_config, options, RowEventsConfig(row, !row.retract_on_evict, true));
    test::EventFeed uncapped(index_config, options, RowEventsConfig(row, row.retract_on_evict, false));
    for (test::EventFeed* feed : {&capped, &flipped, &uncapped}) {
      ASSERT_NO_FATAL_FAILURE(BuildRowContexts(*feed, row));
    }
    if (row.prunes) {
      ExpectNeighbourCapFired(capped);
    }
    if (WriteStoresNothing(row)) {
      // Nothing is dropped and nothing is stored: the store and the index stay as they were before the write.
      test::EventFeed untouched(index_config, options, events_config);
      ASSERT_NO_FATAL_FAILURE(BuildRowContexts(untouched, row));
      for (test::EventFeed* feed : {&capped, &flipped}) {
        ASSERT_NO_FATAL_FAILURE(ApplyEvictingWrite(*feed, row));
        const auto stats = feed->store.GetStatistics();
        EXPECT_EQ(stats.states_evicted, 0U);
        EXPECT_EQ(stats.contexts_evicted, 0U);
        EXPECT_EQ(stats.deduped_events, 1U);
        EXPECT_EQ(stats.total_events, untouched.store.GetStatistics().total_events);
        ExpectSameStates(untouched.store, feed->store);
        test::ExpectReferencesMatch(ReadIndex(untouched.index), ReadIndex(feed->index), Tolerance::kRelative);
      }
      return;
    }
    for (test::EventFeed* feed : {&capped, &flipped, &uncapped}) {
      ASSERT_NO_FATAL_FAILURE(ApplyEvictingWrite(*feed, row));
    }

    ExpectOneEviction(capped.store, row.eviction);
    ExpectOneEviction(flipped.store, row.eviction);
    EXPECT_EQ(uncapped.store.GetStatistics().states_evicted, 0U);
    EXPECT_EQ(uncapped.store.GetStatistics().contexts_evicted, 0U);
    ExpectSameStates(flipped.store, capped.store);
    ExpectStatesAfterTheDrop(uncapped.store, capped.store, row.eviction);
    ExpectNoNegativeEntries(capped.index);

    const Reference actual = ReadIndex(capped.index);
    if (row.eviction == Eviction::kStateOverflow) {
      // The new state arrived after the dropped one left, so the two never formed a pair.
      EXPECT_EQ(actual.edges.count(EdgeKey{kNewItem, kVictimItem}), 0U);
      EXPECT_EQ(actual.edges.count(EdgeKey{kVictimItem, kNewItem}), 0U);
    }
    if (!row.retract_on_evict || row.victim != VictimScore::kPositive) {
      // The drop leaves the index as the uncapped run has it, but for the pair the uncapped run alone formed.
      Reference expected = ReadIndex(uncapped.index);
      if (row.eviction == Eviction::kStateOverflow) {
        expected.edges.erase(EdgeKey{kNewItem, kVictimItem});
        expected.edges.erase(EdgeKey{kVictimItem, kNewItem});
      }
      test::ExpectReferencesMatch(expected, actual, Tolerance::kRelative);
    }
    if (row.retract_on_evict) {
      ExpectIndexFollowsTheKeptStates(capped.store, capped.index, options, row);
    }
  }

  /// A snapshot written without caps is read into stores with smaller ones.
  void RunLoadTrimRow(const EvictionRow& row) {
    const auto index_config = RowIndexConfig(row);
    const auto written_config = RowEventsConfig(row, row.retract_on_evict, false);
    const auto options = events::MakeIngestOptions(written_config);
    test::EventFeed written(index_config, options, written_config);
    ASSERT_NO_FATAL_FAILURE(BuildRowContexts(written, row));
    if (row.prunes) {
      ExpectNeighbourCapFired(written);
    }
    const std::string path = TestFilePath("eviction_matrix.dmp");
    ASSERT_TRUE(WriteSnapshotV1(path, config_, written.store, written.index, *vector_store_).has_value());

    LoadedFeed loaded(RowEventsConfig(row, row.retract_on_evict, true), index_config);
    LoadedFeed flipped(RowEventsConfig(row, !row.retract_on_evict, true), index_config);
    ASSERT_NO_FATAL_FAILURE(loaded.Load(path));
    ASSERT_NO_FATAL_FAILURE(flipped.Load(path));

    ExpectOneEviction(loaded.store, row.eviction);
    ExpectOneEviction(flipped.store, row.eviction);
    ExpectSameStates(flipped.store, loaded.store);
    ExpectStatesAfterTheDrop(written.store, loaded.store, row.eviction);
    ExpectNoNegativeEntries(loaded.index);

    if (!row.retract_on_evict || row.victim != VictimScore::kPositive) {
      test::ExpectReferencesMatch(ReadIndex(written.index), ReadIndex(loaded.index), Tolerance::kRelative);
    }
    if (row.retract_on_evict) {
      ExpectIndexFollowsTheKeptStates(loaded.store, loaded.index, options, row);
    }
  }
};

}  // namespace

TEST_P(EvictionRetractionMatrixTest, StateTableAndIndexFollowTheDrop) {
  const EvictionRow& row = GetParam();
  if (IsLoadTrim(row.eviction)) {
    RunLoadTrimRow(row);
  } else {
    RunLiveRow(row);
  }
}

INSTANTIATE_TEST_SUITE_P(Pairwise, EvictionRetractionMatrixTest, ::testing::ValuesIn(kEvictionRows), EvictionRowName);

namespace {

std::vector<std::string> StateIds(const std::vector<events::ItemState>& states) {
  std::vector<std::string> ids;
  ids.reserve(states.size());
  for (const auto& state : states) {
    ids.push_back(state.item_id);
  }
  return ids;
}

/// Events config for the shrunk-limit loads: temporal weighting on, caps only when @p shrunk.
config::EventsConfig ShrinkConfig(bool retract_on_evict, bool shrunk) {
  config::EventsConfig config = test::FeedEventsConfig();
  config.retract_on_evict = retract_on_evict;
  config.temporal_cooccurrence = true;
  config.temporal_half_life_sec = 100.0;
  config.max_contexts = shrunk ? 3 : 0;
  if (shrunk) {
    config.context_buffer_size = 4;
  }
  return config;
}

/// Five contexts of two to seven states with a decay among them; c1 is rewritten last.
void BuildShrinkableFeed(test::EventFeed& feed) {
  const std::vector<std::vector<int>> items = {
      {0, 1, 2}, {1, 3, 4, 5, 6, 7}, {0, 2}, {2, 3, 4, 5, 6, 7, 0}, {4, 5, 6, 7, 1}};
  for (size_t c = 0; c < items.size(); ++c) {
    for (size_t k = 0; k < items[c].size(); ++k) {
      const auto score = static_cast<int>(10 * ((c * 3 + k * 7) % 9 + 1));
      feed.Apply("c" + std::to_string(c), "i" + std::to_string(items[c][k]), score, events::EventType::SET,
                 1000 + c * 50 + k * 7);
    }
    if (c == 2) {
      feed.index.ApplyDecay(0.5, 5000);
    }
  }
  feed.Apply("c1", "i3", 95, events::EventType::SET, 1400);
}

/// The three most recently written contexts remain, each with its last four states.
void ExpectNewestStatesAndContexts(const events::EventStore& written, const events::EventStore& loaded) {
  ASSERT_EQ(written.GetContextsByWriteRecency(), (std::vector<std::string>{"c0", "c2", "c3", "c4", "c1"}));
  ASSERT_EQ(loaded.GetContextsByWriteRecency(), (std::vector<std::string>{"c3", "c4", "c1"}));
  for (const char* ctx : {"c3", "c4", "c1"}) {
    auto want = written.GetStates(ctx);
    ASSERT_GE(want.size(), 4U) << ctx;
    want.erase(want.begin(), want.end() - 4);
    ExpectStatesEqual(want, loaded.GetStates(ctx), ctx);
  }
  // c0 and c2 dropped whole; c3 loses 3 of 7, c4 1 of 5, c1 2 of 6.
  const auto stats = loaded.GetStatistics();
  EXPECT_EQ(stats.contexts_evicted, 2U);
  EXPECT_EQ(stats.states_evicted, 6U);
}

}  // namespace

TEST_F(SnapshotFormatV3Test, ShrunkLimitsRetractOnLoad) {
  const auto written_config = ShrinkConfig(true, false);
  const auto options = events::MakeIngestOptions(written_config);
  test::EventFeed written({}, options, written_config);
  BuildShrinkableFeed(written);
  test::ExpectReferencesMatch(RecomputeFromStates(written.store, written.index.GetDecayState(), options),
                              ReadIndex(written.index), Tolerance::kRelative);

  const std::string path = TestFilePath("shrunk_retract.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, written.store, written.index, *vector_store_).has_value());
  LoadedFeed loaded(ShrinkConfig(true, true), {});
  ASSERT_NO_FATAL_FAILURE(loaded.Load(path));

  ExpectNewestStatesAndContexts(written.store, loaded.store);
  const Reference expected = RecomputeFromStates(loaded.store, loaded.index.GetDecayState(), options);
  test::ExpectReferencesMatch(expected, ReadIndex(loaded.index), Tolerance::kRelative);
  ExpectNoNegativeEntries(loaded.index);
}

// Loading under a smaller context_buffer_size drops each list's score-0 states oldest first, and its oldest
// positive states only while it is still over the limit.
TEST_F(SnapshotFormatV3Test, ShrunkLimitsDropZeroStatesFirst) {
  const auto written_config = ShrinkConfig(true, false);
  const auto options = events::MakeIngestOptions(written_config);
  test::EventFeed written({}, options, written_config);
  using States = std::vector<std::pair<std::string, int>>;
  const std::vector<std::pair<std::string, States>> contexts = {
      {"z", {{"a", 30}, {"b", 0}, {"c", 40}, {"d", 0}, {"e", 50}, {"f", 0}}},
      {"y", {{"p", 10}, {"q", 0}, {"r", 20}, {"s", 30}, {"t", 40}}},
      {"w", {{"a", 20}, {"f", 30}, {"p", 10}}},
  };
  uint64_t timestamp = 1000;
  for (const auto& [ctx, states] : contexts) {
    for (const auto& [item, score] : states) {
      written.Apply(ctx, item, score, events::EventType::SET, timestamp);
      timestamp += 10;
    }
  }

  const std::string path = TestFilePath("shrunk_zero_first.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, written.store, written.index, *vector_store_).has_value());
  config::EventsConfig shrunk = written_config;
  shrunk.context_buffer_size = 3;
  LoadedFeed loaded(shrunk, {});
  ASSERT_NO_FATAL_FAILURE(loaded.Load(path));
  config::EventsConfig shrunk_keeping = shrunk;
  shrunk_keeping.retract_on_evict = false;
  LoadedFeed kept_without_retraction(shrunk_keeping, {});
  ASSERT_NO_FATAL_FAILURE(kept_without_retraction.Load(path));

  for (const events::EventStore* store : {&loaded.store, &kept_without_retraction.store}) {
    // z has three score-0 states for its three excess states; y has one, then gives up its oldest state.
    EXPECT_EQ(StateIds(store->GetStates("z")), (std::vector<std::string>{"a", "c", "e"}));
    EXPECT_EQ(StateIds(store->GetStates("y")), (std::vector<std::string>{"r", "s", "t"}));
    EXPECT_EQ(StateIds(store->GetStates("w")), (std::vector<std::string>{"a", "f", "p"}));
    EXPECT_EQ(store->GetStatistics().states_evicted, 5U);
  }
  const Reference expected = RecomputeFromStates(loaded.store, loaded.index.GetDecayState(), options);
  test::ExpectReferencesMatch(expected, ReadIndex(loaded.index), Tolerance::kRelative);
  ExpectNoNegativeEntries(loaded.index);
}

TEST_F(SnapshotFormatV3Test, ShrunkLimitsKeepTheNewestStatesAndContexts) {
  const auto written_config = ShrinkConfig(false, false);
  test::EventFeed written({}, events::MakeIngestOptions(written_config), written_config);
  BuildShrinkableFeed(written);

  const std::string path = TestFilePath("shrunk_keep.dmp");
  ASSERT_TRUE(WriteSnapshotV1(path, config_, written.store, written.index, *vector_store_).has_value());
  LoadedFeed loaded(ShrinkConfig(false, true), {});
  ASSERT_NO_FATAL_FAILURE(loaded.Load(path));

  ExpectNewestStatesAndContexts(written.store, loaded.store);
  ExpectSameIndex(written.index, loaded.index);
}
