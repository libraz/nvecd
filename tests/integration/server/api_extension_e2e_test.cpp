/**
 * @file api_extension_e2e_test.cpp
 * @brief E2E tests for SIM/SIMV parameter extensions (filter, min_score) and the search vocabulary on TCP and HTTP
 */

#include <gtest/gtest.h>
#include <httplib.h>

#include <algorithm>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../test_server_fixture.h"
#include "../test_tcp_client.h"

class ApiExtensionE2ETest : public NvecdTestFixture {
 protected:
  void SetUp() override { SetUpServer(3); }
  void TearDown() override { TearDownServer(); }
};

// --- SIM with filter ---

TEST_F(ApiExtensionE2ETest, SimWithFilterReturnsFilteredResults) {
  TcpClient client("127.0.0.1", port_);

  // Register vectors
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 1.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("METASET item1 status:active")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("METASET item2 status:active")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("METASET item3 status:draft")));

  // Register events for co-occurrence
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item3 80")));

  // SIM without filter — baseline
  auto response = client.SendCommand("SIM item1 10");
  EXPECT_TRUE(ContainsOK(response));
  auto baseline = ParseSimResults(response);
  EXPECT_GT(baseline.size(), 0U);

  // SIM with filter — verify the filter parameter is accepted and applied.
  auto filtered_response = client.SendCommand("SIM item1 10 mode=vectors filter=status:active");
  EXPECT_TRUE(ContainsOK(filtered_response));
  auto filtered = ParseSimResults(filtered_response);

  ASSERT_EQ(filtered.size(), 1U);
  EXPECT_EQ(filtered[0].first, "item2");
}

// --- SIM with min_score ---

TEST_F(ApiExtensionE2ETest, SimWithMinScoreFiltersLowScores) {
  TcpClient client("127.0.0.1", port_);

  // Register vectors with varying similarity to item1
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 0.0 1.0")));

  // Events for co-occurrence (item3 has low weight to produce lower score)
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item3 10")));

  // Get all results without min_score
  auto all_response = client.SendCommand("SIM item1 10");
  EXPECT_TRUE(ContainsOK(all_response));
  auto all_parsed = ParseSimResults(all_response);
  ASSERT_GE(all_parsed.size(), 2U) << "Need at least 2 results to test filtering";

  // Verify results are sorted descending by score
  for (size_t i = 1; i < all_parsed.size(); ++i) {
    EXPECT_GE(all_parsed[i - 1].second, all_parsed[i].second) << "Results should be sorted by score descending";
  }

  // Find a threshold between the highest and lowest scores
  float highest_score = all_parsed.front().second;
  float lowest_score = all_parsed.back().second;
  ASSERT_GT(highest_score, lowest_score) << "Need distinct scores to test min_score filtering";

  // Set min_score to midpoint — should exclude the lowest-scored items
  float threshold = (highest_score + lowest_score) / 2.0F;
  std::string cmd = "SIM item1 10 min_score=" + std::to_string(threshold);
  auto filtered_response = client.SendCommand(cmd);
  EXPECT_TRUE(ContainsOK(filtered_response));
  auto filtered_parsed = ParseSimResults(filtered_response);

  // Strictly fewer results than unfiltered
  EXPECT_LT(filtered_parsed.size(), all_parsed.size())
      << "min_score=" << threshold << " should have excluded at least one result"
      << " (lowest score was " << lowest_score << ")";

  // All returned results must have score >= threshold
  for (const auto& [id, score] : filtered_parsed) {
    EXPECT_GE(score, threshold) << "Item " << id << " has score " << score << " which is below min_score=" << threshold;
  }

  // Verify that the lowest-scored item from the unfiltered results is absent
  const std::string& lowest_id = all_parsed.back().first;
  bool lowest_found = std::any_of(filtered_parsed.begin(), filtered_parsed.end(),
                                  [&lowest_id](const auto& p) { return p.first == lowest_id; });
  EXPECT_FALSE(lowest_found) << "Item " << lowest_id << " (score=" << lowest_score
                             << ") should have been filtered out by min_score=" << threshold;
}

TEST_F(ApiExtensionE2ETest, SimWithMinScoreZeroReturnsAll) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 0.0 1.0")));

  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item3 10")));

  // Without min_score no floor applies; every score here is non-negative
  auto default_response = client.SendCommand("SIM item1 10");
  EXPECT_TRUE(ContainsOK(default_response));
  auto default_results = ParseSimResults(default_response);

  // An explicit min_score=0.0 drops only negative scores, so the rows match
  auto zero_response = client.SendCommand("SIM item1 10 min_score=0.0");
  EXPECT_TRUE(ContainsOK(zero_response));
  auto zero_results = ParseSimResults(zero_response);

  EXPECT_EQ(default_results.size(), zero_results.size())
      << "min_score=0.0 should return the same number of results as default";

  // Verify same items are returned
  for (size_t i = 0; i < default_results.size() && i < zero_results.size(); ++i) {
    EXPECT_EQ(default_results[i].first, zero_results[i].first);
  }
}

