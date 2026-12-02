/**
 * @file http_server_test.cpp
 * @brief Unit tests for HTTP server
 *
 * Tests HTTP endpoints:
 * - Health endpoints
 * - Info/Config endpoints
 * - Metrics endpoint
 * - nvecd-specific endpoints (EVENT, VECSET, SIM, SIMV)
 * - Cache management endpoints
 */

#include "server/http_server.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <httplib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "client/protocol_transport.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/handlers/replication_handler.h"
#include "server/replication/control.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/wire_limits.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

using json = nlohmann::json;
using namespace nvecd;

namespace {

// Test fixture with HTTP server and components
class HttpServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Create config
    config_ = std::make_unique<config::Config>();
    config_->events.ctx_buffer_size = 50;
    config_->vectors.default_dimension = 4;
    config_->similarity.default_top_k = 10;
    config_->similarity.fusion_alpha = 0.6f;
    config_->similarity.fusion_beta = 0.4f;
    config_->cache.enabled = true;

    // Initialize components
    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());
    auto manager_result = config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager_result);
    variable_manager_ = std::move(*manager_result);
    cache_controller_ = std::make_unique<cache::SimilarityCacheController>(10 * 1024 * 1024, 0.1, 0, true, 1, true,
                                                                           &handler_ctx_.cache);
    cache_ = &cache_controller_->Cache();
    variable_manager_->SetCacheController(cache_controller_.get());

    // Setup handler context (pointers only, references already set in initializer)
    handler_ctx_.event_store = event_store_.get();
    handler_ctx_.co_index = co_index_.get();
    handler_ctx_.vector_store = vector_store_.get();
    handler_ctx_.metadata_store = metadata_store_.get();
    handler_ctx_.similarity_engine = similarity_engine_.get();
    handler_ctx_.cache_controller = cache_controller_.get();
    handler_ctx_.variable_manager = variable_manager_.get();
    handler_ctx_.config = config_.get();
    handler_ctx_.write_serialization_gate = &write_serialization_gate_;

    // Create HTTP server. Port 0 lets the OS pick a free port, so the suite
    // never collides with whatever else happens to be listening on the host.
    server::HttpServerConfig http_config;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    http_config.allow_cidrs = {"127.0.0.0/8"};
    ConfigureHttpServer(&http_config);

    http_server_ = std::make_unique<server::HttpServer>(http_config, &handler_ctx_, config_.get(), &loading_, &stats_);

    // Start server
    auto result = http_server_->Start();
    ASSERT_TRUE(result) << "Failed to start HTTP server: " << result.error().message();

    port_ = http_server_->GetPort();
    ASSERT_GT(port_, 0) << "HTTP server did not report a bound port";

    // Wait for server to be ready
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Create HTTP client
    client_ = std::make_unique<httplib::Client>(BaseUrl());
  }

  void TearDown() override {
    client_.reset();
    if (http_server_) {
      http_server_->Stop();
    }
    cache_controller_.reset();
  }

  virtual void ConfigureHttpServer(server::HttpServerConfig* /* config */) {}

  /// Start a second listener on an OS-assigned port with the given ACL lists; @p port receives its port.
  std::unique_ptr<server::HttpServer> StartAclServer(const std::vector<std::string>& allow_cidrs,
                                                     const std::vector<std::string>& monitoring_allow_cidrs,
                                                     int* port) {
    server::HttpServerConfig acl_config;
    acl_config.bind = "127.0.0.1";
    acl_config.port = 0;
    acl_config.allow_cidrs = allow_cidrs;
    acl_config.monitoring_allow_cidrs = monitoring_allow_cidrs;
    auto acl_server =
        std::make_unique<server::HttpServer>(acl_config, &handler_ctx_, config_.get(), &loading_, &stats_);
    auto started = acl_server->Start();
    EXPECT_TRUE(started) << (started ? "" : started.error().message());
    *port = acl_server->GetPort();
    return acl_server;
  }

  /// Base URL of the server on the port the OS assigned.
  std::string BaseUrl() const { return "http://127.0.0.1:" + std::to_string(port_); }

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  cache::SimilarityCache* cache_ = nullptr;
  std::unique_ptr<cache::SimilarityCacheController> cache_controller_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;

  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_serialization_gate_;
  server::HandlerContext handler_ctx_{
      .event_store = nullptr,
      .co_index = nullptr,
      .vector_store = nullptr,
      .metadata_store = nullptr,
      .similarity_engine = nullptr,
      .cache = nullptr,
      .stats = stats_,
      .config = nullptr,
      .loading = loading_,
      .read_only = read_only_,
      .dump_dir = "",
  };

  std::unique_ptr<server::HttpServer> http_server_;
  std::unique_ptr<httplib::Client> client_;
  int port_ = 0;
};

// Health endpoint tests
TEST_F(HttpServerTest, HealthLive) {
  auto res = client_->Get("/health/live");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "alive");
  EXPECT_TRUE(body.contains("timestamp"));
}

TEST_F(HttpServerTest, HealthReady) {
  auto res = client_->Get("/health/ready");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ready");
  EXPECT_EQ(body["loading"], false);
}

TEST_F(HttpServerTest, HealthReadyWhileLoading) {
  loading_.store(true);

  auto res = client_->Get("/health/ready");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 503);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "not_ready");
  EXPECT_EQ(body["loading"], true);

  loading_.store(false);
}

TEST_F(HttpServerTest, MutationIsRejectedWhileLoading) {
  loading_.store(true, std::memory_order_release);

  json body;
  body["id"] = "blocked";
  body["vector"] = {1.0, 0.0, 0.0, 0.0};
  auto res = client_->Post("/vecset", body.dump(), "application/json");

  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 503);
  EXPECT_EQ(json::parse(res->body)["code"], "LOADING");
  EXPECT_EQ(json::parse(res->body)["error"], "Snapshot load in progress");
  EXPECT_EQ(res->get_header_value("Retry-After"), "1");
  EXPECT_FALSE(vector_store_->HasVector("blocked"));
  loading_.store(false, std::memory_order_release);
}

TEST_F(HttpServerTest, WalAppendFailureReturns503WithoutMutation) {
  storage::WriteAheadLog closed_wal;
  handler_ctx_.wal = &closed_wal;
  json body;
  body["id"] = "not-accepted";
  body["vector"] = {1.0, 0.0, 0.0, 0.0};

  auto res = client_->Post("/vecset", body.dump(), "application/json");

  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 503);
  EXPECT_EQ(json::parse(res->body)["code"], "PERSISTENCE");
  EXPECT_EQ(json::parse(res->body)["error"], "Writes are refused until restart");
  EXPECT_FALSE(res->has_header("Retry-After"));
  EXPECT_FALSE(vector_store_->HasVector("not-accepted"));
  EXPECT_TRUE(handler_ctx_.durability_failed.load(std::memory_order_acquire));
  EXPECT_FALSE(read_only_.load(std::memory_order_acquire));
}

TEST_F(HttpServerTest, HealthDetail) {
  auto res = client_->Get("/health/detail");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "healthy");
  EXPECT_TRUE(body.contains("components"));
  EXPECT_TRUE(body["components"].contains("event_store"));
  EXPECT_TRUE(body["components"].contains("vector_store"));
  EXPECT_TRUE(body["components"].contains("co_index"));
}

TEST_F(HttpServerTest, HealthDetail_ReturnsRealUptime) {
  std::this_thread::sleep_for(std::chrono::seconds(1));
  auto res = client_->Get("/health/detail");
  ASSERT_TRUE(res);
  auto body = json::parse(res->body);
  EXPECT_GT(body["uptime_seconds"].get<uint64_t>(), 0);
}

// Info and Config tests
TEST_F(HttpServerTest, Info) {
  auto res = client_->Get("/info");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["server"], "nvecd");
  EXPECT_TRUE(body.contains("version"));
  EXPECT_TRUE(body.contains("memory"));
  EXPECT_TRUE(body.contains("stores"));
}

TEST_F(HttpServerTest, Info_ReturnsRealUptime) {
  // uptime_seconds is reported as whole seconds, so wait comfortably past the
  // integer-second boundary to avoid flaking when the elapsed time rounds down
  // to 0 under load.
  std::this_thread::sleep_for(std::chrono::milliseconds(2100));
  auto res = client_->Get("/info");
  ASSERT_TRUE(res);
  auto body = json::parse(res->body);
  EXPECT_GT(body["uptime_seconds"].get<uint64_t>(), 0);
}

TEST_F(HttpServerTest, Info_ReturnsRealPeakMemory) {
  auto res = client_->Get("/info");
  ASSERT_TRUE(res);
  auto body = json::parse(res->body);
  EXPECT_GT(body["memory"]["peak_memory_bytes"].get<uint64_t>(), 0);
}

TEST_F(HttpServerTest, Config) {
  auto res = client_->Get("/config");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_TRUE(body.contains("network"));
  EXPECT_TRUE(body.contains("events"));
  EXPECT_TRUE(body.contains("vectors"));
  EXPECT_TRUE(body.contains("similarity"));
}

TEST_F(HttpServerTest, ConfigReportsWhetherTcpIsEnabled) {
  auto enabled = client_->Get("/config");
  ASSERT_TRUE(enabled);
  EXPECT_EQ(json::parse(enabled->body)["network"]["tcp_enabled"], true);

  config_->api.tcp.enable = false;
  auto disabled = client_->Get("/config");
  ASSERT_TRUE(disabled);
  EXPECT_EQ(json::parse(disabled->body)["network"]["tcp_enabled"], false);
}

TEST_F(HttpServerTest, StatelessDebugEndpointsAreExplicitlyUnsupported) {
  auto enabled = client_->Post("/debug/on", "", "application/json");
  ASSERT_TRUE(enabled);
  EXPECT_EQ(enabled->status, 410);

  auto disabled = client_->Post("/debug/off", "", "application/json");
  ASSERT_TRUE(disabled);
  EXPECT_EQ(disabled->status, 410);
}

// Metrics test
TEST_F(HttpServerTest, Metrics) {
  auto res = client_->Get("/metrics");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
  EXPECT_EQ(res->get_header_value("Content-Type"), "text/plain; version=0.0.4; charset=utf-8");

  // Check for Prometheus format
  EXPECT_TRUE(res->body.find("# HELP nvecd_uptime_seconds") != std::string::npos);
  EXPECT_TRUE(res->body.find("# TYPE nvecd_uptime_seconds counter") != std::string::npos);
  EXPECT_TRUE(res->body.find("nvecd_commands_total") != std::string::npos);
  EXPECT_TRUE(res->body.find("nvecd_memory_bytes") != std::string::npos);
}

TEST_F(HttpServerTest, Metrics_ReturnsRealUptime) {
  std::this_thread::sleep_for(std::chrono::seconds(1));
  auto res = client_->Get("/metrics");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->body.find("nvecd_uptime_seconds 0"), std::string::npos);
}

