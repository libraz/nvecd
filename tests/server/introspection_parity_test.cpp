/**
 * @file introspection_parity_test.cpp
 * @brief Every introspection surface renders the rows of kInfoFields: keys, order, types and metric names agree
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/info_fields.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/http_server.h"
#include "server/httplib_compat.h"
#include "server/replication/control.h"
#include "server/server_types.h"
#include "vectors/vector_store.h"

using json = nlohmann::json;
using namespace nvecd;
using server::handlers::InfoField;
using server::handlers::InfoSection;
using server::handlers::kInfoFields;
using server::handlers::kOnCacheStats;
using server::handlers::kOnInfo;

namespace {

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

using Rows = std::vector<std::pair<std::string, std::string>>;

constexpr InfoSection kSections[] = {InfoSection::kServer,     InfoSection::kStats, InfoSection::kMemory,
                                     InfoSection::kCache,      InfoSection::kData,  InfoSection::kMaintenance,
                                     InfoSection::kReplication};

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

/// A "replicaN: ..." line of INFO's Replication block, as opposed to a "replication_*" row.
bool IsReplicaLine(const std::string& key) {
  return key.rfind("replica", 0) == 0 && key.rfind("replication_", 0) != 0;
}

/// Every "key: value" line of @p text in order, without the trailing CR.
Rows ParseRows(const std::string& text) {
  Rows rows;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto sep = line.find(": ");
    if (sep != std::string::npos && line[0] != '#') {
      rows.emplace_back(line.substr(0, sep), line.substr(sep + 2));
    }
  }
  return rows;
}

/// The "key: value" lines of each INFO block, keyed by its heading ("Server", "Stats", ...).
std::map<std::string, Rows> InfoBlocks(const std::string& info) {
  std::map<std::string, Rows> blocks;
  std::istringstream lines(info);
  std::string line;
  std::string heading;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.rfind("# ", 0) == 0) {
      heading = line.substr(2);
      continue;
    }
    const auto sep = line.find(": ");
    if (!heading.empty() && sep != std::string::npos) {
      blocks[heading].emplace_back(line.substr(0, sep), line.substr(sep + 2));
    }
  }
  return blocks;
}

std::vector<std::string> KeysOf(const Rows& rows) {
  std::vector<std::string> keys;
  for (const auto& [key, text] : rows) {
    if (!IsReplicaLine(key)) {
      keys.push_back(key);
    }
  }
  return keys;
}

std::set<std::string> JsonKeys(const json& object) {
  std::set<std::string> keys;
  for (const auto& [key, value] : object.items()) {
    if (key != "replicas" && key != "status") {
      keys.insert(key);
    }
  }
  return keys;
}

std::string Find(const Rows& rows, const std::string& key) {
  const auto found = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.first == key; });
  return found == rows.end() ? std::string("<absent>") : found->second;
}

class IntrospectionParity : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.vectors.index_presize_dimension = 4;
    event_store_ = std::make_unique<events::EventStore>(config_.events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_.vectors);
    ctx_.event_store = event_store_.get();
    ctx_.co_index = co_index_.get();
    ctx_.vector_store = vector_store_.get();
    ctx_.config = &config_;
    ctx_.write_serialization_gate = &write_serialization_gate_;
    cache_controller_ =
        std::make_unique<cache::SimilarityCacheController>(2U * 1024U * 1024U, 0.0, 60, true, 8, true, &ctx_.cache);
    ctx_.cache_controller = cache_controller_.get();

    server::HttpServerConfig http_config;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    http_config.allow_cidrs = {"127.0.0.0/8"};
    http_server_ = std::make_unique<server::HttpServer>(http_config, &ctx_);
    auto started = http_server_->Start();
    ASSERT_TRUE(started) << started.error().message();
    client_ = std::make_unique<httplib::Client>("http://127.0.0.1:" + std::to_string(http_server_->GetPort()));

    // Non-zero figures on every surface: two vectors, one event, one cache hit and one miss.
    ASSERT_TRUE(vector_store_->SetVector("a", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
    ASSERT_TRUE(vector_store_->SetVector("b", {0.0F, 1.0F, 0.0F, 0.0F}).has_value());
    const json event = {{"ctx", "c"}, {"type", "ADD"}, {"id", "a"}, {"score", 1}};
    auto posted = client_->Post("/event", event.dump(), "application/json");
    ASSERT_TRUE(posted);
    ASSERT_EQ(posted->status, 200);
    auto& cache = cache_controller_->Cache();
    ASSERT_TRUE(cache.Insert(cache::CacheKey{1, 2}, {{"a", 1.0F}}, 1.0));
    ASSERT_TRUE(cache.Lookup(cache::CacheKey{1, 2}).has_value());
    ASSERT_FALSE(cache.Lookup(cache::CacheKey{3, 4}).has_value());

    // Distinct refusal counts, so a row that reads another reason's counter shows the wrong value.
    stats_.connections_refused_limit.store(101);                 // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.connections_refused_acl.store(102);                   // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.connections_refused_per_ip.store(103);                // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.connections_closed_response_buffer_limit.store(104);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.requests_refused_acl.store(105);                      // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.requests_refused_rate_limit.store(106);               // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.requests_refused_buffer_limit.store(107);             // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.requests_refused_busy.store(108);                     // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    stats_.requests_refused_auth.store(109);                     // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  }

  void TearDown() override {
    client_.reset();
    if (http_server_) {
      http_server_->Stop();
    }
  }

  server::handlers::IntrospectionInputs Gather() { return server::handlers::GatherIntrospectionInputs(&ctx_, stats_); }

  /// Keys of the rows shown on @p surface (and in @p section when given), in table order, skipping rows without a
  /// value.
  static std::vector<std::string> ExpectedKeys(uint8_t surface, const server::handlers::IntrospectionInputs& inputs,
                                               const InfoSection* section = nullptr) {
    std::vector<std::string> keys;
    for (const InfoField& row : kInfoFields) {
      if ((row.surfaces & surface) != 0 && (section == nullptr || row.section == *section) &&
          row.get(inputs).has_value()) {
        keys.emplace_back(row.key);
      }
    }
    return keys;
  }

  json GetJson(const std::string& path) {
    auto res = client_->Get(path);
    EXPECT_TRUE(res) << path;
    if (!res) {
      return json::object();
    }
    EXPECT_EQ(res->status, 200) << path;
    return json::parse(res->body);
  }

  std::string TcpInfo() {
    auto info = server::handlers::HandleInfo(ctx_);
    EXPECT_TRUE(info.has_value());
    return info ? *info : std::string();
  }

  std::string TcpCacheStats() {
    auto stats = server::handlers::HandleCacheStats(ctx_);
    EXPECT_TRUE(stats.has_value());
    return stats ? *stats : std::string();
  }

  /// Require every boolean row to read 0/1 in text and true/false in JSON on each surface that shows it.
  /// Returns how many boolean rows were checked.
  size_t ExpectBooleansOnEverySurface() {
    const auto inputs = Gather();
    const auto info_blocks = InfoBlocks(TcpInfo());
    const auto cache_rows = ParseRows(TcpCacheStats());
    json info_body = GetJson("/info");
    json cache_body = GetJson("/cache/stats");
    size_t checked = 0;
    for (const InfoField& row : kInfoFields) {
      const auto reading = row.get(inputs);
      if (!reading || !std::holds_alternative<bool>(*reading)) {
        continue;
      }
      SCOPED_TRACE(std::string(row.key));
      const bool expected = std::get<bool>(*reading);
      const std::string text = expected ? "1" : "0";
      ++checked;
      if ((row.surfaces & kOnInfo) != 0) {
        const std::string heading(server::handlers::InfoSectionName(row.section));
        EXPECT_TRUE(info_blocks.count(heading)) << heading;
        EXPECT_EQ(Find(info_blocks.count(heading) ? info_blocks.at(heading) : Rows{}, std::string(row.key)), text);
        const json& value = info_body[Lower(heading)][std::string(row.key)];
        EXPECT_TRUE(value.is_boolean()) << value.dump();
        EXPECT_EQ(value, expected);
      }
      if ((row.surfaces & kOnCacheStats) != 0) {
        EXPECT_EQ(Find(cache_rows, std::string(row.key)), text);
        const json& value = cache_body[std::string(row.key)];
        EXPECT_TRUE(value.is_boolean()) << value.dump();
        EXPECT_EQ(value, expected);
      }
    }
    return checked;
  }

  config::Config config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<cache::SimilarityCacheController> cache_controller_;
  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_serialization_gate_;
  server::HandlerContext ctx_{nullptr, nullptr, nullptr,  nullptr,    nullptr, nullptr, nullptr,
                              stats_,  nullptr, loading_, read_only_, "",      "",      ""};
  StatusControl control_;
  std::unique_ptr<server::HttpServer> http_server_;
  std::unique_ptr<httplib::Client> client_;
};

TEST_F(IntrospectionParity, InfoRowsAppearInTableOrderUnderTheirHeadingOnTcp) {
  const auto inputs = Gather();
  const auto blocks = InfoBlocks(TcpInfo());
  for (const InfoSection section : kSections) {
    const std::string heading(server::handlers::InfoSectionName(section));
    SCOPED_TRACE(heading);
    const auto expected = ExpectedKeys(kOnInfo, inputs, &section);
    ASSERT_FALSE(expected.empty());
    ASSERT_TRUE(blocks.count(heading));
    EXPECT_EQ(KeysOf(blocks.at(heading)), expected);
  }
}

TEST_F(IntrospectionParity, RefusalRowsReadTheirOwnCounter) {
  const std::vector<std::pair<std::string, std::string>> expected = {
      {"connections_refused_limit", "101"},     {"connections_refused_acl", "102"},
      {"connections_refused_per_ip", "103"},    {"connections_closed_response_buffer_limit", "104"},
      {"requests_refused_acl", "105"},          {"requests_refused_rate_limit", "106"},
      {"requests_refused_buffer_limit", "107"}, {"requests_refused_busy", "108"},
      {"requests_refused_auth", "109"},
  };
  const auto blocks = InfoBlocks(TcpInfo());
  const std::string heading(server::handlers::InfoSectionName(InfoSection::kStats));
  ASSERT_TRUE(blocks.count(heading));
  for (const auto& [key, value] : expected) {
    EXPECT_EQ(Find(blocks.at(heading), key), value) << key;
  }
}

TEST_F(IntrospectionParity, InfoRowsAppearUnderTheLowerCaseSectionNameInJson) {
  const auto inputs = Gather();
  json body = GetJson("/info");
  std::set<std::string> top_level;
  for (const auto& [key, value] : body.items()) {
    top_level.insert(key);
  }
  std::set<std::string> expected_top = {"commandstats"};
  for (const InfoSection section : kSections) {
    const std::string name = Lower(std::string(server::handlers::InfoSectionName(section)));
    SCOPED_TRACE(name);
    expected_top.insert(name);
    const auto expected = ExpectedKeys(kOnInfo, inputs, &section);
    ASSERT_TRUE(body.contains(name));
    EXPECT_EQ(JsonKeys(body[name]), std::set<std::string>(expected.begin(), expected.end()));
  }
  EXPECT_EQ(top_level, expected_top);
}

TEST_F(IntrospectionParity, InfoOmitsRowsMeantForCacheStatsOnly) {
  const auto blocks = InfoBlocks(TcpInfo());
  json body = GetJson("/info");
  for (const InfoField& row : kInfoFields) {
    if ((row.surfaces & kOnInfo) != 0) {
      continue;
    }
    const std::string key(row.key);
    EXPECT_EQ(Find(blocks.at("Cache"), key), "<absent>") << key;
    EXPECT_FALSE(body["cache"].contains(key)) << key;
  }
}

TEST_F(IntrospectionParity, CacheStatsRowsAppearInTableOrderOnTcp) {
  const auto inputs = Gather();
  const std::string text = TcpCacheStats();
  ASSERT_EQ(text.rfind("OK CACHE_STATS\n", 0), 0U) << text;
  ASSERT_GE(text.size(), 5U);
  EXPECT_EQ(text.substr(text.size() - 5), "END\r\n");
  const auto expected = ExpectedKeys(kOnCacheStats, inputs);
  ASSERT_FALSE(expected.empty());
  EXPECT_EQ(KeysOf(ParseRows(text)), expected);
}

TEST_F(IntrospectionParity, CacheStatsJsonHoldsTheSameKeysPlusStatus) {
  const auto inputs = Gather();
  json body = GetJson("/cache/stats");
  EXPECT_EQ(body["status"], "ok");
  const auto expected = ExpectedKeys(kOnCacheStats, inputs);
  EXPECT_EQ(JsonKeys(body), std::set<std::string>(expected.begin(), expected.end()));
}

TEST_F(IntrospectionParity, CacheStatsAndInfoAgreeOnTheRowsTheyShare) {
  const auto info = InfoBlocks(TcpInfo()).at("Cache");
  const auto stats = ParseRows(TcpCacheStats());
  size_t shared = 0;
  for (const InfoField& row : kInfoFields) {
    if ((row.surfaces & kOnInfo) == 0 || (row.surfaces & kOnCacheStats) == 0) {
      continue;
    }
    ++shared;
    EXPECT_EQ(Find(info, std::string(row.key)), Find(stats, std::string(row.key))) << row.key;
  }
  EXPECT_GT(shared, 0U);
}

TEST_F(IntrospectionParity, MetricsCarryEveryRowWithAMetricInTableOrderWithItsTypeAndHelp) {
  const auto inputs = Gather();
  auto res = client_->Get("/metrics");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  const std::string& body = res->body;

  std::set<std::string> expected_names = {"nvecd_commands_total", "nvecd_commands_failed_total"};
  // Figures the /metrics request itself moves after Gather() read them.
  const std::set<std::string> volatile_keys = {"http_connections_received", "http_active_connections", "busy_workers",
                                               "queued_connections", "http_busy_workers"};
  size_t cursor = 0;
  size_t checked = 0;
  for (const InfoField& row : kInfoFields) {
    if (row.metric.empty() || !row.get(inputs)) {
      continue;
    }
    const std::string metric(row.metric);
    SCOPED_TRACE(metric);
    const std::string type = row.kind == server::handlers::InfoKind::kCounter ? "counter" : "gauge";
    const std::string head =
        "# HELP " + metric + " " + std::string(row.help) + "\n# TYPE " + metric + " " + type + "\n" + metric + " ";
    const auto pos = body.find(head, cursor);
    ASSERT_NE(pos, std::string::npos) << head;
    cursor = pos + head.size();
    expected_names.insert(metric);
    ++checked;

    // Plain integers and booleans are the sample as it stands.
    if (row.metric_value == server::handlers::MetricValue::kSame && volatile_keys.count(std::string(row.key)) == 0) {
      const auto sample = body.substr(cursor, body.find('\n', cursor) - cursor);
      const auto reading = *row.get(inputs);
      if (const auto* number = std::get_if<uint64_t>(&reading)) {
        EXPECT_EQ(sample, std::to_string(*number));
      } else if (const auto* flag = std::get_if<bool>(&reading)) {
        EXPECT_EQ(sample, *flag ? "1" : "0");
      }
    }
  }
  EXPECT_GT(checked, 0U);

  std::set<std::string> emitted;
  std::istringstream lines(body);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.rfind("# TYPE ", 0) == 0) {
      emitted.insert(line.substr(7, line.find(' ', 7) - 7));
    }
  }
  EXPECT_EQ(emitted, expected_names);
}

TEST_F(IntrospectionParity, MetricsDropTheNamesTheTableRenamed) {
  auto res = client_->Get("/metrics");
  ASSERT_TRUE(res);
  for (const char* old_name : {"nvecd_uptime_seconds", "nvecd_vectors_total", "nvecd_contexts_total",
                               "nvecd_cache_hit_rate", "nvecd_replication_lag_ms"}) {
    EXPECT_EQ(res->body.find(std::string(old_name) + " "), std::string::npos) << old_name;
  }
}

TEST_F(IntrospectionParity, BooleansAreZeroOrOneInTextAndTrueOrFalseInJson) {
  control_.status.role = "primary";
  control_.status.replication_link_state = "none";
  control_.status.replication_handover_state = "none";
  control_.status.replication_config_mismatch = 1;
  ctx_.replication = &control_;
  ctx_.memory_limited.store(true);
  EXPECT_GE(ExpectBooleansOnEverySurface(), 4U);

  control_.status.replication_config_mismatch = 0;
  ctx_.memory_limited.store(false);
  ASSERT_TRUE(cache_controller_->SetEnabled(false).has_value());
  EXPECT_GE(ExpectBooleansOnEverySurface(), 4U);
  ctx_.replication = nullptr;
}

TEST_F(IntrospectionParity, ReplicationConfigMismatchIsAJsonBooleanAndInfoReplicationEqualsReplicationStatus) {
  auto& status = control_.status;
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
  ctx_.replication = &control_;

  json info = GetJson("/info");
  json replication_status = GetJson("/replication/status");
  ASSERT_TRUE(info["replication"]["replication_config_mismatch"].is_boolean());
  EXPECT_EQ(info["replication"]["replication_config_mismatch"], true);
  ASSERT_TRUE(replication_status["replication_config_mismatch"].is_boolean());
  replication_status.erase("status");
  EXPECT_EQ(info["replication"], replication_status);

  auto tcp = server::handlers::HandleReplicationStatus(ctx_);
  ASSERT_TRUE(tcp.has_value());
  EXPECT_EQ(Find(ParseRows(*tcp), "replication_config_mismatch"), "1");
  ctx_.replication = nullptr;
}

}  // namespace