TEST_F(ApiExtensionE2ETest, SimWithMinScoreAboveMaxReturnsNone) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 0.0 1.0")));

  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item3 10")));

  // min_score=1.01 is above the maximum possible normalized score (1.0),
  // so no results should pass the filter
  auto response = client.SendCommand("SIM item1 10 min_score=1.01");
  EXPECT_TRUE(ContainsOK(response));
  auto results = ParseSimResults(response);
  EXPECT_EQ(results.size(), 0U) << "min_score=1.01 should return no results since scores are in [0, 1]";
}

// --- SIMV basic ---

TEST_F(ApiExtensionE2ETest, SimvReturnsResults) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 1.0 0.0")));

  auto response = client.SendCommand("SIMV 3 1.0 0.0 0.0");
  EXPECT_TRUE(response.find("OK") != std::string::npos);
  auto results = ParseSimResults(response);
  EXPECT_GT(results.size(), 0U);

  // item1 should be the closest match
  if (!results.empty()) {
    EXPECT_EQ(results[0].first, "item1");
  }
}

// --- SIMV with filter ---

TEST_F(ApiExtensionE2ETest, SimvWithFilterParsesCorrectly) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("METASET item1 tag:control")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("METASET item2 tag:test")));

  auto response = client.SendCommand("SIMV 3 filter=tag:test 1.0 0.0 0.0");
  EXPECT_TRUE(ContainsOK(response));
  auto results = ParseSimResults(response);
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].first, "item2");
}

// --- SIMV with min_score ---

TEST_F(ApiExtensionE2ETest, SimvWithMinScoreFiltersLowScores) {
  TcpClient client("127.0.0.1", port_);

  // Register vectors at varying distances from query [1.0, 0.0, 0.0]
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));  // identical
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));  // close
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 0.0 1.0")));  // orthogonal

  // Get all results without min_score
  auto all_response = client.SendCommand("SIMV 10 1.0 0.0 0.0");
  EXPECT_TRUE(ContainsOK(all_response));
  auto all_parsed = ParseSimResults(all_response);
  ASSERT_GE(all_parsed.size(), 2U) << "Need at least 2 results to test filtering";

  // Verify results are sorted descending by score
  for (size_t i = 1; i < all_parsed.size(); ++i) {
    EXPECT_GE(all_parsed[i - 1].second, all_parsed[i].second) << "Results should be sorted by score descending";
  }

  float highest_score = all_parsed.front().second;
  float lowest_score = all_parsed.back().second;
  ASSERT_GT(highest_score, lowest_score) << "Need distinct scores to test min_score filtering";

  // Set threshold between highest and lowest
  float threshold = (highest_score + lowest_score) / 2.0F;
  std::string cmd = "SIMV 10 min_score=" + std::to_string(threshold) + " 1.0 0.0 0.0";
  auto filtered_response = client.SendCommand(cmd);
  EXPECT_TRUE(ContainsOK(filtered_response));
  auto filtered_parsed = ParseSimResults(filtered_response);

  // Strictly fewer results
  EXPECT_LT(filtered_parsed.size(), all_parsed.size())
      << "min_score=" << threshold << " should have excluded at least one result"
      << " (lowest score was " << lowest_score << ")";

  // All returned results must have score >= threshold
  for (const auto& [id, score] : filtered_parsed) {
    EXPECT_GE(score, threshold) << "Item " << id << " has score " << score << " which is below min_score=" << threshold;
  }

  // Verify the lowest-scored item is absent
  const std::string& lowest_id = all_parsed.back().first;
  bool lowest_found = std::any_of(filtered_parsed.begin(), filtered_parsed.end(),
                                  [&lowest_id](const auto& p) { return p.first == lowest_id; });
  EXPECT_FALSE(lowest_found) << "Item " << lowest_id << " (score=" << lowest_score
                             << ") should have been filtered out by min_score=" << threshold;
}

// --- Backward compatibility ---

TEST_F(ApiExtensionE2ETest, BackwardCompatSIMWithoutParams) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));

  // Plain SIM — no extra params
  auto response = client.SendCommand("SIM item1 10");
  EXPECT_TRUE(response.find("OK") != std::string::npos);
  EXPECT_GT(ParseSimResults(response).size(), 0U);
}

TEST_F(ApiExtensionE2ETest, BackwardCompatSIMVWithoutParams) {
  TcpClient client("127.0.0.1", port_);

  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  EXPECT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));

  // Plain SIMV — no extra params
  auto response = client.SendCommand("SIMV 3 1.0 0.0 0.0");
  EXPECT_TRUE(response.find("OK") != std::string::npos);
}

// --- CTXDEL over both surfaces ---