// Vector operations tests
TEST_F(HttpServerTest, Vecset) {
  json req_body;
  req_body["id"] = "test1";
  req_body["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};

  auto res = client_->Post("/vecset", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ok");
  EXPECT_EQ(body["dimension"], 4);
}

TEST_F(HttpServerTest, VecsetInvalidJSON) {
  auto res = client_->Post("/vecset", "invalid json", "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);

  auto body = json::parse(res->body);
  EXPECT_TRUE(body.contains("error"));
}

TEST_F(HttpServerTest, VecsetMissingFields) {
  json req_body;
  req_body["id"] = "test1";
  // Missing "vector" field

  auto res = client_->Post("/vecset", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);

  auto body = json::parse(res->body);
  EXPECT_TRUE(body.contains("error"));
}

TEST_F(HttpServerTest, VecdelKeepsMetadata) {
  auto vecset = client_->Post("/vecset", R"({"id":"delete_me","vector":[1,0,0,0]})", "application/json");
  ASSERT_TRUE(vecset);
  ASSERT_EQ(vecset->status, 200);
  auto metaset = client_->Post("/metaset", R"({"id":"delete_me","metadata":{"state":"active"}})", "application/json");
  ASSERT_TRUE(metaset);
  ASSERT_EQ(metaset->status, 200);

  auto deleted = client_->Delete("/vecset", R"({"id":"delete_me"})", "application/json");
  ASSERT_TRUE(deleted);
  EXPECT_EQ(deleted->status, 200);
  EXPECT_FALSE(vector_store_->HasVector("delete_me"));
  EXPECT_TRUE(metadata_store_->Get("delete_me").has_value());

  auto missing = client_->Delete("/vecset", R"({"id":"delete_me"})", "application/json");
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status, 200);
  EXPECT_EQ(json::parse(missing->body)["status"], "ok");
}

TEST_F(HttpServerTest, WritesToADeletedItemReturn410) {
  ASSERT_TRUE(event_store_->DeleteItem("gone").newly_deleted);

  auto vecset = client_->Post("/vecset", R"({"id":"gone","vector":[1,0,0,0]})", "application/json");
  ASSERT_TRUE(vecset);
  EXPECT_EQ(vecset->status, 410);
  EXPECT_EQ(json::parse(vecset->body)["error"], "Item is deleted: gone");
  EXPECT_EQ(json::parse(vecset->body)["code"], "GONE");

  auto metaset = client_->Post("/metaset", R"({"id":"gone","metadata":{"state":"active"}})", "application/json");
  ASSERT_TRUE(metaset);
  EXPECT_EQ(metaset->status, 410);
  EXPECT_EQ(json::parse(metaset->body)["error"], "Item is deleted: gone");
  EXPECT_EQ(json::parse(metaset->body)["code"], "GONE");

  EXPECT_FALSE(vector_store_->HasVector("gone"));
  EXPECT_FALSE(metadata_store_->Get("gone").has_value());
  EXPECT_FALSE(handler_ctx_.durability_failed.load(std::memory_order_acquire));
}

// Event operations tests
TEST_F(HttpServerTest, Event) {
  json req_body;
  req_body["ctx"] = "user123";
  req_body["type"] = "ADD";
  req_body["id"] = "item456";
  req_body["score"] = 10;

  auto res = client_->Post("/event", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ok");
}

TEST_F(HttpServerTest, EventMissingFields) {
  json req_body;
  req_body["ctx"] = "user123";
  // Missing "id" and "score"

  auto res = client_->Post("/event", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
}

// Similarity search tests
TEST_F(HttpServerTest, Simv) {
  // First, add some vectors
  json vec1;
  vec1["id"] = "test1";
  vec1["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  client_->Post("/vecset", vec1.dump(), "application/json");

  json vec2;
  vec2["id"] = "test2";
  vec2["vector"] = {0.9f, 0.1f, 0.8f, 0.3f};
  client_->Post("/vecset", vec2.dump(), "application/json");

  // Search by vector
  json req_body;
  req_body["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  req_body["top_k"] = 5;

  auto res = client_->Post("/simv", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ok");
  EXPECT_EQ(body["mode"], "vectors");
  EXPECT_TRUE(body.contains("results"));
  EXPECT_GT(body["count"], 0);
  EXPECT_EQ(body["dimension"], 4);
}

TEST_F(HttpServerTest, Sim) {
  // First, add vectors
  json vec1;
  vec1["id"] = "test1";
  vec1["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  client_->Post("/vecset", vec1.dump(), "application/json");

  json vec2;
  vec2["id"] = "test2";
  vec2["vector"] = {0.9f, 0.1f, 0.8f, 0.3f};
  client_->Post("/vecset", vec2.dump(), "application/json");

  // Search by ID
  json req_body;
  req_body["id"] = "test1";
  req_body["top_k"] = 5;
  req_body["mode"] = "vectors";

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ok");
  EXPECT_EQ(body["mode"], "vectors");
  EXPECT_TRUE(body.contains("results"));
}

TEST_F(HttpServerTest, SimWithMetadataFilter) {
  json vec1;
  vec1["id"] = "active_item";
  vec1["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  vec1["metadata"] = {{"status", "active"}, {"category", "electronics"}};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  json vec2;
  vec2["id"] = "draft_item";
  vec2["vector"] = {0.9f, 0.1f, 0.0f, 0.0f};
  vec2["metadata"] = {{"status", "draft"}, {"category", "electronics"}};
  ASSERT_EQ(client_->Post("/vecset", vec2.dump(), "application/json")->status, 200);

  json req_body;
  req_body["id"] = "active_item";
  req_body["top_k"] = 5;
  req_body["mode"] = "vectors";
  req_body["filter"] = "status:draft";

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  ASSERT_EQ(body["count"], 1);
  EXPECT_EQ(body["results"][0]["id"], "draft_item");
}

TEST_F(HttpServerTest, SimvWithMetadataFilterAndMinScore) {
  json vec1;
  vec1["id"] = "active_item";
  vec1["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  vec1["metadata"] = {{"status", "active"}};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  json vec2;
  vec2["id"] = "draft_item";
  vec2["vector"] = {0.9f, 0.1f, 0.0f, 0.0f};
  vec2["metadata"] = {{"status", "draft"}};
  ASSERT_EQ(client_->Post("/vecset", vec2.dump(), "application/json")->status, 200);

  json req_body;
  req_body["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  req_body["top_k"] = 5;
  req_body["filter"] = "status:draft";
  req_body["min_score"] = 0.1;

  auto res = client_->Post("/simv", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  ASSERT_EQ(body["count"], 1);
  EXPECT_EQ(body["results"][0]["id"], "draft_item");
}

TEST_F(HttpServerTest, SimUnknownIdIsEmpty) {
  json req_body;
  req_body["id"] = "nonexistent";
  req_body["top_k"] = 5;
  req_body["mode"] = "vectors";

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  const auto body = json::parse(res->body);
  EXPECT_EQ(body["count"], 0);
  EXPECT_TRUE(body["results"].empty());
}

TEST_F(HttpServerTest, SimAndSimvRejectWrongOptionalFieldTypesWithBadRequest) {
  json sim_body = {{"id", "item"}, {"top_k", "five"}, {"mode", true}};
  auto sim_response = client_->Post("/sim", sim_body.dump(), "application/json");
  ASSERT_TRUE(sim_response);
  EXPECT_EQ(sim_response->status, 400);

  json simv_body = {{"vector", json::array({1.0, 0.0, 0.0, 0.0})}, {"top_k", "five"}};
  auto simv_response = client_->Post("/simv", simv_body.dump(), "application/json");
  ASSERT_TRUE(simv_response);
  EXPECT_EQ(simv_response->status, 400);

  json invalid_top_k = {{"vector", json::array({1.0, 0.0, 0.0, 0.0})}, {"top_k", -1}};
  auto invalid_top_k_response = client_->Post("/simv", invalid_top_k.dump(), "application/json");
  ASSERT_TRUE(invalid_top_k_response);
  EXPECT_EQ(invalid_top_k_response->status, 400);
}

TEST_F(HttpServerTest, SimAndSimvRefuseFieldsTheyDoNotTake) {
  const json vector = json::array({1.0, 0.0, 0.0, 0.0});
  const std::vector<std::pair<std::string, json>> cases = {
      {"/sim", json{{"id", "item"}, {"bogus", 1}}},
      {"/sim", json{{"id", "item"}, {"candidate_limit", 10}}},
      {"/simv", json{{"vector", vector}, {"explain", true}}},
      {"/simv", json{{"vector", vector}, {"mode", "events"}}},
      {"/simv", json{{"vector", vector}, {"adaptive", true}}},
  };
  const std::vector<std::string> messages = {"Unknown field: bogus", "Unknown field: candidate_limit",
                                             "Unknown field: explain", "Unknown field: mode",
                                             "Unknown field: adaptive"};
  for (size_t i = 0; i < cases.size(); ++i) {
    auto res = client_->Post(cases[i].first, cases[i].second.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << cases[i].second.dump();
    EXPECT_EQ(json::parse(res->body)["error"], messages[i]);
    EXPECT_EQ(json::parse(res->body)["code"], "SYNTAX") << cases[i].second.dump();
  }
}

TEST_F(HttpServerTest, WriteRoutesRefuseUnknownFieldsWithoutTouchingTheStore) {
  auto res = client_->Post("/vecset", R"({"id":"item","vector":[1,0,0,0],"dimension":4})", "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
  EXPECT_EQ(json::parse(res->body)["error"], "Unknown field: dimension");
  EXPECT_FALSE(vector_store_->HasVector("item"));
}

TEST_F(HttpServerTest, MetadataFollowsTheMetasetPairRulesOnHttp) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
  metadata_store_->Set("item", {{"k", std::string("original")}});

  for (const char* metadata : {R"({"a:b":"v"})", R"({"a,b":"v"})", R"({"a b":"v"})"}) {
    const std::string body = std::string(R"({"id":"item","metadata":)") + metadata + "}";
    auto res = client_->Post("/metaset", body, "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << metadata;
  }
  ASSERT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("item")->at("k")), "original");
}

TEST_F(HttpServerTest, EmptyMetadataObjectClearsAndAbsentMetadataLeavesTheItemAlone) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
  metadata_store_->Set("item", {{"k", std::string("original")}});

  // A vector write without metadata keeps what the item has.
  auto kept = client_->Post("/vecset", R"({"id":"item","vector":[1,0,0,0]})", "application/json");
  ASSERT_TRUE(kept);
  EXPECT_EQ(kept->status, 200) << kept->body;
  ASSERT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("item")->at("k")), "original");

  // An empty object clears it, on /vecset as on /metaset.
  auto cleared = client_->Post("/vecset", R"({"id":"item","vector":[1,0,0,0],"metadata":{}})", "application/json");
  ASSERT_TRUE(cleared);
  EXPECT_EQ(cleared->status, 200) << cleared->body;
  const auto after_vecset = metadata_store_->Get("item");
  EXPECT_TRUE(!after_vecset.has_value() || after_vecset->empty());

  metadata_store_->Set("item", {{"k", std::string("again")}});
  auto metaset = client_->Post("/metaset", R"({"id":"item","metadata":{}})", "application/json");
  ASSERT_TRUE(metaset);
  EXPECT_EQ(metaset->status, 200) << metaset->body;
  const auto after_metaset = metadata_store_->Get("item");
  EXPECT_TRUE(!after_metaset.has_value() || after_metaset->empty());

  // A non-empty object replaces.
  auto replaced = client_->Post("/metaset", R"({"id":"item","metadata":{"j":"new"}})", "application/json");
  ASSERT_TRUE(replaced);
  EXPECT_EQ(replaced->status, 200) << replaced->body;
  ASSERT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(metadata_store_->Get("item")->size(), 1U);
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("item")->at("j")), "new");
}

TEST_F(HttpServerTest, LookupRoutesRejectAnInvalidIdWithBadRequest) {
  for (const char* id : {"", " item", "a\tb"}) {
    for (const char* mode : {"events", "vectors", "fusion"}) {
      json sim = {{"id", id}, {"mode", mode}};
      auto res = client_->Post("/sim", sim.dump(), "application/json");
      ASSERT_TRUE(res);
      EXPECT_EQ(res->status, 400) << mode << " '" << id << "'";
    }
    json metaset = {{"id", id}, {"metadata", {{"k", "v"}}}};
    auto meta_res = client_->Post("/metaset", metaset.dump(), "application/json");
    ASSERT_TRUE(meta_res);
    EXPECT_EQ(meta_res->status, 400) << id;
    json vecdel = {{"id", id}};
    auto del_res = client_->Delete("/vecset", vecdel.dump(), "application/json");
    ASSERT_TRUE(del_res);
    EXPECT_EQ(del_res->status, 400) << id;
  }
}

TEST_F(HttpServerTest, SearchRendersAStoredIdThatIsNotValidUtf8) {
  const std::string bad_id = "item\xC3\x28";
  ASSERT_TRUE(vector_store_->SetVector(bad_id, {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
  ASSERT_TRUE(vector_store_->SetVector("query", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());

  auto simv = client_->Post("/simv", R"({"vector":[1,0,0,0],"top_k":5})", "application/json");
  ASSERT_TRUE(simv);
  EXPECT_EQ(simv->status, 200) << simv->body;
  auto sim = client_->Post("/sim", R"({"id":"query","top_k":5,"mode":"vectors"})", "application/json");
  ASSERT_TRUE(sim);
  EXPECT_EQ(sim->status, 200) << sim->body;
  EXPECT_EQ(json::parse(sim->body)["count"], 1);
}

TEST_F(HttpServerTest, BindFailureIsReportedSynchronouslyAndStopStillJoinsSafely) {
  server::HttpServerConfig duplicate_config;
  duplicate_config.bind = "invalid-bind-address";
  // The bind fails while resolving the address, so no port is ever claimed;
  // 0 keeps the test from depending on a fixed port being free anyway.
  duplicate_config.port = 0;
  duplicate_config.allow_cidrs = {"127.0.0.0/8"};
  server::HttpServer duplicate(duplicate_config, &handler_ctx_, config_.get(), &loading_, &stats_);

  auto started = duplicate.Start();
  ASSERT_FALSE(started.has_value());
  // A failure to resolve the address is not a port conflict, and must not be
  // reported as one.
  EXPECT_EQ(started.error().code(), utils::ErrorCode::kNetworkBindFailed) << started.error().to_string();
  duplicate.Stop();
  EXPECT_FALSE(duplicate.IsRunning());
}

TEST_F(HttpServerTest, SecondServerOnTheSamePortIsRefused) {
  // The fixture's server already holds port_. A second listener on the same
  // address must be refused rather than admitted alongside it: two servers
  // sharing one port would have the kernel hand each connection to whichever
  // instance it picked, so clients would see answers from two different
  // datasets with nothing logged.
  server::HttpServerConfig duplicate_config;
  duplicate_config.bind = "127.0.0.1";
  duplicate_config.port = port_;
  duplicate_config.allow_cidrs = {"127.0.0.0/8"};
  server::HttpServer duplicate(duplicate_config, &handler_ctx_, config_.get(), &loading_, &stats_);

  auto started = duplicate.Start();
  ASSERT_FALSE(started.has_value()) << "Second server bound port " << port_ << " already held by the first";
  EXPECT_EQ(started.error().code(), utils::ErrorCode::kNetworkAddressInUse) << started.error().to_string();
  EXPECT_NE(started.error().message().find("another server is listening"), std::string::npos)
      << "Bind conflict was not reported as such: " << started.error().message();
  EXPECT_FALSE(duplicate.IsRunning());

  // The original server must still be the one serving the port.
  auto res = client_->Get("/health/live");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
}

TEST_F(HttpServerTest, RestartOnTheSamePortSucceedsWhileEarlierSocketsLinger) {
  // Drive a connection the server itself closes, so the accepted socket is
  // still lingering on the port when the listener is rebound the way an
  // operator restart would. SO_REUSEADDR is what lets that bind succeed; the
  // duplicate-bind refusal above must not come at the cost of every restart.
  const httplib::Headers close_connection = {{"Connection", "close"}};
  auto res = client_->Get("/health/live", close_connection);
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  client_.reset();
  http_server_->Stop();

  server::HttpServerConfig restart_config;
  restart_config.bind = "127.0.0.1";
  restart_config.port = port_;
  restart_config.allow_cidrs = {"127.0.0.0/8"};
  server::HttpServer restarted(restart_config, &handler_ctx_, config_.get(), &loading_, &stats_);

  auto started = restarted.Start();
  ASSERT_TRUE(started) << "Restart on port " << port_ << " failed: " << started.error().message();
  EXPECT_EQ(restarted.GetPort(), port_);

  httplib::Client reconnected("http://127.0.0.1:" + std::to_string(port_));
  auto after_restart = reconnected.Get("/health/live");
  ASSERT_TRUE(after_restart);
  EXPECT_EQ(after_restart->status, 200);
  restarted.Stop();
}

TEST_F(HttpServerTest, MonitoringCidrsReachOnlyProbesAndMetrics) {
  // Tests connect from 127.0.0.1: outside allow_cidrs, inside monitoring_allow_cidrs.
  int port = 0;
  auto monitoring_only = StartAclServer({"10.0.0.0/8"}, {"127.0.0.0/8"}, &port);
  ASSERT_GT(port, 0);
  httplib::Client monitor("http://127.0.0.1:" + std::to_string(port));

  for (const char* path : {"/metrics", "/health", "/health/live", "/health/ready", "/health/detail"}) {
    auto res = monitor.Get(path);
    ASSERT_TRUE(res) << path;
    EXPECT_EQ(res->status, 200) << path;
  }
  auto head = monitor.Head("/metrics");
  ASSERT_TRUE(head);
  EXPECT_EQ(head->status, 200);

  auto expect_denied = [](httplib::Client& client, const char* label) {
    auto rec = client.Post("/rec", R"({"id":"a"})", "application/json");
    ASSERT_TRUE(rec) << label;
    EXPECT_EQ(rec->status, 403) << label << " POST /rec";
    EXPECT_EQ(json::parse(rec->body)["code"], "NOPERM") << label;
    EXPECT_EQ(json::parse(rec->body)["error"], "Access denied by network.allow_cidrs") << label;
    auto context = client.Get("/context");
    ASSERT_TRUE(context) << label;
    EXPECT_EQ(context->status, 403) << label << " GET /context";
    auto info = client.Get("/info");
    ASSERT_TRUE(info) << label;
    EXPECT_EQ(info->status, 403) << label << " GET /info";
    auto metrics_post = client.Post("/metrics", "", "application/json");
    ASSERT_TRUE(metrics_post) << label;
    EXPECT_EQ(metrics_post->status, 403) << label << " POST /metrics";
  };
  expect_denied(monitor, "monitoring-only source");

  // A source in neither list is refused everywhere, probes and metrics included.
  int neither_port = 0;
  auto neither = StartAclServer({"10.0.0.0/8"}, {"10.0.0.0/8"}, &neither_port);
  ASSERT_GT(neither_port, 0);
  httplib::Client outsider("http://127.0.0.1:" + std::to_string(neither_port));
  for (const char* path : {"/metrics", "/health", "/health/live", "/health/ready", "/health/detail"}) {
    auto res = outsider.Get(path);
    ASSERT_TRUE(res) << path;
    EXPECT_EQ(res->status, 403) << path;
  }
  expect_denied(outsider, "outsider");

  neither->Stop();
  monitoring_only->Stop();
}

TEST_F(HttpServerTest, MonitoringRoutesAreExactlyTheProbesAndMetrics) {
  // No accessor exposes the set, so observe it: a monitoring-only source is
  // answered something other than 403 on exactly the monitoring routes.
  int port = 0;
  auto monitoring_only = StartAclServer({"10.0.0.0/8"}, {"127.0.0.0/8"}, &port);
  ASSERT_GT(port, 0);
  httplib::Client monitor("http://127.0.0.1:" + std::to_string(port));

  struct Candidate {
    const char* method;
    const char* path;
  };
  const Candidate candidates[] = {
      {"POST", "/event"},
      {"POST", "/events"},
      {"POST", "/vecset"},
      {"DELETE", "/vecset"},
      {"POST", "/metaset"},
      {"DELETE", "/item"},
      {"DELETE", "/context"},
      {"POST", "/sim"},
      {"POST", "/simv"},
      {"POST", "/rec"},
      {"POST", "/top"},
      {"GET", "/info"},
      {"GET", "/config"},
      {"GET", "/cache/stats"},
      {"POST", "/cache/clear"},
      {"POST", "/cache/enable"},
      {"POST", "/cache/disable"},
      {"POST", "/dump/save"},
      {"POST", "/dump/load"},
      {"POST", "/dump/verify"},
      {"POST", "/dump/info"},
      {"GET", "/dump/status"},
      {"POST", "/debug/on"},
      {"POST", "/debug/off"},
      {"GET", "/health"},
      {"GET", "/health/live"},
      {"GET", "/health/ready"},
      {"GET", "/health/detail"},
      {"GET", "/metrics"},
      {"POST", "/metrics"},
      {"GET", "/metrics/"},
      {"OPTIONS", "/metrics"},
      {"POST", "/health"},
      {"DELETE", "/health/live"},
      {"GET", "/health/ready/"},
      {"GET", "/context"},
      {"GET", "/health/primary"},
      {"GET", "/replication/status"},
      {"POST", "/replication/follow"},
      {"POST", "/replication/promote"},
      {"POST", "/replication/handover"},
  };
  std::set<std::string> reachable;
  for (const auto& candidate : candidates) {
    const std::string method = candidate.method;
    const auto res = [&]() -> httplib::Result {
      if (method == "GET") {
        return monitor.Get(candidate.path);
      }
      if (method == "POST") {
        return monitor.Post(candidate.path, "{}", "application/json");
      }
      if (method == "DELETE") {
        return monitor.Delete(candidate.path, "{}", "application/json");
      }
      return monitor.Options(candidate.path);
    }();
    ASSERT_TRUE(res) << method << " " << candidate.path;
    if (res->status != 403) {
      reachable.insert(method + " " + candidate.path);
    }
  }
  const std::set<std::string> expected = {"GET /health",        "GET /health/live", "GET /health/ready",
                                          "GET /health/detail", "GET /metrics",     "GET /health/primary"};
  EXPECT_EQ(reachable, expected);

  monitoring_only->Stop();
}

TEST_F(HttpServerTest, ConfigSummaryReportsMonitoringListAndRetractionKnobs) {
  auto res = client_->Get("/config");
  ASSERT_TRUE(res);
  auto body = json::parse(res->body);
  EXPECT_EQ(body["network"]["monitoring_allow_cidrs_configured"], false);
  EXPECT_EQ(body["events"]["retract_on_evict"], false);
  EXPECT_DOUBLE_EQ(body["events"]["seed_recency_floor"].get<double>(), config::defaults::kSeedRecencyFloor);

  config_->network.monitoring_allow_cidrs = {"127.0.0.0/8"};
  config_->events.retract_on_evict = true;
  config_->events.seed_recency_floor = 0.25;
  auto changed = client_->Get("/config");
  ASSERT_TRUE(changed);
  auto changed_body = json::parse(changed->body);
  EXPECT_EQ(changed_body["network"]["monitoring_allow_cidrs_configured"], true);
  EXPECT_EQ(changed_body["events"]["retract_on_evict"], true);
  EXPECT_DOUBLE_EQ(changed_body["events"]["seed_recency_floor"].get<double>(), 0.25);
}

// Cache management tests
TEST_F(HttpServerTest, CacheStats) {
  auto res = client_->Get("/cache/stats");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["enabled"], true);
  EXPECT_TRUE(body.contains("total_queries"));
  EXPECT_TRUE(body.contains("cache_hits"));
  EXPECT_TRUE(body.contains("cache_misses"));
  EXPECT_TRUE(body.contains("hit_rate"));
  EXPECT_TRUE(body.contains("current_entries"));
  EXPECT_TRUE(body.contains("current_memory_bytes"));
}

TEST_F(HttpServerTest, CacheClear) {
  json req_body;
  req_body["scope"] = "all";

  auto res = client_->Post("/cache/clear", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["status"], "ok");
  EXPECT_EQ(body["scope"], "all");
  EXPECT_TRUE(body.contains("entries_removed"));
}

TEST_F(HttpServerTest, CacheClearInvalidScope) {
  json req_body;
  req_body["scope"] = "invalid";

  auto res = client_->Post("/cache/clear", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
  EXPECT_EQ(json::parse(res->body)["error"], "Invalid scope value: invalid (must be all)");
  EXPECT_EQ(json::parse(res->body)["code"], "ARG");
}

TEST_F(HttpServerTest, CacheClearRejectsMalformedOrWrongTypedBodyWithoutClearing) {
  const auto entries_before = cache_->GetStatistics().current_entries;

  auto malformed = client_->Post("/cache/clear", "{", "application/json");
  ASSERT_TRUE(malformed);
  EXPECT_EQ(malformed->status, 400);
  EXPECT_EQ(json::parse(malformed->body)["error"], "Invalid JSON body");
  EXPECT_EQ(json::parse(malformed->body)["code"], "SYNTAX");
  EXPECT_EQ(cache_->GetStatistics().current_entries, entries_before);

  auto wrong_type = client_->Post("/cache/clear", R"({"scope":42})", "application/json");
  ASSERT_TRUE(wrong_type);
  EXPECT_EQ(wrong_type->status, 400);
  EXPECT_EQ(json::parse(wrong_type->body)["error"], "Field 'scope' must be a string");
  EXPECT_EQ(json::parse(wrong_type->body)["code"], "ARG");
  EXPECT_EQ(cache_->GetStatistics().current_entries, entries_before);

  auto not_object = client_->Post("/cache/clear", "[]", "application/json");
  ASSERT_TRUE(not_object);
  EXPECT_EQ(not_object->status, 400);
  EXPECT_EQ(json::parse(not_object->body)["error"], "Request body must be a JSON object");
  EXPECT_EQ(json::parse(not_object->body)["code"], "SYNTAX");

  auto unknown = client_->Post("/cache/clear", R"({"scope":"all","extra":1})", "application/json");
  ASSERT_TRUE(unknown);
  EXPECT_EQ(unknown->status, 400);
  EXPECT_EQ(json::parse(unknown->body)["error"], "Unknown field: extra");
  EXPECT_EQ(json::parse(unknown->body)["code"], "SYNTAX");
  EXPECT_EQ(cache_->GetStatistics().current_entries, entries_before);
}

TEST_F(HttpServerTest, DumpRoutesThatReadAFileRequireItsPath) {
  for (const char* route : {"/dump/load", "/dump/verify", "/dump/info"}) {
    for (const char* body : {"{}", R"({"filepath":""})"}) {
      auto res = client_->Post(route, body, "application/json");
      ASSERT_TRUE(res) << route;
      EXPECT_EQ(res->status, 400) << route << " " << body;
      EXPECT_EQ(json::parse(res->body)["error"], "Missing field: filepath") << route << " " << body;
      EXPECT_EQ(json::parse(res->body)["code"], "SYNTAX") << route << " " << body;
    }
  }
}

TEST_F(HttpServerTest, CacheControlSurfacesShareEffectiveStateAndTuning) {
  auto disabled = client_->Post("/cache/disable", "{}", "application/json");
  ASSERT_TRUE(disabled);
  ASSERT_EQ(disabled->status, 200);
  EXPECT_EQ(handler_ctx_.cache.load(), nullptr);
  EXPECT_EQ(*variable_manager_->GetVariable("cache.enabled"), "false");

  ASSERT_TRUE(variable_manager_->SetVariable("cache.ttl_seconds", "19"));
  ASSERT_TRUE(variable_manager_->SetVariable("cache.min_query_cost_ms", "2.5"));

  auto enabled = client_->Post("/cache/enable", "{}", "application/json");
  ASSERT_TRUE(enabled);
  ASSERT_EQ(enabled->status, 200);
  EXPECT_EQ(handler_ctx_.cache.load(), cache_);
  EXPECT_EQ(*variable_manager_->GetVariable("cache.enabled"), "true");

  auto stats_response = client_->Get("/cache/stats");
  ASSERT_TRUE(stats_response);
  ASSERT_EQ(stats_response->status, 200);
  const auto stats = json::parse(stats_response->body);
  EXPECT_TRUE(stats["enabled"].get<bool>());
  EXPECT_EQ(stats["ttl_seconds"], 19);
  EXPECT_DOUBLE_EQ(stats["min_query_cost_ms"].get<double>(), 2.5);
}

// Default SIM mode is fusion when the request omits "mode"
TEST_F(HttpServerTest, SimDefaultModeIsFusion) {
  json vec1;
  vec1["id"] = "test1";
  vec1["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  json req_body;
  req_body["id"] = "test1";
  req_body["top_k"] = 5;
  // mode intentionally omitted

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  auto body = json::parse(res->body);
  EXPECT_EQ(body["mode"], "fusion");
}

// POST /metaset sets metadata that subsequently affects filtered search
TEST_F(HttpServerTest, MetasetAffectsFilteredSearch) {
  json vec1;
  vec1["id"] = "item_a";
  vec1["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  json vec2;
  vec2["id"] = "item_b";
  vec2["vector"] = {0.9f, 0.1f, 0.0f, 0.0f};
  ASSERT_EQ(client_->Post("/vecset", vec2.dump(), "application/json")->status, 200);

  // Tag item_b via METASET
  json meta;
  meta["id"] = "item_b";
  meta["metadata"] = {{"status", "draft"}};
  auto meta_res = client_->Post("/metaset", meta.dump(), "application/json");
  ASSERT_TRUE(meta_res);
  ASSERT_EQ(meta_res->status, 200);

  // Filtered search should now return only item_b
  json req_body;
  req_body["id"] = "item_a";
  req_body["top_k"] = 5;
  req_body["mode"] = "vectors";
  req_body["filter"] = "status:draft";

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  auto body = json::parse(res->body);
  ASSERT_EQ(body["count"], 1);
  EXPECT_EQ(body["results"][0]["id"], "item_b");
}

// METASET on an id without a vector stores the metadata
TEST_F(HttpServerTest, MetasetSucceedsWithoutAVector) {
  json meta;
  meta["id"] = "does_not_exist";
  meta["metadata"] = {{"status", "draft"}};
  auto res = client_->Post("/metaset", meta.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
  EXPECT_TRUE(metadata_store_->Get("does_not_exist").has_value());
}

// /info exposes the documented cache block keys
TEST_F(HttpServerTest, InfoIncludesCacheBlock) {
  auto res = client_->Get("/info");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  auto body = json::parse(res->body);
  ASSERT_TRUE(body.contains("cache"));
  EXPECT_TRUE(body["cache"].contains("hit_rate"));
  EXPECT_TRUE(body["cache"].contains("total_queries"));
  EXPECT_TRUE(body["cache"].contains("cache_hits"));
}

// HTTP SIM populates the query cache: a second identical query is a cache hit
TEST_F(HttpServerTest, SimPopulatesCache) {
  // Cache trivial queries too (the default min-cost threshold would skip them).
  cache_->SetMinQueryCost(0.0);

  json vec1;
  vec1["id"] = "c1";
  vec1["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);
  json vec2;
  vec2["id"] = "c2";
  vec2["vector"] = {0.9f, 0.1f, 0.8f, 0.3f};
  ASSERT_EQ(client_->Post("/vecset", vec2.dump(), "application/json")->status, 200);

  json req_body;
  req_body["id"] = "c1";
  req_body["top_k"] = 5;
  req_body["mode"] = "vectors";

  uint64_t hits_before = cache_->GetStatistics().cache_hits;
  ASSERT_EQ(client_->Post("/sim", req_body.dump(), "application/json")->status, 200);
  // Second identical query should be served from cache.
  ASSERT_EQ(client_->Post("/sim", req_body.dump(), "application/json")->status, 200);

  uint64_t hits_after = cache_->GetStatistics().cache_hits;
  EXPECT_GT(hits_after, hits_before);
}

// A warmed HTTP SIMV result must be invalidated when HTTP itself adds a new
// vector. The generation bump is essential here because a brand-new ID is not
// present in the cached result and therefore cannot be evicted selectively.
TEST_F(HttpServerTest, VecsetInvalidatesWarmSimvCacheViaVectorGeneration) {
  cache_->SetMinQueryCost(0.0);
  cache::CachePolicy vector_policy;
  vector_policy.enabled = true;
  vector_policy.ttl_seconds = 0;
  cache_->SetSearchTypePolicy(cache::SearchType::kVectorSearch, vector_policy);

  json first_vector;
  first_vector["id"] = "existing";
  first_vector["vector"] = {0.0F, 1.0F, 0.0F, 0.0F};
  ASSERT_EQ(client_->Post("/vecset", first_vector.dump(), "application/json")->status, 200);

  json query;
  query["vector"] = {1.0F, 0.0F, 0.0F, 0.0F};
  query["top_k"] = 10;
  auto warm = client_->Post("/simv", query.dump(), "application/json");
  ASSERT_TRUE(warm);
  ASSERT_EQ(warm->status, 200);

  // Confirm the second request is served from the warmed cache before the
  // mutation, so this test specifically covers cache invalidation.
  const uint64_t hits_before = cache_->GetStatistics().cache_hits;
  ASSERT_EQ(client_->Post("/simv", query.dump(), "application/json")->status, 200);
  EXPECT_GT(cache_->GetStatistics().cache_hits, hits_before);

  json added_vector;
  added_vector["id"] = "new_match";
  added_vector["vector"] = {1.0F, 0.0F, 0.0F, 0.0F};
  ASSERT_EQ(client_->Post("/vecset", added_vector.dump(), "application/json")->status, 200);

  auto refreshed = client_->Post("/simv", query.dump(), "application/json");
  ASSERT_TRUE(refreshed);
  ASSERT_EQ(refreshed->status, 200);
  const auto response = json::parse(refreshed->body);
  ASSERT_TRUE(response.contains("results"));
  EXPECT_TRUE(std::any_of(response["results"].begin(), response["results"].end(),
                          [](const json& item) { return item["id"] == "new_match"; }));
}

TEST_F(HttpServerTest, MetadataCommitPreventsInflightFilteredResultReadmission) {
  cache_->SetMinQueryCost(0.0);
  json vector;
  vector["id"] = "active";
  vector["vector"] = {1.0F, 0.0F, 0.0F, 0.0F};
  vector["metadata"] = {{"status", "active"}};
  ASSERT_EQ(client_->Post("/vecset", vector.dump(), "application/json")->status, 200);

  json query_body;
  query_body["vector"] = {1.0F, 0.0F, 0.0F, 0.0F};
  query_body["top_k"] = 10;
  query_body["filter"] = "status:active";
  const auto queries_before = cache_->GetStatistics().total_queries;

  std::unique_lock mutation_guard(write_serialization_gate_);
  auto query = std::async(std::launch::async, [body = query_body.dump(), url = BaseUrl()] {
    httplib::Client client(url);
    auto response = client.Post("/simv", body, "application/json");
    return response ? response->status : -1;
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (cache_->GetStatistics().total_queries == queries_before && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT_GT(cache_->GetStatistics().total_queries, queries_before);

  metadata_store_->Set("active", {{"status", std::string("draft")}});
  handler_ctx_.metadata_generation.fetch_add(1, std::memory_order_acq_rel);
  cache_->Clear();
  mutation_guard.unlock();

  EXPECT_EQ(query.get(), 200);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 0U);
}

// DUMP SAVE failure returns a non-2xx with a real error (not 200 ok)
TEST_F(HttpServerTest, DumpSaveFailureReturnsError) {
  // dump_dir points at a non-existent directory, so the save must fail.
  handler_ctx_.dump_dir = "/nonexistent_nvecd_dir_xyz";

  json req_body;  // empty filepath -> auto-generated name under dump_dir
  auto res = client_->Post("/dump/save", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_NE(res->status, 200);
  EXPECT_GE(res->status, 400);
  auto body = json::parse(res->body);
  EXPECT_TRUE(body.contains("error"));
}

// Integration test: Full workflow
TEST_F(HttpServerTest, FullWorkflow) {
  // 1. Add vectors
  json vec1;
  vec1["id"] = "item1";
  vec1["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  auto res1 = client_->Post("/vecset", vec1.dump(), "application/json");
  ASSERT_EQ(res1->status, 200);

  json vec2;
  vec2["id"] = "item2";
  vec2["vector"] = {0.9f, 0.1f, 0.8f, 0.3f};
  auto res2 = client_->Post("/vecset", vec2.dump(), "application/json");
  ASSERT_EQ(res2->status, 200);

  // 2. Add events
  json evt1;
  evt1["ctx"] = "user1";
  evt1["type"] = "ADD";
  evt1["id"] = "item1";
  evt1["score"] = 10;
  auto res3 = client_->Post("/event", evt1.dump(), "application/json");
  ASSERT_EQ(res3->status, 200);

  json evt2;
  evt2["ctx"] = "user1";
  evt2["type"] = "ADD";
  evt2["id"] = "item2";
  evt2["score"] = 5;
  auto res4 = client_->Post("/event", evt2.dump(), "application/json");
  ASSERT_EQ(res4->status, 200);

  // 3. Search by vector
  json simv_req;
  simv_req["vector"] = {0.1f, 0.9f, 0.2f, 0.5f};
  simv_req["top_k"] = 5;
  auto res5 = client_->Post("/simv", simv_req.dump(), "application/json");
  ASSERT_EQ(res5->status, 200);

  auto simv_body = json::parse(res5->body);
  EXPECT_GT(simv_body["count"], 0);

  // 4. Search by ID
  json sim_req;
  sim_req["id"] = "item1";
  sim_req["top_k"] = 5;
  sim_req["mode"] = "fusion";
  auto res6 = client_->Post("/sim", sim_req.dump(), "application/json");
  ASSERT_EQ(res6->status, 200);

  auto sim_body = json::parse(res6->body);
  EXPECT_EQ(sim_body["mode"], "fusion");

  // 5. Check metrics
  auto res7 = client_->Get("/metrics");
  ASSERT_EQ(res7->status, 200);
  EXPECT_TRUE(res7->body.find("nvecd_vectors_total 2") != std::string::npos);
  EXPECT_TRUE(res7->body.find("nvecd_events_total 2") != std::string::npos);
  EXPECT_NE(res7->body.find("# TYPE nvecd_events_total counter\n"), std::string::npos);
  EXPECT_EQ(event_store_->GetTotalEventCount(), 2U);

  // 6. Check info
  auto res8 = client_->Get("/info");
  ASSERT_EQ(res8->status, 200);
  auto info = json::parse(res8->body);
  EXPECT_EQ(info["stores"]["vector_store"]["vectors"], 2);
  EXPECT_EQ(info["stores"]["event_store"]["total_events"], 2);
}

TEST_F(HttpServerTest, SimScoresUseFixedFourDecimalPrecision) {
  json vec1;
  vec1["id"] = "self";
  vec1["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  json vec2;
  vec2["id"] = "other";
  vec2["vector"] = {0.0f, 1.0f, 0.0f, 0.0f};
  ASSERT_EQ(client_->Post("/vecset", vec2.dump(), "application/json")->status, 200);

  // Cosine([1,0,0,0], [0.9,0.1,0,0]) = 0.99388..., which only the shared
  // rounding turns into the TCP-rendered 0.9939.
  json req_body;
  req_body["vector"] = {0.9f, 0.1f, 0.0f, 0.0f};
  req_body["top_k"] = 1;
  req_body["min_score"] = 0.0;
  auto res = client_->Post("/simv", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  ASSERT_GE(body["count"].get<int>(), 1);
  EXPECT_EQ(body["results"][0]["id"], "self");
  EXPECT_DOUBLE_EQ(body["results"][0]["score"].get<double>(), 0.9939);
}

// ============================================================================
// One validator, one error path, one search path shared with TCP
// ============================================================================

TEST_F(HttpServerTest, TcpAndHttpResolveTheSameQueryToOneCacheEntry) {
  cache_->SetMinQueryCost(0.0);
  vector_store_->SetVector("self", {1.0F, 0.0F, 0.0F, 0.0F});
  vector_store_->SetVector("other", {0.9F, 0.1F, 0.0F, 0.0F});
  metadata_store_->Set("other", {{"status", std::string("active")}});
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;

  ASSERT_EQ(dispatcher.Dispatch("SIM self 3 mode=vectors\r\n", conn).rfind("OK RESULTS", 0), 0U);
  const auto sim_hits = cache_->GetStatistics().cache_hits;
  json sim = {{"id", "self"}, {"top_k", 3}, {"mode", "vectors"}};
  auto sim_res = client_->Post("/sim", sim.dump(), "application/json");
  ASSERT_TRUE(sim_res);
  ASSERT_EQ(sim_res->status, 200) << sim_res->body;
  EXPECT_EQ(cache_->GetStatistics().cache_hits, sim_hits + 1);

  // Unfiltered SIMV is not cached by default, so the filtered form carries it.
  ASSERT_EQ(dispatcher.Dispatch("SIMV 3 filter=status:active 1 0 0 0\r\n", conn).rfind("OK RESULTS", 0), 0U);
  const auto simv_hits = cache_->GetStatistics().cache_hits;
  json simv = {{"vector", {1.0, 0.0, 0.0, 0.0}}, {"top_k", 3}, {"filter", "status:active"}};
  auto simv_res = client_->Post("/simv", simv.dump(), "application/json");
  ASSERT_TRUE(simv_res);
  ASSERT_EQ(simv_res->status, 200) << simv_res->body;
  EXPECT_EQ(cache_->GetStatistics().cache_hits, simv_hits + 1);
}

TEST_F(HttpServerTest, ReadOnlyGateMatchesTcpAndNamesTheCause) {
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});
  json write = {{"id", "item"}, {"vector", {1.0, 0.0, 0.0, 0.0}}};

  read_only_.store(true, std::memory_order_release);
  auto refused = client_->Post("/vecset", write.dump(), "application/json");
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->status, 503);
  EXPECT_EQ(json::parse(refused->body)["error"], "Snapshot in progress");
  EXPECT_EQ(json::parse(refused->body)["code"], "READONLY");
  EXPECT_EQ(refused->get_header_value("Retry-After"), "1");
  // Diagnostic and cache administration stay available, as on TCP.
  EXPECT_EQ(client_->Get("/dump/status")->status, 200);
  EXPECT_EQ(client_->Post("/cache/clear", "", "application/json")->status, 200);
  json sim = {{"id", "item"}, {"top_k", 1}, {"mode", "vectors"}};
  EXPECT_EQ(client_->Post("/sim", sim.dump(), "application/json")->status, 200);
  read_only_.store(false, std::memory_order_release);

  handler_ctx_.durability_failed.store(true, std::memory_order_release);
  auto latched = client_->Post("/vecset", write.dump(), "application/json");
  ASSERT_TRUE(latched);
  EXPECT_EQ(latched->status, 503);
  EXPECT_EQ(json::parse(latched->body)["error"], "Writes are refused until restart");
  EXPECT_EQ(json::parse(latched->body)["code"], "PERSISTENCE");
  EXPECT_FALSE(latched->has_header("Retry-After"));
  handler_ctx_.durability_failed.store(false, std::memory_order_release);
}

TEST_F(HttpServerTest, NonObjectBodiesAndMistypedFieldsAre400WithAPlainMessage) {
  const std::vector<std::pair<std::string, std::string>> requests = {{"/event", "[1]"},
                                                                     {"/vecset", "1"},
                                                                     {"/metaset", "\"x\""},
                                                                     {"/sim", "[]"},
                                                                     {"/simv", "null"},
                                                                     {"/dump/save", "[]"},
                                                                     {"/dump/save", R"({"filepath":5})"},
                                                                     {"/dump/load", "[]"},
                                                                     {"/dump/verify", R"({"filepath":[]})"},
                                                                     {"/dump/info", "1"},
                                                                     {"/sim", R"({"id":"x","mode":7})"}};
  for (const auto& [path, body] : requests) {
    auto res = client_->Post(path, body, "application/json");
    ASSERT_TRUE(res) << path;
    EXPECT_EQ(res->status, 400) << path << " " << body << " -> " << res->body;
    auto parsed = json::parse(res->body);
    ASSERT_TRUE(parsed["error"].is_string()) << res->body;
    EXPECT_NE(parsed["error"].get<std::string>().front(), '{') << res->body;
  }
  auto vecdel = client_->Delete("/vecset", "[1]", "application/json");
  ASSERT_TRUE(vecdel);
  EXPECT_EQ(vecdel->status, 400) << vecdel->body;
}

TEST_F(HttpServerTest, TopKAndMinScoreAreRejectedNotNarrowed) {
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});
  config_->similarity.max_top_k = 100;
  for (const char* top_k : {"4294967297", "-4294967295", "18446744073709551615", "0", "101"}) {
    const std::string sim = std::string(R"({"id":"item","mode":"vectors","top_k":)") + top_k + "}";
    auto sim_res = client_->Post("/sim", sim, "application/json");
    ASSERT_TRUE(sim_res);
    EXPECT_EQ(sim_res->status, 400) << top_k << " -> " << sim_res->body;
    EXPECT_NE(sim_res->body.find("top_k"), std::string::npos) << sim_res->body;

    const std::string simv = std::string(R"({"vector":[1,0,0,0],"top_k":)") + top_k + "}";
    auto simv_res = client_->Post("/simv", simv, "application/json");
    ASSERT_TRUE(simv_res);
    EXPECT_EQ(simv_res->status, 400) << top_k << " -> " << simv_res->body;
  }
  // The message matches the one TCP SIM gives for the same value.
  auto over = client_->Post("/sim", R"({"id":"item","top_k":4294967297})", "application/json");
  EXPECT_EQ(json::parse(over->body)["error"], "top_k 4294967297 exceeds maximum allowed: 100");
  EXPECT_EQ(json::parse(over->body)["code"], "ARG");

  auto min_score = client_->Post("/sim", R"({"id":"item","min_score":1e300})", "application/json");
  ASSERT_TRUE(min_score);
  EXPECT_EQ(min_score->status, 400) << min_score->body;
}

TEST_F(HttpServerTest, MetadataIntegerBeyondInt64IsStoredAsTheDoubleTcpWouldStore) {
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});
  auto res = client_->Post("/metaset", R"({"id":"item","metadata":{"big":18446744073709551615}})", "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  const auto metadata = metadata_store_->Get("item");
  ASSERT_TRUE(metadata.has_value());
  EXPECT_DOUBLE_EQ(std::get<double>(metadata->at("big")), 18446744073709551615.0);
}

TEST_F(HttpServerTest, IdsThatWouldBreakTcpFramingAreRejectedWith400) {
  for (const char* id : {"a b", "a\r\nb", "tab\there"}) {
    json vecset = {{"id", id}, {"vector", {1.0, 0.0, 0.0, 0.0}}};
    auto vecset_res = client_->Post("/vecset", vecset.dump(), "application/json");
    ASSERT_TRUE(vecset_res);
    EXPECT_EQ(vecset_res->status, 400) << vecset_res->body;

    json event = {{"ctx", "ctx1"}, {"id", id}, {"type", "ADD"}, {"score", 10}};
    auto event_res = client_->Post("/event", event.dump(), "application/json");
    ASSERT_TRUE(event_res);
    EXPECT_EQ(event_res->status, 400) << event_res->body;
  }
  EXPECT_EQ(vector_store_->GetVectorCount(), 0U);
  EXPECT_FALSE(handler_ctx_.durability_failed.load());
}

TEST_F(HttpServerTest, DumpResponsesReportPathsContainingWhitespaceWhole) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("nvecd http dump " + std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
  handler_ctx_.dump_dir = dir.string();
  config_->snapshot.mode = "lock";
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});

  // The operator's directory may contain a space; a requested name may not.
  const std::string expected = fs::weakly_canonical(dir / "snap.nvec").string();
  json body = {{"filepath", "snap.nvec"}};
  for (const char* route : {"/dump/save", "/dump/verify", "/dump/load"}) {
    auto res = client_->Post(route, body.dump(), "application/json");
    ASSERT_TRUE(res) << route;
    ASSERT_EQ(res->status, 200) << route << " -> " << res->body;
    EXPECT_EQ(json::parse(res->body)["filepath"], expected) << route;
  }
  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, DumpPathsThatCannotBeOneProtocolTokenAreRejected) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("nvecd_http_token_" + std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
  handler_ctx_.dump_dir = dir.string();
  config_->snapshot.mode = "lock";

  for (const char* name : {"a\r\nEND.nvec", "with space.nvec", "tab\there.nvec", "bell\a.nvec"}) {
    json body = {{"filepath", name}};
    for (const char* route : {"/dump/save", "/dump/verify", "/dump/load", "/dump/info"}) {
      auto res = client_->Post(route, body.dump(), "application/json");
      ASSERT_TRUE(res) << route;
      EXPECT_EQ(res->status, 400) << route << " -> " << res->body;
      EXPECT_EQ(json::parse(res->body)["error"], "Invalid filepath: must not contain whitespace or control characters");
      EXPECT_EQ(json::parse(res->body)["code"], "ARG");
    }
  }
  EXPECT_TRUE(fs::is_empty(dir));
  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, ClientMistakesReturn4xxNot5xx) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("nvecd_http_missing_" + std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
  handler_ctx_.dump_dir = dir.string();

  json missing = {{"filepath", "absent.nvec"}};
  for (const char* route : {"/dump/verify", "/dump/info", "/dump/load"}) {
    auto res = client_->Post(route, missing.dump(), "application/json");
    ASSERT_TRUE(res) << route;
    EXPECT_EQ(res->status, 404) << route << " -> " << res->body;
  }

  json evt = {{"ctx", ""}, {"type", "ADD"}, {"id", "item"}, {"score", 10}};
  auto res = client_->Post("/event", evt.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400) << res->body;

  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, EventsModeFilterKeepsVectorlessMatches) {
  // Seed co-occurrence between "query" and four neighbors in one context. The
  // neighbors have no stored vectors, exercising the cold-start path.
  for (const char* id : {"query", "keep1", "drop1", "keep2", "drop2"}) {
    json evt;
    evt["ctx"] = "ctx1";
    evt["type"] = "ADD";
    evt["id"] = id;
    evt["score"] = 50;
    ASSERT_EQ(client_->Post("/event", evt.dump(), "application/json")->status, 200);
  }

  metadata_store_->Set("keep1", {{"status", std::string("active")}});
  metadata_store_->Set("drop1", {{"status", std::string("draft")}});
  metadata_store_->Set("keep2", {{"status", std::string("active")}});
  metadata_store_->Set("drop2", {{"status", std::string("draft")}});
  // Put more than the old fixed 3x prefix ahead of both matches.
  for (int i = 0; i < 10; ++i) {
    const std::string id = "high_drop" + std::to_string(i);
    co_index_->SetScore("query", id, 10000.0F - static_cast<float>(i));
    metadata_store_->Set(id, {{"status", std::string("draft")}});
  }

  json req_body;
  req_body["id"] = "query";
  req_body["top_k"] = 2;
  req_body["mode"] = "events";
  req_body["filter"] = "status:active";

  auto res = client_->Post("/sim", req_body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);

  auto body = json::parse(res->body);
  EXPECT_EQ(body["count"], 2);
  std::vector<std::string> ids;
  for (const auto& item : body["results"]) {
    ids.push_back(item["id"].get<std::string>());
  }
  EXPECT_NE(std::find(ids.begin(), ids.end(), "keep1"), ids.end());
  EXPECT_NE(std::find(ids.begin(), ids.end(), "keep2"), ids.end());
  EXPECT_EQ(std::find(ids.begin(), ids.end(), "drop1"), ids.end());
}

TEST_F(HttpServerTest, VecsetDimensionMismatchRejectedEarly) {
  json vec1;
  vec1["id"] = "first";
  vec1["vector"] = {1.0f, 0.0f, 0.0f, 0.0f};
  ASSERT_EQ(client_->Post("/vecset", vec1.dump(), "application/json")->status, 200);

  // Store dimension is now fixed at 4; a 2-dim vector must be rejected with 400.
  json vec2;
  vec2["id"] = "bad";
  vec2["vector"] = {1.0f, 0.0f};
  auto res = client_->Post("/vecset", vec2.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
}

TEST_F(HttpServerTest, FiniteDoubleOutsideFloatRangeIsRejectedWithoutMutation) {
  json vecset = {{"id", "huge"}, {"vector", json::array({1e300, 0.0, 0.0, 0.0})}};
  auto vecset_response = client_->Post("/vecset", vecset.dump(), "application/json");
  ASSERT_TRUE(vecset_response);
  EXPECT_EQ(vecset_response->status, 400);
  EXPECT_FALSE(vector_store_->HasVector("huge"));

  json simv = {{"vector", json::array({1e300, 0.0, 0.0, 0.0})}, {"top_k", 1}};
  auto simv_response = client_->Post("/simv", simv.dump(), "application/json");
  ASSERT_TRUE(simv_response);
  EXPECT_EQ(simv_response->status, 400);
}

TEST_F(HttpServerTest, ExcludedVectorPayloadsStillLogInlineMetadata) {
  // include_vectors=false omits only the vector payload. A VECSET without
  // metadata writes no record, so a closed WAL cannot fail it; one carrying
  // metadata logs that metadata, so the closed WAL refuses it before any
  // mutation, exactly as a METASET would be refused.
  config_->wal.include_vectors = false;
  storage::WriteAheadLog closed_wal;
  handler_ctx_.wal = &closed_wal;

  json plain;
  plain["id"] = "snapshot-backed";
  plain["vector"] = {1.0, 0.0, 0.0, 0.0};
  auto plain_res = client_->Post("/vecset", plain.dump(), "application/json");
  ASSERT_TRUE(plain_res);
  EXPECT_EQ(plain_res->status, 200) << plain_res->body;
  EXPECT_TRUE(vector_store_->HasVector("snapshot-backed"));

  json with_metadata = plain;
  with_metadata["id"] = "with-metadata";
  with_metadata["metadata"] = {{"status", "active"}};
  auto metadata_res = client_->Post("/vecset", with_metadata.dump(), "application/json");
  ASSERT_TRUE(metadata_res);
  EXPECT_EQ(metadata_res->status, 503) << metadata_res->body;
  EXPECT_FALSE(vector_store_->HasVector("with-metadata"));
  EXPECT_FALSE(metadata_store_->Get("with-metadata").has_value());
  handler_ctx_.wal = nullptr;
}

TEST_F(HttpServerTest, EventScoreRangeIsEnforcedByTheSharedWritePath) {
  json body;
  body["ctx"] = "ctx1";
  body["id"] = "item1";
  body["type"] = "ADD";
  body["score"] = 101;

  auto res = client_->Post("/event", body.dump(), "application/json");

  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400) << res->body;
  EXPECT_EQ(event_store_->GetTotalEventCount(), 0U);
}

TEST_F(HttpServerTest, EventScoreBoundsAreInclusiveAndValuesOutsideThemAreRejected) {
  // Both ends of the accepted range are valid values, and the first value past
  // either end is not. Posting all four over HTTP pins the boundary rather than
  // one side of it, and the store count distinguishes a rejected write from an
  // accepted one that merely reported an error.
  const auto post_score = [this](const std::string& id, const json& score) {
    json body;
    body["ctx"] = "bounds";
    body["id"] = id;
    body["type"] = "ADD";
    body["score"] = score;
    return client_->Post("/event", body.dump(), "application/json");
  };

  auto lower_bound = post_score("at-zero", 0);
  ASSERT_TRUE(lower_bound);
  EXPECT_EQ(lower_bound->status, 200) << lower_bound->body;

  auto upper_bound = post_score("at-hundred", 100);
  ASSERT_TRUE(upper_bound);
  EXPECT_EQ(upper_bound->status, 200) << upper_bound->body;

  const uint64_t accepted = event_store_->GetTotalEventCount();
  EXPECT_EQ(accepted, 2U) << "Both boundary values should have been stored";

  auto below = post_score("below-zero", -1);
  ASSERT_TRUE(below);
  EXPECT_EQ(below->status, 400) << below->body;
  EXPECT_NE(below->body.find("[0, 100]"), std::string::npos)
      << "Rejection did not name the accepted range: " << below->body;

  auto above = post_score("above-hundred", 101);
  ASSERT_TRUE(above);
  EXPECT_EQ(above->status, 400) << above->body;
  EXPECT_NE(above->body.find("[0, 100]"), std::string::npos)
      << "Rejection did not name the accepted range: " << above->body;

  EXPECT_EQ(event_store_->GetTotalEventCount(), accepted) << "A rejected score must not reach the store";
}

TEST_F(HttpServerTest, EventScoreMustBeAnIntegerBeforeTheWriteIsAttempted) {
  // A fractional or textual score is rejected by the HTTP layer itself. The
  // shared write path cannot stand in for this check: it only ever sees an int,
  // so a fraction that got past here would be truncated to a value the store
  // happily accepts, and the request would report success for a score the
  // client never sent.
  const auto post_raw_score = [this](const std::string& id, const std::string& raw_score) {
    const std::string body = R"({"ctx":"types","id":")" + id + R"(","type":"ADD","score":)" + raw_score + "}";
    return client_->Post("/event", body, "application/json");
  };

  auto fractional = post_raw_score("fractional", "50.5");
  ASSERT_TRUE(fractional);
  EXPECT_EQ(fractional->status, 400) << fractional->body;
  EXPECT_NE(fractional->body.find("must be an integer"), std::string::npos)
      << "Fractional score was not rejected as a type error: " << fractional->body;

  auto textual = post_raw_score("textual", R"("fifty")");
  ASSERT_TRUE(textual);
  EXPECT_EQ(textual->status, 400) << textual->body;
  EXPECT_NE(textual->body.find("must be an integer"), std::string::npos)
      << "Non-numeric score was not rejected as a type error: " << textual->body;

  EXPECT_EQ(event_store_->GetTotalEventCount(), 0U) << "A non-integer score must not reach the store";
}

TEST_F(HttpServerTest, RoutesWithoutASuccessBodyAreStillCountedByType) {
  // /config and /cache/stats have no per-handler counter of their own: the
  // route declaration is what puts them in the command statistics, exactly as
  // the TCP dispatcher counts CONFIG SHOW and CACHE STATS.
  const uint64_t config_before = stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kConfig)].load();
  const uint64_t cache_before = stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kCache)].load();

  ASSERT_TRUE(client_->Get("/config"));
  ASSERT_TRUE(client_->Get("/cache/stats"));

  EXPECT_EQ(stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kConfig)].load(), config_before + 1);
  EXPECT_EQ(stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kCache)].load(), cache_before + 1);
}

TEST_F(HttpServerTest, HealthAndMetricsAreNotCountedAsCommands) {
  const uint64_t total_before = stats_.total_commands.load();

  ASSERT_TRUE(client_->Get("/health"));
  ASSERT_TRUE(client_->Get("/health/live"));
  ASSERT_TRUE(client_->Get("/health/ready"));
  ASSERT_TRUE(client_->Get("/health/detail"));
  ASSERT_TRUE(client_->Get("/metrics"));

  EXPECT_EQ(stats_.total_commands.load(), total_before);
}

TEST_F(HttpServerTest, RejectedWriteIsCountedAsAFailedCommand) {
  const uint64_t total_before = stats_.total_commands.load();
  const uint64_t failed_before = stats_.failed_commands.load();

  auto res = client_->Post("/vecset", "{not json", "application/json");

  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 400);
  EXPECT_EQ(stats_.total_commands.load(), total_before + 1);
  EXPECT_EQ(stats_.failed_commands.load(), failed_before + 1);
  EXPECT_LE(stats_.failed_commands.load(), stats_.total_commands.load());
}

TEST_F(HttpServerTest, WriteEndpointsRejectDuringLockSnapshot) {
  read_only_.store(true);
  json vec;
  vec["id"] = "blocked";
  vec["vector"] = {1.0F, 0.0F, 0.0F, 0.0F};
  auto res = client_->Post("/vecset", vec.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 503);
}

namespace {

/// One row of a search response.
struct SearchRow {
  std::string id;
  double score;
};

/// Rows of a TCP "OK RESULTS n" reply, ignoring any trailing block.
std::optional<std::vector<SearchRow>> TcpRows(const std::string& response) {
  auto parsed = nvecd::client::transport::ParseSearchResponse(response);
  if (!parsed) {
    return std::nullopt;
  }
  std::vector<SearchRow> rows;
  rows.reserve(parsed->results.size());
  for (auto& row : parsed->results) {
    rows.push_back({std::move(row.id), row.score});
  }
  return rows;
}

/// Rows of an HTTP search response body.
std::vector<SearchRow> HttpRows(const json& body) {
  std::vector<SearchRow> rows;
  for (const auto& item : body["results"]) {
    rows.push_back({item["id"].get<std::string>(), item["score"].get<double>()});
  }
  return rows;
}

/// Ids of an HTTP search response body, in rank order.
std::vector<std::string> HttpIds(const json& body) {
  std::vector<std::string> ids;
  for (const auto& item : body["results"]) {
    ids.push_back(item["id"].get<std::string>());
  }
  return ids;
}

void ExpectSameRows(const std::optional<std::vector<SearchRow>>& parsed_tcp, const std::vector<SearchRow>& http,
                    const std::string& what) {
  ASSERT_TRUE(parsed_tcp.has_value()) << what;
  const auto& tcp = *parsed_tcp;
  ASSERT_EQ(tcp.size(), http.size()) << what;
  for (size_t i = 0; i < tcp.size(); ++i) {
    EXPECT_EQ(tcp[i].id, http[i].id) << what << " row " << i;
    EXPECT_NEAR(tcp[i].score, http[i].score, 1e-4) << what << " row " << i;
  }
}

/// True when no value anywhere in @p value is null.
bool HasNoNull(const json& value) {
  if (value.is_null()) {
    return false;
  }
  if (value.is_structured()) {
    for (const auto& child : value) {
      if (!HasNoNull(child)) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

TEST_F(HttpServerTest, RecTopItemdelMirrorTcp) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD seed_a 5\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD pop_a 9\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT v ADD pop_b 3\r\n", conn), "OK EVENT\r\n");
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_a", 10.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_b", 4.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_c", 2.0F).has_value());

  auto rec = client_->Post("/rec", R"({"ctx":"u","top_k":5,"mode":"events"})", "application/json");
  ASSERT_TRUE(rec);
  ASSERT_EQ(rec->status, 200) << rec->body;
  auto rec_body = json::parse(rec->body);
  EXPECT_EQ(rec_body["status"], "ok");
  EXPECT_EQ(rec_body["mode"], "events");
  EXPECT_EQ(rec_body["count"], rec_body["results"].size());
  const auto tcp_rec = TcpRows(dispatcher.Dispatch("REC u 5 mode=events\r\n", conn));
  ASSERT_TRUE(tcp_rec.has_value());
  ASSERT_FALSE(tcp_rec->empty());
  ExpectSameRows(tcp_rec, HttpRows(rec_body), "REC");

  auto rec_excl =
      client_->Post("/rec", R"({"ctx":"u","top_k":5,"mode":"events","exclude":["x_a"]})", "application/json");
  ASSERT_TRUE(rec_excl);
  ASSERT_EQ(rec_excl->status, 200) << rec_excl->body;
  ExpectSameRows(TcpRows(dispatcher.Dispatch("REC u 5 mode=events exclude=x_a\r\n", conn)),
                 HttpRows(json::parse(rec_excl->body)), "REC exclude");

  auto top = client_->Post("/top", R"({"top_k":3})", "application/json");
  ASSERT_TRUE(top);
  ASSERT_EQ(top->status, 200) << top->body;
  auto top_body = json::parse(top->body);
  EXPECT_EQ(top_body["mode"], "popularity");
  const auto tcp_top = TcpRows(dispatcher.Dispatch("TOP 3\r\n", conn));
  ASSERT_TRUE(tcp_top.has_value());
  ASSERT_FALSE(tcp_top->empty());
  ExpectSameRows(tcp_top, HttpRows(top_body), "TOP");

  auto top_excl = client_->Post("/top", R"({"top_k":3,"exclude":["pop_a"]})", "application/json");
  ASSERT_TRUE(top_excl);
  ASSERT_EQ(top_excl->status, 200) << top_excl->body;
  ExpectSameRows(TcpRows(dispatcher.Dispatch("TOP 3 exclude=pop_a\r\n", conn)), HttpRows(json::parse(top_excl->body)),
                 "TOP exclude");

  // ITEMDEL: unknown and repeated ids succeed, a deleted id refuses later writes, and the item leaves the results.
  auto deleted = client_->Delete("/item", R"({"id":"x_a"})", "application/json");
  ASSERT_TRUE(deleted);
  EXPECT_EQ(deleted->status, 200) << deleted->body;
  EXPECT_EQ(client_->Delete("/item", R"({"id":"x_a"})", "application/json")->status, 200);
  EXPECT_EQ(client_->Delete("/item", R"({"id":"never_existed"})", "application/json")->status, 200);
  auto vecset = client_->Post("/vecset", R"({"id":"x_a","vector":[1,0,0,0]})", "application/json");
  ASSERT_TRUE(vecset);
  EXPECT_EQ(vecset->status, 410);
  EXPECT_EQ(dispatcher.Dispatch("VECSET x_a 1 0 0 0\r\n", conn).rfind("ERROR", 0), 0U);

  auto after = client_->Post("/rec", R"({"ctx":"u","top_k":5,"mode":"events"})", "application/json");
  ASSERT_TRUE(after);
  ASSERT_EQ(after->status, 200);
  const auto http_after = HttpRows(json::parse(after->body));
  ExpectSameRows(TcpRows(dispatcher.Dispatch("REC u 5 mode=events\r\n", conn)), http_after, "REC after ITEMDEL");
  for (const auto& row : http_after) {
    EXPECT_NE(row.id, "x_a");
  }

  auto bad_id = client_->Delete("/item", R"({"id":"bad id"})", "application/json");
  ASSERT_TRUE(bad_id);
  EXPECT_EQ(bad_id->status, 400);
  EXPECT_EQ(json::parse(bad_id->body)["error"], server::ValidateItemId("bad id").error().message());
  auto unknown = client_->Delete("/item", R"({"id":"x","extra":1})", "application/json");
  ASSERT_TRUE(unknown);
  EXPECT_EQ(unknown->status, 400);
  EXPECT_EQ(json::parse(unknown->body)["error"], "Unknown field: extra");
}

TEST_F(HttpServerTest, RankingOptionsRefuseTheSameValuesAsTcp) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  struct Case {
    std::string tcp;
    std::string path;
    json body;
    std::string message;
  };
  const json explore_ok = {{"ratio", 0.1}, {"max_popularity", 5}};
  // Each value is spelled the same by the TCP token and by the JSON number's dump().
  const std::vector<Case> cases = {
      {"SIM item 5 events_norm=zipf",
       "/sim",
       {{"id", "item"}, {"top_k", 5}, {"events_norm", "zipf"}},
       "Invalid events_norm value: zipf (must be none or popularity)"},
      {"SIM item 5 fusion_method=bm25",
       "/sim",
       {{"id", "item"}, {"top_k", 5}, {"fusion_method", "bm25"}},
       "Invalid fusion_method value: bm25 (must be linear or rrf)"},
      {"REC u 5 events_norm=",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"events_norm", ""}},
       "Invalid events_norm value:  (must be none or popularity)"},
      {"REC u 5 fusion_method=on",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"fusion_method", "on"}},
       "Invalid fusion_method value: on (must be linear or rrf)"},
      {"REC u 5 explore=1.5:5",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"explore", {{"ratio", 1.5}, {"max_popularity", 5}}}},
       "explore ratio 1.5 is out of range (0 to 1)"},
      {"REC u 5 explore=-1:5",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"explore", {{"ratio", -1}, {"max_popularity", 5}}}},
       "explore ratio -1 is out of range (0 to 1)"},
      {"REC u 5 explore=1.0001:5",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"explore", {{"ratio", 1.0001}, {"max_popularity", 5}}}},
       "explore ratio 1.0001 is out of range (0 to 1)"},
      {"REC u 5 explore=0.1:-1",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"explore", {{"ratio", 0.1}, {"max_popularity", -1}}}},
       "explore max_popularity -1 is out of range (0 or greater)"},
      {"REC u 5 explore=0.1:1e39",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"explore", {{"ratio", 0.1}, {"max_popularity", 1e39}}}},
       "explore max_popularity exceeds the finite float range"},
      {"REC u 5 fusion_method=bm25 explore=0.1:5",
       "/rec",
       {{"ctx", "u"}, {"top_k", 5}, {"fusion_method", "bm25"}, {"explore", explore_ok}},
       "Invalid fusion_method value: bm25 (must be linear or rrf)"},
  };
  for (const auto& c : cases) {
    EXPECT_EQ(dispatcher.Dispatch(c.tcp + "\r\n", conn), "ERROR ARG " + c.message + "\r\n") << c.tcp;
    auto res = client_->Post(c.path, c.body.dump(), "application/json");
    ASSERT_TRUE(res) << c.body.dump();
    EXPECT_EQ(res->status, 400) << c.body.dump();
    EXPECT_EQ(json::parse(res->body)["error"], c.message) << c.body.dump();
    EXPECT_EQ(json::parse(res->body)["code"], "ARG") << c.body.dump();
  }

  // Enum values are case-insensitive on TCP and exact on HTTP.
  EXPECT_EQ(dispatcher.Dispatch("SIM item 5 events_norm=Popularity fusion_method=RRF\r\n", conn).rfind("OK RESULTS", 0),
            0U);
  struct EnumRow {
    const char* field;
    const char* value;
    const char* allowed;
  };
  for (const EnumRow& row :
       {EnumRow{"events_norm", "Popularity", "none or popularity"}, EnumRow{"fusion_method", "RRF", "linear or rrf"}}) {
    auto res =
        client_->Post("/sim", json({{"id", "item"}, {"top_k", 5}, {row.field, row.value}}).dump(), "application/json");
    ASSERT_TRUE(res) << row.field;
    EXPECT_EQ(res->status, 400) << res->body;
    EXPECT_EQ(json::parse(res->body)["error"],
              std::string("Invalid ") + row.field + " value: " + row.value + " (must be " + row.allowed + ")");
    EXPECT_EQ(json::parse(res->body)["code"], "ARG");
  }

  // The accepting side of the same options answers on both surfaces.
  EXPECT_EQ(dispatcher.Dispatch("REC u 5 events_norm=popularity fusion_method=rrf explore=0.1:5\r\n", conn),
            "OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n");
  auto ok = client_->Post("/rec",
                          json({{"ctx", "u"},
                                {"top_k", 5},
                                {"events_norm", "popularity"},
                                {"fusion_method", "rrf"},
                                {"explore", explore_ok}})
                              .dump(),
                          "application/json");
  ASSERT_TRUE(ok);
  EXPECT_EQ(ok->status, 200) << ok->body;
}

