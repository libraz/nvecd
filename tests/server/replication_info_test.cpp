/**
 * @file replication_info_test.cpp
 * @brief INFO's Replication section and the memory-limit and ANN figures in its Memory section
 */

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <memory>
#include <sstream>
#include <string>

#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "vectors/vector_store.h"

namespace {

using namespace nvecd;
using namespace nvecd::server;
using namespace nvecd::server::handlers;

/// Control that answers GetStatus with a preset status and refuses everything else.
class StatusControl : public replication::Control {
 public:
  replication::ReplicationStatus GetStatus() const override { return status; }
  replication::ControlResult Follow(const std::string& /*host*/, uint16_t /*port*/, bool /*discard*/) override {
    return {};
  }
  replication::ControlResult Promote(bool /*force*/) override { return {}; }
  replication::ControlResult Handover(const std::string& /*host*/, uint16_t /*port*/,
                                      uint32_t /*timeout_ms*/) override {
    return {};
  }
  utils::Expected<void, utils::Error> OnDatasetReplaced() override { return {}; }

  replication::ReplicationStatus status;
};

/// Status of a replica that has served and loaded full syncs and has one replica of its own.
replication::ReplicationStatus BusyReplicaStatus() {
  replication::ReplicationStatus status;
  status.role = "replica";
  status.replication_history_id = "00112233445566778899aabbccddeeff";
  status.wal_sequence = 42;
  status.wal_durable_sequence = 40;
  status.replication_source = "db1:7000";
  status.replication_link_state = "streaming";
  status.replication_applied_sequence = 41;
  status.replication_lag_records = 3;
  status.replication_lag_ms = 17;
  status.replication_replicas = 1;
  status.replication_config_mismatch = 1;
  status.replication_records_skipped = 5;
  status.replication_full_syncs = 2;
  status.replication_handover_state = "unresolved";
  status.replication_last_handover_result = "timeout";
  status.replicas.push_back({"10.0.0.2:7001", "streaming", 40, 2, 9});
  return status;
}

class ReplicationInfoTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.vectors.default_dimension = 3;
    config_.similarity.index_type = "hnsw";
    config_.similarity.hnsw_m = 8;
    config_.similarity.hnsw_ef_construction = 32;
    config_.memory.limit_mb = 256;
    event_store_ = std::make_unique<events::EventStore>(config_.events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_.vectors);
    engine_ = std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                             config_.similarity, config_.vectors);
    auto variables = config::RuntimeVariableManager::Create(config_);
    ASSERT_TRUE(variables) << variables.error().message();
    variables_ = std::move(*variables);
    ctx_.event_store = event_store_.get();
    ctx_.co_index = co_index_.get();
    ctx_.vector_store = vector_store_.get();
    ctx_.similarity_engine = engine_.get();
    ctx_.variable_manager = variables_.get();
    ctx_.config = &config_;
  }

  /// INFO text from "# Replication" up to, not including, END.
  std::string InfoReplicationSection() {
    auto info = HandleInfo(ctx_);
    EXPECT_TRUE(info.has_value());
    if (!info) {
      return {};
    }
    const auto begin = info->find("# Replication\n");
    const auto end = info->rfind("END\r\n");
    EXPECT_NE(begin, std::string::npos);
    EXPECT_NE(end, std::string::npos);
    if (begin == std::string::npos || end == std::string::npos) {
      return {};
    }
    return info->substr(begin, end - begin);
  }

  /// "key: value" lines of INFO's Memory section.
  std::map<std::string, std::string> InfoMemoryFields() {
    std::map<std::string, std::string> fields;
    auto info = HandleInfo(ctx_);
    EXPECT_TRUE(info.has_value());
    if (!info) {
      return fields;
    }
    std::istringstream lines(*info);
    std::string line;
    bool in_memory = false;
    while (std::getline(lines, line)) {
      if (line.rfind("# ", 0) == 0) {
        in_memory = line == "# Memory";
        continue;
      }
      const auto sep = line.find(": ");
      if (in_memory && sep != std::string::npos) {
        fields[line.substr(0, sep)] = line.substr(sep + 2);
      }
    }
    return fields;
  }

  config::Config config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<similarity::SimilarityEngine> engine_;
  std::unique_ptr<config::RuntimeVariableManager> variables_;
  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  HandlerContext ctx_{.stats = stats_, .loading = loading_, .read_only = read_only_};
};