TEST_F(ApiExtensionE2ETest, CtxdelMatchesAcrossTcpAndHttp) {
  server_->Stop();
  config_.api.http.enable = true;
  config_.api.http.bind = "127.0.0.1";
  config_.api.http.port = 0;
  server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
  ASSERT_TRUE(server_->Start().has_value());
  port_ = server_->GetPort();
  ASSERT_GT(server_->GetHttpPort(), 0);
  httplib::Client http("127.0.0.1", server_->GetHttpPort());
  TcpClient tcp("127.0.0.1", port_);

  // Two disjoint item sets with the same shape: one context to remove and one to keep in each.
  for (const std::string side : {"tcp", "http"}) {
    ASSERT_EQ(tcp.SendCommand("EVENT gone_" + side + " ADD " + side + "_a 10"), "OK EVENT\r\n");
    ASSERT_EQ(tcp.SendCommand("EVENT gone_" + side + " ADD " + side + "_b 20"), "OK EVENT\r\n");
    ASSERT_EQ(tcp.SendCommand("EVENT keep_" + side + " ADD " + side + "_a 3"), "OK EVENT\r\n");
    ASSERT_EQ(tcp.SendCommand("EVENT keep_" + side + " ADD " + side + "_b 4"), "OK EVENT\r\n");
    ASSERT_EQ(tcp.SendCommand("SIM " + side + "_a 10 mode=events"),
              "OK RESULTS 1\r\n" + side + "_b 212.0000\r\nEND\r\n");
  }
  ASSERT_EQ(ParseResponseField(tcp.SendCommand("INFO"), "ctx_count"), "4");

  EXPECT_EQ(tcp.SendCommand("CTXDEL gone_tcp"), "OK CTXDEL\r\n");
  auto removed = http.Post("/ctxdel", R"({"ctx":"gone_http"})", "application/json");
  ASSERT_TRUE(removed);
  ASSERT_EQ(removed->status, 200) << removed->body;
  EXPECT_EQ(nlohmann::json::parse(removed->body), nlohmann::json({{"status", "ok"}}));

  // Each side keeps exactly what its other context contributed: 3 * 4, and scores 3 and 4.
  EXPECT_EQ(ParseResponseField(tcp.SendCommand("INFO"), "ctx_count"), "2");
  for (const std::string side : {"tcp", "http"}) {
    EXPECT_EQ(tcp.SendCommand("SIM " + side + "_a 10 mode=events"),
              "OK RESULTS 1\r\n" + side + "_b 12.0000\r\nEND\r\n");
    EXPECT_EQ(tcp.SendCommand("REC gone_" + side + " 10 mode=events"), "OK RESULTS 0\r\nEND\r\n");
  }
  EXPECT_EQ(tcp.SendCommand("TOP 10"),
            "OK RESULTS 4\r\nhttp_b 4.0000\r\ntcp_b 4.0000\r\nhttp_a 3.0000\r\ntcp_a 3.0000\r\nEND\r\n");

  // Removing a context that does not exist succeeds on both surfaces and changes nothing.
  EXPECT_EQ(tcp.SendCommand("CTXDEL gone_tcp"), "OK CTXDEL\r\n");
  auto repeated = http.Post("/ctxdel", R"({"ctx":"gone_http"})", "application/json");
  ASSERT_TRUE(repeated);
  EXPECT_EQ(repeated->status, 200);
  EXPECT_EQ(ParseResponseField(tcp.SendCommand("INFO"), "ctx_count"), "2");

  // The same context id rule refuses the request on both surfaces.
  const std::string tcp_error = tcp.SendCommand("CTXDEL bad\x01id");
  ASSERT_EQ(tcp_error.rfind("ERROR ", 0), 0U) << tcp_error;
  auto refused = http.Post("/ctxdel", nlohmann::json({{"ctx", "bad\x01id"}}).dump(), "application/json");
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->status, 400);
  const auto refused_body = nlohmann::json::parse(refused->body);
  EXPECT_EQ(refused_body["code"], "ARG");
  EXPECT_EQ("ERROR ARG " + refused_body["error"].get<std::string>() + "\r\n", tcp_error);
}

// --- CTXGET over both surfaces ---