namespace {

/// The write made between the first and second query of a cache-matrix row.
enum class CacheWrite { kNone, kEdgeEvent, kPopularityEvent, kVecset };

/// Whether the written item is the cached row's first item or an item outside the row.
enum class WrittenItem { kNotApplicable, kInRow, kOutsideRow };

/// One row of the cache matrix; the expected outcome follows from the id and generation rules.
struct CacheMatrixRow {
  const char* name;
  const char* mode;
  const char* events_norm;
  const char* fusion;
  CacheWrite write;
  WrittenItem item;
  bool other_surface;
  bool hit;
};

// Pairwise over the six factors, with every triple of {using, events_norm, write, written item}.
constexpr CacheWrite kNoWrite = CacheWrite::kNone;
constexpr CacheWrite kEdge = CacheWrite::kEdgeEvent;
constexpr CacheWrite kPopularity = CacheWrite::kPopularityEvent;
constexpr CacheWrite kVecset = CacheWrite::kVecset;
constexpr WrittenItem kNa = WrittenItem::kNotApplicable;
constexpr WrittenItem kIn = WrittenItem::kInRow;
constexpr WrittenItem kOut = WrittenItem::kOutsideRow;
constexpr std::array<CacheMatrixRow, 26> kCacheMatrix = {{
    {"r01", "vectors", "popularity", "linear", kNoWrite, kNa, true, true},
    {"r02", "fusion", "none", "rrf", kVecset, kOut, true, false},
    {"r03", "events", "none", "linear", kPopularity, kOut, false, true},
    {"r04", "fusion", "popularity", "linear", kEdge, kIn, false, false},
    {"r05", "vectors", "none", "rrf", kNoWrite, kNa, false, true},
    {"r06", "events", "none", "rrf", kEdge, kIn, true, false},
    {"r07", "vectors", "popularity", "rrf", kPopularity, kIn, true, false},
    {"r08", "fusion", "none", "rrf", kNoWrite, kNa, false, true},
    {"r09", "events", "popularity", "rrf", kVecset, kIn, false, false},
    {"r10", "fusion", "none", "rrf", kPopularity, kIn, true, false},
    {"r11", "events", "popularity", "rrf", kEdge, kOut, true, false},
    {"r12", "vectors", "none", "linear", kEdge, kOut, true, true},
    {"r13", "events", "none", "rrf", kNoWrite, kNa, true, true},
    {"r14", "events", "none", "rrf", kVecset, kIn, false, false},
    {"r15", "fusion", "popularity", "rrf", kVecset, kIn, true, false},
    {"r16", "fusion", "popularity", "rrf", kNoWrite, kNa, false, true},
    {"r17", "vectors", "popularity", "linear", kVecset, kOut, false, false},
    {"r18", "vectors", "none", "rrf", kVecset, kIn, false, false},
    {"r19", "events", "popularity", "rrf", kPopularity, kIn, true, false},
    {"r20", "fusion", "popularity", "linear", kPopularity, kOut, true, false},
    {"r21", "events", "none", "linear", kVecset, kOut, false, true},
    {"r22", "fusion", "none", "rrf", kEdge, kOut, false, false},
    {"r23", "vectors", "popularity", "linear", kPopularity, kOut, true, true},
    {"r24", "events", "popularity", "linear", kNoWrite, kNa, false, true},
    {"r25", "vectors", "popularity", "rrf", kEdge, kIn, false, false},
    {"r26", "vectors", "none", "rrf", kPopularity, kOut, false, true},
}};

}  // namespace

