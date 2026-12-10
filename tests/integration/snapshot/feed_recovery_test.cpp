/**
 * @file feed_recovery_test.cpp
 * @brief Recovery tests for item and context deletion, decay, popularity and ranking options across snapshots and
 *        WAL replay
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../../utils/item_store_probes.h"
#include "../../utils/private_directory.h"
#include "../../utils/state_oracle.h"
#include "config/config.h"
#include "events/index_ingest.h"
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

  /// Log a decay the way the maintenance scheduler does, then apply it.
  void LogAndApplyDecay(double alpha, uint64_t decay_time_sec) {
    const auto payload = EncodeMaintenance(alpha, decay_time_sec);
    auto appended = wal.Append(storage::WalOpType::kCoOccurrenceMaintenance, payload.data(), payload.size());
    ASSERT_TRUE(appended.has_value()) << appended.error().message();
    co_index->ApplyDecay(alpha, decay_time_sec);
  }

  /// One full pass of the background reclaim.
  void Sweep() { co_index->SweepSlice(std::chrono::seconds(1)); }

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

uint64_t Bits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

/// The stored value of @p neighbor in @p row; nullopt when the row has no such entry.
std::optional<double> StoredEdge(const std::optional<events::CoOccurrenceIndex::RawRow>& row,
                                 const std::string& neighbor) {
  if (!row.has_value()) {
    return std::nullopt;
  }
  for (const auto& [id, stored] : row->neighbors) {
    if (id == neighbor) {
      return stored;
    }
  }
  return std::nullopt;
}

/**
 * @brief Expect @p recovered to hold what @p live holds
 *
 * State tables and decay scalars match exactly. An edge or a popularity score
 * whose effective value is at least twice its threshold on either side has the
 * same stored bits on both, and such an edge sits in rows at the same decay
 * position. Entries below that are not compared: the reclaim may or may not
 * have removed them.
 *
 * @return (edges compared, popularity scores compared)
 */
