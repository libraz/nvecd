/**
 * @file snapshot_lock_test.cpp
 * @brief Unit tests for lock-mode snapshot
 */

#include "storage/snapshot_lock.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>

#include "../utils/private_directory.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "storage/snapshot_format_v1.h"
#include "vectors/vector_store.h"

using namespace nvecd;

class SnapshotLockTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.events.context_buffer_size = 50;
    config_.vectors.index_presize_dimension = 3;
    config_.vectors.distance_metric = "cosine";

    event_store_ = std::make_unique<events::EventStore>(config_.events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_.vectors);

    // Add some test data
    event_store_->ApplyEvent("ctx1", "item1", 10, events::EventType::ADD, 0, co_index_->GetDecayLog());
    event_store_->ApplyEvent("ctx1", "item2", 20, events::EventType::ADD, 0, co_index_->GetDecayLog());
    vector_store_->SetVector("item1", {1.0f, 0.0f, 0.0f});
    vector_store_->SetVector("item2", {0.0f, 1.0f, 0.0f});

    test_dir_ = std::filesystem::temp_directory_path() / ("nvecd_lock_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
    std::filesystem::permissions(test_dir_, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    snapshot_path_ = (test_dir_ / "snapshot.dmp").string();
  }

  void TearDown() override { std::filesystem::remove_all(test_dir_); }

  config::Config config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::filesystem::path test_dir_;
  std::string snapshot_path_;
};

TEST_F(SnapshotLockTest, WritesValidSnapshot) {
  storage::SnapshotResult outcome;
  auto result = storage::WriteSnapshotWithLock(snapshot_path_, config_, *event_store_, *co_index_, *vector_store_,
                                               nullptr, nullptr, nullptr, nullptr, nullptr, &outcome);

  ASSERT_TRUE(result) << result.error().message();
  EXPECT_TRUE(std::filesystem::exists(snapshot_path_));
  EXPECT_EQ(outcome.status, storage::SnapshotStatus::kCompleted);
  EXPECT_EQ(outcome.filepath, snapshot_path_);
  EXPECT_EQ(outcome.file_size, std::filesystem::file_size(snapshot_path_));
}

TEST_F(SnapshotLockTest, SnapshotCanBeReadBack) {
  auto write_result =
      storage::WriteSnapshotWithLock(snapshot_path_, config_, *event_store_, *co_index_, *vector_store_);
  ASSERT_TRUE(write_result) << write_result.error().message();

  // Read back
  config::Config loaded_config;
  events::EventStore loaded_es(config_.events);
  events::CoOccurrenceIndex loaded_co;
  vectors::VectorStore loaded_vs(config_.vectors);

  auto read_result =
      storage::snapshot_v1::ReadSnapshotV1(snapshot_path_, loaded_config, loaded_es, loaded_co, loaded_vs);
  ASSERT_TRUE(read_result) << read_result.error().message();

  // Verify data
  EXPECT_EQ(loaded_vs.GetVectorCount(), 2);
  EXPECT_TRUE(loaded_vs.GetVector("item1").has_value());
  EXPECT_TRUE(loaded_vs.GetVector("item2").has_value());
}

TEST_F(SnapshotLockTest, EmptyStoresWork) {
  events::EventStore empty_es(config_.events);
  events::CoOccurrenceIndex empty_co;
  vectors::VectorStore empty_vs(config_.vectors);

  auto result = storage::WriteSnapshotWithLock(snapshot_path_, config_, empty_es, empty_co, empty_vs);
  ASSERT_TRUE(result) << result.error().message();
}