TEST_F(HttpServerTest, TcpAndHttpResolveTheSameRankingQueryToOneCacheEntry) {
  cache_->SetMinQueryCost(0.0);
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;

  for (const auto& row : kCacheMatrix) {
    const std::string prefix = std::string(row.name) + "_";
    const std::string query = prefix + "q";
    const std::string outside = prefix + "x";
    // a and b lead every mode; x is in the query's event row below them and has no vector.
    vector_store_->SetVector(query, {1.0F, 0.0F, 0.0F, 0.0F});
    vector_store_->SetVector(prefix + "a", {0.9F, 0.1F, 0.0F, 0.0F});
    vector_store_->SetVector(prefix + "b", {0.8F, 0.2F, 0.0F, 0.0F});
    ASSERT_TRUE(co_index_->SetScore(query, prefix + "a", 10.0).has_value()) << row.name;
    ASSERT_TRUE(co_index_->SetScore(query, prefix + "b", 9.0).has_value()) << row.name;
    ASSERT_TRUE(co_index_->SetScore(query, outside, 1.0).has_value()) << row.name;
    // The context an edge-changing EVENT joins.
    ASSERT_EQ(dispatcher.Dispatch("EVENT " + prefix + "e ADD " + prefix + "y 10\r\n", conn), "OK EVENT\r\n");

    // events_norm applies to events and fusion, fusion_method to fusion only; the others are refused.
    const bool sends_events_norm = std::string(row.mode) != "vectors";
    const bool sends_fusion = std::string(row.mode) == "fusion";
    const std::string tcp = "SIM " + query + " 2 mode=" + row.mode +
                            (sends_events_norm ? std::string(" events_norm=") + row.events_norm : std::string()) +
                            (sends_fusion ? std::string(" fusion_method=") + row.fusion : std::string()) + "\r\n";
    const auto entries_before = cache_->GetStatistics().current_entries;
    const auto warm = TcpRows(dispatcher.Dispatch(tcp, conn));
    ASSERT_TRUE(warm.has_value()) << row.name;
    ASSERT_FALSE(warm->empty()) << row.name;
    for (const auto& cached : *warm) {
      ASSERT_NE(cached.id, outside) << row.name;
    }
    ASSERT_EQ(cache_->GetStatistics().current_entries, entries_before + 1) << row.name;

    const std::string written = row.item == WrittenItem::kInRow ? warm->front().id : outside;
    switch (row.write) {
      case CacheWrite::kNone:
        break;
      case CacheWrite::kEdgeEvent:
        ASSERT_EQ(dispatcher.Dispatch("EVENT " + prefix + "e ADD " + written + " 10\r\n", conn), "OK EVENT\r\n");
        break;
      case CacheWrite::kPopularityEvent:
        ASSERT_EQ(dispatcher.Dispatch("EVENT " + prefix + "solo ADD " + written + " 10\r\n", conn), "OK EVENT\r\n");
        break;
      case CacheWrite::kVecset:
        ASSERT_EQ(dispatcher.Dispatch("VECSET " + written + " 0 0 1 0\r\n", conn).rfind("OK", 0), 0U) << row.name;
        break;
    }

    const auto hits_before = cache_->GetStatistics().cache_hits;
    if (row.other_surface) {
      json body = {{"id", query}, {"top_k", 2}, {"mode", row.mode}};
      if (sends_events_norm) {
        body["events_norm"] = row.events_norm;
      }
      if (sends_fusion) {
        body["fusion_method"] = row.fusion;
      }
      auto res = client_->Post("/sim", body.dump(), "application/json");
      ASSERT_TRUE(res) << row.name;
      ASSERT_EQ(res->status, 200) << row.name << " " << res->body;
    } else {
      ASSERT_TRUE(TcpRows(dispatcher.Dispatch(tcp, conn)).has_value()) << row.name;
    }
    EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before + (row.hit ? 1 : 0)) << row.name;
  }
}

TEST_F(HttpServerTest, ExploreFieldRules) {
  const auto expect_400 = [&](const std::string& path, const std::string& body, const std::string& message) {
    auto res = client_->Post(path, body, "application/json");
    ASSERT_TRUE(res) << path << " " << body;
    EXPECT_EQ(res->status, 400) << path << " " << body;
    EXPECT_EQ(json::parse(res->body)["error"], message) << path << " " << body;
  };
  const auto rec_with = [](const std::string& field, const std::string& value) {
    return R"({"ctx":"u","top_k":5,")" + field + R"(":)" + value + "}";
  };

  // The explore object: shape, required members, member types.
  for (const char* value : {"null", "[0.1,5]", R"("0.1:5")", "1"}) {
    expect_400("/rec", rec_with("explore", value), "Field 'explore' must be an object");
  }
  expect_400("/rec", rec_with("explore", "{}"), "Missing field: explore.ratio");
  expect_400("/rec", rec_with("explore", R"({"ratio":0.1})"), "Missing field: explore.max_popularity");
  expect_400("/rec", rec_with("explore", R"({"max_popularity":5})"), "Missing field: explore.ratio");
  expect_400("/rec", rec_with("explore", R"({"ratio":0.1,"max_popularity":5,"filter":"a:b"})"),
             "Unknown field: explore.filter");
  for (const char* ratio : {R"("0.1")", "true", "null"}) {
    expect_400("/rec", rec_with("explore", std::string(R"({"ratio":)") + ratio + R"(,"max_popularity":5})"),
               "Field 'explore.ratio' must be a finite number");
  }
  for (const char* max_popularity : {R"("5")", "false", "[5]"}) {
    expect_400("/rec", rec_with("explore", std::string(R"({"ratio":0.1,"max_popularity":)") + max_popularity + "}"),
               "Field 'explore.max_popularity' must be a finite number");
  }

  // A number beyond double range fails the body parse before any field rule.
  expect_400("/rec", rec_with("explore", R"({"ratio":1e999,"max_popularity":5})"), "Invalid JSON body");
  expect_400("/rec", rec_with("explore", R"({"ratio":0.1,"max_popularity":1e999})"), "Invalid JSON body");

  // Range ends: checked as doubles, so values a float would round into range are still refused.
  expect_400("/rec", rec_with("explore", R"({"ratio":-0.0001,"max_popularity":0})"),
             "explore ratio -0.0001 is out of range (0 to 1)");
  expect_400("/rec", rec_with("explore", R"({"ratio":1.00000001,"max_popularity":0})"),
             "explore ratio 1.00000001 is out of range (0 to 1)");
  expect_400("/rec", rec_with("explore", R"({"ratio":0,"max_popularity":1e39})"),
             "explore max_popularity exceeds the finite float range");

  // events_norm and fusion_method take strings only; a string outside the set gets the value message.
  for (const char* value : {"null", "0", "true", R"(["popularity"])"}) {
    expect_400("/rec", rec_with("events_norm", value), "Field 'events_norm' must be a string");
    expect_400("/sim", std::string(R"({"id":"item","events_norm":)") + value + "}",
               "Field 'events_norm' must be a string");
  }
  for (const char* value : {"null", "1", "false", R"(["rrf"])"}) {
    expect_400("/rec", rec_with("fusion_method", value), "Field 'fusion_method' must be a string");
    expect_400("/sim", std::string(R"({"id":"item","fusion_method":)") + value + "}",
               "Field 'fusion_method' must be a string");
  }
  expect_400("/sim", R"({"id":"item","events_norm":"p"})", "Invalid events_norm value: p (must be none or popularity)");
  expect_400("/sim", R"({"id":"item","fusion_method":""})", "Invalid fusion_method value:  (must be linear or rrf)");

  // Routes that do not take the fields refuse them by name.
  expect_400("/sim", R"({"id":"item","explore":{"ratio":0.1,"max_popularity":5}})", "Unknown field: explore");
  expect_400("/simv", R"({"vector":[1,0,0,0],"events_norm":"popularity"})", "Unknown field: events_norm");
  expect_400("/simv", R"({"vector":[1,0,0,0],"fusion_method":"rrf"})", "Unknown field: fusion_method");
  expect_400("/simv", R"({"vector":[1,0,0,0],"explore":{"ratio":0.1,"max_popularity":5}})", "Unknown field: explore");
  expect_400("/top", R"({"top_k":3,"events_norm":"popularity"})", "Unknown field: events_norm");
  expect_400("/top", R"({"top_k":3,"fusion_method":"rrf"})", "Unknown field: fusion_method");
  expect_400("/top", R"({"top_k":3,"explore":{"ratio":0.1,"max_popularity":5}})", "Unknown field: explore");

  // Accepted values: 0 and -0 reserve no slot, and the answer carries "explored" exactly when asked.
  const auto expect_explored = [&](const std::string& body, bool present) {
    auto res = client_->Post("/rec", body, "application/json");
    ASSERT_TRUE(res) << body;
    ASSERT_EQ(res->status, 200) << body << " -> " << res->body;
    const auto parsed = json::parse(res->body);
    EXPECT_EQ(parsed["count"], parsed["results"].size()) << body;
    ASSERT_EQ(parsed.contains("explored"), present) << body;
    if (present) {
      EXPECT_EQ(parsed["explored"], json::array()) << body;
    }
  };
  expect_explored(rec_with("explore", R"({"ratio":0,"max_popularity":0})"), true);
  expect_explored(rec_with("explore", R"({"ratio":-0.0,"max_popularity":-0.0})"), true);
  expect_explored(rec_with("explore", R"({"max_popularity":3.4028234663852886e38,"ratio":1})"), true);
  expect_explored(rec_with("explore", R"({"ratio":0.5,"max_popularity":10})"), true);
  expect_explored(rec_with("events_norm", R"("popularity")"), false);
  expect_explored(R"({"ctx":"u","top_k":5})", false);
}