TEST_F(ApiExtensionE2ETest, CtxgetMatchesAcrossTcpAndHttp) {
  server_->Stop();
  config_.api.http.enable = true;
  config_.api.http.bind = "127.0.0.1";
  config_.api.http.port = 0;
  server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
  ASSERT_TRUE(server_->Start().has_value());
  port_ = server_->GetPort();
  ASSERT_GT(server_->GetHttpPort(), 0);
  httplib::Client http("127.0.0.1", server_->GetHttpPort());
  http.set_path_encode(false);
  TcpClient tcp("127.0.0.1", port_);

  ASSERT_EQ(tcp.SendCommand("EVENT u ADD a 30 timestamp=1000"), "OK EVENT\r\n");
  ASSERT_EQ(tcp.SendCommand("EVENT u SET b 100 timestamp=1001"), "OK EVENT\r\n");
  ASSERT_EQ(tcp.SendCommand("EVENT u DEL c timestamp=1002"), "OK EVENT\r\n");
  ASSERT_EQ(tcp.SendCommand("EVENT u ADD a 20 timestamp=1003"), "OK EVENT\r\n");

  // Oldest change first; the DEL keeps a score-0 state and the second ADD moves "a" to the end.
  const std::string block = tcp.SendCommand("CTXGET u");
  ASSERT_EQ(block, "OK CTXGET 3\r\nb 100 1001\r\nc 0 1002\r\na 50 1003\r\nEND\r\n");

  auto read = http.Get("/ctxget?ctx=u");
  ASSERT_TRUE(read);
  ASSERT_EQ(read->status, 200) << read->body;
  EXPECT_EQ(read->get_header_value("Cache-Control"), "no-store");
  const auto body = nlohmann::json::parse(read->body);
  EXPECT_EQ(body["status"], "ok");
  EXPECT_EQ(body["ctx"], "u");
  ASSERT_EQ(body["count"], 3);
  std::string rendered = "OK CTXGET " + std::to_string(body["count"].get<size_t>()) + "\r\n";
  for (const auto& state : body["states"]) {
    rendered += state["id"].get<std::string>() + " " + std::to_string(state["score"].get<int>()) + " " +
                std::to_string(state["timestamp"].get<uint64_t>()) + "\r\n";
  }
  EXPECT_EQ(rendered + "END\r\n", block);

  // An unknown context is an empty success on both surfaces.
  EXPECT_EQ(tcp.SendCommand("CTXGET nobody"), "OK CTXGET 0\r\nEND\r\n");
  auto unknown = http.Get("/ctxget?ctx=nobody");
  ASSERT_TRUE(unknown);
  ASSERT_EQ(unknown->status, 200) << unknown->body;
  EXPECT_EQ(nlohmann::json::parse(unknown->body),
            nlohmann::json::parse(R"({"status":"ok","ctx":"nobody","count":0,"states":[]})"));

  // The same context id rule refuses the request on both surfaces.
  const std::string tcp_error = tcp.SendCommand("CTXGET bad\x01id");
  ASSERT_EQ(tcp_error.rfind("ERROR ", 0), 0U) << tcp_error;
  auto refused = http.Get("/ctxget?ctx=bad%01id");
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->status, 400);
  const auto refused_body = nlohmann::json::parse(refused->body);
  EXPECT_EQ(refused_body["code"], "ARG");
  EXPECT_EQ("ERROR ARG " + refused_body["error"].get<std::string>() + "\r\n", tcp_error);

  // Reading wrote nothing: the context still holds the same three states.
  EXPECT_EQ(ParseResponseField(tcp.SendCommand("INFO"), "ctx_count"), "1");
  EXPECT_EQ(tcp.SendCommand("CTXGET u"), block);
}

// --- Search vocabulary over both surfaces ---

namespace {

using nlohmann::json;

struct HttpReply {
  int status = 0;
  json body;
};

struct SearchRow {
  std::string surface;
  std::string command;
  std::string detail;
};

std::string RowName(const ::testing::TestParamInfo<SearchRow>& info) {
  return info.param.surface + "_" + info.param.command + "_" + info.param.detail;
}

// The full product of surface, command and mode.
const std::vector<SearchRow> kUnknownIdRows = {
    {"tcp", "SIM", "events"},  {"tcp", "SIM", "vectors"}, {"tcp", "SIM", "fusion"},   {"tcp", "REC", "events"},
    {"tcp", "REC", "vectors"}, {"tcp", "REC", "fusion"},  {"http", "SIM", "events"},  {"http", "SIM", "vectors"},
    {"http", "SIM", "fusion"}, {"http", "REC", "events"}, {"http", "REC", "vectors"}, {"http", "REC", "fusion"},
};

const std::vector<SearchRow> kOldNameRows = {
    {"http", "REC", "fusion"}, {"tcp", "REC", "seeds"},  {"http", "SIM", "fusion"}, {"http", "REC", "seeds"},
    {"tcp", "SIM", "using"},   {"tcp", "SIM", "fusion"}, {"tcp", "REC", "using"},
};

const std::vector<SearchRow> kNewNameRows = {
    {"http", "REC", "mode"},         {"tcp", "REC", "max_seeds"},      {"http", "SIM", "fusion_method"},
    {"http", "REC", "max_seeds"},    {"http", "REC", "fusion_method"}, {"tcp", "SIM", "mode"},
    {"tcp", "SIM", "fusion_method"},
};

const std::vector<SearchRow> kExplainRows = {
    {"http", "REC", "events"},  {"tcp", "REC", "fusion"}, {"http", "SIM", "vectors"}, {"http", "SIM", "fusion"},
    {"http", "REC", "vectors"}, {"tcp", "SIM", "events"}, {"tcp", "REC", "vectors"},
};

// The full product of surface, command and floor.
const std::vector<SearchRow> kMinScoreRows = {
    {"tcp", "SIM", "omitted"},  {"tcp", "SIM", "zero"},  {"tcp", "SIMV", "omitted"},  {"tcp", "SIMV", "zero"},
    {"http", "SIM", "omitted"}, {"http", "SIM", "zero"}, {"http", "SIMV", "omitted"}, {"http", "SIMV", "zero"},
};

}  // namespace

