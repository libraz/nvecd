/**
 * @file snapshot_format_v1_fixture.h
 * @brief Shared fixtures for snapshot format and store section tests
 */

#pragma once

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "storage/snapshot_format_v1.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::test {

namespace fs = std::filesystem;

inline constexpr size_t kSnapshotTimestampOffset = 8;
inline constexpr size_t kFileSizeOffset = 16;
inline constexpr size_t kFileCrcOffset = 24;
inline constexpr size_t kReservedStringOffset = 28;

struct LoadedStores {
  config::EventsConfig events_config;
  config::VectorsConfig vectors_config;
  events::EventStore loaded_events{events_config};
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vectors{vectors_config};
  vectors::MetadataStore loaded_metadata;
  config::Config loaded_config;

  utils::Expected<void, utils::Error> Load(const std::string& path, vectors::MetadataStore* metadata = nullptr) {
    using storage::snapshot_v1::ReadSnapshotV1;
    return ReadSnapshotV1(path, loaded_config, loaded_events, loaded_co, loaded_vectors, nullptr, nullptr, nullptr,
                          metadata);
  }

  utils::Expected<void, utils::Error> LoadWithMetadata(const std::string& path) { return Load(path, &loaded_metadata); }
};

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

}  // namespace nvecd::test