TEST_F(HttpServerTest, CtxdelMirrorsTcp) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  // Two contexts with the same content, one removed over each surface, and a third that stays.
  for (const char* ctx : {"u_tcp", "u_http"}) {
    ASSERT_EQ(dispatcher.Dispatch(std::string("EVENT ") + ctx + " ADD a 10\r\n", conn), "OK EVENT\r\n");
    ASSERT_EQ(dispatcher.Dispatch(std::string("EVENT ") + ctx + " ADD b 20\r\n", conn), "OK EVENT\r\n");
  }
  ASSERT_EQ(dispatcher.Dispatch("EVENT keep ADD a 3\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT keep ADD b 4\r\n", conn), "OK EVENT\r\n");
  ASSERT_FLOAT_EQ(co_index_->GetScore("a", "b"), 412.0F);

  ASSERT_EQ(dispatcher.Dispatch("CTXDEL u_tcp\r\n", conn), "OK CTXDEL\r\n");
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 212.0F);

  auto removed = client_->Delete("/context", R"({"ctx":"u_http"})", "application/json");
  ASSERT_TRUE(removed);
  ASSERT_EQ(removed->status, 200) << removed->body;
  EXPECT_EQ(json::parse(removed->body), json({{"status", "ok"}}));
  EXPECT_FALSE(event_store_->HasContext("u_http"));
  EXPECT_TRUE(event_store_->HasContext("keep"));
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 12.0F);

  // A repeated and an unknown context succeed and change nothing.
  const auto generation = co_index_->GetGeneration();
  EXPECT_EQ(client_->Delete("/context", R"({"ctx":"u_http"})", "application/json")->status, 200);
  EXPECT_EQ(client_->Delete("/context", R"({"ctx":"never_existed"})", "application/json")->status, 200);
  EXPECT_EQ(co_index_->GetGeneration(), generation);

  auto top = client_->Post("/top", R"({"top_k":3})", "application/json");
  ASSERT_TRUE(top);
  ASSERT_EQ(top->status, 200) << top->body;
  const auto tcp_top = TcpRows(dispatcher.Dispatch("TOP 3\r\n", conn));
  ASSERT_TRUE(tcp_top.has_value());
  ASSERT_EQ(tcp_top->size(), 2U);
  ExpectSameRows(tcp_top, HttpRows(json::parse(top->body)), "TOP after CTXDEL");

  auto bad_ctx = client_->Delete("/context", R"({"ctx":"bad ctx"})", "application/json");
  ASSERT_TRUE(bad_ctx);
  EXPECT_EQ(bad_ctx->status, 400);
  EXPECT_EQ(json::parse(bad_ctx->body)["error"], server::ValidateContextId("bad ctx").error().message());
  auto wrong_field = client_->Delete("/context", R"({"id":"keep"})", "application/json");
  ASSERT_TRUE(wrong_field);
  EXPECT_EQ(wrong_field->status, 400);
  EXPECT_EQ(json::parse(wrong_field->body)["error"], "Unknown field: id");
  EXPECT_TRUE(event_store_->HasContext("keep"));
}

TEST_F(HttpServerTest, CtxgetMatchesTheTcpBlock) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD a 30 timestamp=1000\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT u SET b 100 timestamp=1001\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT u DEL c timestamp=1002\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD a 20 timestamp=1003\r\n", conn), "OK EVENT\r\n");
  ASSERT_EQ(dispatcher.Dispatch("CTXGET u\r\n", conn), "OK CTXGET 3\r\nb 100 1001\r\nc 0 1002\r\na 50 1003\r\nEND\r\n");

  auto res = client_->Get("/context?ctx=u");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(res->get_header_value("Cache-Control"), "no-store");
  EXPECT_EQ(json::parse(res->body), json::parse(R"({"status":"ok","ctx":"u","count":3,"states":[
      {"id":"b","score":100,"timestamp":1001},
      {"id":"c","score":0,"timestamp":1002},
      {"id":"a","score":50,"timestamp":1003}]})"));

  auto unknown = client_->Get("/context?ctx=nobody");
  ASSERT_TRUE(unknown);
  ASSERT_EQ(unknown->status, 200) << unknown->body;
  EXPECT_EQ(json::parse(unknown->body), json::parse(R"({"status":"ok","ctx":"nobody","count":0,"states":[]})"));
  EXPECT_FALSE(event_store_->HasContext("nobody"));
}

TEST_F(HttpServerTest, CtxgetIsServedWithoutCredentials) {
  server::HttpServerConfig gated_config;
  gated_config.bind = "127.0.0.1";
  gated_config.port = 0;
  gated_config.allow_cidrs = {"127.0.0.0/8"};
  gated_config.requirepass = "s3cret";
  server::HttpServer gated(gated_config, &handler_ctx_, config_.get(), &loading_, &stats_);
  ASSERT_TRUE(gated.Start());
  httplib::Client client("http://127.0.0.1:" + std::to_string(gated.GetPort()));

  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD a 10 timestamp=1000\r\n", conn), "OK EVENT\r\n");

  auto read = client.Get("/context?ctx=u");
  ASSERT_TRUE(read);
  EXPECT_EQ(read->status, 200) << read->body;
  EXPECT_EQ(json::parse(read->body)["count"], 1);
  // Removing the same context still needs the credential.
  auto remove = client.Delete("/context?ctx=u");
  ASSERT_TRUE(remove);
  EXPECT_EQ(remove->status, 401);
  EXPECT_TRUE(event_store_->HasContext("u"));
  gated.Stop();
}

TEST_F(HttpServerTest, CtxgetIsRefusedWhileASnapshotLoads) {
  loading_.store(true, std::memory_order_release);
  auto res = client_->Get("/context?ctx=u");
  loading_.store(false, std::memory_order_release);
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 503);
}

TEST_F(HttpServerTest, CtxgetIsCountedUnderItsOwnGroup) {
  auto ok = client_->Get("/context?ctx=u");
  ASSERT_TRUE(ok);
  ASSERT_EQ(ok->status, 200);
  auto missing = client_->Get("/context");
  ASSERT_TRUE(missing);
  ASSERT_EQ(missing->status, 400);

  const auto groups = stats_.CommandGroupStats();
  const auto& ctxget = groups[server::GroupIndex(server::CommandGroup::kCtxget)];
  EXPECT_EQ(ctxget.calls, 2U);
  EXPECT_EQ(ctxget.failed, 1U);
}

namespace {

/// Status code and body of one request written to the socket byte for byte, so the target reaches the server as is.
std::pair<int, std::string> RawExchange(int port, const std::string& request) {
  const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return {-1, ""};
  }
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  timeval timeout = {};
  timeout.tv_sec = 5;
  if (::setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
      ::connect(socket_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      ::send(socket_fd, request.data(), request.size(), 0) != static_cast<ssize_t>(request.size())) {
    ::close(socket_fd);
    return {-1, ""};
  }
  std::string response;
  std::array<char, 4096> buffer{};
  ssize_t received = 0;
  while ((received = ::recv(socket_fd, buffer.data(), buffer.size(), 0)) > 0) {
    response.append(buffer.data(), static_cast<size_t>(received));
  }
  ::close(socket_fd);
  const size_t status_start = response.find(' ');
  const size_t body_start = response.find("\r\n\r\n");
  if (status_start == std::string::npos || body_start == std::string::npos) {
    return {-1, response};
  }
  return {std::stoi(response.substr(status_start + 1, 3)), response.substr(body_start + 4)};
}

}  // namespace

/**
 * @brief Where the id-only routes read their identifier: query string, JSON body, or neither
 *
 * Context "a" holds one state, item "a" has a vector and is not deleted, so a
 * request that should succeed has something to act on and one that should not
 * can be seen to leave all three alone. Targets go out verbatim.
 */
class HttpIdentifierSourceTest : public HttpServerTest {
 protected:
  enum class Route : uint8_t { kGetContext, kDeleteContext, kDeleteItem, kDeleteVecset };
  enum class Query : uint8_t {
    kAbsent,
    kValid,
    kRepeatedSame,
    kRepeatedDiffer,
    kWithExtraKey,
    kForeignOnly,
    kInvalidId
  };
  enum class Body : uint8_t { kAbsent, kValidJson, kValidJsonFormContentType, kMalformed, kUnknownField };

  void SetUp() override {
    HttpServerTest::SetUp();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(vector_store_->SetVector("a", {1.0F, 0.0F, 0.0F, 0.0F}).has_value());
    server::RequestDispatcher dispatcher(handler_ctx_);
    server::ConnectionContext conn;
    ASSERT_EQ(dispatcher.Dispatch("EVENT a ADD seen 10 timestamp=1000\r\n", conn), "OK EVENT\r\n");
    verbatim_ = std::make_unique<httplib::Client>(BaseUrl());
    verbatim_->set_path_encode(false);
  }

  void TearDown() override {
    verbatim_.reset();
    HttpServerTest::TearDown();
  }

  /// One request with its target sent unchanged; an empty body sends no Content-Type.
  httplib::Result Send(const std::string& method, const std::string& target, const std::string& body = "",
                       const std::string& content_type = "application/json") {
    httplib::Request request;
    request.method = method;
    request.path = target;
    request.body = body;
    if (!body.empty()) {
      request.set_header("Content-Type", content_type);
    }
    return verbatim_->send(request);
  }

  void ExpectUntouched(const std::string& label) {
    EXPECT_TRUE(event_store_->HasContext("a")) << label;
    EXPECT_TRUE(vector_store_->HasVector("a")) << label;
    EXPECT_FALSE(event_store_->IsItemDeleted("a")) << label;
  }

  /// Sends one row of the identifier-source model and checks it against the rule table, first match wins.
  void ExpectRow(Route route, Query query, Body body) {
    const bool get = route == Route::kGetContext;
    const std::string field = route == Route::kGetContext || route == Route::kDeleteContext ? "ctx" : "id";
    const std::string path =
        route == Route::kDeleteItem ? "/item" : (route == Route::kDeleteVecset ? "/vecset" : "/context");
    const std::string method = get ? "GET" : "DELETE";

    std::string target = path;
    switch (query) {
      case Query::kAbsent:
        break;
      case Query::kValid:
        target += "?" + field + "=a";
        break;
      case Query::kRepeatedSame:
        target += "?" + field + "=a&" + field + "=a";
        break;
      case Query::kRepeatedDiffer:
        target += "?" + field + "=a&" + field + "=b";
        break;
      case Query::kWithExtraKey:
        target += "?" + field + "=a&x=1";
        break;
      case Query::kForeignOnly:
        target += "?x=1";
        break;
      case Query::kInvalidId:
        target += "?" + field + "=a%20b";
        break;
    }

    std::string payload;
    std::string content_type = "application/json";
    switch (body) {
      case Body::kAbsent:
        break;
      case Body::kValidJson:
        payload = json({{field, "a"}}).dump();
        break;
      case Body::kValidJsonFormContentType:
        payload = json({{field, "a"}}).dump();
        content_type = "application/x-www-form-urlencoded";
        break;
      case Body::kMalformed:
        payload = "{\"" + field + "\":";
        break;
      case Body::kUnknownField:
        payload = json({{field, "a"}, {"x", 1}}).dump();
        break;
    }

    const std::string invalid_id_message = field == "ctx" ? server::ValidateContextId("a b").error().message()
                                                          : server::ValidateItemId("a b").error().message();
    const bool query_names_field = query != Query::kAbsent && query != Query::kForeignOnly;
    std::optional<std::string> error;
    std::string code = "SYNTAX";
    if (query == Query::kWithExtraKey || (get && query == Query::kForeignOnly)) {
      error = "Unknown field: x";
    } else if (query == Query::kRepeatedSame || query == Query::kRepeatedDiffer) {
      error = "Field given more than once: " + field;
    } else if (get && query == Query::kAbsent) {
      error = "Missing field: ctx";
    } else if (get && query == Query::kInvalidId) {
      error = invalid_id_message;
      code = "ARG";
    } else if (get) {
      error = std::nullopt;
    } else if (query_names_field && body != Body::kAbsent) {
      error = "Give " + field + " in the query string or in the body, not both";
    } else if (query == Query::kInvalidId) {
      error = invalid_id_message;
      code = "ARG";
    } else if (query_names_field) {
      error = std::nullopt;
    } else if (body == Body::kAbsent || body == Body::kMalformed) {
      error = "Invalid JSON body";
    } else if (body == Body::kUnknownField) {
      error = "Unknown field: x";
    }

    const std::string label = method + " " + target + " body=" + payload + " (" + content_type + ")";
    auto res = Send(method, target, payload, content_type);
    ASSERT_TRUE(res) << label;
    if (error.has_value()) {
      EXPECT_EQ(res->status, 400) << label;
      EXPECT_EQ(json::parse(res->body), json({{"error", *error}, {"code", code}})) << label;
      ExpectUntouched(label);
      return;
    }
    ASSERT_EQ(res->status, 200) << label << " " << res->body;
    switch (route) {
      case Route::kGetContext:
        EXPECT_EQ(
            json::parse(res->body),
            json::parse(R"({"status":"ok","ctx":"a","count":1,"states":[{"id":"seen","score":10,"timestamp":1000}]})"))
            << label;
        ExpectUntouched(label);
        break;
      case Route::kDeleteContext:
        EXPECT_FALSE(event_store_->HasContext("a")) << label;
        break;
      case Route::kDeleteItem:
        EXPECT_TRUE(event_store_->IsItemDeleted("a")) << label;
        break;
      case Route::kDeleteVecset:
        EXPECT_FALSE(vector_store_->HasVector("a")) << label;
        break;
    }
  }

  std::unique_ptr<httplib::Client> verbatim_;
};