/**
 * @brief Server with both the TCP and the HTTP listener, one client per surface
 */
class VocabularyE2EBase : public ApiExtensionE2ETest {
 protected:
  void SetUp() override {
    ApiExtensionE2ETest::SetUp();
    server_->Stop();
    config_.api.http.enable = true;
    config_.api.http.bind = "127.0.0.1";
    config_.api.http.port = 0;
    server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
    ASSERT_TRUE(server_->Start().has_value());
    port_ = server_->GetPort();
    ASSERT_GT(server_->GetHttpPort(), 0);
    http_ = std::make_unique<httplib::Client>("127.0.0.1", server_->GetHttpPort());
    tcp_ = std::make_unique<TcpClient>("127.0.0.1", port_);
  }

  void TearDown() override {
    tcp_.reset();
    http_.reset();
    ApiExtensionE2ETest::TearDown();
  }

  void Seed(const std::vector<std::string>& commands) {
    for (const auto& command : commands) {
      ASSERT_TRUE(ContainsOK(tcp_->SendCommand(command))) << command;
    }
  }

  void SeedSearchData() {
    Seed({"VECSET a 1.0 0.0 0.0", "VECSET b 0.9 0.1 0.0", "VECSET c 0.0 1.0 0.0", "EVENT ctx1 ADD a 100",
          "EVENT ctx1 ADD b 90", "EVENT ctx1 ADD c 80", "EVENT u ADD a 10"});
  }

  HttpReply Post(const std::string& path, const json& body) {
    auto response = http_->Post(path, body.dump(), "application/json");
    EXPECT_TRUE(response) << path;
    if (!response) {
      return {};
    }
    return {response->status, json::parse(response->body, nullptr, false)};
  }

  static std::string PathOf(const std::string& command) { return command == "SIM" ? "/sim" : "/rec"; }

  static std::string SubjectOf(const std::string& command, bool known) {
    if (command == "SIM") {
      return known ? "a" : "ghost";
    }
    return known ? "u" : "ghost_ctx";
  }

  static std::string TcpLine(const std::string& command, const std::string& subject, const std::string& options) {
    return command + " " + subject + " 10" + (options.empty() ? "" : " " + options);
  }

  static json HttpBody(const std::string& command, const std::string& subject, const json& extra) {
    json body = {{command == "SIM" ? "id" : "ctx", subject}, {"top_k", 10}};
    body.update(extra);
    return body;
  }

  static std::vector<std::pair<std::string, float>> HttpRows(const json& body) {
    std::vector<std::pair<std::string, float>> rows;
    for (const auto& row : body["results"]) {
      rows.emplace_back(row["id"].get<std::string>(), row["score"].get<float>());
    }
    return rows;
  }

  std::unique_ptr<httplib::Client> http_;
  std::unique_ptr<TcpClient> tcp_;
};

class VocabularyE2E : public VocabularyE2EBase {};

class VocabularyE2EUnknownId : public VocabularyE2EBase, public ::testing::WithParamInterface<SearchRow> {};

TEST_P(VocabularyE2EUnknownId, SearchByAnUnknownIdIsAnEmptyResult) {
  const auto& row = GetParam();
  SeedSearchData();
  const std::string subject = SubjectOf(row.command, false);

  if (row.surface == "tcp") {
    EXPECT_EQ(tcp_->SendCommand(TcpLine(row.command, subject, "mode=" + row.detail)), "OK RESULTS 0\r\nEND\r\n");
    return;
  }
  const auto reply = Post(PathOf(row.command), HttpBody(row.command, subject, {{"mode", row.detail}}));
  ASSERT_EQ(reply.status, 200) << reply.body.dump();
  EXPECT_EQ(reply.body["status"], "ok");
  EXPECT_EQ(reply.body["count"], 0);
  EXPECT_EQ(reply.body["mode"], row.detail);
  ASSERT_TRUE(reply.body["results"].is_array());
  EXPECT_TRUE(reply.body["results"].empty());
}

INSTANTIATE_TEST_SUITE_P(Matrix, VocabularyE2EUnknownId, ::testing::ValuesIn(kUnknownIdRows), RowName);

