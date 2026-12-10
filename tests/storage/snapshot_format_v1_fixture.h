/**
 * @file snapshot_format_v1_fixture.h
 * @brief Shared fixtures for snapshot format and store section tests
 */

#pragma once

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "../utils/private_directory.h"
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
    nvecd::test::CreatePrivateDirectories(test_dir_);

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

  /// A copy of the committed fixture @p source at mode 0600 in the test directory, since the snapshot reader
  /// refuses a file others can write and a checkout's mode follows the umask it was made under.
  std::string PrivateFixtureCopy(const char* source) {
    const fs::path copy = test_dir_ / fs::path(source).filename();
    fs::copy_file(source, copy, fs::copy_options::overwrite_existing);
    fs::permissions(copy, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    return copy.string();
  }

  /// @brief Apply one event to the event store and its transition to the index, as the server does
  void ApplyEvent(const std::string& ctx, const std::string& item_id, int score,
                  events::EventType type = events::EventType::ADD, uint64_t timestamp = 0) {
    auto result = event_store_->ApplyEvent(ctx, item_id, score, type, timestamp, co_index_->GetDecayLog());
    ASSERT_TRUE(result.has_value()) << "ApplyEvent " << ctx << "/" << item_id << " failed";
    if (result->transition.has_value()) {
      co_index_->ApplyTransition(*result->transition, {});
    }
  }

  /// @brief Populate stores with test data for round-trip verification
  void PopulateStores() {
    ApplyEvent("ctx1", "item1", 100);
    ApplyEvent("ctx1", "item2", 80);
    ApplyEvent("ctx2", "item2", 90);
    ApplyEvent("ctx2", "item3", 70);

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