std::pair<size_t, size_t> ExpectRecoveredEqualsLive(const FeedRecoveryInstance& live,
                                                    const FeedRecoveryInstance& recovered) {
  const auto contexts = live.event_store->GetContextsByWriteRecency();
  EXPECT_EQ(recovered.event_store->GetContextsByWriteRecency(), contexts);
  for (const auto& ctx_id : contexts) {
    const auto live_states = live.event_store->GetStates(ctx_id);
    const auto recovered_states = recovered.event_store->GetStates(ctx_id);
    EXPECT_EQ(recovered_states.size(), live_states.size()) << ctx_id;
    for (size_t i = 0; i < std::min(live_states.size(), recovered_states.size()); ++i) {
      EXPECT_EQ(recovered_states[i].item_id, live_states[i].item_id) << ctx_id << "[" << i << "]";
      EXPECT_EQ(recovered_states[i].score, live_states[i].score) << ctx_id << "[" << i << "]";
      EXPECT_EQ(recovered_states[i].timestamp, live_states[i].timestamp) << ctx_id << "[" << i << "]";
      EXPECT_EQ(Bits(recovered_states[i].decay_log), Bits(live_states[i].decay_log)) << ctx_id << "[" << i << "]";
    }
  }

  const auto decay = live.co_index->GetDecayState();
  const auto recovered_decay = recovered.co_index->GetDecayState();
  EXPECT_EQ(Bits(recovered_decay.decay_log), Bits(decay.decay_log));
  EXPECT_EQ(Bits(recovered_decay.floor_log), Bits(decay.floor_log));
  EXPECT_EQ(recovered_decay.last_decay_time, decay.last_decay_time);
  EXPECT_EQ(Bits(recovered_decay.popularity_base_log), Bits(decay.popularity_base_log));

  auto items = live.co_index->GetRowItems();
  const auto recovered_items = recovered.co_index->GetRowItems();
  items.insert(items.end(), recovered_items.begin(), recovered_items.end());
  std::sort(items.begin(), items.end());
  items.erase(std::unique(items.begin(), items.end()), items.end());

  size_t edges_compared = 0;
  for (const auto& item : items) {
    const auto live_row = live.co_index->GetRawRow(item);
    const auto recovered_row = recovered.co_index->GetRawRow(item);
    std::vector<std::string> neighbors;
    for (const auto* row : {&live_row, &recovered_row}) {
      if (!row->has_value()) {
        continue;
      }
      const double factor = std::exp(-(decay.decay_log - (*row)->decay_log));
      for (const auto& [neighbor, stored] : (*row)->neighbors) {
        if (std::abs(stored * factor) >= 2.0 * events::kMinEdgeMagnitude) {
          neighbors.push_back(neighbor);
        }
      }
    }
    std::sort(neighbors.begin(), neighbors.end());
    neighbors.erase(std::unique(neighbors.begin(), neighbors.end()), neighbors.end());
    if (neighbors.empty()) {
      continue;
    }
    EXPECT_TRUE(live_row.has_value()) << item;
    EXPECT_TRUE(recovered_row.has_value()) << item;
    if (!live_row.has_value() || !recovered_row.has_value()) {
      continue;
    }
    EXPECT_EQ(Bits(recovered_row->decay_log), Bits(live_row->decay_log)) << item;
    for (const auto& neighbor : neighbors) {
      const auto live_edge = StoredEdge(live_row, neighbor);
      const auto recovered_edge = StoredEdge(recovered_row, neighbor);
      EXPECT_TRUE(live_edge.has_value()) << item << " -> " << neighbor;
      EXPECT_TRUE(recovered_edge.has_value()) << item << " -> " << neighbor;
      if (live_edge.has_value() && recovered_edge.has_value()) {
        EXPECT_EQ(Bits(*recovered_edge), Bits(*live_edge)) << item << " -> " << neighbor;
      }
      ++edges_compared;
    }
  }

  // Stored popularity is expressed at the shared base position.
  const double popularity_factor = std::exp(decay.popularity_base_log - decay.decay_log);
  const auto significant = [popularity_factor](const std::vector<std::pair<std::string, double>>& stored) {
    std::vector<std::pair<std::string, uint64_t>> kept;
    for (const auto& [id, value] : stored) {
      if (value * popularity_factor >= 2.0 * events::kMinItemScore) {
        kept.emplace_back(id, Bits(value));
      }
    }
    return kept;
  };
  const auto live_popularity = significant(live.co_index->GetStoredItemScores());
  EXPECT_EQ(significant(recovered.co_index->GetStoredItemScores()), live_popularity);
  return {edges_compared, live_popularity.size()};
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
    EXPECT_EQ(b.Dispatch("VECSET gone 1 0"), "ERROR GONE Item is deleted: gone\r\n");
    EXPECT_EQ(b.Dispatch("EVENT u1 ADD gone 10"), "OK EVENT\r\n");
    EXPECT_FALSE(b.BufferHolds("u1", "gone"));
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemdelReplaysFromWal) {
  const std::string root = MakeTempDir("wal");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);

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
    EXPECT_EQ(b.Dispatch("METASET gone state:active"), "ERROR GONE Item is deleted: gone\r\n");
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, ItemdelAfterCheckpointReplaysOverSnapshot) {
  const std::string root = MakeTempDir("checkpoint");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);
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
  nvecd::test::CreatePrivateDirectories(wal_dir);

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
  nvecd::test::CreatePrivateDirectories(wal_dir);

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    SeedTwoItems(a);

    a.LogAndApplyDecay(0.5, /*decay_time_sec=*/1'700'000'000ULL);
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
    a.co_index->ApplyDecay(0.5, /*decay_time_sec=*/1'700'000'000ULL);
    const auto live_scores = a.co_index->GetAllItemScores();
    ASSERT_EQ(live_scores.size(), 2U);
    a.SaveSnapshot(snapshot_path);

    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    EXPECT_EQ(b.co_index->GetAllItemScores(), live_scores);
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, RecoveredStateEqualsLiveStateAfterSweeps) {
  const std::string root = MakeTempDir("sweeps");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);
  const std::string snapshot_path = root + "/snap.nvec";

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    for (const char* event :
         {"EVENT u1 ADD a 10 timestamp=1000", "EVENT u1 ADD b 20 timestamp=1001", "EVENT u1 ADD c 1 timestamp=1002",
          "EVENT u2 ADD a 5 timestamp=1003", "EVENT u2 ADD d 7 timestamp=1004", "EVENT u3 ADD c 1 timestamp=1005",
          "EVENT u3 ADD d 1 timestamp=1006"}) {
      ASSERT_EQ(a.Dispatch(event), "OK EVENT\r\n") << event;
    }
    a.LogAndApplyDecay(0.5, /*decay_time_sec=*/10'000);
    a.Sweep();
    ASSERT_EQ(a.Dispatch("EVENT u1 SET b 3 timestamp=1100"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 ADD e 9 timestamp=1101"), "OK EVENT\r\n");

    const uint64_t captured = a.SaveSnapshot(snapshot_path);
    ASSERT_GT(captured, 0U);
    ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot_path, captured).has_value());
    ASSERT_TRUE(a.wal.Truncate(captured).has_value());

    // Two decays take every pair of "c" below the threshold; only the live side reclaims them.
    a.LogAndApplyDecay(1e-4, /*decay_time_sec=*/20'000);
    a.LogAndApplyDecay(1e-3, /*decay_time_sec=*/30'000);
    ASSERT_TRUE(a.co_index->GetRawRow("c").has_value());
    a.Sweep();
    ASSERT_FALSE(a.co_index->GetRawRow("c").has_value());

    // Writes that land on reclaimed entries, a retraction, both deletions and a no-op.
    ASSERT_EQ(a.Dispatch("EVENT u3 ADD c 5 timestamp=1200"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u4 ADD a 50 timestamp=1201"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u4 ADD d 60 timestamp=1202"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 DEL a timestamp=1203"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u4 SET a 50 timestamp=1201"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("CTXDEL u1"), "OK CTXDEL\r\n");
    ASSERT_EQ(a.Dispatch("ITEMDEL e"), "OK ITEMDEL\r\n");
    a.Sweep();
    a.LogAndApplyDecay(0.9, /*decay_time_sec=*/40'000);
    ASSERT_EQ(a.Dispatch("EVENT u4 ADD b 2 timestamp=1300"), "OK EVENT\r\n");
    a.Sweep();
    a.wal.Close();

    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    b.OpenWal(wal_dir);
    auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
    ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
    // 3 decays, 5 state-changing events, 1 context removal, 1 item deletion.
    EXPECT_EQ(b.Replay(/*from=*/*checkpoint + 1), 10U);
    EXPECT_EQ(b.stats.wal_replay_records_skipped.load(), 0U);

    const auto [edges_compared, popularity_compared] = ExpectRecoveredEqualsLive(a, b);
    // c-d and a-d (each in both rows) survive every decay, as do a, b, c and d.
    EXPECT_GE(edges_compared, 4U);
    EXPECT_GE(popularity_compared, 4U);
    EXPECT_EQ(b.co_index->GetLastDecayTime(), 40'000U);
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, CtxdelSurvivesRestart) {
  const std::string root = MakeTempDir("ctxdel");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);
  const std::string snapshot_path = root + "/snap.nvec";

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD a 10"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u1 ADD b 20"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 ADD a 3"), "OK EVENT\r\n");
    ASSERT_EQ(a.Dispatch("EVENT u2 ADD b 4"), "OK EVENT\r\n");
    const uint64_t captured = a.SaveSnapshot(snapshot_path);
    ASSERT_GT(captured, 0U);
    ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot_path, captured).has_value());
    ASSERT_TRUE(a.wal.Truncate(captured).has_value());

    ASSERT_EQ(a.Dispatch("CTXDEL u1"), "OK CTXDEL\r\n");
    ASSERT_EQ(a.Dispatch("CTXDEL nobody"), "OK CTXDEL\r\n");
    a.wal.Close();
  }

  {
    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    // The snapshot predates the removal.
    ASSERT_TRUE(b.event_store->HasContext("u1"));
    ASSERT_FLOAT_EQ(b.co_index->GetScore("a", "b"), 212.0F);

    b.OpenWal(wal_dir);
    auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
    ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
    // Removing a context that does not exist logged nothing.
    EXPECT_EQ(b.Replay(/*from=*/*checkpoint + 1), 1U);
    EXPECT_EQ(b.stats.wal_replay_records_skipped.load(), 0U);

    EXPECT_FALSE(b.event_store->HasContext("u1"));
    EXPECT_EQ(b.event_store->GetStates("u2").size(), 2U);
    // What u2 contributed is all that is left: 3 * 4, and its two scores.
    EXPECT_FLOAT_EQ(b.co_index->GetScore("a", "b"), 12.0F);
    EXPECT_EQ(b.co_index->GetAllItemScores(), (std::vector<std::pair<std::string, double>>{{"a", 3.0}, {"b", 4.0}}));
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, EvictionRetractionSurvivesRestart) {
  const std::string root = MakeTempDir("evictions");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);
  const std::string snapshot_path = root + "/snap.nvec";

  config::EventsConfig events_cfg;
  events_cfg.context_buffer_size = 3;
  events_cfg.max_contexts = 2;
  events_cfg.dedup_cache_size = 0;
  events_cfg.retract_on_evict = true;
  events_cfg.temporal_cooccurrence = true;
  events_cfg.temporal_half_life_sec = 100.0;

  {
    FeedRecoveryInstance a(root, events_cfg);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    for (const char* event :
         {"EVENT u1 SET a 10 timestamp=1000", "EVENT u1 SET b 20 timestamp=1010", "EVENT u1 SET c 30 timestamp=1020",
          "EVENT u2 SET a 40 timestamp=1030", "EVENT u2 SET d 50 timestamp=1040"}) {
      ASSERT_EQ(a.Dispatch(event), "OK EVENT\r\n") << event;
    }
    const uint64_t captured = a.SaveSnapshot(snapshot_path);
    ASSERT_GT(captured, 0U);
    ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot_path, captured).has_value());
    ASSERT_TRUE(a.wal.Truncate(captured).has_value());
    ASSERT_EQ(a.event_store->GetStatistics().states_evicted, 0U);
    ASSERT_EQ(a.event_store->GetStatistics().contexts_evicted, 0U);

    // u1 drops a; u3 evicts u2; after a decay u3, which holds no score-0 state, drops the decayed b; u4 evicts u1.
    for (const char* event : {"EVENT u1 SET e 60 timestamp=1100", "EVENT u3 ADD b 30 timestamp=1101",
                              "EVENT u3 SET f 15 timestamp=1102", "EVENT u1 SET b 70 timestamp=1103"}) {
      ASSERT_EQ(a.Dispatch(event), "OK EVENT\r\n") << event;
    }
    a.LogAndApplyDecay(0.5, /*decay_time_sec=*/10'000);
    for (const char* event : {"EVENT u3 ADD c 20 timestamp=1104", "EVENT u3 SET g 10 timestamp=1105",
                              "EVENT u4 SET a 50 timestamp=1106", "EVENT u4 SET d 40 timestamp=1107"}) {
      ASSERT_EQ(a.Dispatch(event), "OK EVENT\r\n") << event;
    }
    a.wal.Close();

    ASSERT_EQ(a.event_store->GetStatistics().states_evicted, 2U);
    ASSERT_EQ(a.event_store->GetStatistics().contexts_evicted, 2U);
    ASSERT_EQ(a.event_store->GetContextsByWriteRecency(), (std::vector<std::string>{"u3", "u4"}));
    // The live side retracted what it evicted: its index is what the kept states define.
    const auto options = events::MakeIngestOptions(events_cfg);
    test::ExpectReferencesMatch(test::RecomputeFromStates(*a.event_store, a.co_index->GetDecayState(), options),
                                test::ReadIndex(*a.co_index), test::Tolerance::kRelative);

    FeedRecoveryInstance b(root, events_cfg);
    b.LoadSnapshot(snapshot_path);
    // The snapshot predates every eviction.
    ASSERT_TRUE(b.event_store->HasContext("u2"));
    ASSERT_TRUE(b.BufferHolds("u1", "a"));

    b.OpenWal(wal_dir);
    auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
    ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
    // 8 state-changing events and 1 decay; the evictions themselves are not logged.
    EXPECT_EQ(b.Replay(/*from=*/*checkpoint + 1), 9U);
    EXPECT_EQ(b.stats.wal_replay_records_skipped.load(), 0U);
    EXPECT_EQ(b.event_store->GetStatistics().states_evicted, 2U);
    EXPECT_EQ(b.event_store->GetStatistics().contexts_evicted, 2U);

    const auto [edges_compared, popularity_compared] = ExpectRecoveredEqualsLive(a, b);
    // c-f, c-g, f-g and a-d, each in both rows; c, f, g, a and d.
    EXPECT_GE(edges_compared, 4U);
    EXPECT_GE(popularity_compared, 4U);
  }

  fs::remove_all(root);
}

TEST(FeedRecovery, RankingOptionsAnswerTheSameAfterRestart) {
  const std::string root = MakeTempDir("ranking");
  const std::string wal_dir = root + "/wal";
  nvecd::test::CreatePrivateDirectories(wal_dir);
  const std::string snapshot_path = root + "/snap.nvec";
  const std::vector<std::string> requests = {
      "SIM s 5 mode=events events_norm=popularity",
      "SIM s 5 mode=fusion events_norm=popularity fusion_method=rrf",
      "REC c3 4 mode=fusion events_norm=popularity fusion_method=rrf explore=0.5:0",
      "REC c3 4 mode=events events_norm=popularity explain=on explore=0.5:0",
  };

  {
    FeedRecoveryInstance a(root);
    a.OpenWal(wal_dir);
    a.EnableWalForLiveWrites();
    // s co-occurs with hub in c1 to c3 and with niche in c1 and c2.
    for (const char* event :
         {"EVENT c1 ADD s 1 timestamp=1000", "EVENT c1 ADD hub 1 timestamp=1001", "EVENT c1 ADD niche 1 timestamp=1002",
          "EVENT c2 ADD s 1 timestamp=1003", "EVENT c2 ADD hub 1 timestamp=1004", "EVENT c2 ADD niche 1 timestamp=1005",
          "EVENT c3 ADD s 1 timestamp=1006", "EVENT c3 ADD hub 1 timestamp=1007"}) {
      ASSERT_EQ(a.Dispatch(event), "OK EVENT\r\n") << event;
    }
    for (const char* vector : {"VECSET s 1 0", "VECSET hub 0.6 0.8", "VECSET niche 0.8 0.6"}) {
      ASSERT_EQ(a.Dispatch(vector), "OK VECSET\r\n") << vector;
    }
    const uint64_t captured = a.SaveSnapshot(snapshot_path);
    ASSERT_GT(captured, 0U);
    ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot_path, captured).has_value());
    ASSERT_TRUE(a.wal.Truncate(captured).has_value());

    // Only the WAL raises hub's popularity to 8, and only the WAL holds the items with no popularity.
    for (int i = 4; i <= 8; ++i) {
      const std::string ctx = "c" + std::to_string(i);
      const std::string timestamp = " timestamp=" + std::to_string(1100 + i);
      ASSERT_EQ(a.Dispatch("EVENT " + ctx + " ADD hub 1" + timestamp), "OK EVENT\r\n") << ctx;
      ASSERT_EQ(a.Dispatch("EVENT " + ctx + " ADD x" + std::to_string(i) + " 1" + timestamp), "OK EVENT\r\n") << ctx;
    }
    for (const char* vector : {"VECSET cold1 1 0.1", "VECSET cold2 1 0.2", "VECSET cold3 1 0.3", "VECSET cold4 1 0.4",
                               "VECSET cold5 1 0.5"}) {
      ASSERT_EQ(a.Dispatch(vector), "OK VECSET\r\n") << vector;
    }

    // Raw, hub (3) leads niche (2); normalized, niche 2 / sqrt(3 * 2) leads hub 3 / sqrt(3 * 8).
    ASSERT_EQ(a.Dispatch(requests[0]), "OK RESULTS 2\r\nniche 0.8165\r\nhub 0.6124\r\nEND\r\n");
    std::vector<std::string> live;
    for (const auto& request : requests) {
      live.push_back(a.Dispatch(request));
      ASSERT_EQ(live.back().rfind("OK RESULTS ", 0), 0U) << request << ": " << live.back();
    }
    // niche is in both lists and outranks every cold item, so the main rows leave two cold items for the slots.
    EXPECT_NE(live[2].find("\r\n# EXPLORE 2\r\ncold"), std::string::npos) << live[2];
    a.wal.Close();

    FeedRecoveryInstance b(root);
    b.LoadSnapshot(snapshot_path);
    b.OpenWal(wal_dir);
    auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
    ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
    // 10 events and 5 vectors.
    EXPECT_EQ(b.Replay(/*from=*/*checkpoint + 1), 15U);
    EXPECT_EQ(b.stats.wal_replay_records_skipped.load(), 0U);

    for (size_t i = 0; i < requests.size(); ++i) {
      EXPECT_EQ(b.Dispatch(requests[i]), live[i]) << requests[i];
    }
  }

  fs::remove_all(root);
}