TEST_F(ReplicationInfoTest, UnconfiguredNodeReportsAPrimaryWithNoHistory) {
  stats_.replication_records_skipped = 4;
  replication::ReplicationStatus expected;
  expected.role = "primary";
  expected.replication_link_state = "none";
  expected.replication_handover_state = "none";
  expected.replication_records_skipped = 4;

  EXPECT_EQ(InfoReplicationSection(), FormatReplicationSection(expected));
  const auto section = InfoReplicationSection();
  EXPECT_NE(section.find("\nreplication_history_id: \n"), std::string::npos) << section;
  EXPECT_NE(section.find("\nreplication_replicas: 0\n"), std::string::npos) << section;
  EXPECT_EQ(section.find("\nreplica0:"), std::string::npos) << section;
}

TEST_F(ReplicationInfoTest, ConfiguredNodeSectionIsTheReplicationStatusBody) {
  StatusControl control;
  control.status = BusyReplicaStatus();
  ctx_.replication = &control;

  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  const std::string prefix = "OK REPLICATION\n\n";
  ASSERT_EQ(status->rfind(prefix, 0), 0U);
  const std::string body =
      status->substr(prefix.size(), status->size() - prefix.size() - std::string("END\r\n").size());

  const auto section = InfoReplicationSection();
  EXPECT_EQ(section, body);
  EXPECT_EQ(section, FormatReplicationSection(control.status));
  EXPECT_NE(section.find("\nreplica0:addr=10.0.0.2:7001,state=streaming,acked_sequence=40,lag_records=2,lag_ms=9\n"),
            std::string::npos)
      << section;
}

TEST_F(ReplicationInfoTest, MemoryLimitFollowsTheRuntimeVariable) {
  EXPECT_EQ(InfoMemoryFields()["memory_limit_bytes"], std::to_string(256ULL * 1024 * 1024));

  ASSERT_TRUE(variables_->SetVariable("memory.limit_mb", "64"));
  EXPECT_EQ(InfoMemoryFields()["memory_limit_bytes"], std::to_string(64ULL * 1024 * 1024));
  EXPECT_EQ(GatherMemoryFigures(ctx_).memory_limit_bytes, 64ULL * 1024 * 1024);

  ASSERT_TRUE(variables_->SetVariable("memory.limit_mb", "0"));
  EXPECT_EQ(InfoMemoryFields()["memory_limit_bytes"], "0");
}

TEST_F(ReplicationInfoTest, MemoryLimitedTracksTheGuardFlag) {
  EXPECT_EQ(InfoMemoryFields()["memory_limited"], "0");
  ctx_.memory_limited.store(true);
  EXPECT_EQ(InfoMemoryFields()["memory_limited"], "1");
  EXPECT_TRUE(GatherMemoryFigures(ctx_).memory_limited);
  ctx_.memory_limited.store(false);
  EXPECT_EQ(InfoMemoryFields()["memory_limited"], "0");
}

TEST_F(ReplicationInfoTest, AnnFiguresAreTheEngines) {
  ASSERT_TRUE(vector_store_->SetVector("a", {1.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("b", {0.0F, 1.0F, 0.0F}).has_value());
  engine_->RebuildAnnFromStore();
  ASSERT_GT(engine_->AnnMemoryBytes(), 0U);

  auto fields = InfoMemoryFields();
  EXPECT_EQ(fields["ann_index_bytes"], std::to_string(engine_->AnnMemoryBytes()));
  EXPECT_EQ(fields["ann_stash_bytes"], std::to_string(engine_->AnnStashBytes()));
}

}  // namespace