TEST_F(VocabularyE2E, SearchByADeletedIdIsAnEmptyResult) {
  SeedSearchData();
  ASSERT_EQ(tcp_->SendCommand("VECDEL a"), "OK VECDEL\r\n");

  EXPECT_EQ(tcp_->SendCommand("SIM a 10 mode=vectors"), "OK RESULTS 0\r\nEND\r\n");
  const auto reply = Post("/sim", {{"id", "a"}, {"top_k", 10}, {"mode", "vectors"}});
  ASSERT_EQ(reply.status, 200) << reply.body.dump();
  EXPECT_EQ(reply.body["count"], 0);
  EXPECT_TRUE(reply.body["results"].empty());
}

class VocabularyE2EOldName : public VocabularyE2EBase, public ::testing::WithParamInterface<SearchRow> {};

TEST_P(VocabularyE2EOldName, RemovedOptionNamesAreRefusedNotIgnored) {
  const auto& row = GetParam();
  SeedSearchData();
  const std::string subject = SubjectOf(row.command, true);

  if (row.surface == "tcp") {
    const std::string token = row.detail == "using"    ? "using=events"
                              : row.detail == "fusion" ? "fusion=rrf"
                                                       : "seeds=2";
    const std::string reply = tcp_->SendCommand(TcpLine(row.command, subject, token));
    EXPECT_EQ(reply.rfind("ERROR SYNTAX ", 0), 0U) << reply;
    EXPECT_NE(reply.find(token), std::string::npos) << reply;
    return;
  }
  const json extra = row.detail == "fusion" ? json{{"fusion", "rrf"}} : json{{"seeds", 2}};
  const auto reply = Post(PathOf(row.command), HttpBody(row.command, subject, extra));
  EXPECT_EQ(reply.status, 400) << reply.body.dump();
  EXPECT_EQ(reply.body["code"], "SYNTAX");
  EXPECT_NE(reply.body["error"].get<std::string>().find(row.detail), std::string::npos) << reply.body.dump();
  EXPECT_FALSE(reply.body.contains("results"));
}

INSTANTIATE_TEST_SUITE_P(Matrix, VocabularyE2EOldName, ::testing::ValuesIn(kOldNameRows), RowName);

class VocabularyE2ENewName : public VocabularyE2EBase, public ::testing::WithParamInterface<SearchRow> {};

TEST_P(VocabularyE2ENewName, CurrentOptionNamesAreAccepted) {
  const auto& row = GetParam();
  SeedSearchData();
  const std::string subject = SubjectOf(row.command, true);

  if (row.surface == "tcp") {
    const std::string options = row.detail == "mode"            ? "mode=fusion"
                                : row.detail == "fusion_method" ? "mode=fusion fusion_method=rrf"
                                                                : "max_seeds=2";
    const std::string reply = tcp_->SendCommand(TcpLine(row.command, subject, options));
    EXPECT_EQ(reply.rfind("OK RESULTS ", 0), 0U) << reply;
    return;
  }
  const json extra = row.detail == "mode"            ? json{{"mode", "fusion"}}
                     : row.detail == "fusion_method" ? json{{"mode", "fusion"}, {"fusion_method", "rrf"}}
                                                     : json{{"max_seeds", 2}};
  const auto reply = Post(PathOf(row.command), HttpBody(row.command, subject, extra));
  ASSERT_EQ(reply.status, 200) << reply.body.dump();
  EXPECT_EQ(reply.body["status"], "ok");
  if (row.detail != "max_seeds") {
    EXPECT_EQ(reply.body["mode"], "fusion");
  }
}

INSTANTIATE_TEST_SUITE_P(Matrix, VocabularyE2ENewName, ::testing::ValuesIn(kNewNameRows), RowName);

TEST_F(VocabularyE2E, InvalidOptionValuesReadTheSameOnBothSurfaces) {
  SeedSearchData();
  struct Case {
    std::string command;
    std::string tcp_options;
    json http_extra;
    std::string text_prefix;
  };
  const std::vector<Case> cases = {
      {"SIM", "mode=bogus", {{"mode", "bogus"}}, "Invalid mode value: bogus (must be events, vectors or fusion)"},
      {"SIM",
       "mode=fusion fusion_method=bogus",
       {{"mode", "fusion"}, {"fusion_method", "bogus"}},
       "Invalid fusion_method value: bogus (must be linear or rrf)"},
      {"REC", "max_seeds=0", {{"max_seeds", 0}}, "Invalid max_seeds value: 0 (must be between 1 and "},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.tcp_options);
    const std::string tcp_reply = tcp_->SendCommand(TcpLine(c.command, SubjectOf(c.command, true), c.tcp_options));
    EXPECT_EQ(tcp_reply.rfind("ERROR ARG " + c.text_prefix, 0), 0U) << tcp_reply;

    const auto reply = Post(PathOf(c.command), HttpBody(c.command, SubjectOf(c.command, true), c.http_extra));
    EXPECT_EQ(reply.status, 400) << reply.body.dump();
    EXPECT_EQ(reply.body["code"], "ARG");
    EXPECT_EQ("ERROR ARG " + reply.body["error"].get<std::string>() + "\r\n", tcp_reply);
  }

  const auto non_integer = Post("/rec", HttpBody("REC", "u", {{"max_seeds", "two"}}));
  EXPECT_EQ(non_integer.status, 400);
  EXPECT_EQ(non_integer.body["code"], "ARG");
  EXPECT_EQ(non_integer.body["error"], "Field 'max_seeds' must be an integer");
}

