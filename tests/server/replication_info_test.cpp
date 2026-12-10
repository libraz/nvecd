/**
 * @file replication_info_test.cpp
 * @brief INFO's Replication section and the memory-limit and ANN figures in its Memory section
 */

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "utils/error.h"
#include "utils/response_words.h"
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

/// Control that answers every role change with a preset result.
class ScriptedControl : public StatusControl {
 public:
  replication::ControlResult Follow(const std::string& /*host*/, uint16_t /*port*/, bool /*discard*/) override {
    return result;
  }
  replication::ControlResult Promote(bool /*force*/) override { return result; }
  replication::ControlResult Handover(const std::string& /*host*/, uint16_t /*port*/,
                                      uint32_t /*timeout_ms*/) override {
    return result;
  }

  replication::ControlResult result;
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
  status.replication_connections_refused_limit = 6;
  status.replication_connections_refused_acl = 7;
  status.replication_handshakes_refused = 8;
  status.replication_handover_state = "unresolved";
  status.replication_last_handover_result = "timed_out";
  status.replicas.push_back({"10.0.0.2:7001", "streaming", 40, 2, 9});
  return status;
}

class ReplicationInfoTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.vectors.index_presize_dimension = 3;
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
  HandlerContext ctx_{nullptr, nullptr, nullptr,  nullptr,    nullptr, nullptr, nullptr,
                      stats_,  nullptr, loading_, read_only_, "",      "",      ""};
};

