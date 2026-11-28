/**
 * @file feed_recovery_test.cpp
 * @brief Recovery tests for item deletion and popularity scores across snapshots and WAL replay
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "../../utils/item_store_probes.h"
#include "config/config.h"
#include "recovery_instance.h"
#include "server/wal_codec.h"
#include "storage/snapshot_format_v1.h"
#include "storage/snapshot_lock.h"
#include "storage/wal_checkpoint.h"

namespace fs = std::filesystem;

using namespace nvecd;
using namespace nvecd::server;

namespace {

struct FeedRecoveryInstance : nvecd::test::RecoveryInstance {
  using RecoveryInstance::RecoveryInstance;

  uint64_t SaveSnapshot(const std::string& path) {
    uint64_t captured = 0;
    auto saved = storage::WriteSnapshotWithLock(path, *config, *event_store, *co_index, *vector_store, nullptr, nullptr,
                                                metadata_store.get(), wal.IsOpen() ? &wal : nullptr, &captured);
    EXPECT_TRUE(saved.has_value()) << saved.error().message();
    return captured;
  }

  void LoadSnapshot(const std::string& path) {
    config::Config loaded_config;
    auto loaded = storage::snapshot_v1::ReadSnapshotV1(path, loaded_config, *event_store, *co_index, *vector_store,
                                                       nullptr, nullptr, nullptr, metadata_store.get());
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
  }

  bool BufferHolds(const std::string& ctx_id, const std::string& id) const {
    return nvecd::test::BufferHolds(*event_store, ctx_id, id);
  }

  bool HasItemScore(const std::string& id) const { return nvecd::test::HasItemScore(*co_index, id); }

  void ExpectDeletedEverywhere(const std::string& id) const {
    EXPECT_TRUE(event_store->IsItemDeleted(id));
    for (const auto& ctx_id : {"u1", "u2"}) {
      EXPECT_FALSE(BufferHolds(ctx_id, id)) << ctx_id;
    }
    EXPECT_EQ(co_index->GetNeighborCount(id), 0U);
    EXPECT_FALSE(HasItemScore(id));
    EXPECT_FALSE(vector_store->HasVector(id));
    EXPECT_FALSE(metadata_store->Get(id).has_value());
  }
};

std::string MakeTempDir(const std::string& tag) {
  return nvecd::test::MakeTempDir("nvecd_feed_recovery", tag, true);
}

/// Events, vectors and metadata for "gone" and "keep", co-occurring in u1; u2 holds only "gone".
void SeedTwoItems(FeedRecoveryInstance& instance) {
  ASSERT_EQ(instance.Dispatch("EVENT u1 ADD gone 10"), "OK EVENT\r\n");
  ASSERT_EQ(instance.Dispatch("EVENT u1 ADD keep 10"), "OK EVENT\r\n");
  ASSERT_EQ(instance.Dispatch("EVENT u2 ADD gone 5"), "OK EVENT\r\n");
  ASSERT_EQ(instance.Dispatch("VECSET gone 1 0"), "OK VECSET\r\n");
  ASSERT_EQ(instance.Dispatch("VECSET keep 0 1"), "OK VECSET\r\n");
  ASSERT_EQ(instance.Dispatch("METASET gone state:active"), "OK METASET\r\n");
  ASSERT_GT(instance.co_index->GetScore("gone", "keep"), 0.0F);
}

}  // namespace

TEST(FeedRecovery, ItemdelSurvivesSnapshotRoundTrip) {
  const std::string root = MakeTempDir("snapshot");
  const std::string snapshot_path = root + "/snap.nvec";

  {
    FeedRecoveryInstance a(root);
    SeedTwoItems(a);
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    ASSERT_EQ(a.Dispatch("ITEMDEL never_seen"), "OK ITEMDEL\r\n");
    a.SaveSnapshot(snapshot_path);

    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    b.ExpectDeletedEverywhere("gone");
    EXPECT_TRUE(b.event_store->IsItemDeleted("never_seen"));
    EXPECT_EQ(b.event_store->GetStatistics().deleted_items, 2U);
    EXPECT_TRUE(b.BufferHolds("u1", "keep"));
    EXPECT_TRUE(b.vector_store->HasVector("keep"));
    EXPECT_TRUE(b.HasItemScore("keep"));

    // The restored tombstone still refuses writes and drops late events.
    EXPECT_EQ(b.Dispatch("VECSET gone 1 0"), "ERROR Item is deleted: gone\r\n");
    EXPECT_EQ(b.Dispatch("EVENT u1 ADD gone 10"), "OK EVENT\r\n");
    EXPECT_FALSE(b.BufferHolds("u1", "gone"));
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemdelReplaysFromWal) {
  const std::string root = MakeTempDir("wal");
  const std::string wal_dir = root + "/wal";
  fs::create_directories(wal_dir);

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    SeedTwoItems(a);
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    const size_t keep_neighbors = a.co_index->GetNeighborCount("keep");
    a.wal.Close();

    FeedRecoveryInstance b(root);
    b.OpenWal(wal_dir);
    EXPECT_EQ(b.Replay(/*from=*/0), 7U);  // 3 events, 2 vectors, 1 metadata, 1 deletion
    EXPECT_EQ(b.stats.wal_replay_records_skipped.load(), 0U);
    b.ExpectDeletedEverywhere("gone");
    EXPECT_TRUE(b.BufferHolds("u1", "keep"));
    EXPECT_TRUE(b.vector_store->HasVector("keep"));
    EXPECT_EQ(b.co_index->GetNeighborCount("keep"), keep_neighbors);
    EXPECT_EQ(b.Dispatch("METASET gone state:active"), "ERROR Item is deleted: gone\r\n");
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemdelAfterCheckpointReplaysOverSnapshot) {
  const std::string root = MakeTempDir("checkpoint");
  const std::string wal_dir = root + "/wal";
  fs::create_directories(wal_dir);
  const std::string snapshot_path = root + "/snap.nvec";

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    SeedTwoItems(a);
    const uint64_t captured = a.SaveSnapshot(snapshot_path);
    ASSERT_GT(captured, 0U);
    ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot_path, captured).has_value());
    ASSERT_TRUE(a.wal.Truncate(captured).has_value());

    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    a.wal.Close();
  }

  {
    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    // The snapshot predates the deletion.
    ASSERT_FALSE(b.event_store->IsItemDeleted("gone"));
    ASSERT_TRUE(b.vector_store->HasVector("gone"));

    b.OpenWal(wal_dir);
    auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
    ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
    EXPECT_EQ(b.Replay(/*from=*/*checkpoint + 1), 1U);

    b.ExpectDeletedEverywhere("gone");
    EXPECT_TRUE(b.BufferHolds("u1", "keep"));
    EXPECT_TRUE(b.vector_store->HasVector("keep"));
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, DroppedEventsAreNotInTheWal) {
  const std::string root = MakeTempDir("dropped");
  const std::string wal_dir = root + "/wal";
  fs::create_directories(wal_dir);

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD gone 10"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 SET gone 20"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 DEL gone"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD keep 10"), "OK EVENT\r\n");
    ASSERT_EQ(a.event_store->GetStatistics().deleted_item_events_dropped, 3U);
    a.wal.Close();

    FeedRecoveryInstance b(root);
    b.OpenWal(wal_dir);
    std::vector<Command> logged;
    auto scanned = b.wal.Replay(/*from=*/0, [&logged](const storage::WalRecord& record) {
      auto decoded = DecodeWalRecord(record);
      EXPECT_TRUE(decoded.has_value()) << decoded.error().message();
      if (decoded) {
        logged.push_back(*decoded);
      }
      return utils::Expected<void, utils::Error>{};
    });
    ASSERT_TRUE(scanned.has_value()) << scanned.error().message();
    ASSERT_EQ(logged.size(), 2U);
    EXPECT_EQ(logged[0].type, CommandType::kItemdel);
    EXPECT_EQ(logged[0].id, "gone");
    EXPECT_EQ(logged[1].type, CommandType::kEvent);
    EXPECT_EQ(logged[1].id, "keep");
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemScoresMatchAfterReplayAndDecay) {
  const std::string root = MakeTempDir("scores_wal");
  const std::string wal_dir = root + "/wal";
  fs::create_directories(wal_dir);

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    SeedTwoItems(a);

    // Log the decay epoch the way the maintenance scheduler does, then apply it.
    const auto payload = EncodeMaintenance(0.5, /*prune=*/false);
    ASSERT_TRUE(a.wal.Append(storage::WalOpType::kCoOccurrenceMaintenance, payload.data(), payload.size()).has_value());
    a.co_index->ApplyDecay(0.5);
    const auto live_scores = a.co_index->GetAllItemScores();
    a.wal.Close();

    ASSERT_EQ(live_scores.size(), 2U);
    EXPECT_EQ(live_scores[0].first, "gone");
    EXPECT_DOUBLE_EQ(live_scores[0].second, 7.5);  // 10 + 5 halved
    EXPECT_EQ(live_scores[1].first, "keep");
    EXPECT_DOUBLE_EQ(live_scores[1].second, 5.0);  // 10 halved

    FeedRecoveryInstance b(root);
    b.OpenWal(wal_dir);
    EXPECT_EQ(b.Replay(/*from=*/0), 7U);  // 3 events, 2 vectors, 1 metadata, 1 decay epoch
    EXPECT_EQ(b.co_index->GetAllItemScores(), live_scores);
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemScoresSurviveSnapshotRoundTrip) {
  const std::string root = MakeTempDir("scores_snapshot");
  const std::string snapshot_path = root + "/snap.nvec";

  {
    FeedRecoveryInstance a(root);
    SeedTwoItems(a);
    a.co_index->ApplyDecay(0.5);
    const auto live_scores = a.co_index->GetAllItemScores();
    ASSERT_EQ(live_scores.size(), 2U);
    a.SaveSnapshot(snapshot_path);

    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    EXPECT_EQ(b.co_index->GetAllItemScores(), live_scores);
  }

  fs::remove_all(root);
}