TEST_F(VocabularyE2E, SimvNamesItsModeOnHttpAndInDebug) {
  Seed({"VECSET a 1.0 0.0 0.0", "VECSET b 0.9 0.1 0.0"});

  const auto reply = Post("/simv", {{"vector", {1.0, 0.0, 0.0}}, {"top_k", 3}});
  ASSERT_EQ(reply.status, 200) << reply.body.dump();
  EXPECT_EQ(reply.body["mode"], "vectors");
  EXPECT_EQ(reply.body["dimension"], 3);
  EXPECT_EQ(reply.body["count"], 2);

  ASSERT_EQ(tcp_->SendCommand("DEBUG ON"), "OK DEBUG_ON\r\n");
  const std::string debug_reply = tcp_->SendCommand("SIMV 3 1.0 0.0 0.0");
  EXPECT_NE(debug_reply.find("mode: vectors\r\n"), std::string::npos) << debug_reply;
  EXPECT_EQ(debug_reply.find("mode: vector\r\n"), std::string::npos) << debug_reply;
}

class VocabularyE2EExplain : public VocabularyE2EBase, public ::testing::WithParamInterface<SearchRow> {};

TEST_P(VocabularyE2EExplain, ScoreKeysCarryTheNormalizedSuffix) {
  const auto& row = GetParam();
  SeedSearchData();
  const std::string subject = SubjectOf(row.command, true);

  std::set<std::string> keys;
  if (row.surface == "tcp") {
    const std::string reply = tcp_->SendCommand(TcpLine(row.command, subject, "mode=" + row.detail + " explain=on"));
    const size_t block = reply.find("# EXPLAIN ");
    ASSERT_NE(block, std::string::npos) << reply;
    const std::string explain = reply.substr(block);
    for (const std::string key : {"event_score_normalized", "vector_score_normalized"}) {
      if (explain.find(key + "=") != std::string::npos) {
        keys.insert(key);
      }
    }
    EXPECT_EQ(explain.find("event_norm="), std::string::npos) << explain;
    EXPECT_EQ(explain.find("vector_norm="), std::string::npos) << explain;
  } else {
    const auto reply =
        Post(PathOf(row.command), HttpBody(row.command, subject, {{"mode", row.detail}, {"explain", true}}));
    ASSERT_EQ(reply.status, 200) << reply.body.dump();
    ASSERT_FALSE(reply.body["results"].empty()) << reply.body.dump();
    for (const auto& result : reply.body["results"]) {
      ASSERT_TRUE(result.contains("explain")) << reply.body.dump();
      for (const auto& item : result["explain"].items()) {
        keys.insert(item.key());
      }
    }
  }

  EXPECT_EQ(keys.count("event_norm"), 0U);
  EXPECT_EQ(keys.count("vector_norm"), 0U);
  EXPECT_EQ(keys.count("event_score_normalized"), row.detail == "vectors" ? 0U : 1U);
  EXPECT_EQ(keys.count("vector_score_normalized"), row.detail == "events" ? 0U : 1U);
}

INSTANTIATE_TEST_SUITE_P(Matrix, VocabularyE2EExplain, ::testing::ValuesIn(kExplainRows), RowName);

class VocabularyE2EMinScore : public VocabularyE2EBase, public ::testing::WithParamInterface<SearchRow> {};