TEST_F(HttpIdentifierSourceTest, GetContextRepeatedDifferFormContentType) {
  ExpectRow(Route::kGetContext, Query::kRepeatedDiffer, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextWithExtraKeyFormContentType) {
  ExpectRow(Route::kDeleteContext, Query::kWithExtraKey, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, GetContextValidNoBody) {
  ExpectRow(Route::kGetContext, Query::kValid, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemRepeatedSameValidJson) {
  ExpectRow(Route::kDeleteItem, Query::kRepeatedSame, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextInvalidIdNoBody) {
  ExpectRow(Route::kDeleteContext, Query::kInvalidId, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetRepeatedDifferNoBody) {
  ExpectRow(Route::kDeleteVecset, Query::kRepeatedDiffer, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, GetContextInvalidIdMalformedBody) {
  ExpectRow(Route::kGetContext, Query::kInvalidId, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, GetContextWithExtraKeyUnknownFieldBody) {
  ExpectRow(Route::kGetContext, Query::kWithExtraKey, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemWithExtraKeyMalformedBody) {
  ExpectRow(Route::kDeleteItem, Query::kWithExtraKey, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextRepeatedDifferValidJson) {
  ExpectRow(Route::kDeleteContext, Query::kRepeatedDiffer, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetValidMalformedBody) {
  ExpectRow(Route::kDeleteVecset, Query::kValid, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextValidValidJson) {
  ExpectRow(Route::kDeleteContext, Query::kValid, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetForeignOnlyFormContentType) {
  ExpectRow(Route::kDeleteVecset, Query::kForeignOnly, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemRepeatedDifferMalformedBody) {
  ExpectRow(Route::kDeleteItem, Query::kRepeatedDiffer, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetInvalidIdValidJson) {
  ExpectRow(Route::kDeleteVecset, Query::kInvalidId, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, GetContextNoQueryValidJson) {
  ExpectRow(Route::kGetContext, Query::kAbsent, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemForeignOnlyUnknownFieldBody) {
  ExpectRow(Route::kDeleteItem, Query::kForeignOnly, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextNoQueryMalformedBody) {
  ExpectRow(Route::kDeleteContext, Query::kAbsent, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextForeignOnlyMalformedBody) {
  ExpectRow(Route::kDeleteContext, Query::kForeignOnly, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetNoQueryUnknownFieldBody) {
  ExpectRow(Route::kDeleteVecset, Query::kAbsent, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, GetContextRepeatedSameNoBody) {
  ExpectRow(Route::kGetContext, Query::kRepeatedSame, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemNoQueryNoBody) {
  ExpectRow(Route::kDeleteItem, Query::kAbsent, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetWithExtraKeyNoBody) {
  ExpectRow(Route::kDeleteVecset, Query::kWithExtraKey, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemWithExtraKeyValidJson) {
  ExpectRow(Route::kDeleteItem, Query::kWithExtraKey, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, GetContextForeignOnlyNoBody) {
  ExpectRow(Route::kGetContext, Query::kForeignOnly, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemInvalidIdFormContentType) {
  ExpectRow(Route::kDeleteItem, Query::kInvalidId, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextNoQueryFormContentType) {
  ExpectRow(Route::kDeleteContext, Query::kAbsent, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemValidNoBody) {
  ExpectRow(Route::kDeleteItem, Query::kValid, Body::kAbsent);
}
TEST_F(HttpIdentifierSourceTest, DeleteItemInvalidIdUnknownFieldBody) {
  ExpectRow(Route::kDeleteItem, Query::kInvalidId, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, DeleteVecsetRepeatedSameFormContentType) {
  ExpectRow(Route::kDeleteVecset, Query::kRepeatedSame, Body::kValidJsonFormContentType);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextRepeatedSameUnknownFieldBody) {
  ExpectRow(Route::kDeleteContext, Query::kRepeatedSame, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextRepeatedDifferUnknownFieldBody) {
  ExpectRow(Route::kDeleteContext, Query::kRepeatedDiffer, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, GetContextForeignOnlyValidJson) {
  ExpectRow(Route::kGetContext, Query::kForeignOnly, Body::kValidJson);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextValidUnknownFieldBody) {
  ExpectRow(Route::kDeleteContext, Query::kValid, Body::kUnknownField);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextRepeatedSameMalformedBody) {
  ExpectRow(Route::kDeleteContext, Query::kRepeatedSame, Body::kMalformed);
}
TEST_F(HttpIdentifierSourceTest, DeleteContextValidFormContentType) {
  ExpectRow(Route::kDeleteContext, Query::kValid, Body::kValidJsonFormContentType);
}

TEST_F(HttpIdentifierSourceTest, MalformedEscapeIsRejected) {
  const std::string message = "Invalid percent-encoding in query string";
  for (const char* target : {"/context?ctx=%zz", "/context?ctx=a%", "/context?ctx=a%2", "/context?ctx=a&trace=50%"}) {
    for (const char* method : {"GET", "DELETE"}) {
      auto res = Send(method, target);
      ASSERT_TRUE(res) << method << " " << target;
      EXPECT_EQ(res->status, 400) << method << " " << target;
      EXPECT_EQ(json::parse(res->body), json({{"error", message}, {"code", "SYNTAX"}})) << method << " " << target;
    }
  }
  // A key that names no field is still decoded when a query is required.
  auto res = Send("GET", "/context?trace=50%");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
  EXPECT_EQ(json::parse(res->body), json({{"error", message}, {"code", "SYNTAX"}}));
  ExpectUntouched("malformed escapes");
}

TEST_F(HttpIdentifierSourceTest, QueryWithoutTheFieldLeavesAMalformedEscapeToTheBodyPath) {
  auto res = Send("DELETE", "/context?trace=50%", R"({"ctx":"a"})");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(json::parse(res->body), json({{"status", "ok"}}));
  EXPECT_FALSE(event_store_->HasContext("a"));
}

TEST_F(HttpIdentifierSourceTest, PlusIsALiteralCharacterAndMatchesItsEscape) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT a+b ADD item 20 timestamp=1001\r\n", conn), "OK EVENT\r\n");
  const json expected =
      json::parse(R"({"status":"ok","ctx":"a+b","count":1,"states":[{"id":"item","score":20,"timestamp":1001}]})");

  for (const char* target : {"/context?ctx=a+b", "/context?ctx=a%2Bb", "/context?ctx=a%2bb"}) {
    auto res = Send("GET", target);
    ASSERT_TRUE(res) << target;
    ASSERT_EQ(res->status, 200) << target << " " << res->body;
    EXPECT_EQ(json::parse(res->body), expected) << target;
  }

  auto removed = Send("DELETE", "/context?ctx=a+b");
  ASSERT_TRUE(removed);
  EXPECT_EQ(removed->status, 200) << removed->body;
  EXPECT_FALSE(event_store_->HasContext("a+b"));
  EXPECT_TRUE(event_store_->HasContext("a"));
}

TEST_F(HttpIdentifierSourceTest, DecodedControlCharactersAreValidated) {
  const std::array<std::pair<const char*, char>, 3> escapes = {{{"%00", '\0'}, {"%0A", '\n'}, {"%09", '\t'}}};
  for (const auto& [escape, decoded] : escapes) {
    auto res = Send("GET", std::string("/context?ctx=a") + escape);
    ASSERT_TRUE(res) << escape;
    EXPECT_EQ(res->status, 400) << escape;
    const std::string message = server::ValidateContextId(std::string("a") + decoded).error().message();
    EXPECT_EQ(json::parse(res->body), json({{"error", message}, {"code", "ARG"}})) << escape;
  }
}

TEST_F(HttpIdentifierSourceTest, DecodedControlCharactersAreValidatedOnEveryDeleteRoute) {
  const std::array<std::pair<const char*, char>, 2> escapes = {{{"%00", '\0'}, {"%0A", '\n'}}};
  struct Route {
    const char* path;
    const char* field;
    bool context;
  };
  for (const Route& route :
       {Route{"/context", "ctx", true}, Route{"/item", "id", false}, Route{"/vecset", "id", false}}) {
    for (const auto& [escape, decoded] : escapes) {
      const std::string value = std::string("a") + decoded;
      const std::string message = route.context ? server::ValidateContextId(value).error().message()
                                                : server::ValidateItemId(value).error().message();
      const std::string target = std::string(route.path) + "?" + route.field + "=a" + escape;
      auto res = Send("DELETE", target);
      ASSERT_TRUE(res) << target;
      EXPECT_EQ(res->status, 400) << target;
      EXPECT_EQ(json::parse(res->body), json({{"error", message}, {"code", "ARG"}})) << target;
    }
  }
  ExpectUntouched("control characters on DELETE");
}

TEST_F(HttpIdentifierSourceTest, NonAsciiContextMatchesTheTcpBlock) {
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT \xE3\x81\x82 ADD seen 10 timestamp=1000\r\n", conn), "OK EVENT\r\n");
  EXPECT_EQ(dispatcher.Dispatch("CTXGET \xE3\x81\x82\r\n", conn), "OK CTXGET 1\r\nseen 10 1000\r\nEND\r\n");

  auto res = Send("GET", "/context?ctx=%E3%81%82");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(json::parse(res->body), json::parse("{\"status\":\"ok\",\"ctx\":\"\xE3\x81\x82\",\"count\":1,"
                                                "\"states\":[{\"id\":\"seen\",\"score\":10,\"timestamp\":1000}]}"));
}

TEST_F(HttpIdentifierSourceTest, EqualsSignInTheValueIsPartOfTheIdentifier) {
  // The value starts after the first '='; "a=b" has no space or control byte, so ValidateContextId accepts it.
  ASSERT_TRUE(server::ValidateContextId("a=b").has_value());
  auto res = Send("GET", "/context?ctx=a=b");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(json::parse(res->body), json::parse(R"({"status":"ok","ctx":"a=b","count":0,"states":[]})"));
  ExpectUntouched("equals sign in value");
}

TEST_F(HttpIdentifierSourceTest, EmptyKeyIsNotTheField) {
  auto res = Send("GET", "/context?=a");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 400);
  EXPECT_EQ(json::parse(res->body), json({{"error", "Unknown field: "}, {"code", "SYNTAX"}}));
  ExpectUntouched("empty key on GET");

  // Without the field in the query, DELETE reads its identifier from the body.
  auto removed = Send("DELETE", "/context?=a", R"({"ctx":"a"})");
  ASSERT_TRUE(removed);
  EXPECT_EQ(removed->status, 200) << removed->body;
  EXPECT_EQ(json::parse(removed->body), json({{"status", "ok"}}));
  EXPECT_FALSE(event_store_->HasContext("a"));
}

TEST_F(HttpIdentifierSourceTest, QueryWithNoPairsNamesNoField) {
  // The trailing '?' and the empty segments reach the server as written.
  for (const char* target : {"/context?", "/context?&", "/context?&&"}) {
    const auto [status, body] =
        RawExchange(port_, std::string("GET ") + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(status, 400) << target;
    EXPECT_EQ(json::parse(body), json({{"error", "Missing field: ctx"}, {"code", "SYNTAX"}})) << target;

    // Without the field, a DELETE takes the body path exactly as without a query.
    const auto [no_body_status, no_body] =
        RawExchange(port_, std::string("DELETE ") + target +
                               " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(no_body_status, 400) << target;
    EXPECT_EQ(json::parse(no_body), json({{"error", "Invalid JSON body"}, {"code", "SYNTAX"}})) << target;
  }
  ExpectUntouched("no pairs");
}

TEST_F(HttpIdentifierSourceTest, FieldWithoutAValueIsAnEmptyIdentifier) {
  const std::string message = server::ValidateContextId("").error().message();
  for (const char* target : {"/context?ctx", "/context?ctx="}) {
    for (const char* method : {"GET", "DELETE"}) {
      auto res = Send(method, target);
      ASSERT_TRUE(res) << method << " " << target;
      EXPECT_EQ(res->status, 400) << method << " " << target;
      EXPECT_EQ(json::parse(res->body), json({{"error", message}, {"code", "ARG"}})) << method << " " << target;
    }
  }
  ExpectUntouched("valueless field");
}

TEST_F(HttpIdentifierSourceTest, EscapedKeyNamesTheField) {
  auto res = Send("GET", "/context?%63tx=a");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(json::parse(res->body)["ctx"], "a");
}

TEST_F(HttpServerTest, NewFieldsRejectWithTcpMessages) {
  const auto expect_400 = [&](const std::string& path, const json& body, const std::string& message) {
    auto res = client_->Post(path, body.dump(), "application/json");
    ASSERT_TRUE(res) << path << " " << body.dump();
    EXPECT_EQ(res->status, 400) << path << " " << body.dump();
    EXPECT_EQ(json::parse(res->body)["error"], message) << path << " " << body.dump();
  };
  const json rec = {{"ctx", "u"}, {"top_k", 5}};
  const auto with = [](json base, const std::string& key, const json& value) {
    base[key] = value;
    return base;
  };
  const uint32_t max_top_k = config_->similarity.max_top_k;

  expect_400("/rec", with(rec, "max_seeds", 0), server::ValidateSeeds(0).error().message());
  const int too_many_seeds = utils::kMaxRecSeeds + 1;
  expect_400("/rec", with(rec, "max_seeds", too_many_seeds), server::ValidateSeeds(too_many_seeds).error().message());
  expect_400("/rec", with(rec, "max_seeds", 1.5), server::ParseSeeds("1.5").error().message());
  expect_400("/rec", with(rec, "max_seeds", "x"), "Field 'max_seeds' must be an integer");

  expect_400("/rec", with(rec, "exclude", json::array({""})), server::ValidateExcludeIds({""}).error().message());
  std::vector<std::string> many;
  json many_json = json::array();
  for (size_t i = 0; i <= utils::kMaxExcludeIds; ++i) {  // one more than the limit
    many.push_back("e" + std::to_string(i));
    many_json.push_back(many.back());
  }
  expect_400("/rec", with(rec, "exclude", many_json), server::ValidateExcludeIds(many).error().message());
  expect_400("/top", json{{"top_k", 3}, {"exclude", many_json}}, server::ValidateExcludeIds(many).error().message());
  for (const json& bad : {json("a"), json::array({1}), json::array({nullptr}), json(nullptr)}) {
    expect_400("/rec", with(rec, "exclude", bad), "Field 'exclude' must be an array of strings");
  }

  expect_400("/rec", with(rec, "diversify", json{{"field", "color"}, {"limit", 0}}),
             server::ValidateDiversify("color", 0, max_top_k).error().message());
  expect_400("/sim", json{{"id", "item"}, {"diversify", json{{"field", "color"}, {"limit", 0}}}},
             server::ValidateDiversify("color", 0, max_top_k).error().message());
  expect_400("/rec", with(rec, "diversify", json{{"field", "color"}, {"limit", 1}, {"extra", 1}}),
             "Unknown field: diversify.extra");
  expect_400("/rec", with(rec, "diversify", "color"), "Field 'diversify' must be an object");
  expect_400("/rec", with(rec, "diversify", json{{"field", "color"}}), "Missing field: diversify.limit");
  expect_400("/rec", with(rec, "diversify", json{{"field", 1}, {"limit", 1}}),
             "Field 'diversify.field' must be a string");
  expect_400("/rec", with(rec, "diversify", json{{"field", "color"}, {"limit", "1"}}),
             "Field 'diversify.limit' must be an integer");

  ASSERT_FALSE(server::ValidateContextId("bad ctx").has_value());
  expect_400("/rec", json{{"ctx", "bad ctx"}, {"top_k", 5}}, server::ValidateContextId("bad ctx").error().message());
  expect_400("/rec", json{{"top_k", 5}}, "Missing field: ctx");

  expect_400("/rec", with(rec, "explain", "yes"), "Field 'explain' must be a boolean");
  expect_400("/rec", with(rec, "exclude_seen", 1), "Field 'exclude_seen' must be a boolean");
  expect_400("/rec", with(rec, "adaptive", "on"), "Field 'adaptive' must be a boolean");
  expect_400("/rec", with(rec, "bogus", 1), "Unknown field: bogus");

  expect_400("/top", json{{"top_k", 3}, {"min_score", 0.5}}, "Unknown field: min_score");
  expect_400("/top", json{{"top_k", 3}, {"mode", "events"}}, "Unknown field: mode");
  expect_400("/top", json{{"top_k", 3}, {"adaptive", true}}, "Unknown field: adaptive");
  expect_400("/top", json{{"top_k", 3}, {"max_seeds", 2}}, "Unknown field: max_seeds");
  expect_400("/top", json{{"top_k", 3}, {"explain", true}}, "Unknown field: explain");
  expect_400("/simv", json{{"vector", {1.0, 0.0, 0.0, 0.0}}, {"explain", true}}, "Unknown field: explain");
  expect_400("/simv", json{{"vector", {1.0, 0.0, 0.0, 0.0}}, {"exclude_seen", true}}, "Unknown field: exclude_seen");
  expect_400("/sim", json{{"id", "item"}, {"max_seeds", 2}}, "Unknown field: max_seeds");
  expect_400("/sim", json{{"id", "item"}, {"fusion", "rrf"}}, "Unknown field: fusion");
  expect_400("/rec", with(rec, "seeds", 2), "Unknown field: seeds");
  expect_400("/rec", with(rec, "fusion", "rrf"), "Unknown field: fusion");
  expect_400("/sim", json{{"id", "item"}, {"explain", "yes"}}, "Field 'explain' must be a boolean");
}

TEST_F(HttpServerTest, SimAcceptsExcludeDiversifyExplain) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "n2", 3.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "n3", 2.0F).has_value());
  metadata_store_->Set("n1", {{"color", std::string("red")}});
  metadata_store_->Set("n2", {{"color", std::string("red")}});
  metadata_store_->Set("n3", {{"color", std::string("blue")}});

  auto excluded = client_->Post("/sim", R"({"id":"query","mode":"events","exclude":["n1"]})", "application/json");
  ASSERT_TRUE(excluded);
  ASSERT_EQ(excluded->status, 200) << excluded->body;
  EXPECT_EQ(HttpIds(json::parse(excluded->body)), (std::vector<std::string>{"n2", "n3"}));

  auto diversified = client_->Post("/sim", R"({"id":"query","mode":"events","diversify":{"field":"color","limit":1}})",
                                   "application/json");
  ASSERT_TRUE(diversified);
  ASSERT_EQ(diversified->status, 200) << diversified->body;
  EXPECT_EQ(HttpIds(json::parse(diversified->body)), (std::vector<std::string>{"n1", "n3"}));

  auto plain = client_->Post("/sim", R"({"id":"query","mode":"events"})", "application/json");
  ASSERT_TRUE(plain);
  for (const auto& item : json::parse(plain->body)["results"]) {
    EXPECT_FALSE(item.contains("explain"));
  }

  auto explained = client_->Post("/sim", R"({"id":"query","mode":"events","explain":true})", "application/json");
  ASSERT_TRUE(explained);
  ASSERT_EQ(explained->status, 200) << explained->body;
  const auto explained_body = json::parse(explained->body);
  ASSERT_EQ(explained_body["results"].size(), 3U);
  for (const auto& item : explained_body["results"]) {
    ASSERT_TRUE(item.contains("explain")) << item.dump();
  }

  vector_store_->SetVector("v1", {1.0F, 0.0F, 0.0F, 0.0F});
  vector_store_->SetVector("v2", {0.9F, 0.1F, 0.0F, 0.0F});
  auto simv = client_->Post("/simv", R"({"vector":[1,0,0,0],"top_k":5,"exclude":["v1"]})", "application/json");
  ASSERT_TRUE(simv);
  ASSERT_EQ(simv->status, 200) << simv->body;
  EXPECT_EQ(HttpIds(json::parse(simv->body)), (std::vector<std::string>{"v2"}));
}

TEST_F(HttpServerTest, MidpointScoresRenderTheSameDigitsOnTcpAndHttp) {
  // Exact binary midpoints at the fourth decimal: the TCP text rounds them to even.
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 0.15625F).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "n2", 0.03125F).has_value());
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  const std::string tcp = dispatcher.Dispatch("SIM query 2 mode=events\r\n", conn);
  EXPECT_NE(tcp.find("\r\nn1 0.1562\r\n"), std::string::npos) << tcp;
  EXPECT_NE(tcp.find("\r\nn2 0.0312\r\n"), std::string::npos) << tcp;

  auto http = client_->Post("/sim", R"({"id":"query","top_k":2,"mode":"events"})", "application/json");
  ASSERT_TRUE(http);
  ASSERT_EQ(http->status, 200) << http->body;
  const auto body = json::parse(http->body);
  ASSERT_EQ(body["results"].size(), 2U) << http->body;
  EXPECT_EQ(body["results"][0]["id"], "n1");
  EXPECT_EQ(body["results"][0]["score"].dump(), "0.1562") << http->body;
  EXPECT_EQ(body["results"][1]["id"], "n2");
  EXPECT_EQ(body["results"][1]["score"].dump(), "0.0312") << http->body;
}

TEST_F(HttpServerTest, ExplainObjectOmitsAbsentComponents) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD seed_a 5\r\n", conn), "OK EVENT\r\n");
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_a", 10.0F).has_value());

  auto sim = client_->Post("/sim", R"({"id":"query","mode":"events","explain":true})", "application/json");
  ASSERT_TRUE(sim);
  ASSERT_EQ(sim->status, 200) << sim->body;
  const auto sim_body = json::parse(sim->body);
  ASSERT_EQ(sim_body["results"].size(), 1U);
  EXPECT_TRUE(HasNoNull(sim_body)) << sim->body;
  const auto& sim_explain = sim_body["results"][0]["explain"];
  EXPECT_TRUE(sim_explain.contains("event_score"));
  EXPECT_TRUE(sim_explain.contains("event_score_normalized"));
  EXPECT_TRUE(sim_explain.contains("event_weight"));
  EXPECT_TRUE(sim_explain.contains("vector_weight"));
  EXPECT_FALSE(sim_explain.contains("vector_score"));
  EXPECT_FALSE(sim_explain.contains("vector_score_normalized"));
  EXPECT_FALSE(sim_explain.contains("seeds"));

  auto rec = client_->Post("/rec", R"({"ctx":"u","top_k":5,"mode":"events","explain":true})", "application/json");
  ASSERT_TRUE(rec);
  ASSERT_EQ(rec->status, 200) << rec->body;
  const auto rec_body = json::parse(rec->body);
  ASSERT_EQ(rec_body["results"].size(), 1U);
  EXPECT_TRUE(HasNoNull(rec_body)) << rec->body;
  const auto& rec_explain = rec_body["results"][0]["explain"];
  ASSERT_TRUE(rec_explain.contains("seeds"));
  EXPECT_EQ(rec_explain["seeds"], json::array({"seed_a"}));
  EXPECT_FALSE(rec_explain.contains("vector_score"));
}

TEST_F(HttpServerTest, ExplainNumbersUseTheSharedScorePrecision) {
  // Fusion weights are floats (0.4f, 0.6f) and cos(query, n1) = 1/sqrt(3) has more than four decimals.
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  vector_store_->SetVector("query", {1.0F, 0.0F, 0.0F, 0.0F});
  vector_store_->SetVector("n1", {1.0F, 1.0F, 1.0F, 0.0F});
  server::RequestDispatcher dispatcher(handler_ctx_);
  server::ConnectionContext conn;
  ASSERT_EQ(dispatcher.Dispatch("EVENT u ADD query 5\r\n", conn), "OK EVENT\r\n");

  const auto expect_rounded = [](const json& explain) {
    const double scale = std::pow(10.0, server::kScorePrecision);
    for (const auto& [key, value] : explain.items()) {
      if (value.is_number()) {
        const double number = value.get<double>();
        EXPECT_EQ(number, std::round(number * scale) / scale) << key << " in " << explain.dump();
      }
    }
  };

  auto sim = client_->Post("/sim", R"({"id":"query","mode":"fusion","explain":true})", "application/json");
  ASSERT_TRUE(sim);
  ASSERT_EQ(sim->status, 200) << sim->body;
  const auto sim_body = json::parse(sim->body);
  ASSERT_EQ(sim_body["results"].size(), 1U) << sim->body;
  const auto& sim_explain = sim_body["results"][0]["explain"];
  EXPECT_EQ(sim_explain["event_weight"].get<double>(), 0.4) << sim->body;
  EXPECT_EQ(sim_explain["vector_weight"].get<double>(), 0.6) << sim->body;
  EXPECT_EQ(sim_explain["vector_score"].get<double>(), 0.5774) << sim->body;
  expect_rounded(sim_explain);

  auto rec = client_->Post("/rec", R"({"ctx":"u","top_k":5,"mode":"fusion","explain":true})", "application/json");
  ASSERT_TRUE(rec);
  ASSERT_EQ(rec->status, 200) << rec->body;
  const auto rec_body = json::parse(rec->body);
  ASSERT_FALSE(rec_body["results"].empty()) << rec->body;
  for (const auto& item : rec_body["results"]) {
    expect_rounded(item["explain"]);
  }
}

namespace {
/// JSON body of a POST /events request for @p count valid ADD events.
json ValidEventsBody(size_t count) {
  json events = json::array();
  for (size_t i = 0; i < count; ++i) {
    events.push_back({{"ctx", "c"}, {"id", "item" + std::to_string(i)}, {"type", "ADD"}, {"score", 1}});
  }
  return json{{"events", events}};
}
}  // namespace

TEST_F(HttpServerTest, EventsBatchAppliesValidItemsAndReportsEachStatus) {
  json single_bad = {{"ctx", "c"}, {"id", "bad"}, {"type", "ADD"}, {"score", 101}};
  auto single = client_->Post("/event", single_bad.dump(), "application/json");
  ASSERT_TRUE(single);
  ASSERT_EQ(single->status, 400);
  const std::string score_message = json::parse(single->body)["error"].get<std::string>();

  json body = {{"events",
                {{{"ctx", "c"}, {"id", "a"}, {"type", "ADD"}, {"score", 5}},
                 single_bad,
                 {{"ctx", "c"}, {"id", "b"}, {"type", "SET"}, {"score", 7}},
                 nullptr,
                 {{"ctx", "c"}, {"id", "d"}, {"type", "ADD"}, {"score", 1}, {"bogus", 1}}}}};
  auto res = client_->Post("/events", body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  const auto out = json::parse(res->body);
  EXPECT_EQ(out["status"], "ok");
  EXPECT_EQ(out["accepted"], 2);
  EXPECT_EQ(out["rejected"], 3);
  ASSERT_EQ(out["results"].size(), 5U);
  EXPECT_EQ(out["results"][0], json::object({{"status", "ok"}}));
  EXPECT_EQ(out["results"][1], json::object({{"status", "error"}, {"error", score_message}, {"code", "ARG"}}));
  EXPECT_EQ(out["results"][2], json::object({{"status", "ok"}}));
  EXPECT_EQ(out["results"][3],
            json::object({{"status", "error"}, {"error", "Request body must be a JSON object"}, {"code", "SYNTAX"}}));
  EXPECT_EQ(out["results"][4],
            json::object({{"status", "error"}, {"error", "Unknown field: bogus"}, {"code", "SYNTAX"}}));
  EXPECT_EQ(event_store_->GetTotalEventCount(), 2U);
}

TEST_F(HttpServerTest, EventsBatchRejectsOversizedOrMalformedEnvelope) {
  const auto expect_400 = [&](const std::string& body) {
    auto res = client_->Post("/events", body, "application/json");
    ASSERT_TRUE(res) << body.substr(0, 80);
    EXPECT_EQ(res->status, 400) << body.substr(0, 80) << " -> " << res->body;
    EXPECT_EQ(event_store_->GetTotalEventCount(), 0U) << body.substr(0, 80);
  };
  expect_400(ValidEventsBody(utils::kMaxEventBatch + 1).dump());
  expect_400(R"({"events":{"ctx":"c"}})");
  expect_400(R"({"events":"x"})");
  expect_400(R"({})");
  expect_400(R"([])");
  expect_400("{bad");
  auto unknown = ValidEventsBody(1);
  unknown["extra"] = 1;
  expect_400(unknown.dump());

  auto at_limit = client_->Post("/events", ValidEventsBody(utils::kMaxEventBatch).dump(), "application/json");
  ASSERT_TRUE(at_limit);
  EXPECT_EQ(at_limit->status, 200);
  EXPECT_EQ(json::parse(at_limit->body)["accepted"], utils::kMaxEventBatch);
}

TEST_F(HttpServerTest, EventsBatchCountsEachItem) {
  const auto group = server::GroupIndex(server::CommandGroup::kEvent);
  const auto calls = [&] { return stats_.calls_by_group[group].load(); };
  const auto failed = [&] { return stats_.failed_by_group[group].load(); };

  const uint64_t calls_before = calls();
  const uint64_t failed_before = failed();
  json body = {{"events",
                {{{"ctx", "c"}, {"id", "a"}, {"type", "ADD"}, {"score", 5}},
                 {{"ctx", "c"}, {"id", "b"}, {"type", "ADD"}, {"score", 101}},
                 {{"ctx", "c"}, {"id", "d"}, {"type", "ADD"}, {"score", 2}}}}};
  ASSERT_EQ(client_->Post("/events", body.dump(), "application/json")->status, 200);
  EXPECT_EQ(calls(), calls_before + 3);
  EXPECT_EQ(failed(), failed_before + 1);

  ASSERT_EQ(client_->Post("/events", R"({"events":[]})", "application/json")->status, 200);
  EXPECT_EQ(calls(), calls_before + 3);
  EXPECT_EQ(failed(), failed_before + 1);

  loading_.store(true, std::memory_order_release);
  auto loading = client_->Post("/events", ValidEventsBody(2).dump(), "application/json");
  loading_.store(false, std::memory_order_release);
  ASSERT_TRUE(loading);
  EXPECT_EQ(loading->status, 503);
  EXPECT_EQ(calls(), calls_before + 4);
  EXPECT_EQ(failed(), failed_before + 2);
  EXPECT_EQ(event_store_->GetTotalEventCount(), 2U);
}

TEST_F(HttpServerTest, EmptyEventsBatchIsAccepted) {
  auto res = client_->Post("/events", R"({"events":[]})", "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  EXPECT_EQ(json::parse(res->body), json::parse(R"({"status":"ok","accepted":0,"rejected":0,"results":[]})"));
  EXPECT_EQ(event_store_->GetTotalEventCount(), 0U);

  // null and a missing field stay refused.
  EXPECT_EQ(client_->Post("/events", R"({"events":null})", "application/json")->status, 400);
  EXPECT_EQ(client_->Post("/events", R"({})", "application/json")->status, 400);
}

TEST_F(HttpServerTest, EmptyExcludeListIsAcceptedOnEveryRoute) {
  const json rec = {{"ctx", "u"}, {"top_k", 5}, {"mode", "events"}, {"exclude", json::array()}};
  auto rec_res = client_->Post("/rec", rec.dump(), "application/json");
  ASSERT_TRUE(rec_res);
  EXPECT_EQ(rec_res->status, 200) << rec_res->body;
  auto top_res = client_->Post("/top", R"({"top_k":3,"exclude":[]})", "application/json");
  ASSERT_TRUE(top_res);
  EXPECT_EQ(top_res->status, 200) << top_res->body;
  auto sim_res = client_->Post("/sim", R"({"id":"a","top_k":3,"exclude":[]})", "application/json");
  ASSERT_TRUE(sim_res);
  EXPECT_NE(sim_res->status, 400) << sim_res->body;
}

TEST_F(HttpServerTest, EventsBatchReportsMidBatchReadOnlyPerItem) {
  // A closed WAL fails the first item and latches the durability state; the
  // state is re-checked per item, so every later item reports the read-only text.
  storage::WriteAheadLog closed_wal;
  handler_ctx_.wal = &closed_wal;

  auto res = client_->Post("/events", ValidEventsBody(3).dump(), "application/json");
  handler_ctx_.wal = nullptr;
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200) << res->body;
  const auto out = json::parse(res->body);
  EXPECT_EQ(out["accepted"], 0);
  EXPECT_EQ(out["rejected"], 3);
  ASSERT_EQ(out["results"].size(), 3U);
  EXPECT_EQ(out["results"][0]["error"], "Writes are refused until restart");
  EXPECT_EQ(out["results"][0]["code"], "PERSISTENCE");
  for (size_t i = 1; i < 3; ++i) {
    EXPECT_EQ(out["results"][i]["status"], "error");
    EXPECT_EQ(out["results"][i]["error"], "Writes are refused until restart");
    EXPECT_EQ(out["results"][i]["code"], "PERSISTENCE");
  }
  EXPECT_EQ(event_store_->GetTotalEventCount(), 0U);

  // With the latch already set, the whole request is refused up front.
  auto refused = client_->Post("/events", ValidEventsBody(2).dump(), "application/json");
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->status, 503);
}

// Authentication tests: requirepass gates write/admin endpoints over HTTP
class HttpServerAuthTest : public ::testing::Test {
 protected:
  virtual void ConfigureServerConfig() {}

  void SetUp() override {
    config_ = std::make_unique<config::Config>();
    config_->vectors.default_dimension = 4;
    config_->similarity.default_top_k = 10;
    ConfigureServerConfig();

    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());
    cache_ = std::make_unique<cache::SimilarityCache>(10 * 1024 * 1024, 0.1);

    handler_ctx_.event_store = event_store_.get();
    handler_ctx_.co_index = co_index_.get();
    handler_ctx_.vector_store = vector_store_.get();
    handler_ctx_.metadata_store = metadata_store_.get();
    handler_ctx_.similarity_engine = similarity_engine_.get();
    handler_ctx_.cache = cache_.get();
    handler_ctx_.config = config_.get();
    handler_ctx_.requirepass = kPassword;

    server::HttpServerConfig http_config;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    http_config.allow_cidrs = {"127.0.0.0/8"};
    http_config.requirepass = kPassword;

    http_server_ = std::make_unique<server::HttpServer>(http_config, &handler_ctx_, config_.get(), &loading_, &stats_);
    ASSERT_TRUE(http_server_->Start());
    const int port = http_server_->GetPort();
    ASSERT_GT(port, 0) << "HTTP server did not report a bound port";
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    client_ = std::make_unique<httplib::Client>("http://127.0.0.1:" + std::to_string(port));
  }

  void TearDown() override {
    client_.reset();
    if (http_server_) {
      http_server_->Stop();
    }
  }

  static constexpr const char* kPassword = "s3cret";

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCache> cache_;

  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  server::HandlerContext handler_ctx_{
      .event_store = nullptr,
      .co_index = nullptr,
      .vector_store = nullptr,
      .metadata_store = nullptr,
      .similarity_engine = nullptr,
      .cache = nullptr,
      .stats = stats_,
      .config = nullptr,
      .loading = loading_,
      .read_only = read_only_,
      .dump_dir = "",
  };

  std::unique_ptr<server::HttpServer> http_server_;
  std::unique_ptr<httplib::Client> client_;
};

TEST_F(HttpServerAuthTest, UnauthenticatedWriteRejected) {
  json vec;
  vec["id"] = "x";
  vec["vector"] = {0.1f, 0.2f, 0.3f, 0.4f};
  auto res = client_->Post("/vecset", vec.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 401);
  EXPECT_EQ(json::parse(res->body)["error"], "Authentication required");
  EXPECT_EQ(json::parse(res->body)["code"], "NOAUTH");
  EXPECT_EQ(res->get_header_value("WWW-Authenticate"), "Bearer realm=\"nvecd\"");
}

TEST_F(HttpServerAuthTest, WrongPasswordRejected) {
  httplib::Headers headers = {{"Authorization", "Bearer wrong"}};
  json vec;
  vec["id"] = "x";
  vec["vector"] = {0.1f, 0.2f, 0.3f, 0.4f};
  auto res = client_->Post("/vecset", headers, vec.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 401);
  EXPECT_EQ(json::parse(res->body)["error"], "Invalid password");
  EXPECT_EQ(json::parse(res->body)["code"], "WRONGPASS");
  EXPECT_EQ(res->get_header_value("WWW-Authenticate"), "Bearer realm=\"nvecd\"");
}

TEST_F(HttpServerAuthTest, UnknownSchemeAndBadBasicPayloadAreWrongPassNotNoAuth) {
  for (const char* header : {"Token s3cret", "Basic !!!not-base64!!!", "Basic dXNlcjp3cm9uZw=="}) {
    httplib::Headers headers = {{"Authorization", header}};
    auto res =
        client_->Post("/vecset", headers, std::string(R"({"id":"x","vector":[0.1,0.2,0.3,0.4]})"), "application/json");
    ASSERT_TRUE(res) << header;
    EXPECT_EQ(res->status, 401) << header;
    EXPECT_EQ(json::parse(res->body)["code"], "WRONGPASS") << header;
    EXPECT_EQ(res->get_header_value("WWW-Authenticate"), "Bearer realm=\"nvecd\"") << header;
  }
}

TEST_F(HttpServerAuthTest, BearerTokenAllowsWrite) {
  httplib::Headers headers = {{"Authorization", std::string("Bearer ") + kPassword}};
  json vec;
  vec["id"] = "x";
  vec["vector"] = {0.1f, 0.2f, 0.3f, 0.4f};
  auto res = client_->Post("/vecset", headers, vec.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
}

TEST_F(HttpServerAuthTest, BasicAuthAllowsWrite) {
  // base64("user:s3cret") = dXNlcjpzM2NyZXQ=
  httplib::Headers headers = {{"Authorization", "Basic dXNlcjpzM2NyZXQ="}};
  json vec;
  vec["id"] = "y";
  vec["vector"] = {0.1f, 0.2f, 0.3f, 0.4f};
  auto res = client_->Post("/vecset", headers, vec.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
}

TEST_F(HttpServerAuthTest, ReadEndpointsStayOpen) {
  // Read-only endpoints are not gated even when a password is configured.
  auto res = client_->Get("/info");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);

  auto health = client_->Get("/health/live");
  ASSERT_TRUE(health);
  EXPECT_EQ(health->status, 200);
}

TEST_F(HttpServerAuthTest, UnauthenticatedDumpSaveRejected) {
  json req;
  req["filepath"] = "test.dmp";
  auto res = client_->Post("/dump/save", req.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 401);
}

TEST_F(HttpServerAuthTest, UnauthenticatedDumpStatusRejected) {
  auto res = client_->Get("/dump/status");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 401);
}

namespace {

/// One row of the HTTP gating contract.
struct GatedRoute {
  const char* method;
  const char* path;
  const char* body;
};

/// Every route whose command type carries a write or admin privilege. The
/// route table derives the gate from GetCommandPrivilege, so this list is the
/// externally observable form of that classification.
const std::array<GatedRoute, 15> kGatedRoutes = {
    GatedRoute{"POST", "/event", R"({"ctx":"c","id":"gated","type":"ADD","score":1})"},
    GatedRoute{"POST", "/events", R"({"events":[{"ctx":"c","id":"gated","type":"ADD","score":1}]})"},
    GatedRoute{"POST", "/vecset", R"({"id":"gated","vector":[0.1,0.2,0.3,0.4]})"},
    GatedRoute{"DELETE", "/vecset", R"({"id":"seeded"})"},
    GatedRoute{"POST", "/metaset", R"({"id":"seeded","metadata":{"k":"v"}})"},
    GatedRoute{"DELETE", "/item", R"({"id":"seeded"})"},
    GatedRoute{"DELETE", "/context", R"({"ctx":"c"})"},
    GatedRoute{"POST", "/dump/save", R"({"filepath":"gated.dmp"})"},
    GatedRoute{"POST", "/dump/load", R"({"filepath":"gated.dmp"})"},
    GatedRoute{"POST", "/dump/verify", R"({"filepath":"gated.dmp"})"},
    GatedRoute{"POST", "/dump/info", R"({"filepath":"gated.dmp"})"},
    GatedRoute{"GET", "/dump/status", ""},
    GatedRoute{"POST", "/cache/clear", R"({"scope":"all"})"},
    GatedRoute{"POST", "/cache/enable", ""},
    GatedRoute{"POST", "/cache/disable", ""}};

}  // namespace

TEST_F(HttpServerAuthTest, EveryGatedRouteRejectsAnAbsentCredential) {
  ASSERT_TRUE(vector_store_->SetVector("seeded", {0.1F, 0.2F, 0.3F, 0.4F}).has_value());
  metadata_store_->Set("seeded", {{"k", std::string("original")}});

  for (const auto& route : kGatedRoutes) {
    httplib::Result res =
        (std::string(route.method) == "GET")
            ? client_->Get(route.path)
            : (std::string(route.method) == "DELETE" ? client_->Delete(route.path, route.body, "application/json")
                                                     : client_->Post(route.path, route.body, "application/json"));
    ASSERT_TRUE(res) << route.method << " " << route.path;
    EXPECT_EQ(res->status, 401) << route.method << " " << route.path;
  }

  // No gated request may have changed state on its way to the rejection.
  EXPECT_TRUE(vector_store_->HasVector("seeded"));
  EXPECT_FALSE(vector_store_->HasVector("gated"));
  ASSERT_TRUE(metadata_store_->Get("seeded").has_value());
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("seeded")->at("k")), "original");
  EXPECT_EQ(event_store_->GetTotalEventCount(), 0U);
}

TEST_F(HttpServerAuthTest, EveryGatedRouteAcceptsTheConfiguredCredential) {
  // The same routes must stop returning 401 once the credential is presented;
  // otherwise the gate would be indistinguishable from a route that is closed
  // outright.
  const httplib::Headers headers = {{"Authorization", std::string("Bearer ") + kPassword}};
  for (const auto& route : kGatedRoutes) {
    httplib::Result res = (std::string(route.method) == "GET")
                              ? client_->Get(route.path, headers)
                              : (std::string(route.method) == "DELETE"
                                     ? client_->Delete(route.path, headers, route.body, "application/json")
                                     : client_->Post(route.path, headers, route.body, "application/json"));
    ASSERT_TRUE(res) << route.method << " " << route.path;
    EXPECT_NE(res->status, 401) << route.method << " " << route.path;
  }
}

TEST_F(HttpServerAuthTest, DocumentedPublicRoutesAreNeverGated) {
  const std::array<const char*, 7> get_routes = {"/health", "/health/live", "/health/ready", "/health/detail",
                                                 "/info",   "/config",      "/metrics"};
  for (const auto* path : get_routes) {
    auto res = client_->Get(path);
    ASSERT_TRUE(res) << path;
    EXPECT_NE(res->status, 401) << path;
  }

  auto cache_stats = client_->Get("/cache/stats");
  ASSERT_TRUE(cache_stats);
  EXPECT_NE(cache_stats->status, 401);

  auto sim = client_->Post("/sim", R"({"id":"anything"})", "application/json");
  ASSERT_TRUE(sim);
  EXPECT_NE(sim->status, 401);

  auto simv = client_->Post("/simv", R"({"vector":[0.1,0.2,0.3,0.4]})", "application/json");
  ASSERT_TRUE(simv);
  EXPECT_NE(simv->status, 401);
}

TEST_F(HttpServerAuthTest, NonConformingAuthorizationValuesAreRejected) {
  // "Bearer " is absent deliberately. Trailing whitespace is optional
  // whitespace around a field value, stripped while the header is parsed, so by
  // the time the server compares anything it holds "Bearer" -- the entry above.
  // It reads like a separate case and is not one.
  const std::array<const char*, 6> rejected = {
      "",                       // present but empty
      "Bearer",                 // scheme without a credential
      "Bearer wrong",           // wrong credential
      "Token s3cret",           // unknown scheme
      "Basic !!not-base64!!",   // undecodable Basic payload
      "Basic dXNlcjp3cm9uZw=="  // base64("user:wrong")
  };
  const json body = {{"id", "rejected"}, {"vector", {0.1F, 0.2F, 0.3F, 0.4F}}};
  for (const auto* value : rejected) {
    httplib::Headers headers = {{"Authorization", value}};
    auto res = client_->Post("/vecset", headers, body.dump(), "application/json");
    // Bracketed so a value that is empty or ends in a space is legible here.
    ASSERT_TRUE(res) << "Authorization: [" << value << "]";
    EXPECT_EQ(res->status, 401) << "Authorization: [" << value << "]";
  }
  EXPECT_FALSE(vector_store_->HasVector("rejected"));
}

TEST_F(HttpServerAuthTest, BasicAuthDecodesLongCredentials) {
  // A payload far longer than the decoder's bit buffer must decode exactly, or
  // the password after the colon would not match.
  const std::string credentials = std::string(40, 'u') + ":s3cret";
  const std::string encoded = httplib::detail::base64_encode(credentials);
  httplib::Headers headers = {{"Authorization", "Basic " + encoded}};
  json body = {{"ctx", "ctx1"}, {"id", "item1"}, {"type", "ADD"}, {"score", 10}};
  auto res = client_->Post("/event", headers, body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200) << res->body;
}

TEST_F(HttpServerAuthTest, BasicPayloadWithoutColonIsTreatedAsThePasswordItself) {
  // Deliberate current behavior: the username is ignored, and a payload with
  // no colon is the password. Pinned so it is changed on purpose, not by
  // accident.
  const json body = {{"id", "colonless"}, {"vector", {0.1F, 0.2F, 0.3F, 0.4F}}};
  httplib::Headers headers = {{"Authorization", "Basic czNjcmV0"}};  // base64("s3cret")
  auto res = client_->Post("/vecset", headers, body.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
}

TEST_F(HttpServerAuthTest, RejectedRequestIsAccountedAsExactlyOneFailedCommand) {
  const uint64_t total_before = stats_.total_commands.load();
  const uint64_t failed_before = stats_.failed_commands.load();

  const json body = {{"id", "unauthorized"}, {"vector", {0.1F, 0.2F, 0.3F, 0.4F}}};
  auto res = client_->Post("/vecset", body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 401);

  EXPECT_EQ(stats_.total_commands.load(), total_before + 1);
  EXPECT_EQ(stats_.failed_commands.load(), failed_before + 1);
  EXPECT_LE(stats_.failed_commands.load(), stats_.total_commands.load());
}

TEST_F(HttpServerAuthTest, AcceptedRequestIsAccountedWithoutAFailure) {
  const httplib::Headers headers = {{"Authorization", std::string("Bearer ") + kPassword}};
  const uint64_t total_before = stats_.total_commands.load();
  const uint64_t failed_before = stats_.failed_commands.load();
  const uint64_t vecset_before = stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kVecset)].load();

  const json body = {{"id", "authorized"}, {"vector", {0.1F, 0.2F, 0.3F, 0.4F}}};
  auto res = client_->Post("/vecset", headers, body.dump(), "application/json");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);

  EXPECT_EQ(stats_.total_commands.load(), total_before + 1);
  EXPECT_EQ(stats_.failed_commands.load(), failed_before);
  EXPECT_EQ(stats_.calls_by_group[server::GroupIndex(server::CommandGroup::kVecset)].load(), vecset_before + 1);
}

class HttpServerRateLimitTest : public HttpServerAuthTest {
 protected:
  // Smallest bucket the configuration schema accepts, so the burst below
  // outruns the refill by the widest margin the product allows.
  static constexpr int kCapacity = 1;
  static constexpr int kRefillPerSec = 1;

  void ConfigureServerConfig() override {
    config_->api.rate_limiting.enable = true;
    config_->api.rate_limiting.capacity = kCapacity;
    config_->api.rate_limiting.refill_rate = kRefillPerSec;
    config_->api.rate_limiting.max_clients = 10;
  }
};

TEST_F(HttpServerRateLimitTest, AppliesConfiguredLimitToHttpRequests) {
  // The token bucket refills against a steady clock, so the number of admitted
  // requests is only bounded by what elapsed while the burst ran. Measuring
  // that elapsed time and asserting the bucket invariant against it keeps the
  // expectation exact under any scheduling delay, where asserting that two
  // consecutive requests land inside the refill interval would not.
  constexpr int kBurst = 50;
  int allowed = 0;
  int limited = 0;

  const auto started = std::chrono::steady_clock::now();
  for (int i = 0; i < kBurst; ++i) {
    auto res = client_->Get("/health/live");
    ASSERT_TRUE(res) << "Request " << i << " produced no response";
    if (res->status == 200) {
      ++allowed;
    } else {
      EXPECT_EQ(res->status, 429) << "Unexpected status for request " << i;
      EXPECT_EQ(json::parse(res->body)["code"], "RATELIMIT");
      EXPECT_EQ(json::parse(res->body)["error"], "Rate limit exceeded");
      EXPECT_EQ(res->get_header_value("Retry-After"), "1");
      ++limited;
    }
  }
  const double elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

  EXPECT_EQ(allowed + limited, kBurst);
  EXPECT_GE(allowed, 1);

  // A bucket that starts full can admit its capacity plus whatever the refill
  // granted over the measured window, and nothing more. The window is measured
  // from before the first request to after the last, so it can only overstate
  // what the limiter had available.
  const double max_admissible = kCapacity + (elapsed_sec * kRefillPerSec);
  EXPECT_LE(allowed, max_admissible) << "Admitted " << allowed << " requests in " << elapsed_sec
                                     << "s, more than the configured bucket allows";

  // Conversely, the burst can only be served in full if the refill covered it.
  // Asserting the rejection only when the measurement rules that out keeps the
  // check honest on a machine slow enough to have earned the tokens.
  if (elapsed_sec * kRefillPerSec < kBurst - kCapacity) {
    EXPECT_GT(limited, 0) << "No request was rejected in " << elapsed_sec << "s despite the configured limit";
  }
}

TEST_F(HttpServerRateLimitTest, RateLimitedCommandRouteIsAccountedUnderItsGroup) {
  const size_t info = server::GroupIndex(server::CommandGroup::kInfo);
  const uint64_t total_before = stats_.total_commands.load();
  const uint64_t failed_before = stats_.failed_commands.load();
  const uint64_t info_calls_before = stats_.calls_by_group[info].load();
  const uint64_t info_failed_before = stats_.failed_by_group[info].load();

  uint64_t sent = 0;
  uint64_t limited = 0;
  for (int i = 0; i < 50 && limited == 0; ++i) {
    auto res = client_->Get("/info");
    ASSERT_TRUE(res);
    ++sent;
    if (res->status == 429) {
      ++limited;
    } else {
      ASSERT_EQ(res->status, 200);
    }
  }
  ASSERT_GT(limited, 0U);

  EXPECT_EQ(stats_.total_commands.load(), total_before + sent);
  EXPECT_EQ(stats_.failed_commands.load(), failed_before + limited);
  EXPECT_EQ(stats_.calls_by_group[info].load(), info_calls_before + sent);
  EXPECT_EQ(stats_.failed_by_group[info].load(), info_failed_before + limited);
}

class HttpServerAdmissionTest : public HttpServerTest {
 protected:
  void ConfigureHttpServer(server::HttpServerConfig* config) override {
    config->worker_threads = 2;
    config->max_queued_connections = 2;
    config->max_connections = 2;
    config->max_connections_per_ip = 1;
    config->read_timeout_sec = 2;
  }
};

TEST_F(HttpServerAdmissionTest, AnswersSecondSlowConnectionFromSameIpWithAFixed503BeforeParsing) {
  auto connect_socket = [port = static_cast<uint16_t>(port_)]() {
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd < 0) {
      return socket_fd;
    }
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(socket_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      ::close(socket_fd);
      return -1;
    }
    return socket_fd;
  };

  const int first = connect_socket();
  ASSERT_GE(first, 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const int second = connect_socket();
  ASSERT_GE(second, 0);

  timeval timeout = {};
  timeout.tv_sec = 1;
  ASSERT_EQ(::setsockopt(second, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
  std::string received;
  char chunk[512];
  ssize_t count = 0;
  while ((count = ::recv(second, chunk, sizeof(chunk), 0)) > 0) {
    received.append(chunk, static_cast<size_t>(count));
  }
  const std::string body =
      R"json({"code":"SERVER_BUSY","error":"Too many connections from this address (performance.max_connections_per_ip)"})json";
  EXPECT_EQ(received, "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nRetry-After: 1\r\nConnection: close\r\n\r\n" + body);
  EXPECT_EQ(count, 0) << "connection was not closed after the refusal";

  ::close(second);
  ::close(first);
}

class HttpServerPayloadLimitTest : public HttpServerTest {
 protected:
  void ConfigureHttpServer(server::HttpServerConfig* config) override { config->max_payload_bytes = 64; }
};

TEST_F(HttpServerPayloadLimitTest, ResponsesGeneratedByTheHttpLayerCarryAJsonError) {
  auto unknown_route = client_->Get("/no/such/route");
  ASSERT_TRUE(unknown_route);
  auto unknown_method = client_->Put("/sim", "{}", "application/json");
  ASSERT_TRUE(unknown_method);
  auto oversized = client_->Post("/sim", std::string(1024, ' '), "application/json");
  ASSERT_TRUE(oversized);
  EXPECT_EQ(unknown_route->status, 404);
  EXPECT_EQ(oversized->status, 413);
  EXPECT_EQ(json::parse(unknown_route->body)["code"], "NOTFOUND");
  EXPECT_EQ(json::parse(unknown_method->body)["code"], "NOTFOUND");
  EXPECT_EQ(json::parse(oversized->body)["code"], "TOOLARGE");
  for (const auto* res : {&unknown_route, &unknown_method, &oversized}) {
    EXPECT_GE((*res)->status, 400);
    auto body = json::parse((*res)->body, nullptr, false);
    ASSERT_TRUE(body.is_object()) << (*res)->status << " " << (*res)->body;
    EXPECT_TRUE(body.contains("error")) << (*res)->body;
  }
}

// CORS behavior: when enabled but no origin is configured, the
// Access-Control-Allow-Origin header must be omitted (not emitted as "null").
class HttpServerCorsTest : public ::testing::Test {
 protected:
  void StartServer(const std::string& origin) {
    config_ = std::make_unique<config::Config>();
    config_->vectors.default_dimension = 4;

    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());

    handler_ctx_.event_store = event_store_.get();
    handler_ctx_.co_index = co_index_.get();
    handler_ctx_.vector_store = vector_store_.get();
    handler_ctx_.metadata_store = metadata_store_.get();
    handler_ctx_.similarity_engine = similarity_engine_.get();
    handler_ctx_.config = config_.get();

    server::HttpServerConfig http_config;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    http_config.allow_cidrs = {"127.0.0.0/8"};
    http_config.enable_cors = true;
    http_config.cors_allow_origin = origin;

    http_server_ = std::make_unique<server::HttpServer>(http_config, &handler_ctx_, config_.get(), &loading_, &stats_);
    ASSERT_TRUE(http_server_->Start());
    const int port = http_server_->GetPort();
    ASSERT_GT(port, 0) << "HTTP server did not report a bound port";
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    client_ = std::make_unique<httplib::Client>("http://127.0.0.1:" + std::to_string(port));
  }

  void TearDown() override {
    client_.reset();
    if (http_server_) {
      http_server_->Stop();
    }
  }

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;

  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  server::HandlerContext handler_ctx_{
      .event_store = nullptr,
      .co_index = nullptr,
      .vector_store = nullptr,
      .metadata_store = nullptr,
      .similarity_engine = nullptr,
      .cache = nullptr,
      .stats = stats_,
      .config = nullptr,
      .loading = loading_,
      .read_only = read_only_,
      .dump_dir = "",
  };

  std::unique_ptr<server::HttpServer> http_server_;
  std::unique_ptr<httplib::Client> client_;
};

TEST_F(HttpServerCorsTest, EmptyOriginOmitsAcaoHeader) {
  StartServer("");
  auto res = client_->Get("/health/live");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
  EXPECT_FALSE(res->has_header("Access-Control-Allow-Origin"));
}

TEST_F(HttpServerCorsTest, ConfiguredOriginEmitsAcaoHeader) {
  StartServer("https://example.com");
  auto res = client_->Get("/health/live");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200);
  ASSERT_TRUE(res->has_header("Access-Control-Allow-Origin"));
  EXPECT_EQ(res->get_header_value("Access-Control-Allow-Origin"), "https://example.com");
}

TEST_F(HttpServerCorsTest, PreflightAllowsAuthenticatedDeleteRoutes) {
  StartServer("https://example.com");
  httplib::Headers headers = {{"Origin", "https://example.com"},
                              {"Access-Control-Request-Method", "DELETE"},
                              {"Access-Control-Request-Headers", "Authorization, Content-Type"}};
  auto res = client_->Options("/vecset", headers);
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 204);
  EXPECT_NE(res->get_header_value("Access-Control-Allow-Methods").find("DELETE"), std::string::npos);
  EXPECT_NE(res->get_header_value("Access-Control-Allow-Headers").find("Authorization"), std::string::npos);
}

namespace fs = std::filesystem;

fs::path MakeHttpDumpDir(const char* tag) {
  const fs::path dir =
      fs::temp_directory_path() / (std::string("nvecd_http_") + tag + "_" + std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
  return dir;
}

TEST_F(HttpServerTest, UnusableSnapshotFileReturns422) {
  const fs::path dir = MakeHttpDumpDir("corrupt");
  handler_ctx_.dump_dir = dir.string();
  {
    std::ofstream bad(dir / "bad.nvec", std::ios::binary);
    bad << "this is not a snapshot";
  }

  json body = {{"filepath", "bad.nvec"}};
  auto load = client_->Post("/dump/load", body.dump(), "application/json");
  ASSERT_TRUE(load);
  EXPECT_EQ(load->status, 422) << load->body;
  auto verify = client_->Post("/dump/verify", body.dump(), "application/json");
  ASSERT_TRUE(verify);
  EXPECT_EQ(verify->status, 422) << verify->body;

  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, SnapshotLoadWhileAnotherIsRunningReturns409) {
  const fs::path dir = MakeHttpDumpDir("busy");
  handler_ctx_.dump_dir = dir.string();
  std::ofstream(dir / "any.nvec", std::ios::binary) << "placeholder";
  loading_.store(true);

  json body = {{"filepath", "any.nvec"}};
  auto load = client_->Post("/dump/load", body.dump(), "application/json");
  ASSERT_TRUE(load);
  EXPECT_EQ(load->status, 409) << load->body;
  EXPECT_EQ(json::parse(load->body)["code"], "SNAPSHOT_BUSY");
  EXPECT_EQ(json::parse(load->body)["error"], "Another snapshot is already in progress");

  loading_.store(false);
  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

namespace {
/// Control whose manager refuses to replace the dataset, as during a role change.
class RefusingDatasetControl : public server::replication::Control {
 public:
  server::replication::ReplicationStatus GetStatus() const override { return {}; }
  server::replication::ControlResult Follow(const std::string& /*host*/, uint16_t /*port*/, bool /*discard*/) override {
    return {};
  }
  server::replication::ControlResult Promote(bool /*force*/) override { return {}; }
  server::replication::ControlResult Handover(const std::string& /*host*/, uint16_t /*port*/,
                                              uint32_t /*timeout_ms*/) override {
    return {};
  }
  utils::Expected<void, utils::Error> OnDatasetReplaced() override {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kReplicationRoleConflict, "Role change in progress"));
  }
};
}  // namespace

TEST_F(HttpServerTest, SnapshotLoadRefusedForTheReplicationRoleReturns409) {
  const fs::path dir = MakeHttpDumpDir("role");
  handler_ctx_.dump_dir = dir.string();
  config_->snapshot.mode = "lock";
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});
  json body = {{"filepath", "role.nvec"}};
  ASSERT_EQ(client_->Post("/dump/save", body.dump(), "application/json")->status, 200);
  RefusingDatasetControl control;
  handler_ctx_.replication = &control;

  auto load = client_->Post("/dump/load", body.dump(), "application/json");
  handler_ctx_.replication = nullptr;
  ASSERT_TRUE(load);
  EXPECT_EQ(load->status, 409) << load->body;
  EXPECT_EQ(json::parse(load->body)["error"], "Role change in progress");
  EXPECT_EQ(json::parse(load->body)["code"], "CONFLICT");

  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, SnapshotRoutesDuringShutdownReturn503) {
  const fs::path dir = MakeHttpDumpDir("shutdown");
  handler_ctx_.dump_dir = dir.string();
  config_->snapshot.mode = "lock";
  std::ofstream(dir / "any.nvec", std::ios::binary) << "placeholder";
  handler_ctx_.snapshot_coordinator.BeginShutdown();

  json body = {{"filepath", "any.nvec"}};
  for (const char* route : {"/dump/save", "/dump/load"}) {
    auto res = client_->Post(route, body.dump(), "application/json");
    ASSERT_TRUE(res) << route;
    EXPECT_EQ(res->status, 503) << route << " -> " << res->body;
    EXPECT_EQ(json::parse(res->body)["error"], "Server is shutting down") << route;
    EXPECT_EQ(json::parse(res->body)["code"], "SHUTDOWN") << route;
    EXPECT_FALSE(res->has_header("Retry-After")) << route;
  }

  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, DumpInfoReportsTheResolvedPath) {
  const fs::path dir = MakeHttpDumpDir("info");
  handler_ctx_.dump_dir = dir.string();
  config_->snapshot.mode = "lock";
  vector_store_->SetVector("item", {1.0F, 0.0F, 0.0F, 0.0F});

  json body = {{"filepath", "info.nvec"}};
  ASSERT_EQ(client_->Post("/dump/save", body.dump(), "application/json")->status, 200);
  auto info = client_->Post("/dump/info", body.dump(), "application/json");
  ASSERT_TRUE(info);
  ASSERT_EQ(info->status, 200) << info->body;
  EXPECT_EQ(json::parse(info->body)["filepath"], fs::weakly_canonical(dir / "info.nvec").string());

  handler_ctx_.dump_dir = "";
  fs::remove_all(dir);
}

TEST_F(HttpServerTest, EventTypeIsCaseInsensitive) {
  for (const char* type : {"add", "Add", "SET", "set"}) {
    json evt = {{"ctx", "ctx1"}, {"type", type}, {"id", "item"}, {"score", 10}};
    auto res = client_->Post("/event", evt.dump(), "application/json");
    ASSERT_TRUE(res) << type;
    EXPECT_EQ(res->status, 200) << type << " -> " << res->body;
  }
  json del = {{"ctx", "ctx1"}, {"type", "dEl"}, {"id", "item"}};
  auto res = client_->Post("/event", del.dump(), "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 200) << res->body;
}

TEST_F(HttpServerTest, CacheStatsReportsTtlExpirations) {
  auto res = client_->Get("/cache/stats");
  ASSERT_TRUE(res);
  ASSERT_EQ(res->status, 200);
  EXPECT_TRUE(json::parse(res->body).contains("ttl_expirations"));
}

TEST_F(HttpServerTest, CacheToggleFailureUsesTheSharedErrorMapping) {
  handler_ctx_.variable_manager = nullptr;
  auto res = client_->Post("/cache/enable", "{}", "application/json");
  ASSERT_TRUE(res);
  EXPECT_EQ(res->status, 500) << res->body;
  EXPECT_TRUE(json::parse(res->body).contains("error"));

  handler_ctx_.variable_manager = variable_manager_.get();
  auto ok = client_->Post("/cache/disable", "{}", "application/json");
  ASSERT_TRUE(ok);
  EXPECT_EQ(ok->status, 200) << ok->body;
}

TEST_F(HttpServerTest, MalformedWriteBodyDoesNotWaitForTheSnapshotGate) {
  // Hold the write gate exclusively with no flag published, so only the gate
  // itself could delay the request.
  auto load = handler_ctx_.snapshot_coordinator.BeginLoad(nullptr);
  ASSERT_TRUE(load.has_value());
  auto publication = load->Publish();
  loading_.store(false, std::memory_order_release);

  auto request = std::async(std::launch::async, [url = BaseUrl()] {
    httplib::Client client(url);
    auto response = client.Post("/vecset", "not json", "application/json");
    return response ? response->status : -1;
  });
  const bool answered = request.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  publication.searches.unlock();
  publication.writes.unlock();
  EXPECT_TRUE(answered) << "a request that fails to parse must be rejected before it takes the snapshot gate";
  EXPECT_EQ(request.get(), 400);
}

TEST_F(HttpServerTest, WriteDuringLockModeSaveReturnsReadOnlyPromptly) {
  auto lock_save = handler_ctx_.snapshot_coordinator.BeginLockSave(nullptr);
  ASSERT_TRUE(lock_save.has_value());

  auto request = std::async(std::launch::async, [url = BaseUrl()] {
    httplib::Client client(url);
    json body;
    body["id"] = "during_save";
    body["vector"] = {1.0, 0.0, 0.0, 0.0};
    auto response = client.Post("/vecset", body.dump(), "application/json");
    return response ? std::make_pair(response->status, response->body) : std::make_pair(-1, std::string());
  });
  ASSERT_EQ(request.wait_for(std::chrono::seconds(2)), std::future_status::ready)
      << "a write during a lock-mode save must be refused, not queued behind it";
  const auto [status, body] = request.get();
  EXPECT_EQ(status, 503);
  EXPECT_NE(body.find("READONLY"), std::string::npos) << body;
  EXPECT_FALSE(vector_store_->HasVector("during_save"));
}

// ---------------------------------------------------------------------------
// Replication routes and /health/primary
// ---------------------------------------------------------------------------

/// Control that records its calls and answers every role change with one preset result.
class ScriptedControl : public server::replication::Control {
 public:
  server::replication::ReplicationStatus GetStatus() const override { return status; }
  server::replication::ControlResult Follow(const std::string& host, uint16_t port, bool discard) override {
    calls.push_back("follow " + host + " " + std::to_string(port) + (discard ? " discard" : ""));
    return result;
  }
  server::replication::ControlResult Promote(bool force) override {
    calls.push_back(force ? "promote force" : "promote");
    return result;
  }
  server::replication::ControlResult Handover(const std::string& host, uint16_t port, uint32_t timeout_ms) override {
    calls.push_back("handover " + host + " " + std::to_string(port) + " " + std::to_string(timeout_ms));
    return result;
  }
  utils::Expected<void, utils::Error> OnDatasetReplaced() override { return {}; }

  server::replication::ReplicationStatus status;
  server::replication::ControlResult result;
  std::vector<std::string> calls;
};

/// Status code and "error" field of an HTTP reply.
std::pair<int, std::string> HttpError(const httplib::Result& res) {
  if (!res) {
    return {0, "<no response>"};
  }
  return {res->status, json::parse(res->body).value("error", "")};
}

/// "code" field of an HTTP error reply.
std::string HttpErrorCode(const httplib::Result& res) {
  return res ? json::parse(res->body).value("code", "") : "<no response>";
}

TEST_F(HttpServerTest, ReplicationRoutesWithoutAManagerReportStatusAndRefuseRoleChangesLikeTcp) {
  handler_ctx_.replication = nullptr;
  const std::string tcp_text = "replication is not enabled";
  const auto tcp_follow = server::handlers::HandleReplicationFollow(handler_ctx_, "db1", "7000", false);
  ASSERT_FALSE(tcp_follow.has_value());
  EXPECT_EQ(tcp_follow.error().message(), tcp_text);

  auto status = client_->Get("/replication/status");
  ASSERT_TRUE(status);
  EXPECT_EQ(status->status, 200);
  auto status_body = json::parse(status->body);
  EXPECT_EQ(status_body["role"], "primary");
  EXPECT_EQ(status_body["replication_link_state"], "none");
  EXPECT_EQ(status_body["replicas"], json::array());
  EXPECT_EQ(HttpError(client_->Post("/replication/follow", R"({"host":"db1","port":7000})", "application/json")),
            std::make_pair(409, tcp_text));
  EXPECT_EQ(HttpError(client_->Post("/replication/promote", "{}", "application/json")), std::make_pair(409, tcp_text));
  EXPECT_EQ(HttpError(client_->Post("/replication/handover", R"({"host":"db1","port":7000,"timeout_ms":1000})",
                                    "application/json")),
            std::make_pair(409, tcp_text));
  EXPECT_EQ(HttpErrorCode(client_->Post("/replication/follow", R"({"host":"db1","port":7000})", "application/json")),
            "CONFLICT");
  EXPECT_EQ(HttpErrorCode(client_->Post("/replication/promote", "{}", "application/json")), "CONFLICT");
}

TEST_F(HttpServerTest, ReplicationRoutesReturnTheSuccessShapes) {
  ScriptedControl control;
  handler_ctx_.replication = &control;
  control.status.role = "replica";
  control.status.replication_source = "db1:7000";
  control.status.replication_full_syncs = 2;

  auto status = client_->Get("/replication/status");
  ASSERT_TRUE(status);
  EXPECT_EQ(status->status, 200);
  auto status_body = json::parse(status->body);
  EXPECT_EQ(status_body["role"], "replica");
  EXPECT_EQ(status_body["replication_source"], "db1:7000");
  EXPECT_EQ(status_body["replication_full_syncs"], 2);
  EXPECT_TRUE(status_body["replicas"].is_array());

  control.result = {};
  control.result.detail = "continue";
  auto follow =
      client_->Post("/replication/follow", R"({"host":"db1","port":7000,"discard":true})", "application/json");
  ASSERT_TRUE(follow);
  EXPECT_EQ(follow->status, 200);
  EXPECT_EQ(json::parse(follow->body),
            (json{{"status", "ok"}, {"source", {{"host", "db1"}, {"port", 7000}}}, {"sync", "continue"}}));

  control.result = {};
  control.result.detail = "00112233445566778899aabbccddeeff";
  control.result.sequence = 12;
  auto promote = client_->Post("/replication/promote", R"({"force":true})", "application/json");
  ASSERT_TRUE(promote);
  EXPECT_EQ(promote->status, 200);
  EXPECT_EQ(
      json::parse(promote->body),
      (json{{"status", "ok"}, {"replication_history_id", "00112233445566778899aabbccddeeff"}, {"first_sequence", 12}}));

  control.result = {};
  control.result.sequence = 40;
  control.result.follow_version_blocked = true;
  auto handover =
      client_->Post("/replication/handover", R"({"host":"db2","port":7001,"timeout_ms":5000})", "application/json");
  ASSERT_TRUE(handover);
  EXPECT_EQ(handover->status, 200);
  auto handover_body = json::parse(handover->body);
  EXPECT_EQ(handover_body["final_sequence"], 40);
  EXPECT_EQ(handover_body["primary"], (json{{"host", "db2"}, {"port", 7001}}));
  EXPECT_EQ(handover_body["follow_blocked"], true);

  const std::vector<std::string> expected_calls = {"follow db1 7000 discard", "promote force",
                                                   "handover db2 7001 5000"};
  EXPECT_EQ(control.calls, expected_calls);
  handler_ctx_.replication = nullptr;
}

TEST_F(HttpServerTest, ReplicationRoutesRejectAMissingFieldWith400) {
  ScriptedControl control;
  handler_ctx_.replication = &control;
  struct Case {
    const char* path;
    const char* body;
    const char* message;
  };
  const Case cases[] = {
      {"/replication/follow", R"({"port":7000})", "Missing field: host"},
      {"/replication/follow", R"({"host":"db1"})", "Missing field: port"},
      {"/replication/handover", R"({"port":7000,"timeout_ms":1000})", "Missing field: host"},
      {"/replication/handover", R"({"host":"db1","timeout_ms":1000})", "Missing field: port"},
      {"/replication/handover", R"({"host":"db1","port":7000})", "Missing field: timeout_ms"},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(std::string(test_case.path) + " " + test_case.body);
    EXPECT_EQ(HttpError(client_->Post(test_case.path, test_case.body, "application/json")),
              std::make_pair(400, std::string(test_case.message)));
    EXPECT_EQ(HttpErrorCode(client_->Post(test_case.path, test_case.body, "application/json")), "SYNTAX");
  }
  // An argument the TCP form also checks gets the same text on both surfaces.
  const std::string tcp_port =
      server::handlers::HandleReplicationFollow(handler_ctx_, "db1", "0", false).error().message();
  EXPECT_EQ(HttpError(client_->Post("/replication/follow", R"({"host":"db1","port":0})", "application/json")),
            std::make_pair(400, tcp_port));
  EXPECT_EQ(HttpErrorCode(client_->Post("/replication/follow", R"({"host":"db1","port":0})", "application/json")),
            "ARG");
  EXPECT_TRUE(control.calls.empty());
  handler_ctx_.replication = nullptr;
}

TEST_F(HttpServerTest, ReplicationRefusalsCarryTheTcpTextAndTheirStatus) {
  using server::replication::ControlError;
  struct Case {
    ControlError error;
    const char* detail;
    const char* message;
    int http_status;
  };
  // Texts as the TCP handler test asserts them; the kInvalidState rows are the manager's own refusals.
  const Case cases[] = {
      {ControlError::kBusy, "", "role change in progress", 409},
      {ControlError::kInvalidState, "not primary", "not primary", 409},
      {ControlError::kInvalidState, "already primary", "already primary", 409},
      {ControlError::kInvalidState, "cannot promote: loading", "cannot promote: loading", 409},
      {ControlError::kInvalidState, "cannot change role: durability failed", "cannot change role: durability failed",
       409},
      {ControlError::kInvalidState, "handover target is not a streaming replica",
       "handover target is not a streaming replica", 409},
      {ControlError::kCannotConnect, "db1:7000", "cannot connect: db1:7000", 502},
      {ControlError::kRefused, "config mismatch", "follow refused: config mismatch", 409},
      {ControlError::kSelf, "", "cannot follow self", 400},
      {ControlError::kTimeout, "", "handover timed out; still primary", 504},
      {ControlError::kRejected, "lagging", "handover rejected: lagging; still primary", 409},
      {ControlError::kUnresolved, "", "handover unresolved; this node is now a replica", 504},
  };
  ScriptedControl control;
  handler_ctx_.replication = &control;
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.message);
    control.result = {};
    control.result.error = test_case.error;
    control.result.detail = test_case.detail;
    const auto expected = std::make_pair(test_case.http_status, std::string(test_case.message));
    const std::string expected_code =
        test_case.http_status == 400 ? "ARG" : (test_case.http_status == 409 ? "CONFLICT" : "INTERNAL");

    auto tcp_follow = server::handlers::HandleReplicationFollow(handler_ctx_, "db1", "7000", false);
    ASSERT_FALSE(tcp_follow.has_value());
    EXPECT_EQ(tcp_follow.error().message(), test_case.message);
    EXPECT_EQ(HttpError(client_->Post("/replication/follow", R"({"host":"db1","port":7000})", "application/json")),
              expected);

    auto tcp_promote = server::handlers::HandleReplicationPromote(handler_ctx_, false);
    ASSERT_FALSE(tcp_promote.has_value());
    EXPECT_EQ(tcp_promote.error().message(), test_case.message);
    EXPECT_EQ(HttpError(client_->Post("/replication/promote", "{}", "application/json")), expected);
    EXPECT_EQ(HttpErrorCode(client_->Post("/replication/promote", "{}", "application/json")), expected_code);

    auto tcp_handover = server::handlers::HandleReplicationHandover(handler_ctx_, "db1", "7000", "1000");
    ASSERT_FALSE(tcp_handover.has_value());
    EXPECT_EQ(tcp_handover.error().message(), test_case.message);
    EXPECT_EQ(HttpError(client_->Post("/replication/handover", R"({"host":"db1","port":7000,"timeout_ms":1000})",
                                      "application/json")),
              expected);
  }
  handler_ctx_.replication = nullptr;
}

TEST_F(HttpServerTest, HealthPrimaryIs200OnlyForAWritablePrimary) {
  auto check = [&](int status, const std::string& reason) {
    auto res = client_->Get("/health/primary");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, status) << res->body;
    auto body = json::parse(res->body);
    EXPECT_EQ(body["status"], reason.empty() ? "primary" : "not_primary");
    if (reason.empty()) {
      EXPECT_FALSE(body.contains("reason"));
    } else {
      EXPECT_EQ(body["reason"], reason);
    }
  };
  check(200, "");

  // A memory limit and a lock-mode save keep the only writer in the pool.
  handler_ctx_.memory_limited.store(true);
  read_only_.store(true);
  check(200, "");
  handler_ctx_.memory_limited.store(false);
  read_only_.store(false);

  handler_ctx_.replica_role.store(true);
  check(503, "replica");
  handler_ctx_.replica_role.store(false);

  handler_ctx_.role_change.store(true);
  check(503, "role change in progress");
  handler_ctx_.role_change.store(false);

  handler_ctx_.durability_failed.store(true);
  check(503, "durability failed");
  handler_ctx_.durability_failed.store(false);

  check(200, "");
}

TEST(HttpServerWithoutContextTest, HealthProbesAnswerWithoutAHandlerContext) {
  server::HttpServerConfig http_config;
  http_config.bind = "127.0.0.1";
  http_config.port = 0;
  http_config.allow_cidrs = {"127.0.0.0/8"};
  server::HttpServer http_server(http_config, nullptr, nullptr, nullptr, nullptr);
  auto started = http_server.Start();
  ASSERT_TRUE(started) << started.error().message();
  httplib::Client client("127.0.0.1", http_server.GetPort());

  for (const char* path : {"/health", "/health/live", "/health/ready", "/health/primary"}) {
    SCOPED_TRACE(path);
    auto res = client.Get(path);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200) << res->body;
  }
  EXPECT_EQ(json::parse(client.Get("/health/primary")->body)["status"], "primary");
  http_server.Stop();
}

}  // namespace
