/**
 * @file apply_replicated_test.cpp
 * @brief RequestDispatcher::ApplyReplicated: append order, failure stages and admission
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "log_capture.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/log_words.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {
namespace {

using Stage = ReplicatedApplyError::Stage;
using storage::WalOpType;
using storage::WalRecord;

constexpr auto kBlockedWait = std::chrono::milliseconds(100);
constexpr auto kReleasedWait = std::chrono::seconds(5);

class ApplyReplicatedTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_ = std::make_unique<config::Config>();
    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());
    cache_ = std::make_unique<cache::SimilarityCache>(1024 * 1024, 0, 0);
    auto manager = config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager.has_value());
    variable_manager_ = std::move(*manager);

    ctx_.reset(new HandlerContext{event_store_.get(),
                                  co_index_.get(),
                                  vector_store_.get(),
                                  metadata_store_.get(),
                                  similarity_engine_.get(),
                                  {},
                                  variable_manager_.get(),
                                  stats_,
                                  config_.get(),
                                  loading_,
                                  read_only_,
                                  "/tmp",
                                  "",
                                  ""});  // NOLINT(cppcoreguidelines-owning-memory)
    ctx_->cache.store(cache_.get(), std::memory_order_release);
    ctx_->write_serialization_gate = &gate_;
    ctx_->replica_role.store(true, std::memory_order_release);

    std::string dir_template = (std::filesystem::temp_directory_path() / "nvecd_apply_replicated_XXXXXX").string();
    ASSERT_NE(mkdtemp(dir_template.data()), nullptr);
    wal_dir_ = dir_template;
    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = wal_dir_;
    ASSERT_TRUE(wal_.Open(wal_config).has_value());
    ctx_->wal = &wal_;

    dispatcher_ = std::make_unique<RequestDispatcher>(*ctx_);
  }

  void TearDown() override {
    dispatcher_.reset();
    wal_.Close();
    std::filesystem::remove_all(wal_dir_);
  }

  /// A record the primary would have written next.
  WalRecord Next(const Command& cmd) const {
    WalRecord record;
    record.sequence = wal_.CurrentSequence() + 1;
    record.timestamp_us = 1'700'000'000'000'000ULL;
    record.op = WalOpForCommand(cmd);
    record.payload = EncodeCommand(cmd);
    return record;
  }

  static Command Vecset(const std::string& id, std::vector<float> vector) {
    Command cmd;
    cmd.type = CommandType::kVecset;
    cmd.id = id;
    cmd.vector = std::move(vector);
    return cmd;
  }

  static Command Vecdel(const std::string& id) {
    Command cmd;
    cmd.type = CommandType::kVecdel;
    cmd.id = id;
    return cmd;
  }

  /// Assert a kBeforeAppend failure left the WAL where it was.
  void ExpectBeforeAppend(const utils::Expected<void, ReplicatedApplyError>& result, uint64_t sequence_before) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, Stage::kBeforeAppend);
    EXPECT_EQ(wal_.CurrentSequence(), sequence_before);
  }

  /// What a promotion does before the role flag is trusted: clear it, then drain the write gate.
  void PromoteAndDrain() {
    ctx_->replica_role.store(false, std::memory_order_release);
    const std::lock_guard<std::mutex> drain(gate_);
  }

  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex gate_;
  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCache> cache_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;
  std::unique_ptr<HandlerContext> ctx_;
  std::string wal_dir_;
  storage::WriteAheadLog wal_;
  std::unique_ptr<RequestDispatcher> dispatcher_;
};

TEST_F(ApplyReplicatedTest, AppendsUnderThePrimarySequenceAndApplies) {
  Command event;
  event.type = CommandType::kEvent;
  event.event_type = events::EventType::ADD;
  event.ctx = "u1";
  event.id = "a";
  event.score = 10;
  event.timestamp = 1000;

  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))).has_value());
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(event)).has_value());
  WalRecord maintenance;
  maintenance.sequence = wal_.CurrentSequence() + 1;
  maintenance.op = WalOpType::kCoOccurrenceMaintenance;
  maintenance.payload = EncodeMaintenance(0.5, 2000);
  ASSERT_TRUE(dispatcher_->ApplyReplicated(maintenance).has_value());

  EXPECT_EQ(wal_.CurrentSequence(), 3U);
  EXPECT_TRUE(vector_store_->HasVector("v1"));
  EXPECT_EQ(event_store_->GetStates("u1").size(), 1U);
  EXPECT_EQ(co_index_->GetLastDecayTime(), 2000U);
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, ReplicatedLegacyMetasetKeepsTheOldRules) {
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("item", {1.0F, 0.0F}))).has_value());
  Command legacy;
  legacy.type = CommandType::kMetaset;
  legacy.id = "item";
  // A quote is an ordinary byte, empty conditions are skipped and a repeated key keeps its last value.
  legacy.filter_expr = R"x(k:"v",,j:1,j:2)x";
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(legacy)).has_value());

  const auto stored = metadata_store_->Get("item");
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->size(), 2U);
  EXPECT_EQ(std::get<std::string>(stored->at("k")), R"x("v")x");
  EXPECT_EQ(std::get<int64_t>(stored->at("j")), 2);
  EXPECT_EQ(stats_.replication_records_skipped.load(), 0U);
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, SequenceGapLatchesAndWritesNothing) {
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))).has_value());
  auto skipped_ahead = Next(Vecset("v2", {0.0F, 1.0F}));
  skipped_ahead.sequence += 1;

  ExpectBeforeAppend(dispatcher_->ApplyReplicated(skipped_ahead), 1U);
  EXPECT_FALSE(vector_store_->HasVector("v2"));
  EXPECT_TRUE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, UndecodableRecordLatchesAndWritesNothing) {
  auto command = Next(Vecset("v1", {1.0F, 0.0F}));
  command.payload.resize(1);
  ExpectBeforeAppend(dispatcher_->ApplyReplicated(command), 0U);
  EXPECT_TRUE(ctx_->durability_failed.load());

  ctx_->durability_failed.store(false);
  WalRecord maintenance;
  maintenance.sequence = 1;
  maintenance.op = WalOpType::kCoOccurrenceMaintenance;
  maintenance.payload = {0x00};
  ExpectBeforeAppend(dispatcher_->ApplyReplicated(maintenance), 0U);
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_FALSE(vector_store_->HasVector("v1"));
}

TEST_F(ApplyReplicatedTest, AppendFailureLatchesAndWritesNothing) {
  storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  auto record = Next(Vecset("v1", {1.0F, 0.0F}));
  record.sequence = 1;

  ExpectBeforeAppend(dispatcher_->ApplyReplicated(record), wal_.CurrentSequence());
  EXPECT_EQ(closed_wal.CurrentSequence(), 0U);
  EXPECT_FALSE(vector_store_->HasVector("v1"));
  EXPECT_TRUE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, VecdelOfAnAbsentVectorAppliesWithoutASkip) {
  auto result = dispatcher_->ApplyReplicated(Next(Vecdel("never_logged")));

  ASSERT_TRUE(result.has_value()) << result.error().error.message();
  EXPECT_EQ(wal_.CurrentSequence(), 1U);
  EXPECT_EQ(stats_.replication_records_skipped.load(), 0U);
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, IntendedGapIsSkippedAndCounted) {
  // An id the store now rejects was logged before that validation.
  auto result = dispatcher_->ApplyReplicated(Next(Vecset("a\r\nb", {1.0F, 0.0F})));

  ASSERT_TRUE(result.has_value()) << result.error().error.message();
  EXPECT_EQ(wal_.CurrentSequence(), 1U);
  EXPECT_EQ(stats_.replication_records_skipped.load(), 1U);
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 0U);
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, SkipLineCarriesTheReplicationTotal) {
  nvecd::test::DefaultLoggerSwap log;
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("a\r\nb", {1.0F, 0.0F}))).has_value());
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("c\r\nd", {1.0F, 0.0F}))).has_value());

  const auto lines =
      log.LinesWith(std::string(R"("event":")") + std::string(utils::kLogReplicationRecordSkipped.text) + "\"");
  ASSERT_EQ(lines.size(), 2U) << log.Logged();
  EXPECT_NE(lines[1].find(R"("item_id":"c\r\nd","replication_records_skipped":2,)"), std::string::npos) << lines[1];
  EXPECT_EQ(lines[1].find(R"("context_id")"), std::string::npos) << lines[1];
}

TEST_F(ApplyReplicatedTest, OtherApplyFailureAfterAppendLatchesAndReportsTheStage) {
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))).has_value());

  auto result = dispatcher_->ApplyReplicated(Next(Vecset("v2", {1.0F, 0.0F, 0.0F})));

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().stage, Stage::kAfterAppend);
  EXPECT_EQ(result.error().error.code(), utils::ErrorCode::kVectorDimensionMismatch);
  EXPECT_EQ(wal_.CurrentSequence(), 2U);
  EXPECT_FALSE(vector_store_->HasVector("v2"));
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_EQ(stats_.replication_records_skipped.load(), 0U);
}

TEST_F(ApplyReplicatedTest, AdmissionRefusalChangesNothingAndDoesNotLatch) {
  ctx_->replica_role.store(false);
  auto result = dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F})));

  ExpectBeforeAppend(result, 0U);
  EXPECT_EQ(result.error().error.code(), utils::ErrorCode::kReplicationRoleConflict);
  EXPECT_FALSE(vector_store_->HasVector("v1"));
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, AlreadyLatchedNodeRefusesWithoutAppending) {
  ctx_->durability_failed.store(true);
  auto result = dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F})));

  ExpectBeforeAppend(result, 0U);
  // Not a role conflict: the link reports it as a durability failure.
  EXPECT_EQ(result.error().error.code(), utils::ErrorCode::kStorageWriteError);
  EXPECT_FALSE(vector_store_->HasVector("v1"));
}

TEST_F(ApplyReplicatedTest, RecordBeforePromotionDrainIsKeptAndRecordAfterIsRefused) {
  ASSERT_TRUE(dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))).has_value());
  PromoteAndDrain();

  auto late = dispatcher_->ApplyReplicated(Next(Vecset("v2", {0.0F, 1.0F})));

  ExpectBeforeAppend(late, 1U);
  EXPECT_EQ(late.error().error.code(), utils::ErrorCode::kReplicationRoleConflict);
  EXPECT_TRUE(vector_store_->HasVector("v1"));
  EXPECT_FALSE(vector_store_->HasVector("v2"));
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, RecordWaitingOnTheGateDuringPromotionIsRefused) {
  std::unique_lock<std::mutex> held(gate_);
  auto pending =
      std::async(std::launch::async, [this] { return dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))); });
  ASSERT_EQ(pending.wait_for(kBlockedWait), std::future_status::timeout) << "apply did not wait on the write gate";

  ctx_->replica_role.store(false, std::memory_order_release);
  held.unlock();
  ASSERT_EQ(pending.wait_for(kReleasedWait), std::future_status::ready);

  ExpectBeforeAppend(pending.get(), 0U);
  EXPECT_FALSE(vector_store_->HasVector("v1"));
  EXPECT_FALSE(ctx_->durability_failed.load());
}

TEST_F(ApplyReplicatedTest, WaitsOutALockModeSnapshot) {
  auto begun = ctx_->snapshot_coordinator.BeginLockSave(/*fork_writer=*/nullptr);
  ASSERT_TRUE(begun.has_value());
  std::optional<SnapshotCoordinator::LockSave> save(std::move(*begun));
  auto pending =
      std::async(std::launch::async, [this] { return dispatcher_->ApplyReplicated(Next(Vecset("v1", {1.0F, 0.0F}))); });
  ASSERT_EQ(pending.wait_for(kBlockedWait), std::future_status::timeout) << "apply ran during a lock-mode save";

  save.reset();
  ASSERT_EQ(pending.wait_for(kReleasedWait), std::future_status::ready);
  EXPECT_TRUE(pending.get().has_value());
  EXPECT_TRUE(vector_store_->HasVector("v1"));
}

}  // namespace
}  // namespace nvecd::server
