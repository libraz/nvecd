/**
 * @file full_sync_restart_e2e_test.cpp
 * @brief A replica stopped at any step of a full-sync install restarts into one consistent state
 *
 * The install runs on a stopped node's own directories through the server's
 * load routine, and right after each step the directories are copied: that
 * copy is what a process killed at that point leaves on disk. A real server
 * then starts from the copy. Depending on the step it serves its previous data
 * under its previous history, refuses reads until a full sync, or serves the
 * primary's snapshot under the primary's history; never one history with the
 * other's data. Each case then follows the primary and converges.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "replication_fixture.h"
#include "server/handlers/dump_handler.h"
#include "server/replication/replica_link.h"
#include "server/replication/state_file.h"
#include "server/server_types.h"
#include "server/snapshot_coordinator.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "switching_proxy.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::test {
namespace {

namespace fs = std::filesystem;

constexpr const char* kLoadingRefusal = "ERROR LOADING Snapshot load in progress\r\n";
constexpr const char* kDumpSavedPrefix = "OK DUMP_SAVED ";

/// What a server started from the directories as they stood right after an install step serves.
enum class AfterRestart : uint8_t {
  kPrevious,     ///< Its own data under its own history; the install left no trace on disk
  kSyncPending,  ///< Nothing: reads are refused until a full sync, under its own history
  kInstalled,    ///< The primary's snapshot under the primary's history
};

struct StepCase {
  int step;
  AfterRestart expected;
};

// From LoadReplicatedSnapshot: sync_pending is persisted at step 3 before
// anything else on disk changes, and cleared together with the adopted
// lineage at step 8.
constexpr StepCase kSteps[] = {
    {2, AfterRestart::kPrevious},     // load session taken, in memory only
    {3, AfterRestart::kSyncPending},  // sync_pending persisted
    {4, AfterRestart::kSyncPending},  // checkpoint sidecars removed
    {5, AfterRestart::kSyncPending},  // WAL reset to the checkpoint
    {6, AfterRestart::kSyncPending},  // snapshot renamed into place and read
    {7, AfterRestart::kSyncPending},  // snapshot bound as the recovery base
    {8, AfterRestart::kInstalled},    // primary's lineage adopted, sync_pending cleared
    {9, AfterRestart::kInstalled},    // load session released, in memory only
};

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

class FullSyncRestartE2ETest : public ReplicationFixture {
 protected:
  void SetUp() override {
    ReplicationFixture::SetUp();
    ASSERT_TRUE(proxy_.Start());
  }

  void TearDown() override {
    proxy_.Stop();
    ReplicationFixture::TearDown();
  }

  void WriteData(size_t index, const std::string& prefix) {
    for (int n = 0; n < 20; ++n) {
      ASSERT_EQ(Send(index, "VECSET " + prefix + std::to_string(n) + " " + std::to_string(n % 7 + 1) + ".0 0.5 1.0"),
                "OK VECSET\r\n");
    }
    for (int n = 0; n < 10; ++n) {
      ASSERT_EQ(Send(index, "EVENT " + prefix + "ctx ADD " + prefix + std::to_string(n) + " " + std::to_string(n + 1) +
                                " timestamp=" + std::to_string(1000 + n)),
                "OK EVENT\r\n");
    }
  }

  /// DUMP SAVE on @p index; the path of the written file.
  std::optional<fs::path> DumpSave(size_t index, const std::string& name) {
    const std::string reply = Send(index, "DUMP SAVE " + name);
    if (!StartsWith(reply, kDumpSavedPrefix)) {
      ADD_FAILURE() << "DUMP SAVE failed: " << reply;
      return std::nullopt;
    }
    std::string path = reply.substr(std::string(kDumpSavedPrefix).size());
    path.erase(path.find_first_of("\r\n"));
    return fs::path(path);
  }

  /**
   * @brief Install @p snapshot on the stopped @p replica's directories as a full sync would
   *
   * The node is first turned into a replica of proxy_ with a pending discard,
   * as FOLLOW ... DISCARD persists it. Right after @p step its whole directory
   * tree is copied to @p image.
   */
  void InstallKeepingImageAfter(size_t replica, int step, const fs::path& snapshot, uint64_t checkpoint_seq,
                                const std::vector<server::replication::LineageEntry>& primary_lineage,
                                const fs::path& image) {
    auto& node = Node(replica);
    const config::Config config = node.config;

    auto state = server::replication::StateStore::Open(node.wal_dir.string());
    ASSERT_TRUE(state.has_value()) << state.error().message();
    ASSERT_TRUE(state->exists());
    ASSERT_TRUE(state
                    ->Update([this](server::replication::ReplicationState& next) {
                      next.role = server::replication::Role::kReplica;
                      next.source_host = kLoopback;
                      next.source_port = proxy_.port();
                      next.discard_pending = true;
                      next.handover_host.clear();
                      next.handover_port = 0;
                    })
                    .has_value());

    events::EventStore event_store(config.events);
    events::CoOccurrenceIndex co_index;
    vectors::VectorStore vector_store(config.vectors);
    vectors::MetadataStore metadata_store;
    similarity::SimilarityEngine engine(&event_store, &co_index, &vector_store, config.similarity, config.vectors,
                                        &metadata_store);
    cache::SimilarityCache cache(1024 * 1024, 0, 0);
    auto variables = config::RuntimeVariableManager::Create(config);
    ASSERT_TRUE(variables.has_value()) << variables.error().message();
    server::ServerStats stats;
    std::atomic<bool> loading{false};
    std::atomic<bool> read_only{false};
    std::mutex gate;
    server::HandlerContext ctx{
        &event_store, &co_index, &vector_store, &metadata_store,    &engine, {}, variables->get(), stats,
        &config,      loading,   read_only,     node.root.string(), "",      ""};
    ctx.cache.store(&cache, std::memory_order_release);
    ctx.write_serialization_gate = &gate;
    ctx.replica_role.store(true);

    storage::WriteAheadLog wal;
    storage::WriteAheadLog::Config wal_config;
    wal_config.directory = node.wal_dir.string();
    ASSERT_TRUE(wal.Open(wal_config).has_value());
    ctx.wal = &wal;

    server::replication::LinkCallbacks callbacks;
    callbacks.state = [&state] { return state->Get(); };
    callbacks.update_state = [&state](const std::function<void(server::replication::ReplicationState&)>& mutate) {
      return state->Update(mutate);
    };

    const fs::path temp = node.snapshot_dir / ".replica-sync.tmp";
    fs::copy_file(snapshot, temp);

    bool copied = false;
    server::handlers::ReplicatedLoadHooks hooks;
    hooks.after_step = [&](int at) {
      if (at == step) {
        fs::copy(node.root, image, fs::copy_options::recursive);
        copied = true;
      }
    };
    std::optional<server::SnapshotCoordinator::Load> load;
    auto installed = server::handlers::LoadReplicatedSnapshot(ctx, temp.string(), checkpoint_seq, primary_lineage,
                                                              callbacks, load, hooks);
    ASSERT_TRUE(installed.has_value()) << installed.error().message();
    ASSERT_TRUE(copied) << "step " << step << " never ran";
    load.reset();
    wal.Close();
  }

  /// The running @p index holds exactly @p expected.
  ::testing::AssertionResult Holds(size_t index, const StoreContent& expected, const std::string& expected_name) {
    auto content = Capture(index);
    if (!content) {
      return ::testing::AssertionFailure() << Node(index).name << ": " << content.error().message();
    }
    return StoreContentEquivalent(expected, *content, expected_name, Node(index).name);
  }

  void RunStep(const StepCase& c) {
    const size_t primary = AddNode(NodeRole::kPrimary);
    // Starts as a primary of its own so it holds data under a history the primary never had.
    const size_t replica = AddNode(NodeRole::kPrimary);
    ASSERT_TRUE(StartNode(primary));
    ASSERT_TRUE(StartNode(replica));
    WriteData(primary, "image");
    WriteData(replica, "previous");

    const auto snapshot = DumpSave(primary, "image.nvec");
    ASSERT_TRUE(snapshot.has_value());
    const auto checkpoint = StatusNumber(primary, "wal_sequence");
    ASSERT_TRUE(checkpoint.has_value());
    auto image_content = Capture(primary);
    ASSERT_TRUE(image_content) << image_content.error().message();
    const std::string primary_history = StatusField(primary, "replication_history_id");
    ASSERT_FALSE(primary_history.empty());
    auto primary_state = server::replication::StateStore::Open(Node(primary).wal_dir.string());
    ASSERT_TRUE(primary_state.has_value()) << primary_state.error().message();
    const auto primary_lineage = primary_state->Get().lineage;
    ASSERT_FALSE(primary_lineage.empty());

    auto previous_content = Capture(replica);
    ASSERT_TRUE(previous_content) << previous_content.error().message();
    const std::string previous_history = StatusField(replica, "replication_history_id");
    ASSERT_FALSE(previous_history.empty());
    ASSERT_NE(previous_history, primary_history);
    StopNode(replica);

    // Until the checks below are done the replica's source closes every connection.
    proxy_.SetUpstream(kLoopback, 0);
    const fs::path image = root_ / ("image-after-step-" + std::to_string(c.step));
    InstallKeepingImageAfter(replica, c.step, *snapshot, *checkpoint, primary_lineage, image);
    if (HasFatalFailure()) {
      return;
    }
    fs::remove_all(Node(replica).root);
    fs::copy(image, Node(replica).root, fs::copy_options::recursive);

    ASSERT_TRUE(StartNode(replica));
    EXPECT_EQ(StatusField(replica, "role"), "replica");
    const std::string history = StatusField(replica, "replication_history_id");
    switch (c.expected) {
      case AfterRestart::kPrevious:
        EXPECT_EQ(history, previous_history);
        EXPECT_TRUE(Holds(replica, *previous_content, "previous"));
        EXPECT_EQ(Send(replica, "SIM image0 5 using=vectors"), "ERROR NOTFOUND Query vector not found: image0\r\n");
        break;
      case AfterRestart::kSyncPending:
        EXPECT_EQ(history, previous_history);
        for (const char* read :
             {"SIM image0 5 using=vectors", "SIM previous0 5 using=vectors", "CTXGET imagectx", "CTXGET previousctx"}) {
          EXPECT_EQ(Send(replica, read), kLoadingRefusal) << read;
        }
        EXPECT_EQ(HttpGet(replica, "/health/ready").status, 503);
        break;
      case AfterRestart::kInstalled:
        EXPECT_EQ(history, primary_history);
        EXPECT_TRUE(Holds(replica, *image_content, "image"));
        EXPECT_EQ(Send(replica, "SIM previous0 5 using=vectors"),
                  "ERROR NOTFOUND Query vector not found: previous0\r\n");
        break;
    }

    // The next handshake: a full sync unless the image was already installed, then the same data as the primary.
    proxy_.SetUpstream(kLoopback, Node(primary).replication_port);
    ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
    ASSERT_EQ(Send(primary, "VECSET after0 1.0 0.0 0.0"), "OK VECSET\r\n");
    ASSERT_TRUE(WaitForCaughtUp(replica, primary));
    EXPECT_EQ(StatusNumber(replica, "replication_full_syncs"), c.expected == AfterRestart::kInstalled ? 0U : 1U);
    EXPECT_EQ(StatusField(replica, "replication_history_id"), primary_history);
    EXPECT_TRUE(NodesEquivalent(primary, replica));

    StopNode(replica);
    StopNode(primary);
  }

  SwitchingProxy proxy_;
};

TEST_F(FullSyncRestartE2ETest, RestartAfterEveryInstallStepServesOneHistoryWithItsOwnData) {
  for (const StepCase& c : kSteps) {
    SCOPED_TRACE("stopped right after install step " + std::to_string(c.step));
    RunStep(c);
    if (HasFatalFailure()) {
      return;
    }
  }
}

}  // namespace
}  // namespace nvecd::test
