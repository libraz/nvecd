/**
 * @file feed_recovery_test.cpp
 * @brief Recovery tests for item deletion and popularity scores across snapshots and WAL replay
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_format_v1.h"
#include "storage/snapshot_lock.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace fs = std::filesystem;

using namespace nvecd;
using namespace nvecd::server;

namespace {

/**
 * @brief Stores, dispatcher and WAL wired the way NvecdServer wires them
 */
struct Instance {
  ServerStats stats;
  std::atomic<bool> loading{false};
  std::atomic<bool> read_only{false};
  std::unique_ptr<config::Config> config;
  std::unique_ptr<events::EventStore> event_store;
  std::unique_ptr<events::CoOccurrenceIndex> co_index;
  std::unique_ptr<vectors::VectorStore> vector_store;
  std::unique_ptr<vectors::MetadataStore> metadata_store;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine;
  std::unique_ptr<cache::SimilarityCache> cache;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager;
  storage::WriteAheadLog wal;

  alignas(HandlerContext) char ctx_storage[sizeof(HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  HandlerContext* ctx = nullptr;
  std::unique_ptr<RequestDispatcher> dispatcher;

  explicit Instance(const std::string& dump_dir) {
    config = std::make_unique<config::Config>();
    config->snapshot.mode = "lock";

    config::EventsConfig events_cfg;
    event_store = std::make_unique<events::EventStore>(events_cfg);
    co_index = std::make_unique<events::CoOccurrenceIndex>();

    config::VectorsConfig vectors_cfg;
    vector_store = std::make_unique<vectors::VectorStore>(vectors_cfg);
    metadata_store = std::make_unique<vectors::MetadataStore>();

    config::SimilarityConfig sim_cfg;
    similarity_engine = std::make_unique<similarity::SimilarityEngine>(
        event_store.get(), co_index.get(), vector_store.get(), sim_cfg, vectors_cfg, metadata_store.get());

    cache = std::make_unique<cache::SimilarityCache>(1024 * 1024, 0, 0);

    auto manager_result = config::RuntimeVariableManager::Create(*config);
    variable_manager = std::move(*manager_result);

    ctx = new (ctx_storage) HandlerContext{/*.event_store=*/event_store.get(),
                                           /*.co_index=*/co_index.get(),
                                           /*.vector_store=*/vector_store.get(),
                                           /*.metadata_store=*/metadata_store.get(),
                                           /*.similarity_engine=*/similarity_engine.get(),
                                           /*.cache=*/{},
                                           /*.variable_manager=*/variable_manager.get(),
                                           /*.stats=*/stats,
                                           /*.config=*/config.get(),
                                           /*.loading=*/loading,
                                           /*.read_only=*/read_only,
                                           /*.dump_dir=*/dump_dir,
                                           /*.requirepass=*/""};
    ctx->cache.store(cache.get(), std::memory_order_release);

    dispatcher = std::make_unique<RequestDispatcher>(*ctx);
  }

  ~Instance() {
    dispatcher.reset();
    if (wal.IsOpen()) {
      wal.Close();
    }
    if (ctx != nullptr) {
      ctx->~HandlerContext();
      ctx = nullptr;
    }
  }

  void OpenWal(const std::string& wal_dir) {
    storage::WriteAheadLog::Config wal_config;
    wal_config.directory = wal_dir;
    wal_config.sync_on_write = true;
    auto opened = wal.Open(wal_config);
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
  }

  void EnableWalForLiveWrites() { ctx->wal = &wal; }

  /// Replay records >= @p from with the WAL unpublished, so nothing is re-appended.
  uint64_t Replay(uint64_t from) {
    ctx->wal = nullptr;
    auto replayed = wal.Replay(from, [this](const storage::WalRecord& r) { return dispatcher->ReplayRecord(r); });
    EXPECT_TRUE(replayed.has_value()) << replayed.error().message();
    return replayed ? *replayed : 0;
  }

  std::string Dispatch(const std::string& request) {
    ConnectionContext conn_ctx;
    conn_ctx.authenticated = true;
    return dispatcher->Dispatch(request + "\r\n", conn_ctx);
  }

  /// Write a lock-mode snapshot; returns the WAL sequence it covers.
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
    const auto events = event_store->GetEvents(ctx_id);
    return std::any_of(events.begin(), events.end(), [&id](const auto& event) { return event.item_id == id; });
  }

  bool HasItemScore(const std::string& id) const {
    const auto scores = co_index->GetAllItemScores();
    return std::any_of(scores.begin(), scores.end(), [&id](const auto& entry) { return entry.first == id; });
  }

  /// The id is tombstoned and no store holds anything for it.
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
  auto base = fs::temp_directory_path() /
              ("nvecd_feed_recovery_" + tag + "_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) +
               "_" + std::to_string(reinterpret_cast<uintptr_t>(&tag)));
  fs::remove_all(base);
  fs::create_directories(base);
  return base.string();
}

/// Events, vectors and metadata for "gone" and "keep", co-occurring in u1; u2 holds only "gone".
void SeedTwoItems(Instance& instance) {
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
    Instance a(root);
    SeedTwoItems(a);
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    ASSERT_EQ(a.Dispatch("ITEMDEL never_seen"), "OK ITEMDEL\r\n");
    a.SaveSnapshot(snapshot_path);

    Instance b(root);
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
    Instance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    SeedTwoItems(a);
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    const size_t keep_neighbors = a.co_index->GetNeighborCount("keep");
    a.wal.Close();

    Instance b(root);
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
    Instance a(root);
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
    Instance b(root);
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
    Instance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    ASSERT_EQ(a.Dispatch("ITEMDEL gone"), "OK ITEMDEL\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD gone 10"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 SET gone 20"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 DEL gone"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD keep 10"), "OK EVENT\r\n");
    ASSERT_EQ(a.event_store->GetStatistics().deleted_item_events_dropped, 3U);
    a.wal.Close();

    Instance b(root);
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
    Instance a(root);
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

    Instance b(root);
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
    Instance a(root);
    SeedTwoItems(a);
    a.co_index->ApplyDecay(0.5);
    const auto live_scores = a.co_index->GetAllItemScores();
    ASSERT_EQ(live_scores.size(), 2U);
    a.SaveSnapshot(snapshot_path);

    Instance b(root);
    b.LoadSnapshot(snapshot_path);
    EXPECT_EQ(b.co_index->GetAllItemScores(), live_scores);
  }

  fs::remove_all(root);
}
