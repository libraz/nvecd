/**
 * @file http_info_parity_test.cpp
 * @brief HTTP /info, /metrics and /dump/status report the same figures as their TCP counterparts
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>

#include "../utils/private_directory.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/http_server.h"
#include "server/replication/control.h"
#include "server/server_types.h"
#include "storage/snapshot_fork.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

using json = nlohmann::json;
using namespace nvecd;

namespace {

class HttpInfoParityTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_ = std::make_unique<config::Config>();
    config_->vectors.index_presize_dimension = 4;
    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    handler_ctx_.event_store = event_store_.get();
    handler_ctx_.co_index = co_index_.get();
    handler_ctx_.vector_store = vector_store_.get();
    handler_ctx_.metadata_store = &metadata_store_;
    handler_ctx_.config = config_.get();
    handler_ctx_.write_serialization_gate = &write_serialization_gate_;

    server::HttpServerConfig http_config;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    http_config.allow_cidrs = {"127.0.0.0/8"};
    http_server_ = std::make_unique<server::HttpServer>(http_config, &handler_ctx_);
    auto started = http_server_->Start();
    ASSERT_TRUE(started) << started.error().message();
    client_ = std::make_unique<httplib::Client>("http://127.0.0.1:" + std::to_string(http_server_->GetPort()));
  }

  void TearDown() override {
    client_.reset();
    if (http_server_) {
      http_server_->Stop();
    }
    fork_writer_.WaitForChild();
    handler_ctx_.fork_snapshot_writer = nullptr;
    if (!snapshot_dir_.empty()) {
      std::filesystem::remove_all(snapshot_dir_);
    }
  }

  /// Attach a fork writer and a scratch directory for snapshot files.
  void AttachForkWriter() {
    snapshot_dir_ = std::filesystem::temp_directory_path() / ("nvecd_http_parity_" + std::to_string(::getpid()));
    std::filesystem::remove_all(snapshot_dir_);
    nvecd::test::CreatePrivateDirectories(snapshot_dir_);
    handler_ctx_.fork_snapshot_writer = &fork_writer_;
  }

  /// "key: value" fields of the TCP DUMP STATUS block, without the status line and END.
  static std::map<std::string, std::string> TcpStatusFields(const std::string& block) {
    std::map<std::string, std::string> fields;
    std::istringstream lines(block);
    std::string line;
    while (std::getline(lines, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const auto sep = line.find(": ");
      if (sep != std::string::npos) {
        fields[line.substr(0, sep)] = line.substr(sep + 2);
      }
    }
    return fields;
  }

  /// Read DUMP STATUS over both surfaces and require the same keys, each HTTP value typed by
  /// DumpBlockToJson and reading back as the TCP text. Returns the TCP field map; the HTTP
  /// object is left in last_snapshot_.
  std::map<std::string, std::string> ExpectDumpStatusParity() {
    auto tcp = server::handlers::HandleDumpStatus(handler_ctx_);
    EXPECT_TRUE(tcp.has_value());
    auto http = client_->Get("/dump/status");
    EXPECT_TRUE(http);
    if (!tcp || !http) {
      return {};
    }
    EXPECT_EQ(http->status, 200);
    const auto body = json::parse(http->body);
    EXPECT_EQ(body["status"], "ok");
    EXPECT_FALSE(body.contains("data"));
    const auto fields = TcpStatusFields(*tcp);
    last_snapshot_ = body["snapshot"];
    EXPECT_EQ(last_snapshot_, server::DumpBlockToJson(*tcp));
    EXPECT_EQ(last_snapshot_.size(), fields.size());
    for (const auto& [key, text] : fields) {
      if (!last_snapshot_.contains(key)) {
        ADD_FAILURE() << "HTTP snapshot lacks " << key;
        continue;
      }
      const json& value = last_snapshot_[key];
      EXPECT_EQ(value.is_string() ? value.get<std::string>() : value.dump(), text) << key;
    }
    return fields;
  }

  /// Value of "<key>: " in a TCP INFO block.
  static std::string InfoField(const std::string& info, const std::string& key) {
    std::istringstream lines(info);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.rfind(key + ": ", 0) == 0) {
        return line.substr(key.size() + 2);
      }
    }
    return {};
  }

  /// "key: value" lines of the INFO section headed @p header; a "replicaN: ..." line is keyed "replicaN".
  static std::map<std::string, std::string> InfoSection(const std::string& info, const std::string& header) {
    std::map<std::string, std::string> fields;
    std::istringstream lines(info);
    std::string line;
    bool inside = false;
    while (std::getline(lines, line)) {
      if (line.rfind("# ", 0) == 0) {
        inside = line == header;
        continue;
      }
      if (!inside) {
        continue;
      }
      const auto sep = line.find(": ");
      if (sep != std::string::npos) {
        fields[line.substr(0, sep)] = line.substr(sep + 2);
      }
    }
    return fields;
  }

  /// Unlabelled "name value" samples of a /metrics body.
  static std::map<std::string, std::string> MetricSamples(const std::string& body) {
    std::map<std::string, std::string> samples;
    std::istringstream lines(body);
    std::string line;
    while (std::getline(lines, line)) {
      const auto sep = line.find(' ');
      if (line.empty() || line[0] == '#' || sep == std::string::npos || line.find('{') < sep) {
        continue;
      }
      samples[line.substr(0, sep)] = line.substr(sep + 1);
    }
    return samples;
  }

  /// A JSON scalar as INFO prints it; booleans are 0/1 in text.
  static std::string AsInfoText(const json& value) {
    if (value.is_boolean()) {
      return value.get<bool>() ? "1" : "0";
    }
    return value.is_string() ? value.get<std::string>() : value.dump();
  }

  /// True when the JSON scalar and the INFO text carry the same figure; numbers compare as numbers
  /// because the text may be fixed-point.
  static bool SameFigure(const json& value, const std::string& text) {
    if (value.is_number()) {
      return std::abs(value.get<double>() - std::stod(text)) <= 5e-5;
    }
    return AsInfoText(value) == text;
  }

  /// Read TCP INFO, /info and /metrics and require the Replication and Memory figures to agree key by key.
  /// Returns INFO's Replication fields for state-specific assertions.
  std::map<std::string, std::string> ExpectReplicationParity() {
    auto tcp = server::handlers::HandleInfo(handler_ctx_);
    EXPECT_TRUE(tcp.has_value());
    auto info = client_->Get("/info");
    auto metrics = client_->Get("/metrics");
    EXPECT_TRUE(info);
    EXPECT_TRUE(metrics);
    if (!tcp || !info || !metrics) {
      return {};
    }
    const auto replication = InfoSection(*tcp, "# Replication");
    const auto memory = InfoSection(*tcp, "# Memory");
    const auto body = json::parse(info->body);
    const auto samples = MetricSamples(metrics->body);

    // TCP INFO and /info: the same keys with the same values, replicas included.
    const auto& http_replication = body["replication"];
    std::map<std::string, std::string> http_fields;
    for (const auto& [key, value] : http_replication.items()) {
      if (key != "replicas") {
        http_fields[key] = AsInfoText(value);
      }
    }
    for (size_t i = 0; i < http_replication["replicas"].size(); ++i) {
      const auto& replica = http_replication["replicas"][i];
      http_fields["replica" + std::to_string(i)] =
          "addr=" + AsInfoText(replica["addr"]) + ",state=" + AsInfoText(replica["state"]) +
          ",acked_sequence=" + AsInfoText(replica["acked_sequence"]) +
          ",lag_records=" + AsInfoText(replica["lag_records"]) + ",lag_ms=" + AsInfoText(replica["lag_ms"]);
    }
    EXPECT_EQ(http_fields, replication);

    // TCP INFO and /metrics: every replication series derives from an INFO field.
    const auto field = [&](const std::string& key) {
      const auto found = replication.find(key);
      EXPECT_NE(found, replication.end()) << key;
      return found == replication.end() ? std::string() : found->second;
    };
    const std::map<std::string, std::string> expected_series = {
        {"nvecd_replication_role", field("role") == "replica" ? "0" : "1"},
        {"nvecd_wal_sequence", field("wal_sequence")},
        {"nvecd_wal_durable_sequence", field("wal_durable_sequence")},
        {"nvecd_replication_applied_sequence", field("replication_applied_sequence")},
        {"nvecd_replication_lag_records", field("replication_lag_records")},
        {"nvecd_replication_replicas", field("replication_replicas")},
        {"nvecd_replication_link_up", field("replication_link_state") == "streaming" ? "1" : "0"},
        {"nvecd_replication_config_mismatch", field("replication_config_mismatch")},
        {"nvecd_replication_records_skipped_total", field("replication_records_skipped")},
        {"nvecd_replication_full_syncs_total", field("replication_full_syncs")},
        {"nvecd_replication_connections_refused_limit_total", field("replication_connections_refused_limit")},
        {"nvecd_replication_connections_refused_acl_total", field("replication_connections_refused_acl")},
        {"nvecd_replication_handshakes_refused_total", field("replication_handshakes_refused")},
        {"nvecd_replication_handover_unresolved", field("replication_handover_state") == "unresolved" ? "1" : "0"},
    };
    for (const auto& [name, value] : expected_series) {
      const auto sample = samples.find(name);
      EXPECT_NE(sample, samples.end()) << name;
      if (sample != samples.end()) {
        EXPECT_EQ(sample->second, value) << name;
      }
    }
    const auto lag = samples.find("nvecd_replication_lag_seconds");
    EXPECT_NE(lag, samples.end());
    if (lag != samples.end()) {
      EXPECT_NEAR(std::stod(lag->second), std::stod(field("replication_lag_ms")) / 1000.0, 1e-9);
    }
    EXPECT_EQ(samples.count("nvecd_replication_lag_ms"), 0U);

    // Memory limit and ANN figures: the same value on all three surfaces.
    for (const std::string key : {"ann_index_bytes", "ann_stash_bytes", "memory_limit_bytes", "memory_limited"}) {
      SCOPED_TRACE(key);
      const auto tcp_value = memory.find(key);
      const auto sample = samples.find("nvecd_" + key);
      EXPECT_NE(tcp_value, memory.end());
      EXPECT_TRUE(body["memory"].contains(key));
      EXPECT_NE(sample, samples.end());
      if (tcp_value == memory.end() || !body["memory"].contains(key) || sample == samples.end()) {
        continue;
      }
      EXPECT_EQ(AsInfoText(body["memory"][key]), tcp_value->second);
      EXPECT_EQ(sample->second, tcp_value->second);
    }
    return replication;
  }

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  vectors::MetadataStore metadata_store_;
  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_serialization_gate_;
  server::HandlerContext handler_ctx_{nullptr, nullptr, nullptr,  nullptr,    nullptr, nullptr, nullptr,
                                      stats_,  nullptr, loading_, read_only_, "",      "",      ""};
  storage::ForkSnapshotWriter fork_writer_;
  json last_snapshot_;
  std::filesystem::path snapshot_dir_;
  std::unique_ptr<server::HttpServer> http_server_;
  std::unique_ptr<httplib::Client> client_;
};

TEST_F(HttpInfoParityTest, UsedMemoryBytesIsTheStoreTotalOnBothSurfaces) {
  ASSERT_TRUE(vector_store_->SetVector("a", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("b", {0.0F, 1.0F, 0.0F, 0.0F}).has_value());
  // Three metadata items against two vectors, so a row reading the wrong store shows.
  metadata_store_.Set("a", {{"category", std::string("tools")}});
  metadata_store_.Set("b", {{"category", std::string("seals")}});
  metadata_store_.Set("c", {});

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  ASSERT_EQ(http->status, 200);

  const auto body = json::parse(http->body);
  const auto& memory = body["memory"];
  EXPECT_EQ(std::to_string(memory["used_memory_bytes"].get<uint64_t>()), InfoField(*tcp, "used_memory_bytes"));
  EXPECT_EQ(memory["used_memory_bytes"].get<uint64_t>(),
            memory["events_bytes"].get<uint64_t>() + memory["vectors_bytes"].get<uint64_t>() +
                memory["cooccurrence_bytes"].get<uint64_t>() + memory["metadata_bytes"].get<uint64_t>());
  EXPECT_GT(memory["metadata_bytes"].get<uint64_t>(), 0U);
  EXPECT_EQ(std::to_string(memory["metadata_bytes"].get<uint64_t>()), InfoField(*tcp, "metadata_bytes"));
  EXPECT_EQ(body["data"]["metadata_items"], 3U);
  EXPECT_EQ(InfoField(*tcp, "metadata_items"), "3");
  EXPECT_EQ(memory["vector_matrix_bytes"], 2U * 4U * sizeof(float));
  EXPECT_EQ(InfoField(*tcp, "vector_matrix_bytes"), "32");
  EXPECT_EQ(memory["used_memory_human"].get<std::string>(), InfoField(*tcp, "used_memory_human"));
  for (const char* removed : {"used_memory_stores_bytes", "peak_memory_bytes", "peak_memory_human", "process_rss",
                              "used_memory_events", "used_memory_vectors", "used_memory_co_occurrence"}) {
    EXPECT_FALSE(memory.contains(removed)) << removed;
  }

  auto metrics = client_->Get("/metrics");
  ASSERT_TRUE(metrics);
  const auto samples = MetricSamples(metrics->body);
  ASSERT_TRUE(samples.count("nvecd_memory_bytes"));
  EXPECT_EQ(samples.at("nvecd_memory_bytes"), InfoField(*tcp, "used_memory_bytes"));
}

TEST_F(HttpInfoParityTest, InfoSectionsHoldTheRowsTcpInfoPrintsUnderTheSameHeading) {
  ASSERT_TRUE(vector_store_->SetVector("a", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
  json event = {{"ctx", "c"}, {"type", "ADD"}, {"id", "a"}, {"score", 1}};
  ASSERT_EQ(client_->Post("/event", event.dump(), "application/json")->status, 200);

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  ASSERT_EQ(http->status, 200);
  const auto body = json::parse(http->body);

  // Figures that move between the two reads or depend on the host.
  const std::set<std::string> volatile_keys = {"uptime_seconds",
                                               "total_commands_processed",
                                               "failed_commands",
                                               "http_connections_received",
                                               "http_active_connections",
                                               "busy_workers",
                                               "queued_connections",
                                               "http_busy_workers",
                                               "memory_health",
                                               "process_rss_bytes",
                                               "process_rss_human",
                                               "process_rss_peak_bytes",
                                               "process_rss_peak_human",
                                               "total_system_memory_bytes",
                                               "total_system_memory_human",
                                               "available_system_memory_bytes",
                                               "available_system_memory_human",
                                               "system_memory_usage_ratio"};
  std::set<std::string> sections;
  for (const char* name : {"Server", "Stats", "Memory", "Cache", "Data", "Maintenance", "Replication"}) {
    SCOPED_TRACE(name);
    std::string lower = name;
    lower[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(lower[0])));
    auto rows = InfoSection(*tcp, std::string("# ") + name);
    ASSERT_FALSE(rows.empty());
    ASSERT_TRUE(body.contains(lower));
    const json& section = body[lower];
    for (auto it = rows.begin(); it != rows.end();) {
      it = it->first.rfind("replica", 0) == 0 && it->first.rfind("replication_", 0) != 0 ? rows.erase(it)
                                                                                         : std::next(it);
    }
    std::set<std::string> json_keys;
    for (const auto& [key, value] : section.items()) {
      if (key != "replicas") {
        json_keys.insert(key);
      }
    }
    std::set<std::string> tcp_keys;
    for (const auto& [key, text] : rows) {
      tcp_keys.insert(key);
    }
    EXPECT_EQ(json_keys, tcp_keys);
    for (const auto& [key, text] : rows) {
      if (volatile_keys.count(key) == 0 && section.contains(key)) {
        EXPECT_TRUE(SameFigure(section[key], text)) << key << ": " << section[key].dump() << " vs " << text;
      }
    }
    sections.insert(lower);
  }
  std::set<std::string> top_level;
  for (const auto& [key, value] : body.items()) {
    top_level.insert(key);
  }
  sections.insert("commandstats");
  EXPECT_EQ(top_level, sections);
}

TEST_F(HttpInfoParityTest, InfoHasTypedBooleansAndNoCacheMeansZeroRows) {
  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  const auto body = json::parse(http->body);
  EXPECT_TRUE(body["cache"]["cache_enabled"].is_boolean());
  EXPECT_FALSE(body["cache"]["cache_enabled"].get<bool>());
  EXPECT_EQ(body["cache"]["cache_entries"], 0);
  EXPECT_EQ(body["cache"]["total_queries"], 0);
  EXPECT_TRUE(body["memory"]["memory_limited"].is_boolean());
  EXPECT_TRUE(body["replication"]["replication_config_mismatch"].is_boolean());

  auto metrics = client_->Get("/metrics");
  ASSERT_TRUE(metrics);
  const auto samples = MetricSamples(metrics->body);
  for (const char* name : {"nvecd_cache_entries", "nvecd_cache_queries_total", "nvecd_cache_hit_ratio", "nvecd_vectors",
                           "nvecd_contexts"}) {
    ASSERT_TRUE(samples.count(name)) << name;
    EXPECT_EQ(samples.at(name), "0") << name;
  }
}

TEST_F(HttpInfoParityTest, InfoReportsWalReplayGapAndCommandStats) {
  stats_.wal_replay_records_skipped.store(3);
  json event = {{"ctx", "c"}, {"type", "ADD"}, {"id", "x"}, {"score", 1}};
  ASSERT_EQ(client_->Post("/event", event.dump(), "application/json")->status, 200);
  ASSERT_EQ(client_->Post("/vecset", "{bad", "application/json")->status, 400);

  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  const auto body = json::parse(http->body);
  EXPECT_EQ(body["stats"]["wal_replay_records_skipped"], 3);
  EXPECT_FALSE(body.contains("wal_replay_records_skipped"));
  EXPECT_EQ(body["commandstats"]["event"]["calls"], 1);
  EXPECT_EQ(body["commandstats"]["event"]["failed"], 0);
  EXPECT_EQ(body["commandstats"]["vecset"]["calls"], 1);
  EXPECT_EQ(body["commandstats"]["vecset"]["failed"], 1);

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  EXPECT_EQ(InfoField(*tcp, "cmdstat_vecset"), "calls=1,failed=1");
  EXPECT_EQ(InfoField(*tcp, "wal_replay_records_skipped"), "3");
}

TEST_F(HttpInfoParityTest, RecTopItemdelAndEventsBatchAreCountedUnderTheirOwnGroups) {
  ASSERT_EQ(client_->Post("/itemdel", R"({"id":"gone"})", "application/json")->status, 200);
  ASSERT_TRUE(client_->Post("/rec", R"({"ctx":"c"})", "application/json"));
  ASSERT_TRUE(client_->Post("/top", R"({})", "application/json"));
  ASSERT_EQ(client_->Post("/top", R"({"min_score":1})", "application/json")->status, 400);
  const json batch = {{"events",
                       {{{"ctx", "c"}, {"id", "a"}, {"type", "ADD"}, {"score", 1}},
                        {{"ctx", "c"}, {"id", "b"}, {"type", "ADD"}, {"score", 101}}}}};
  ASSERT_EQ(client_->Post("/events", batch.dump(), "application/json")->status, 200);

  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  const auto body = json::parse(http->body);
  EXPECT_EQ(body["commandstats"]["itemdel"]["calls"], 1);
  EXPECT_EQ(body["commandstats"]["itemdel"]["failed"], 0);
  EXPECT_EQ(body["commandstats"]["rec"]["calls"], 1);
  EXPECT_EQ(body["commandstats"]["top"]["calls"], 2);
  EXPECT_EQ(body["commandstats"]["top"]["failed"], 2);
  EXPECT_EQ(body["commandstats"]["event"]["calls"], 2);
  EXPECT_EQ(body["commandstats"]["event"]["failed"], 1);

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  EXPECT_EQ(InfoField(*tcp, "cmdstat_itemdel"), "calls=1,failed=0");
  EXPECT_EQ(InfoField(*tcp, "cmdstat_top"), "calls=2,failed=2");
  EXPECT_EQ(InfoField(*tcp, "cmdstat_event"), "calls=2,failed=1");
}

TEST_F(HttpInfoParityTest, MetricsHaveOnlyLabelledCommandSeriesThatSumToTheTotal) {
  json event = {{"ctx", "c"}, {"type", "ADD"}, {"id", "x"}, {"score", 1}};
  ASSERT_EQ(client_->Post("/event", event.dump(), "application/json")->status, 200);
  ASSERT_EQ(client_->Post("/vecset", "{bad", "application/json")->status, 400);

  auto res = client_->Get("/metrics");
  ASSERT_TRUE(res);

  uint64_t calls = 0;
  uint64_t failed = 0;
  std::istringstream lines(res->body);
  std::string line;
  while (std::getline(lines, line)) {
    EXPECT_NE(line.rfind("nvecd_commands_total ", 0), 0U) << "unlabelled series double counts: " << line;
    EXPECT_NE(line.rfind("nvecd_commands_failed_total ", 0), 0U) << line;
    if (line.rfind("nvecd_commands_total{command=\"", 0) == 0) {
      calls += std::stoull(line.substr(line.rfind(' ') + 1));
    } else if (line.rfind("nvecd_commands_failed_total{command=\"", 0) == 0) {
      failed += std::stoull(line.substr(line.rfind(' ') + 1));
    }
  }
  EXPECT_EQ(calls, stats_.total_commands.load());
  EXPECT_EQ(failed, stats_.failed_commands.load());
  EXPECT_EQ(failed, 1U);
  EXPECT_NE(res->body.find("nvecd_commands_failed_total{command=\"vecset\"} 1"), std::string::npos);
}

TEST_F(HttpInfoParityTest, DeletedItemCountersMatchTcpInfo) {
  ASSERT_TRUE(event_store_->DeleteItem("gone").newly_deleted);
  ASSERT_TRUE(event_store_->DeleteItem("also_gone").newly_deleted);
  for (const char* ctx : {"c1", "c2", "c3"}) {
    json event = {{"ctx", ctx}, {"type", "ADD"}, {"id", "gone"}, {"score", 1}};
    ASSERT_EQ(client_->Post("/event", event.dump(), "application/json")->status, 200);
  }

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  EXPECT_EQ(InfoField(*tcp, "deleted_items"), "2");
  EXPECT_EQ(InfoField(*tcp, "deleted_item_events_dropped"), "3");

  auto http = client_->Get("/info");
  ASSERT_TRUE(http);
  ASSERT_EQ(http->status, 200);
  const auto body = json::parse(http->body);
  EXPECT_EQ(std::to_string(body["data"]["deleted_items"].get<uint64_t>()), InfoField(*tcp, "deleted_items"));
  EXPECT_EQ(std::to_string(body["data"]["deleted_item_events_dropped"].get<uint64_t>()),
            InfoField(*tcp, "deleted_item_events_dropped"));

  auto metrics = client_->Get("/metrics");
  ASSERT_TRUE(metrics);
  EXPECT_NE(metrics->body.find("\nnvecd_deleted_items 2\n"), std::string::npos) << metrics->body;
  EXPECT_NE(metrics->body.find("\nnvecd_deleted_item_events_dropped_total 3\n"), std::string::npos) << metrics->body;
}

TEST_F(HttpInfoParityTest, DumpStatusIdleUsesTheTcpFieldsAndSpelling) {
  auto tcp = server::handlers::HandleDumpStatus(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  EXPECT_NE(tcp->find("status: idle"), std::string::npos);

  const auto fields = ExpectDumpStatusParity();
  EXPECT_EQ(fields, (std::map<std::string, std::string>{{"status", "idle"}}));

  // A writer that has not run reports the same block.
  AttachForkWriter();
  EXPECT_EQ(ExpectDumpStatusParity(), fields);
}

TEST_F(HttpInfoParityTest, DumpStatusCompletedUsesTheTcpFieldsAndSpelling) {
  AttachForkWriter();
  const std::string path = (snapshot_dir_ / "parity.nvec").string();
  ASSERT_TRUE(server::handlers::StartForkSnapshot(handler_ctx_, path).has_value());
  fork_writer_.WaitForChild(10000);

  const auto fields = ExpectDumpStatusParity();
  EXPECT_EQ(fields.at("status"), "completed");
  EXPECT_EQ(fields.at("filepath"), path);
  std::set<std::string> keys;
  for (const auto& [key, value] : fields) {
    keys.insert(key);
  }
  EXPECT_EQ(keys, (std::set<std::string>{"status", "filepath", "start_time", "end_time", "file_size"}));
  for (const char* key : {"start_time", "end_time", "file_size"}) {
    EXPECT_TRUE(last_snapshot_[key].is_number_unsigned()) << key;
  }
  EXPECT_TRUE(last_snapshot_["filepath"].is_string());
  EXPECT_GT(std::stoull(fields.at("file_size")), 0U);
  EXPECT_EQ(std::stoull(fields.at("file_size")), std::filesystem::file_size(path));
}

TEST_F(HttpInfoParityTest, MaintenanceFiguresMatchAcrossSurfaces) {
  // A store with a one-context cap and a two-state list makes every eviction counter move.
  config::Config capped;
  capped.events.max_contexts = 1;
  capped.events.context_buffer_size = 2;
  events::EventStore capped_store(capped.events);
  handler_ctx_.event_store = &capped_store;
  const struct Restore {
    server::HandlerContext& ctx;
    events::EventStore* original;
    ~Restore() { ctx.event_store = original; }
  } restore{handler_ctx_, event_store_.get()};
  for (const char* id : {"x", "y", "z"}) {
    json event = {{"ctx", "a"}, {"type", "ADD"}, {"id", id}, {"score", 5}};
    ASSERT_EQ(client_->Post("/event", event.dump(), "application/json")->status, 200);
  }
  json other = {{"ctx", "b"}, {"type", "ADD"}, {"id", "x"}, {"score", 5}};
  ASSERT_EQ(client_->Post("/event", other.dump(), "application/json")->status, 200);
  constexpr uint64_t kDecayTime = 1700000000;
  co_index_->ApplyDecay(0.5, kDecayTime);
  handler_ctx_.snapshot_last_size_bytes.store(4096);
  handler_ctx_.snapshot_last_duration_ms.store(1500);

  const auto figures = server::handlers::GatherMaintenanceFigures(handler_ctx_);
  EXPECT_EQ(figures.decay_runs, 1U);
  EXPECT_EQ(figures.decay_last_time, kDecayTime);
  EXPECT_EQ(figures.contexts_evicted, 1U);
  EXPECT_EQ(figures.context_states_evicted, 1U);
  EXPECT_GT(figures.co_pairs, 0U);
  EXPECT_EQ(figures.snapshot_last_size_bytes, 4096U);
  EXPECT_EQ(figures.snapshot_last_duration_ms, 1500U);

  auto tcp = server::handlers::HandleInfo(handler_ctx_);
  ASSERT_TRUE(tcp.has_value());
  auto info = client_->Get("/info");
  ASSERT_TRUE(info);
  ASSERT_EQ(info->status, 200);
  const auto maintenance = json::parse(info->body)["maintenance"];
  auto metrics = client_->Get("/metrics");
  ASSERT_TRUE(metrics);

  const auto metric = [&](const std::string& name) {
    std::istringstream lines(metrics->body);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.rfind(name + " ", 0) == 0) {
        return std::stod(line.substr(name.size() + 1));
      }
    }
    ADD_FAILURE() << "missing series " << name;
    return -1.0;
  };

  // INFO name, /info name, /metrics series, and the factor from the INFO unit to the series unit.
  struct Figure {
    const char* info_name;
    const char* series;
    double series_per_info;
  };
  const Figure counters[] = {
      {"decay_runs", "nvecd_decay_runs_total", 1.0},
      {"decay_last_timestamp", "nvecd_decay_last_timestamp_seconds", 1.0},
      {"cooccurrence_pairs", "nvecd_cooccurrence_pairs", 1.0},
      {"cooccurrence_sweep_passes", "nvecd_cooccurrence_sweep_passes_total", 1.0},
      {"cooccurrence_sweep_removed", "nvecd_cooccurrence_sweep_removed_total", 1.0},
      {"contexts_evicted", "nvecd_contexts_evicted_total", 1.0},
      {"context_states_evicted", "nvecd_context_states_evicted_total", 1.0},
      {"snapshot_last_size_bytes", "nvecd_snapshot_last_size_bytes", 1.0},
      {"snapshot_last_duration_ms", "nvecd_snapshot_last_duration_seconds", 0.001},
      {"decay_last_duration_ms", "nvecd_decay_last_duration_seconds", 0.001},
  };
  EXPECT_EQ(maintenance.size(), std::size(counters));
  for (const auto& figure : counters) {
    SCOPED_TRACE(figure.info_name);
    const std::string text = InfoField(*tcp, figure.info_name);
    ASSERT_FALSE(text.empty());
    ASSERT_TRUE(maintenance.contains(figure.info_name));
    const double on_info = std::stod(text);
    EXPECT_DOUBLE_EQ(maintenance[figure.info_name].get<double>(), on_info);
    EXPECT_NEAR(metric(figure.series), on_info * figure.series_per_info, 1e-9);
  }
  EXPECT_EQ(InfoField(*tcp, "snapshot_last_duration_ms"), "1500");
}

TEST_F(HttpInfoParityTest, MaintenanceFiguresStartAtZero) {
  const auto figures = server::handlers::GatherMaintenanceFigures(handler_ctx_);
  EXPECT_EQ(figures.decay_runs, 0U);
  EXPECT_EQ(figures.decay_last_time, 0U);
  EXPECT_EQ(figures.co_pairs, 0U);
  EXPECT_EQ(figures.contexts_evicted, 0U);
  EXPECT_EQ(figures.snapshot_last_size_bytes, 0U);
  auto info = client_->Get("/info");
  ASSERT_TRUE(info);
  EXPECT_EQ(json::parse(info->body)["maintenance"]["decay_runs"], 0);
}

TEST_F(HttpInfoParityTest, CompletedForkSnapshotFeedsTheSnapshotFigures) {
  AttachForkWriter();
  const std::string path = (snapshot_dir_ / "figures.nvec").string();
  ASSERT_TRUE(server::handlers::StartForkSnapshot(handler_ctx_, path).has_value());
  fork_writer_.WaitForChild(10000);
  ASSERT_EQ(fork_writer_.GetStatus().status, storage::SnapshotStatus::kCompleted);

  const auto figures = server::handlers::GatherMaintenanceFigures(handler_ctx_);
  EXPECT_GT(figures.snapshot_last_size_bytes, 0U);
  EXPECT_EQ(figures.snapshot_last_size_bytes, std::filesystem::file_size(path));
  EXPECT_EQ(figures.snapshot_last_duration_ms, fork_writer_.GetStatus().duration_ms);
}

TEST_F(HttpInfoParityTest, DumpStatusFailedUsesTheTcpFieldsAndSpelling) {
  AttachForkWriter();
  const std::string path = (snapshot_dir_ / "missing_dir" / "parity.nvec").string();
  ASSERT_TRUE(server::handlers::StartForkSnapshot(handler_ctx_, path).has_value());
  fork_writer_.WaitForChild(10000);

  const auto fields = ExpectDumpStatusParity();
  EXPECT_EQ(fields.at("status"), "failed");
  EXPECT_EQ(fields.at("filepath"), path);
  EXPECT_FALSE(fields.at("error").empty());
  std::set<std::string> keys;
  for (const auto& [key, value] : fields) {
    keys.insert(key);
  }
  EXPECT_EQ(keys, (std::set<std::string>{"status", "filepath", "start_time", "end_time", "error"}));
  for (const char* key : {"start_time", "end_time"}) {
    EXPECT_TRUE(last_snapshot_[key].is_number_unsigned()) << key;
  }
  EXPECT_TRUE(last_snapshot_["error"].is_string());
}

/// Control that answers GetStatus with a preset status and accepts nothing else.
class StatusControl : public server::replication::Control {
 public:
  server::replication::ReplicationStatus GetStatus() const override { return status; }
  server::replication::ControlResult Follow(const std::string& /*host*/, uint16_t /*port*/, bool /*discard*/) override {
    return {};
  }
  server::replication::ControlResult Promote(bool /*force*/) override { return {}; }
  server::replication::ControlResult Handover(const std::string& /*host*/, uint16_t /*port*/,
                                              uint32_t /*timeout_ms*/) override {
    return {};
  }
  utils::Expected<void, utils::Error> OnDatasetReplaced() override { return {}; }

  server::replication::ReplicationStatus status;
};