TEST_F(ReplicationInfoTest, UnconfiguredNodeReportsAPrimaryWithNoHistory) {
  stats_.replication_records_skipped = 4;
  stats_.replication_connections_refused_limit = 6;
  stats_.replication_connections_refused_acl = 7;
  stats_.replication_handshakes_refused = 8;
  replication::ReplicationStatus expected;
  expected.role = "primary";
  expected.replication_link_state = "none";
  expected.replication_handover_state = "none";
  expected.replication_records_skipped = 4;
  expected.replication_connections_refused_limit = 6;
  expected.replication_connections_refused_acl = 7;
  expected.replication_handshakes_refused = 8;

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
  const std::string prefix = "OK REPLICATION_STATUS\n\n";
  ASSERT_EQ(status->rfind(prefix, 0), 0U);
  const std::string body =
      status->substr(prefix.size(), status->size() - prefix.size() - std::string("END\r\n").size());

  const auto section = InfoReplicationSection();
  EXPECT_EQ(section, body);
  EXPECT_EQ(section, FormatReplicationSection(control.status));
  EXPECT_NE(section.find("\nreplica0: addr=10.0.0.2:7001,state=streaming,acked_sequence=40,lag_records=2,lag_ms=9\n"),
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

using nlohmann::json;

class ReplicationControlShape : public ReplicationInfoTest {};

constexpr char kNotEnabledText[] = "replication is not enabled";

TEST_F(ReplicationControlShape, FollowPromoteHandoverRepliesMatchOnBothSurfaces) {
  ScriptedControl control;
  ctx_.replication = &control;

  control.result.detail = "continue";
  auto follow = HandleReplicationFollow(ctx_, "db1", "7000", false);
  ASSERT_TRUE(follow.has_value()) << follow.error().message();
  EXPECT_EQ(*follow, "OK REPLICATION_FOLLOWING source=db1:7000 sync=continue\r\n");
  const auto follow_http = HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":7000})");
  EXPECT_EQ(follow_http.status, 200);
  EXPECT_EQ(follow_http.body,
            (json{{"status", "ok"}, {"source", {{"host", "db1"}, {"port", 7000}}}, {"sync", "continue"}}));

  control.result = {};
  control.result.detail = "00112233445566778899aabbccddeeff";
  control.result.sequence = 12;
  auto promote = HandleReplicationPromote(ctx_, false);
  ASSERT_TRUE(promote.has_value()) << promote.error().message();
  EXPECT_EQ(*promote,
            "OK REPLICATION_PROMOTED replication_history_id=00112233445566778899aabbccddeeff first_sequence=12\r\n");
  const auto promote_http = HandleReplicationPromoteHttp(ctx_, "");
  EXPECT_EQ(promote_http.status, 200);
  EXPECT_EQ(
      promote_http.body,
      (json{{"status", "ok"}, {"replication_history_id", "00112233445566778899aabbccddeeff"}, {"first_sequence", 12}}));

  for (const bool blocked : {false, true}) {
    SCOPED_TRACE(blocked);
    control.result = {};
    control.result.sequence = 40;
    control.result.follow_version_blocked = blocked;
    const std::string flag = blocked ? "true" : "false";
    auto handover = HandleReplicationHandover(ctx_, "db2", "7001", "5000");
    ASSERT_TRUE(handover.has_value()) << handover.error().message();
    EXPECT_EQ(*handover,
              "OK REPLICATION_HANDED_OVER final_sequence=40 primary=db2:7001 follow_blocked=" + flag + "\r\n");
    const auto handover_http = HandleReplicationHandoverHttp(ctx_, R"({"host":"db2","port":7001,"timeout_ms":5000})");
    EXPECT_EQ(handover_http.status, 200);
    EXPECT_EQ(handover_http.body, (json{{"status", "ok"},
                                        {"final_sequence", 40},
                                        {"primary", {{"host", "db2"}, {"port", 7001}}},
                                        {"follow_blocked", blocked}}));
  }
}

TEST_F(ReplicationControlShape, StandaloneStatusSucceeds) {
  ASSERT_EQ(ctx_.replication, nullptr);

  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_EQ(status->rfind("OK REPLICATION_STATUS\n\n# Replication\nrole: primary\n", 0), 0U) << *status;
  EXPECT_NE(status->find("\nreplication_link_state: none\n"), std::string::npos) << *status;
  EXPECT_NE(status->find("\nreplication_handover_state: none\n"), std::string::npos) << *status;
  EXPECT_EQ(status->find("\nreplica0:"), std::string::npos) << *status;
  EXPECT_EQ(status->substr(status->size() - 5), "END\r\n");

  const auto http = HandleReplicationStatusHttp(ctx_);
  EXPECT_EQ(http.status, 200);
  EXPECT_EQ(http.body["role"], "primary");
  EXPECT_EQ(http.body["replication_link_state"], "none");
  ASSERT_TRUE(http.body.contains("replicas"));
  EXPECT_EQ(http.body["replicas"], json::array());
}

TEST_F(ReplicationControlShape, StandaloneHttpStatusEqualsInfoReplication) {
  stats_.replication_records_skipped = 4;
  stats_.replication_connections_refused_limit = 6;
  stats_.replication_connections_refused_acl = 7;
  stats_.replication_handshakes_refused = 8;
  // GET /info puts ReplicationStatusJson(GatherReplicationStatus(ctx)) under "replication"; http_info_parity_test
  // compares that member with INFO on a running HttpServer.
  const auto http = HandleReplicationStatusHttp(ctx_);
  EXPECT_EQ(http.body["status"], "ok");
  json without_envelope = http.body;
  without_envelope.erase("status");
  EXPECT_EQ(without_envelope, ReplicationStatusJson(GatherReplicationStatus(ctx_)));
  EXPECT_EQ(http.body["replication_records_skipped"], 4);
  EXPECT_EQ(http.body["replication_connections_refused_limit"], 6);
  EXPECT_EQ(http.body["replication_connections_refused_acl"], 7);
  EXPECT_EQ(http.body["replication_handshakes_refused"], 8);
}

TEST_F(ReplicationControlShape, StandaloneRoleChangesStayConflict) {
  ASSERT_EQ(ctx_.replication, nullptr);

  const auto follow = HandleReplicationFollow(ctx_, "db1", "7000", false);
  const auto promote = HandleReplicationPromote(ctx_, false);
  const auto handover = HandleReplicationHandover(ctx_, "db1", "7000", "1000");
  for (const auto* reply : {&follow, &promote, &handover}) {
    ASSERT_FALSE(reply->has_value());
    EXPECT_EQ((*reply).error().code(), utils::ErrorCode::kReplicationRoleConflict);
    EXPECT_EQ((*reply).error().message(), kNotEnabledText);
  }

  const ReplicationHttpReply replies[] = {
      HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":7000})"),
      HandleReplicationPromoteHttp(ctx_, ""),
      HandleReplicationHandoverHttp(ctx_, R"({"host":"db1","port":7000,"timeout_ms":1000})"),
  };
  for (const auto& reply : replies) {
    EXPECT_EQ(reply.status, 409);
    EXPECT_EQ(reply.body, (json{{"error", kNotEnabledText}, {"code", "CONFLICT"}}));
  }
}