TEST_P(VocabularyE2EMinScore, OmittedKeepsNegativeScoresAndZeroDropsThem) {
  const auto& row = GetParam();
  Seed({"VECSET a 1.0 0.0 0.0", "VECSET n -1.0 0.1 0.0"});
  const bool zero = row.detail == "zero";

  std::vector<std::pair<std::string, float>> rows;
  if (row.surface == "tcp") {
    const std::string floor = zero ? " min_score=0" : "";
    const std::string reply = row.command == "SIM" ? tcp_->SendCommand("SIM a 10 mode=vectors" + floor)
                                                   : tcp_->SendCommand("SIMV 10" + floor + " 1.0 0.0 0.0");
    ASSERT_EQ(reply.rfind("OK RESULTS ", 0), 0U) << reply;
    rows = ParseSimResults(reply);
  } else {
    json body = row.command == "SIM" ? json{{"id", "a"}, {"top_k", 10}, {"mode", "vectors"}}
                                     : json{{"vector", {1.0, 0.0, 0.0}}, {"top_k", 10}};
    if (zero) {
      body["min_score"] = 0.0;
    }
    const auto reply = Post(row.command == "SIM" ? "/sim" : "/simv", body);
    ASSERT_EQ(reply.status, 200) << reply.body.dump();
    rows = HttpRows(reply.body);
  }

  const bool has_self = row.command == "SIMV";
  const size_t expected = (has_self ? 1U : 0U) + (zero ? 0U : 1U);
  ASSERT_EQ(rows.size(), expected);
  for (const auto& [id, score] : rows) {
    if (id == "n") {
      EXPECT_FALSE(zero);
      EXPECT_LT(score, 0.0F);
    } else {
      EXPECT_EQ(id, "a");
      EXPECT_GT(score, 0.0F);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Matrix, VocabularyE2EMinScore, ::testing::ValuesIn(kMinScoreRows), RowName);

TEST_F(VocabularyE2E, NegativeZeroMinScoreFloorsLikeZero) {
  Seed({"VECSET a 1.0 0.0 0.0", "VECSET n -1.0 0.1 0.0"});

  EXPECT_EQ(tcp_->SendCommand("SIM a 10 mode=vectors min_score=-0"), "OK RESULTS 0\r\nEND\r\n");
  const auto reply = Post("/sim", {{"id", "a"}, {"top_k", 10}, {"mode", "vectors"}, {"min_score", -0.0}});
  ASSERT_EQ(reply.status, 200) << reply.body.dump();
  EXPECT_EQ(reply.body["count"], 0);
}

TEST_F(VocabularyE2E, VecdelOfAnUnknownIdSucceedsOnBothSurfaces) {
  Seed({"VECSET kept 1.0 0.0 0.0"});

  EXPECT_EQ(tcp_->SendCommand("VECDEL ghost"), "OK VECDEL\r\n");
  auto removed = http_->Post("/vecdel", R"({"id":"ghost"})", "application/json");
  ASSERT_TRUE(removed);
  ASSERT_EQ(removed->status, 200) << removed->body;
  EXPECT_EQ(json::parse(removed->body), json({{"status", "ok"}}));

  EXPECT_EQ(ParseResponseField(tcp_->SendCommand("INFO"), "vector_count"), "1");
}

// --- HTTP surface through the real NvecdServer wiring ---

/**
 * @brief Fixture that enables the HTTP listener on an ephemeral port with a password set
 */
class HttpWiringE2ETest : public NvecdTestFixture {
 protected:
  static constexpr const char* kPassword = "s3cret";

  void SetUp() override {
    SetUpServer(3);
    server_->Stop();
    config_.api.http.enable = true;
    config_.api.http.bind = "127.0.0.1";
    config_.api.http.port = 0;
    config_.security.requirepass = kPassword;
    server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
    ASSERT_TRUE(server_->Start().has_value());
    port_ = server_->GetPort();
    http_port_ = server_->GetHttpPort();
    ASSERT_GT(http_port_, 0);
    client_ = std::make_unique<httplib::Client>("127.0.0.1", http_port_);
  }

  void TearDown() override {
    client_.reset();
    TearDownServer();
  }

  static std::string VecsetBody(const std::string& id) {
    nlohmann::json body;
    body["id"] = id;
    body["vector"] = {1.0F, 0.0F, 0.0F};
    return body.dump();
  }

  uint16_t http_port_ = 0;
  std::unique_ptr<httplib::Client> client_;
};

TEST_F(HttpWiringE2ETest, WritesRequireCredentialsAndMatchTcpState) {
  // Without credentials the write is refused and nothing is stored.
  auto denied = client_->Post("/vecset", VecsetBody("http_item"), "application/json");
  ASSERT_TRUE(denied);
  EXPECT_EQ(denied->status, 401);

  const httplib::Headers auth = {{"Authorization", std::string("Bearer ") + kPassword}};
  auto accepted = client_->Post("/vecset", auth, VecsetBody("http_item"), "application/json");
  ASSERT_TRUE(accepted);
  EXPECT_EQ(accepted->status, 200);

  // The same server state is visible through both surfaces.
  auto info = client_->Get("/info");
  ASSERT_TRUE(info);
  ASSERT_EQ(info->status, 200);
  const auto body = nlohmann::json::parse(info->body);
  EXPECT_EQ(body["stores"]["vector_store"]["vectors"].get<uint64_t>(), 1U);

  TcpClient tcp("127.0.0.1", port_);
  EXPECT_EQ(ParseResponseField(tcp.SendCommand("INFO"), "vector_count"), "1");
  EXPECT_NE(tcp.SendCommand("SIMV 5 1.0 0.0 0.0").find("http_item"), std::string::npos);
}