TEST_F(HttpInfoParityTest, ReplicationAndMemoryFiguresAgreeOnAnUnconfiguredNode) {
  stats_.replication_records_skipped.store(2);
  stats_.replication_connections_refused_limit.store(6);
  stats_.replication_connections_refused_acl.store(7);
  stats_.replication_handshakes_refused.store(8);
  const auto fields = ExpectReplicationParity();
  EXPECT_EQ(fields.at("role"), "primary");
  EXPECT_EQ(fields.at("replication_history_id"), "");
  EXPECT_EQ(fields.at("replication_link_state"), "none");
  EXPECT_EQ(fields.at("replication_handover_state"), "none");
  EXPECT_EQ(fields.at("replication_replicas"), "0");
  EXPECT_EQ(fields.at("replication_records_skipped"), "2");
  EXPECT_EQ(fields.at("replication_connections_refused_limit"), "6");
  EXPECT_EQ(fields.at("replication_connections_refused_acl"), "7");
  EXPECT_EQ(fields.at("replication_handshakes_refused"), "8");
}

TEST_F(HttpInfoParityTest, ReplicationAndMemoryFiguresAgreeOnAConfiguredNode) {
  StatusControl control;
  auto& status = control.status;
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
  handler_ctx_.replication = &control;
  config_->memory.limit_mb = 128;
  handler_ctx_.memory_limited.store(true);

  const auto fields = ExpectReplicationParity();
  handler_ctx_.replication = nullptr;
  EXPECT_EQ(fields.at("role"), "replica");
  EXPECT_EQ(fields.at("replica0"), "addr=10.0.0.2:7001,state=streaming,acked_sequence=40,lag_records=2,lag_ms=9");
}

}  // namespace