TEST_F(ReplicationControlShape, ConfigMismatchIsAJsonBooleanAndZeroOrOneInText) {
  StatusControl control;
  control.status = BusyReplicaStatus();
  ctx_.replication = &control;

  const auto http = HandleReplicationStatusHttp(ctx_);
  ASSERT_TRUE(http.body["replication_config_mismatch"].is_boolean());
  EXPECT_EQ(http.body["replication_config_mismatch"], true);
  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_NE(status->find("\nreplication_config_mismatch: 1\n"), std::string::npos) << *status;

  control.status.replication_config_mismatch = 0;
  EXPECT_EQ(HandleReplicationStatusHttp(ctx_).body["replication_config_mismatch"], false);
}

TEST_F(ReplicationControlShape, ReplicaLineIsKeyColonSpaceValue) {
  auto status = BusyReplicaStatus();
  status.replicas.push_back({"10.0.0.3:7002", "syncing", 0, 42, 900});

  std::istringstream lines(FormatReplicationSection(status));
  std::string line;
  std::vector<std::string> replica_lines;
  while (std::getline(lines, line)) {
    if (line.rfind("replica", 0) == 0 && line.rfind("replication_", 0) != 0) {
      replica_lines.push_back(line);
    }
  }
  ASSERT_EQ(replica_lines.size(), 2U);
  const std::string expected_values[] = {
      "addr=10.0.0.2:7001,state=streaming,acked_sequence=40,lag_records=2,lag_ms=9",
      "addr=10.0.0.3:7002,state=syncing,acked_sequence=0,lag_records=42,lag_ms=900",
  };
  for (size_t i = 0; i < replica_lines.size(); ++i) {
    const auto sep = replica_lines[i].find(": ");
    ASSERT_NE(sep, std::string::npos) << replica_lines[i];
    EXPECT_EQ(replica_lines[i].substr(0, sep), "replica" + std::to_string(i));
    EXPECT_EQ(replica_lines[i].substr(sep + 2), expected_values[i]);
  }
}

TEST_F(ReplicationControlShape, OnlyStatusWordIsMultiLine) {
  EXPECT_TRUE(utils::IsMultiLineReplyHeader("OK REPLICATION_STATUS"));
  for (const char* header : {"OK REPLICATION_FOLLOWING source=a:1 sync=continue",
                             "OK REPLICATION_PROMOTED replication_history_id=ab first_sequence=1",
                             "OK REPLICATION_HANDED_OVER final_sequence=1 primary=a:1 follow_blocked=false"}) {
    SCOPED_TRACE(header);
    EXPECT_FALSE(utils::IsMultiLineReplyHeader(header));
  }
}

TEST_F(ReplicationControlShape, StatusBodyEqualsInfoReplicationSection) {
  StatusControl control;
  control.status = BusyReplicaStatus();
  for (replication::Control* installed :
       {static_cast<replication::Control*>(nullptr), static_cast<replication::Control*>(&control)}) {
    ctx_.replication = installed;

    auto status = HandleReplicationStatus(ctx_);
    auto info = HandleInfo(ctx_);
    ASSERT_TRUE(status.has_value()) << status.error().message();
    ASSERT_TRUE(info.has_value()) << info.error().message();

    const std::string header = "OK REPLICATION_STATUS\n\n";
    ASSERT_EQ(status->rfind(header, 0), 0U);
    const std::string status_body = status->substr(header.size());
    const auto begin = info->find("# Replication\n");
    ASSERT_NE(begin, std::string::npos);
    EXPECT_EQ(status_body, info->substr(begin));
    EXPECT_EQ(status_body.substr(status_body.size() - 5), "END\r\n");
  }
}

}  // namespace
