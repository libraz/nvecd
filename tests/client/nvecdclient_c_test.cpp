/**
 * @file nvecdclient_c_test.cpp
 * @brief Unit tests for nvecd C API client library
 */

#include "client/nvecdclient_c.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "canned_response_server.h"
#include "client/cache_statistics_fields.h"
#include "client/nvecdclient.h"
#include "client/server_info_fields.h"
#include "config/config.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/command_parser.h"
#include "server/handlers/debug_handler.h"
#include "server/nvecd_server.h"
#include "server/replication/control.h"
#include "similarity/similarity_result.h"
#include "utils/memory_utils.h"

using namespace nvecd;

namespace nvecd::client::testing {
void FailNextCAllocationForTest();
}

namespace {

constexpr uint16_t kTestPort = 0;  // Let OS assign random port

using ClientPtr = std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)>;
using ResponsePtr = std::unique_ptr<NvecdSearchResponse_C, decltype(&nvecdclient_free_search_response)>;

/// A config from nvecdclient_config_init pointed at @p port.
NvecdClientConfig_C MakeConfig(uint16_t port) {
  NvecdClientConfig_C config;
  nvecdclient_config_init(&config);
  config.host = "127.0.0.1";
  config.port = port;
  config.timeout_ms = 2000;  // NOLINT
  return config;
}

ClientPtr CreateClient(uint16_t port) {
  const NvecdClientConfig_C config = MakeConfig(port);
  return ClientPtr(nvecdclient_create(&config), nvecdclient_destroy);
}

/// A command's words in sorted order, so option order does not matter.
std::vector<std::string> SortedWords(const std::string& command) {
  std::istringstream stream(command);
  std::vector<std::string> words;
  std::string word;
  while (stream >> word) {
    words.push_back(word);
  }
  std::sort(words.begin(), words.end());
  return words;
}

/// Unique per test case, so parallel cases never share a directory.
std::filesystem::path PerTestDir(const char* prefix) {
  const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
  return std::filesystem::temp_directory_path() /
         (std::string(prefix) + std::to_string(::getpid()) + "_" + info->test_suite_name() + "_" + info->name());
}

/**
 * @brief Test fixture with embedded server
 */
class NvecdClientCTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_ = std::make_unique<config::Config>();
    config_->api.tcp.port = kTestPort;
    config_->api.http.enabled = false;
    config_->perf.thread_pool_size = 2;               // NOLINT
    config_->events.context_buffer_size = 100;        // NOLINT
    config_->events.decay_interval_sec = 60;          // NOLINT
    config_->events.decay_factor = 0.9;               // NOLINT
    config_->vectors.index_presize_dimension = 3;     // Small dimension for tests
    config_->network.allow_cidrs = {"127.0.0.1/32"};  // Allow localhost
    snapshot_dir_ = PerTestDir("nvecd_client_c_test_");
    std::filesystem::remove_all(snapshot_dir_);
    config_->snapshot.dir = snapshot_dir_.string();

    server_start_ = std::chrono::steady_clock::now();
    server_ = std::make_unique<server::NvecdServer>(*config_);
    auto start_result = server_->Start();
    ASSERT_TRUE(start_result) << "Failed to start server";

    port_ = server_->GetPort();
    ASSERT_GT(port_, 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // NOLINT
  }

  void TearDown() override {
    if (server_) {
      server_->Stop();
    }
    std::filesystem::remove_all(snapshot_dir_);
  }

  /// A handle connected to the embedded server.
  ClientPtr ConnectedClient() const {
    ClientPtr client = CreateClient(port_);
    if (client != nullptr) {
      EXPECT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());
    }
    return client;
  }

  uint64_t SecondsSinceServerStart() const {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - server_start_).count());
  }

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<server::NvecdServer> server_;
  std::chrono::steady_clock::time_point server_start_;
  std::filesystem::path snapshot_dir_;
  uint16_t port_ = 0;
};

}  // namespace

//
// Connection tests
//

TEST_F(NvecdClientCTest, CreateAndConnect) {
  NvecdClientConfig_C config = MakeConfig(port_);
  config.timeout_ms = 5000;          // NOLINT
  config.recv_buffer_bytes = 65536;  // NOLINT

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  int result = nvecdclient_connect(client);
  EXPECT_EQ(result, 0) << "Connect failed: " << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_is_connected(client), 1);

  nvecdclient_disconnect(client);
  EXPECT_EQ(nvecdclient_is_connected(client), 0);

  nvecdclient_destroy(client);
}

TEST_F(NvecdClientCTest, ConnectAcceptsAHostnameAsWellAsANumericAddress) {
  // The quick-start snippets for this ABI pass "localhost", so the C path has to
  // resolve a name exactly as the C++ one does.
  NvecdClientConfig_C config = MakeConfig(port_);
  config.host = "localhost";

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_connect(client), 0) << "Connect failed: " << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_is_connected(client), 1);

  nvecdclient_destroy(client);
}

TEST(NvecdClientCConnectTest, UnresolvableHostReportsTheResolutionFailure) {
  // The .invalid top-level domain is reserved precisely so it never resolves.
  NvecdClientConfig_C config = MakeConfig(11017);  // NOLINT
  config.host = "nvecd-no-such-host.invalid";
  config.timeout_ms = 1000;  // NOLINT

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_connect(client), -1);
  const std::string message = nvecdclient_get_last_error(client);
  EXPECT_NE(message.find("Failed to resolve host"), std::string::npos) << message;
  EXPECT_EQ(message.find("Invalid address"), std::string::npos) << message;
  EXPECT_EQ(nvecdclient_get_last_error_code(client), NVECDCLIENT_ERR_CONNECTION_FAILED);
  EXPECT_EQ(nvecdclient_is_connected(client), 0);

  nvecdclient_destroy(client);
}

TEST(NvecdClientCVersionTest, VersionFunctionMatchesTheMacro) {
  EXPECT_STREQ(nvecdclient_version(), NVECDCLIENT_VERSION_STRING);

  unsigned major = 0;
  unsigned minor = 0;
  unsigned patch = 0;
  ASSERT_EQ(std::sscanf(nvecdclient_version(), "%u.%u.%u", &major, &minor, &patch), 3);
  EXPECT_EQ((major << 16) | (minor << 8) | patch, static_cast<unsigned>(NVECDCLIENT_VERSION_NUMBER));
}

TEST(NvecdClientCConfigTest, InitFillsTheCppClientDefaults) {
  NvecdClientConfig_C config;
  std::memset(&config, 0xAB, sizeof(config));  // NOLINT
  nvecdclient_config_init(&config);
  EXPECT_EQ(config.struct_size, sizeof(NvecdClientConfig_C));
  EXPECT_STREQ(config.host, "127.0.0.1");
  EXPECT_EQ(config.port, 11017);
  EXPECT_EQ(config.timeout_ms, 5000U);
  EXPECT_EQ(config.recv_buffer_bytes, 65536U);
  EXPECT_EQ(config.unix_socket_path, nullptr);
  EXPECT_EQ(config.readonly_retry_ms, 0U);
  nvecdclient_config_init(nullptr);
}

TEST(NvecdClientCConfigTest, UnixSocketPathIsUsed) {
  const std::string path = nvecd::testing::CannedResponseServer::UniqueUnixSocketPath();
  nvecd::testing::CannedResponseServer server({"OK CTXDEL\r\n"}, false, std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(server.Listening());

  NvecdClientConfig_C config = MakeConfig(1);
  config.unix_socket_path = path.c_str();
  ClientPtr client(nvecdclient_create(&config), nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_ctxdel(client.get(), "ctx-a"), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"CTXDEL ctx-a\r\n"}));
}

//
// EVENT command tests
//

TEST_F(NvecdClientCTest, EventCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  int result = nvecdclient_event(client.get(), "ctx123", NVECDCLIENT_EVENT_ADD, "vec456", 95, nullptr);  // NOLINT
  EXPECT_EQ(result, 0) << "Event failed: " << nvecdclient_get_last_error(client.get());
}

TEST(NvecdClientCFramingTest, EventSendsEachTypeAndTheTimestamp) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdEventOptions_C options;
  nvecdclient_event_options_init(&options);
  options.timestamp = 1700000000;  // NOLINT
  options.has_timestamp = 1;

  EXPECT_EQ(nvecdclient_event(client.get(), "c", NVECDCLIENT_EVENT_ADD, "a", 10, nullptr), 0)  // NOLINT
      << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_event(client.get(), "c", NVECDCLIENT_EVENT_SET, "a", 20, &options), 0)  // NOLINT
      << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_event(client.get(), "c", NVECDCLIENT_EVENT_DEL, "a", 0, &options), 0)
      << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(server.Commands(),
            (std::vector<std::string>{"EVENT c ADD a 10\r\n", "EVENT c SET a 20 timestamp=1700000000\r\n",
                                      "EVENT c DEL a timestamp=1700000000\r\n"}));
}

TEST(NvecdClientCFailureTest, DelWithAScoreIsRefusedWithTheServersArityText) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_event(client.get(), "ctx", NVECDCLIENT_EVENT_DEL, "item", 5, nullptr), -1);  // NOLINT
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  // A DEL with one argument too many draws the server's arity error.
  const auto server_refusal = server::ParseCommand("EVENT ctx DEL item 5 6");
  ASSERT_FALSE(server_refusal);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())), server_refusal.error().message());
  EXPECT_TRUE(server.Commands().empty());
}

TEST(NvecdClientCFailureTest, OutOfRangeEnumValuesAreRefusedLocally) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  const auto bad_event_type = static_cast<NvecdEventType_C>(7);  // NOLINT
  EXPECT_EQ(nvecdclient_event(client.get(), "ctx", bad_event_type, "item", 1, nullptr), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())), nvecd::events::InvalidEventTypeText("7"));

  const auto bad_mode = static_cast<NvecdSearchMode_C>(9);  // NOLINT
  NvecdSearchResponse_C* raw = nullptr;
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, bad_mode, nullptr, &raw), -1);
  EXPECT_EQ(raw, nullptr);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(nvecdclient_rec(client.get(), "ctx", 1, bad_mode, nullptr, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  NvecdSimOptions_C options;
  nvecdclient_sim_options_init(&options);
  options.events_norm = static_cast<NvecdEventsNorm_C>(5);  // NOLINT
  options.has_events_norm = 1;
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, NVECDCLIENT_MODE_FUSION, &options, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  nvecdclient_sim_options_init(&options);
  options.fusion_method = static_cast<NvecdFusionMethod_C>(5);  // NOLINT
  options.has_fusion_method = 1;
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, NVECDCLIENT_MODE_FUSION, &options, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  EXPECT_TRUE(server.Commands().empty());
}

TEST(NvecdClientCFailureTest, NoEffectOptionsAreRefusedWithTheServersText) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  const auto server_text = [](std::string_view mode, bool adaptive, bool events_norm, bool fusion_method) {
    auto refusal =
        server::ValidateOptionEffect(mode, adaptive, events_norm, fusion_method, server::OptionSurface::kTcp);
    return refusal ? std::string() : refusal.error().message();
  };
  NvecdSearchResponse_C* raw = nullptr;

  NvecdSimOptions_C adaptive;
  nvecdclient_sim_options_init(&adaptive);
  adaptive.adaptive = 1;
  adaptive.has_adaptive = 1;
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, NVECDCLIENT_MODE_VECTORS, &adaptive, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())),
            server_text(similarity::kSearchModeVectors, true, false, false));

  NvecdRecOptions_C events_norm;
  nvecdclient_rec_options_init(&events_norm);
  events_norm.events_norm = NVECDCLIENT_EVENTS_NORM_POPULARITY;
  events_norm.has_events_norm = 1;
  EXPECT_EQ(nvecdclient_rec(client.get(), "ctx", 1, NVECDCLIENT_MODE_VECTORS, &events_norm, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())),
            server_text(similarity::kSearchModeVectors, false, true, false));

  NvecdSimOptions_C fusion_method;
  nvecdclient_sim_options_init(&fusion_method);
  fusion_method.fusion_method = NVECDCLIENT_FUSION_RRF;
  fusion_method.has_fusion_method = 1;
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, NVECDCLIENT_MODE_EVENTS, &fusion_method, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())),
            server_text(similarity::kSearchModeEvents, false, false, true));

  EXPECT_EQ(raw, nullptr);
  EXPECT_TRUE(server.Commands().empty());
}

//
// VECSET command tests
//

TEST_F(NvecdClientCTest, VecsetCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vector[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  int result = nvecdclient_vecset(client.get(), "vec1", vector, 3);
  EXPECT_EQ(result, 0) << "Vecset failed: " << nvecdclient_get_last_error(client.get());
}

TEST_F(NvecdClientCTest, VecdelCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vector[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "delete_me", vector, 3), 0);
  EXPECT_EQ(nvecdclient_vecdel(client.get(), "delete_me"), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_vecdel(client.get(), "delete_me"), 0) << nvecdclient_get_last_error(client.get());
}

//
// SIM command tests
//

TEST_F(NvecdClientCTest, SimCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec2", vec2, 3), 0);

  NvecdSearchResponse_C* raw = nullptr;
  int result = nvecdclient_sim(client.get(), "vec1", 10, NVECDCLIENT_MODE_VECTORS, nullptr, &raw);  // NOLINT
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(result, 0) << "Sim failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);

  EXPECT_EQ(response->struct_size, sizeof(NvecdSearchResponse_C));
  EXPECT_GE(response->count, 1U);
  if (response->count > 0) {
    EXPECT_STREQ(response->results[0].id, "vec2");  // vec2 should be most similar (self is skipped)
  }
  EXPECT_EQ(response->explain, nullptr);
  EXPECT_EQ(response->has_debug, 0);
  EXPECT_EQ(response->debug_mode, nullptr);
}

//
// SIMV command tests
//

TEST_F(NvecdClientCTest, SimvCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec1", vec1, 3), 0);

  float query[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  NvecdSearchResponse_C* raw = nullptr;
  int result = nvecdclient_simv(client.get(), query, 3, 10, nullptr, &raw);  // NOLINT
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(result, 0) << "Simv failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);

  EXPECT_GE(response->count, 1U);
  if (response->count > 0) {
    EXPECT_STREQ(response->results[0].id, "vec1");
  }
}

//
// METASET command tests
//

TEST_F(NvecdClientCTest, MetasetCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vec[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "item1", vec, 3), 0);

  const NvecdMetadataPair_C pairs[] = {{"category", "books", 1}, {"active", "true", 0}};
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item1", pairs, 2), 0)
      << "Metaset failed: " << nvecdclient_get_last_error(client.get());

  // An item without a vector accepts metadata too.
  EXPECT_EQ(nvecdclient_metaset(client.get(), "ghost", pairs, 1), 0)
      << "Metaset failed: " << nvecdclient_get_last_error(client.get());

  // No pairs clears the map.
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item1", nullptr, 0), 0)
      << "Metaset failed: " << nvecdclient_get_last_error(client.get());
}

TEST(NvecdClientCFramingTest, MetasetSendsStringsQuotedAndOtherValuesBare) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  const NvecdMetadataPair_C pairs[] = {{"code", "007", 1}, {"rank", "7", 0}};
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item", pairs, 2), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item", nullptr, 0), 0) << nvecdclient_get_last_error(client.get());

  // A non-zero count with NULL pairs, or a NULL key, is refused before sending.
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item", nullptr, 1), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  const NvecdMetadataPair_C null_key[] = {{nullptr, "x", 1}};
  EXPECT_EQ(nvecdclient_metaset(client.get(), "item", null_key, 1), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"METASET item code:\"007\",rank:7\r\n", "METASET item\r\n"}));
}

//
// Quoting: METASET bare values and exclude elements
//

namespace {

/// One quoting row: the value, and the wire it produces (empty = refused locally).
struct QuotingRow {
  const char* label;
  std::string value;
  std::string wire;
};

}  // namespace

TEST_F(NvecdClientCTest, QuotingMetasetBareValues) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  // An empty bare value, or one holding a space or a double quote, is refused; any other goes out as written.
  const std::vector<QuotingRow> rows = {
      {"pipe end", "ab|", "METASET item k:ab|\r\n"},
      {"comma end", "ab,", "METASET item k:ab,\r\n"},
      {"empty whole", "", ""},
      {"none whole", "ab", "METASET item k:ab\r\n"},
      {"comma middle", "a,b", "METASET item k:a,b\r\n"},
      {"backslash start", "\\ab", "METASET item k:\\ab\r\n"},
      {"double_quote middle", "a\"b", ""},
      {"colon start", ":ab", "METASET item k::ab\r\n"},
      {"space middle", "a b", ""},
  };

  std::vector<std::string> expected_commands;
  for (const auto& row : rows) {
    const NvecdMetadataPair_C pair = {"k", row.value.c_str(), 0};
    const int status = nvecdclient_metaset(client.get(), "item", &pair, 1);
    if (row.wire.empty()) {
      EXPECT_EQ(status, -1) << row.label;
      EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT) << row.label;
    } else {
      EXPECT_EQ(status, 0) << row.label << ": " << nvecdclient_get_last_error(client.get());
      expected_commands.push_back(row.wire);
    }
  }
  EXPECT_EQ(server.Commands(), expected_commands);
}

TEST_F(NvecdClientCTest, QuotingExcludeElements) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  // Elements holding | " \ , are quoted; an empty element or a space is refused as the server refuses it.
  const std::vector<QuotingRow> rows = {
      {"comma start", ",ab", "TOP 1 exclude=\",ab\"\r\n"},          {"none whole", "ab", "TOP 1 exclude=ab\r\n"},
      {"double_quote end", "ab\"", "TOP 1 exclude=\"ab\\\"\"\r\n"}, {"colon middle", "a:b", "TOP 1 exclude=a:b\r\n"},
      {"backslash end", "ab\\", "TOP 1 exclude=\"ab\\\\\"\r\n"},    {"space start", " ab", ""},
      {"pipe start", "|ab", "TOP 1 exclude=\"|ab\"\r\n"},           {"empty whole", "", ""},
  };

  std::vector<std::string> expected_commands;
  for (const auto& row : rows) {
    const char* const exclude[] = {row.value.c_str()};
    NvecdFilterOptions_C options;
    nvecdclient_filter_options_init(&options);
    options.exclude = exclude;
    options.exclude_count = 1;
    NvecdSearchResponse_C* raw = nullptr;
    const int status = nvecdclient_top(client.get(), 1, &options, &raw);
    ResponsePtr response(raw, nvecdclient_free_search_response);
    if (row.wire.empty()) {
      EXPECT_EQ(status, -1) << row.label;
      EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT) << row.label;
    } else {
      EXPECT_EQ(status, 0) << row.label << ": " << nvecdclient_get_last_error(client.get());
      expected_commands.push_back(row.wire);
    }
  }
  EXPECT_EQ(server.Commands(), expected_commands);
}

//
// AUTH command tests
//

TEST_F(NvecdClientCTest, AuthCommand) {
  // No requirepass configured: the server returns "OK AUTH no_password_required".
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_auth(client.get(), "anything"), 0)
      << "Auth failed: " << nvecdclient_get_last_error(client.get());
}

//
// SIM/SIMV options tests
//

TEST_F(NvecdClientCTest, SimWithFilter) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec2", vec2, 3), 0);
  const NvecdMetadataPair_C pair = {"category", "books", 1};
  ASSERT_EQ(nvecdclient_metaset(client.get(), "vec2", &pair, 1), 0) << nvecdclient_get_last_error(client.get());

  NvecdSimOptions_C options;
  nvecdclient_sim_options_init(&options);
  options.filter = "category:music";  // vec2 does not match

  NvecdSearchResponse_C* raw = nullptr;
  int result = nvecdclient_sim(client.get(), "vec1", 10, NVECDCLIENT_MODE_VECTORS, &options, &raw);  // NOLINT
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(result, 0) << "sim failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);
  for (size_t i = 0; i < response->count; ++i) {
    EXPECT_STRNE(response->results[i].id, "vec2");
  }
}

TEST_F(NvecdClientCTest, SimvWithMinScore) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.0F, 1.0F, 0.0F};  // NOLINT - orthogonal
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client.get(), "vec2", vec2, 3), 0);

  float query[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  NvecdSimvOptions_C options;
  nvecdclient_simv_options_init(&options);
  options.min_score = 0.99F;  // NOLINT
  options.has_min_score = 1;

  NvecdSearchResponse_C* raw = nullptr;
  int result = nvecdclient_simv(client.get(), query, 3, 10, &options, &raw);  // NOLINT
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(result, 0) << "simv failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);
  for (size_t i = 0; i < response->count; ++i) {
    EXPECT_GE(response->results[i].score, 0.99F);
    EXPECT_STRNE(response->results[i].id, "vec2");
  }
}

//
// CACHE command tests
//

TEST_F(NvecdClientCTest, CacheCommands) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  char* stats = nullptr;
  ASSERT_EQ(nvecdclient_cache_stats(client.get(), &stats), 0)
      << "cache_stats failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(stats, nullptr);
  nvecdclient_free_string(stats);

  EXPECT_EQ(nvecdclient_cache_clear(client.get()), 0);
  EXPECT_EQ(nvecdclient_cache_enable(client.get()), 0);
  EXPECT_EQ(nvecdclient_cache_disable(client.get()), 0);
}

//
// DUMP STATUS command tests
//

TEST_F(NvecdClientCTest, DumpStatusCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  char* status = nullptr;
  ASSERT_EQ(nvecdclient_dump_status(client.get(), &status), 0)
      << "dump_status failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(status, nullptr);
  EXPECT_NE(std::string(status).find("status:"), std::string::npos);
  nvecdclient_free_string(status);
}

//
// INFO command tests
//

TEST_F(NvecdClientCTest, InfoCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  // Drive some traffic so the correctly named INFO fields become non-zero.
  // Two distinct items in one context register a co-occurrence pair (tracked_ids).
  float vec[] = {0.5F, 0.5F, 0.5F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client.get(), "metric_item", vec, 3), 0);
  ASSERT_EQ(nvecdclient_event(client.get(), "ctxA", NVECDCLIENT_EVENT_ADD, "metric_item", 50, nullptr), 0);   // NOLINT
  ASSERT_EQ(nvecdclient_event(client.get(), "ctxA", NVECDCLIENT_EVENT_ADD, "metric_item2", 60, nullptr), 0);  // NOLINT
  // A deleted item, and one event the server drops because of it.
  ASSERT_EQ(nvecdclient_event(client.get(), "ctxB", NVECDCLIENT_EVENT_ADD, "metric_doomed", 40, nullptr),  // NOLINT
            0);
  ASSERT_EQ(nvecdclient_itemdel(client.get(), "metric_doomed"), 0);
  ASSERT_EQ(nvecdclient_event(client.get(), "ctxB", NVECDCLIENT_EVENT_ADD, "metric_doomed", 40, nullptr),  // NOLINT
            0);

  NvecdServerInfo_C* info = nullptr;
  int result = nvecdclient_info(client.get(), &info);
  ASSERT_EQ(result, 0) << "Info failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(info, nullptr);

  EXPECT_EQ(info->struct_size, sizeof(NvecdServerInfo_C));
  EXPECT_NE(info->version, nullptr);
  // Uptime is counted from server start, so it cannot exceed the time since the fixture began starting it.
  EXPECT_LE(info->uptime_seconds, SecondsSinceServerStart());
  EXPECT_GT(info->total_commands_processed, 0U);
  EXPECT_GT(info->vectors, 0U);
  EXPECT_GT(info->tracked_ids, 0U);
  EXPECT_EQ(info->deleted_items, 1U);
  EXPECT_EQ(info->deleted_item_events_dropped, 1U);

  nvecdclient_free_server_info(info);
}

namespace {

/// One NvecdServerInfo_C member, written by hand: the only proof of the key-to-member binding
/// that does not read client::detail::kServerInfoFields on both sides.
struct CInfoMember {
  std::string_view key;
  size_t offset;
  std::optional<size_t> has_offset;  ///< has_<name>, for a number that can be missing
};

const std::vector<CInfoMember>& CInfoMembers() {
  static const std::vector<CInfoMember> members = {
      {"version", offsetof(NvecdServerInfo_C, version), std::nullopt},
      {"uptime_seconds", offsetof(NvecdServerInfo_C, uptime_seconds), std::nullopt},
      {"total_commands_processed", offsetof(NvecdServerInfo_C, total_commands_processed), std::nullopt},
      {"failed_commands", offsetof(NvecdServerInfo_C, failed_commands), std::nullopt},
      {"total_connections_received", offsetof(NvecdServerInfo_C, total_connections_received), std::nullopt},
      {"active_connections", offsetof(NvecdServerInfo_C, active_connections), std::nullopt},
      {"total_events", offsetof(NvecdServerInfo_C, total_events), std::nullopt},
      {"vectors", offsetof(NvecdServerInfo_C, vectors), std::nullopt},
      {"tracked_ids", offsetof(NvecdServerInfo_C, tracked_ids), std::nullopt},
      {"contexts", offsetof(NvecdServerInfo_C, contexts), std::nullopt},
      {"deleted_items", offsetof(NvecdServerInfo_C, deleted_items), std::nullopt},
      {"deleted_item_events_dropped", offsetof(NvecdServerInfo_C, deleted_item_events_dropped), std::nullopt},
      {"http_connections_received", offsetof(NvecdServerInfo_C, http_connections_received), std::nullopt},
      {"http_active_connections", offsetof(NvecdServerInfo_C, http_active_connections), std::nullopt},
      {"connections_refused_limit", offsetof(NvecdServerInfo_C, connections_refused_limit), std::nullopt},
      {"connections_refused_acl", offsetof(NvecdServerInfo_C, connections_refused_acl), std::nullopt},
      {"connections_refused_per_ip", offsetof(NvecdServerInfo_C, connections_refused_per_ip), std::nullopt},
      {"busy_workers", offsetof(NvecdServerInfo_C, busy_workers), std::nullopt},
      {"queued_connections", offsetof(NvecdServerInfo_C, queued_connections), std::nullopt},
      {"http_busy_workers", offsetof(NvecdServerInfo_C, http_busy_workers), std::nullopt},
      {"event_commands", offsetof(NvecdServerInfo_C, event_commands), std::nullopt},
      {"sim_commands", offsetof(NvecdServerInfo_C, sim_commands), std::nullopt},
      {"vecset_commands", offsetof(NvecdServerInfo_C, vecset_commands), std::nullopt},
      {"wal_replay_records_skipped", offsetof(NvecdServerInfo_C, wal_replay_records_skipped), std::nullopt},
      {"dimension", offsetof(NvecdServerInfo_C, dimension), std::nullopt},
      {"used_memory_bytes", offsetof(NvecdServerInfo_C, used_memory_bytes), std::nullopt},
      {"used_memory_human", offsetof(NvecdServerInfo_C, used_memory_human), std::nullopt},
      {"vector_matrix_bytes", offsetof(NvecdServerInfo_C, vector_matrix_bytes), std::nullopt},
      {"events_bytes", offsetof(NvecdServerInfo_C, events_bytes), std::nullopt},
      {"vectors_bytes", offsetof(NvecdServerInfo_C, vectors_bytes), std::nullopt},
      {"cooccurrence_bytes", offsetof(NvecdServerInfo_C, cooccurrence_bytes), std::nullopt},
      {"ann_index_bytes", offsetof(NvecdServerInfo_C, ann_index_bytes), std::nullopt},
      {"ann_stash_bytes", offsetof(NvecdServerInfo_C, ann_stash_bytes), std::nullopt},
      {"memory_limit_bytes", offsetof(NvecdServerInfo_C, memory_limit_bytes), std::nullopt},
      {"memory_limited", offsetof(NvecdServerInfo_C, memory_limited), std::nullopt},
      {"memory_health", offsetof(NvecdServerInfo_C, memory_health), std::nullopt},
      {"process_rss_bytes", offsetof(NvecdServerInfo_C, process_rss_bytes),
       offsetof(NvecdServerInfo_C, has_process_rss_bytes)},
      {"process_rss_human", offsetof(NvecdServerInfo_C, process_rss_human), std::nullopt},
      {"process_rss_peak_bytes", offsetof(NvecdServerInfo_C, process_rss_peak_bytes),
       offsetof(NvecdServerInfo_C, has_process_rss_peak_bytes)},
      {"process_rss_peak_human", offsetof(NvecdServerInfo_C, process_rss_peak_human), std::nullopt},
      {"total_system_memory_bytes", offsetof(NvecdServerInfo_C, total_system_memory_bytes),
       offsetof(NvecdServerInfo_C, has_total_system_memory_bytes)},
      {"total_system_memory_human", offsetof(NvecdServerInfo_C, total_system_memory_human), std::nullopt},
      {"available_system_memory_bytes", offsetof(NvecdServerInfo_C, available_system_memory_bytes),
       offsetof(NvecdServerInfo_C, has_available_system_memory_bytes)},
      {"available_system_memory_human", offsetof(NvecdServerInfo_C, available_system_memory_human), std::nullopt},
      {"system_memory_usage_ratio", offsetof(NvecdServerInfo_C, system_memory_usage_ratio),
       offsetof(NvecdServerInfo_C, has_system_memory_usage_ratio)},
      {"decay_runs", offsetof(NvecdServerInfo_C, decay_runs), std::nullopt},
      {"decay_last_duration_ms", offsetof(NvecdServerInfo_C, decay_last_duration_ms), std::nullopt},
      {"decay_last_timestamp", offsetof(NvecdServerInfo_C, decay_last_timestamp), std::nullopt},
      {"cooccurrence_pairs", offsetof(NvecdServerInfo_C, cooccurrence_pairs), std::nullopt},
      {"cooccurrence_sweep_passes", offsetof(NvecdServerInfo_C, cooccurrence_sweep_passes), std::nullopt},
      {"cooccurrence_sweep_removed", offsetof(NvecdServerInfo_C, cooccurrence_sweep_removed), std::nullopt},
      {"contexts_evicted", offsetof(NvecdServerInfo_C, contexts_evicted), std::nullopt},
      {"context_states_evicted", offsetof(NvecdServerInfo_C, context_states_evicted), std::nullopt},
      {"snapshot_last_size_bytes", offsetof(NvecdServerInfo_C, snapshot_last_size_bytes), std::nullopt},
      {"snapshot_last_duration_ms", offsetof(NvecdServerInfo_C, snapshot_last_duration_ms), std::nullopt},
      {"role", offsetof(NvecdServerInfo_C, role), std::nullopt},
      {"replication_history_id", offsetof(NvecdServerInfo_C, replication_history_id), std::nullopt},
      {"wal_sequence", offsetof(NvecdServerInfo_C, wal_sequence), std::nullopt},
      {"wal_durable_sequence", offsetof(NvecdServerInfo_C, wal_durable_sequence), std::nullopt},
      {"replication_source", offsetof(NvecdServerInfo_C, replication_source), std::nullopt},
      {"replication_link_state", offsetof(NvecdServerInfo_C, replication_link_state), std::nullopt},
      {"replication_applied_sequence", offsetof(NvecdServerInfo_C, replication_applied_sequence), std::nullopt},
      {"replication_lag_records", offsetof(NvecdServerInfo_C, replication_lag_records), std::nullopt},
      {"replication_lag_ms", offsetof(NvecdServerInfo_C, replication_lag_ms), std::nullopt},
      {"replication_replicas", offsetof(NvecdServerInfo_C, replication_replicas), std::nullopt},
      {"replication_config_mismatch", offsetof(NvecdServerInfo_C, replication_config_mismatch), std::nullopt},
      {"replication_records_skipped", offsetof(NvecdServerInfo_C, replication_records_skipped), std::nullopt},
      {"replication_full_syncs", offsetof(NvecdServerInfo_C, replication_full_syncs), std::nullopt},
      {"replication_connections_refused_limit", offsetof(NvecdServerInfo_C, replication_connections_refused_limit),
       std::nullopt},
      {"replication_connections_refused_acl", offsetof(NvecdServerInfo_C, replication_connections_refused_acl),
       std::nullopt},
      {"replication_handshakes_refused", offsetof(NvecdServerInfo_C, replication_handshakes_refused), std::nullopt},
      {"replication_handover_state", offsetof(NvecdServerInfo_C, replication_handover_state), std::nullopt},
      {"replication_last_handover_result", offsetof(NvecdServerInfo_C, replication_last_handover_result), std::nullopt},
      {"connections_closed_response_buffer_limit",
       offsetof(NvecdServerInfo_C, connections_closed_response_buffer_limit), std::nullopt},
      {"requests_refused_acl", offsetof(NvecdServerInfo_C, requests_refused_acl), std::nullopt},
      {"requests_refused_rate_limit", offsetof(NvecdServerInfo_C, requests_refused_rate_limit), std::nullopt},
      {"requests_refused_buffer_limit", offsetof(NvecdServerInfo_C, requests_refused_buffer_limit), std::nullopt},
      {"requests_refused_busy", offsetof(NvecdServerInfo_C, requests_refused_busy), std::nullopt},
      {"requests_refused_auth", offsetof(NvecdServerInfo_C, requests_refused_auth), std::nullopt},
      {"metadata_bytes", offsetof(NvecdServerInfo_C, metadata_bytes), std::nullopt},
      {"metadata_items", offsetof(NvecdServerInfo_C, metadata_items), std::nullopt},
  };
  return members;
}

template <typename T, typename Struct>
T ReadCMember(const Struct* object, size_t offset) {
  T value{};
  std::memcpy(&value, reinterpret_cast<const char*>(object) + offset, sizeof(value));  // NOLINT
  return value;
}

NvecdReplicationRole_C ToC(client::ReplicationRole role) {
  switch (role) {
    case client::ReplicationRole::kPrimary:
      return NVECDCLIENT_ROLE_PRIMARY;
    case client::ReplicationRole::kReplica:
      return NVECDCLIENT_ROLE_REPLICA;
  }
  return NVECDCLIENT_ROLE_PRIMARY;
}
NvecdHandoverState_C ToC(client::HandoverState state) {
  switch (state) {
    case client::HandoverState::kNone:
      return NVECDCLIENT_HANDOVER_NONE;
    case client::HandoverState::kInProgress:
      return NVECDCLIENT_HANDOVER_IN_PROGRESS;
    case client::HandoverState::kUnresolved:
      return NVECDCLIENT_HANDOVER_UNRESOLVED;
  }
  return NVECDCLIENT_HANDOVER_NONE;
}
NvecdMemoryHealth_C ToC(client::MemoryHealth health) {
  switch (health) {
    case client::MemoryHealth::kHealthy:
      return NVECDCLIENT_MEMORY_HEALTHY;
    case client::MemoryHealth::kWarning:
      return NVECDCLIENT_MEMORY_WARNING;
    case client::MemoryHealth::kCritical:
      return NVECDCLIENT_MEMORY_CRITICAL;
    case client::MemoryHealth::kUnknown:
      return NVECDCLIENT_MEMORY_UNKNOWN;
  }
  return NVECDCLIENT_MEMORY_UNKNOWN;
}

/**
 * @brief An INFO reply with a value for every ServerInfo key
 *
 * Numbers and texts are distinct and non-zero; the two flags and the three
 * closed-set words change between the sets. Without @p with_missable_rows the
 * nine rows that can be missing are left out and every plain text is empty.
 */
std::string InfoReply(bool second_set, bool with_missable_rows) {
  std::string reply = "OK INFO\r\n# Server\r\n";
  uint64_t next = 101;  // NOLINT(readability-magic-numbers)
  size_t flag_index = 0;
  for (const auto& field : client::detail::kServerInfoFields) {
    std::string value;
    bool missable = false;
    std::visit(
        [&](auto member) {
          using Member = std::decay_t<decltype(std::declval<client::ServerInfo&>().*member)>;
          if constexpr (std::is_same_v<Member, uint64_t> || std::is_same_v<Member, std::optional<uint64_t>>) {
            value = std::to_string(next++);
            missable = !std::is_same_v<Member, uint64_t>;
          } else if constexpr (std::is_same_v<Member, double> || std::is_same_v<Member, std::optional<double>>) {
            value = std::to_string(next++) + ".5";
            missable = !std::is_same_v<Member, double>;
          } else if constexpr (std::is_same_v<Member, bool>) {
            value = ((flag_index++ % 2 == 0) != second_set) ? "1" : "0";
          } else if constexpr (std::is_same_v<Member, std::string>) {
            value = with_missable_rows ? "text" + std::to_string(next++) : "";
          } else if constexpr (std::is_same_v<Member, std::optional<std::string>>) {
            value = "text" + std::to_string(next++);
            missable = true;
          } else if constexpr (std::is_same_v<Member, client::ReplicationRole>) {
            value = second_set ? server::replication::kRolePrimary : server::replication::kRoleReplica;
          } else if constexpr (std::is_same_v<Member, client::HandoverState>) {
            value = second_set ? server::replication::kHandoverUnresolved : server::replication::kHandoverInProgress;
          } else {
            static_assert(std::is_same_v<Member, client::MemoryHealth>);
            value = utils::MemoryHealthStatusToString(second_set ? utils::MemoryHealthStatus::CRITICAL
                                                                 : utils::MemoryHealthStatus::WARNING);
          }
        },
        field.member);
    if (missable && !with_missable_rows) {
      continue;
    }
    reply += std::string(field.key) + ": " + value + "\r\n";
  }
  return reply + "END\r\n";
}

/// Each C member against the C++ member of the same key.
void ExpectCMatchesCpp(const NvecdServerInfo_C* c_info, const client::ServerInfo& cpp_info) {
  const auto& members = CInfoMembers();
  for (size_t index = 0; index < members.size(); ++index) {
    const auto& c_member = members[index];
    const auto& field = client::detail::kServerInfoFields[index];
    SCOPED_TRACE(std::string(c_member.key));
    std::visit(
        [&](auto member) {
          const auto& cpp = cpp_info.*member;
          using Member = std::decay_t<decltype(cpp)>;
          if constexpr (std::is_same_v<Member, uint64_t> || std::is_same_v<Member, double>) {
            EXPECT_NE(cpp, Member{});
            EXPECT_EQ(ReadCMember<Member>(c_info, c_member.offset), cpp);
          } else if constexpr (std::is_same_v<Member, bool>) {
            EXPECT_EQ(ReadCMember<int>(c_info, c_member.offset), cpp ? 1 : 0);
          } else if constexpr (std::is_same_v<Member, std::string>) {
            const char* text = ReadCMember<const char*>(c_info, c_member.offset);
            ASSERT_NE(text, nullptr) << "a present text is never NULL";
            EXPECT_EQ(std::string(text), cpp);
          } else if constexpr (std::is_same_v<Member, std::optional<std::string>>) {
            const char* text = ReadCMember<const char*>(c_info, c_member.offset);
            if (cpp) {
              ASSERT_NE(text, nullptr);
              EXPECT_EQ(std::string(text), *cpp);
            } else {
              EXPECT_EQ(text, nullptr);
            }
          } else if constexpr (std::is_same_v<Member, std::optional<uint64_t>> ||
                               std::is_same_v<Member, std::optional<double>>) {
            ASSERT_TRUE(c_member.has_offset.has_value()) << "a number that can be missing has a has_ member";
            using Value = typename Member::value_type;
            EXPECT_EQ(ReadCMember<int>(c_info, *c_member.has_offset), cpp ? 1 : 0);
            EXPECT_EQ(ReadCMember<Value>(c_info, c_member.offset), cpp.value_or(Value{}));
          } else if constexpr (std::is_same_v<Member, client::ReplicationRole>) {
            EXPECT_EQ(ReadCMember<NvecdReplicationRole_C>(c_info, c_member.offset), ToC(cpp));
          } else if constexpr (std::is_same_v<Member, client::HandoverState>) {
            EXPECT_EQ(ReadCMember<NvecdHandoverState_C>(c_info, c_member.offset), ToC(cpp));
          } else {
            static_assert(std::is_same_v<Member, client::MemoryHealth>);
            EXPECT_EQ(ReadCMember<NvecdMemoryHealth_C>(c_info, c_member.offset), ToC(cpp));
          }
        },
        field.member);
  }
}

}  // namespace

TEST(NvecdClientCShapeTest, ServerInfoMembersMatchTheCppClient) {
  // The C++ table is pinned to the server's INFO rows by NvecdClientShapeTest.ServerInfoMembersMatchInfoKeys.
  const auto& c_members = CInfoMembers();
  std::set<std::string_view> c_keys;
  for (const auto& member : c_members) {
    c_keys.insert(member.key);
  }
  EXPECT_EQ(c_keys.size(), c_members.size()) << "two C members hold the same INFO key";
  // The C struct repeats the C++ members in the same order; has_ members sit between them and are skipped.
  ASSERT_EQ(c_members.size(), std::size(client::detail::kServerInfoFields));
  for (size_t index = 0; index < c_members.size(); ++index) {
    EXPECT_EQ(c_members[index].key, client::detail::kServerInfoFields[index].key) << index;
    if (index > 0) {
      EXPECT_GT(c_members[index].offset, c_members[index - 1].offset) << c_members[index].key;
    }
    if (c_members[index].has_offset) {
      EXPECT_GT(*c_members[index].has_offset, c_members[index].offset) << c_members[index].key;
    }
  }

  const std::vector<std::pair<bool, bool>> replies = {{false, true}, {true, true}, {false, false}};
  for (const auto& [second_set, with_missable_rows] : replies) {
    SCOPED_TRACE(std::string(second_set ? "second set" : "first set") +
                 (with_missable_rows ? "" : ", missable rows left out"));
    const std::string reply = InfoReply(second_set, with_missable_rows);

    nvecd::testing::CannedResponseServer cpp_server({reply});
    ASSERT_GT(cpp_server.Port(), 0);
    client::ClientConfig cpp_config;
    cpp_config.host = "127.0.0.1";
    cpp_config.port = cpp_server.Port();
    cpp_config.timeout_ms = 2000;  // NOLINT(readability-magic-numbers)
    client::NvecdClient cpp_client(cpp_config);
    ASSERT_TRUE(cpp_client.Connect());
    const auto cpp_info = cpp_client.Info();
    ASSERT_TRUE(cpp_info) << cpp_info.error().message();
    cpp_client.Disconnect();

    nvecd::testing::CannedResponseServer c_server({reply});
    ASSERT_GT(c_server.Port(), 0);
    ClientPtr c_client = CreateClient(c_server.Port());
    ASSERT_NE(c_client, nullptr);
    ASSERT_EQ(nvecdclient_connect(c_client.get()), 0) << nvecdclient_get_last_error(c_client.get());
    NvecdServerInfo_C* c_info = nullptr;
    ASSERT_EQ(nvecdclient_info(c_client.get(), &c_info), 0) << nvecdclient_get_last_error(c_client.get());
    ASSERT_NE(c_info, nullptr);
    EXPECT_EQ(c_info->struct_size, sizeof(NvecdServerInfo_C));
    ExpectCMatchesCpp(c_info, *cpp_info);
    if (!with_missable_rows) {
      EXPECT_EQ(c_info->has_process_rss_bytes, 0);
      EXPECT_EQ(c_info->process_rss_human, nullptr);
      EXPECT_EQ(c_info->has_system_memory_usage_ratio, 0);
      EXPECT_EQ(c_info->available_system_memory_human, nullptr);
      ASSERT_NE(c_info->replication_source, nullptr) << "a present empty text is \"\", not NULL";
      EXPECT_STREQ(c_info->replication_source, "");
    }
    nvecdclient_free_server_info(c_info);
  }
}

namespace {

/// One NvecdCacheStatistics_C member, written by hand as CInfoMembers() is.
struct CCacheMember {
  std::string_view key;
  size_t offset;
};

const std::vector<CCacheMember>& CCacheMembers() {
  static const std::vector<CCacheMember> members = {
      {"cache_enabled", offsetof(NvecdCacheStatistics_C, cache_enabled)},
      {"cache_entries", offsetof(NvecdCacheStatistics_C, cache_entries)},
      {"cache_memory_bytes", offsetof(NvecdCacheStatistics_C, cache_memory_bytes)},
      {"cache_memory_mb", offsetof(NvecdCacheStatistics_C, cache_memory_mb)},
      {"min_query_cost_ms", offsetof(NvecdCacheStatistics_C, min_query_cost_ms)},
      {"ttl_sec", offsetof(NvecdCacheStatistics_C, ttl_sec)},
      {"compression_enabled", offsetof(NvecdCacheStatistics_C, compression_enabled)},
      {"eviction_batch_size", offsetof(NvecdCacheStatistics_C, eviction_batch_size)},
      {"max_memory_mb", offsetof(NvecdCacheStatistics_C, max_memory_mb)},
      {"total_queries", offsetof(NvecdCacheStatistics_C, total_queries)},
      {"cache_hits", offsetof(NvecdCacheStatistics_C, cache_hits)},
      {"cache_misses", offsetof(NvecdCacheStatistics_C, cache_misses)},
      {"cache_misses_invalidated", offsetof(NvecdCacheStatistics_C, cache_misses_invalidated)},
      {"cache_misses_not_found", offsetof(NvecdCacheStatistics_C, cache_misses_not_found)},
      {"cache_hit_rate", offsetof(NvecdCacheStatistics_C, cache_hit_rate)},
      {"evictions", offsetof(NvecdCacheStatistics_C, evictions)},
      {"ttl_expirations", offsetof(NvecdCacheStatistics_C, ttl_expirations)},
      {"avg_hit_latency_ms", offsetof(NvecdCacheStatistics_C, avg_hit_latency_ms)},
      {"avg_miss_latency_ms", offsetof(NvecdCacheStatistics_C, avg_miss_latency_ms)},
      {"total_time_saved_ms", offsetof(NvecdCacheStatistics_C, total_time_saved_ms)},
  };
  return members;
}

}  // namespace

TEST(NvecdClientCShapeTest, CacheStatisticsMembersMatchTheCppClient) {
  // The C++ table is pinned to the server's CACHE STATS rows by
  // NvecdClientShapeTest.CacheStatisticsMembersMatchCacheStatsKeys.
  const auto& c_members = CCacheMembers();
  ASSERT_EQ(c_members.size(), std::size(client::detail::kCacheStatisticsFields));
  for (size_t index = 0; index < c_members.size(); ++index) {
    EXPECT_EQ(c_members[index].key, client::detail::kCacheStatisticsFields[index].key) << index;
    if (index > 0) {
      EXPECT_GT(c_members[index].offset, c_members[index - 1].offset) << c_members[index].key;
    }
  }

  // Distinct non-zero numbers and alternating flags, so a member read from a neighbour's slot differs.
  std::string reply = "OK CACHE_STATS\r\n";
  uint64_t next = 101;  // NOLINT(readability-magic-numbers)
  size_t flag_index = 0;
  for (const auto& field : client::detail::kCacheStatisticsFields) {
    std::string value;
    std::visit(
        [&](auto member) {
          using Member = std::decay_t<decltype(std::declval<client::CacheStatistics&>().*member)>;
          if constexpr (std::is_same_v<Member, bool>) {
            value = flag_index++ % 2 == 0 ? "1" : "0";
          } else if constexpr (std::is_same_v<Member, uint64_t>) {
            value = std::to_string(next++);
          } else {
            static_assert(std::is_same_v<Member, double>);
            value = std::to_string(next++) + ".5";
          }
        },
        field.member);
    reply += std::string(field.key) + ": " + value + "\r\n";
  }
  reply += "END\r\n";

  nvecd::testing::CannedResponseServer cpp_server({reply});
  ASSERT_GT(cpp_server.Port(), 0);
  client::ClientConfig cpp_config;
  cpp_config.host = "127.0.0.1";
  cpp_config.port = cpp_server.Port();
  cpp_config.timeout_ms = 2000;  // NOLINT(readability-magic-numbers)
  client::NvecdClient cpp_client(cpp_config);
  ASSERT_TRUE(cpp_client.Connect());
  const auto cpp_stats = cpp_client.GetCacheStatistics();
  ASSERT_TRUE(cpp_stats) << cpp_stats.error().message();
  cpp_client.Disconnect();

  nvecd::testing::CannedResponseServer c_server({reply});
  ASSERT_GT(c_server.Port(), 0);
  ClientPtr c_client = CreateClient(c_server.Port());
  ASSERT_NE(c_client, nullptr);
  ASSERT_EQ(nvecdclient_connect(c_client.get()), 0) << nvecdclient_get_last_error(c_client.get());
  NvecdCacheStatistics_C* c_stats = nullptr;
  ASSERT_EQ(nvecdclient_get_cache_statistics(c_client.get(), &c_stats), 0)
      << nvecdclient_get_last_error(c_client.get());
  ASSERT_NE(c_stats, nullptr);
  EXPECT_EQ(c_stats->struct_size, sizeof(NvecdCacheStatistics_C));
  for (size_t index = 0; index < c_members.size(); ++index) {
    SCOPED_TRACE(std::string(c_members[index].key));
    std::visit(
        [&](auto member) {
          const auto& cpp = (*cpp_stats).*member;
          using Member = std::decay_t<decltype(cpp)>;
          if constexpr (std::is_same_v<Member, bool>) {
            EXPECT_EQ(ReadCMember<int>(c_stats, c_members[index].offset), cpp ? 1 : 0);
          } else {
            EXPECT_NE(cpp, Member{});
            EXPECT_EQ(ReadCMember<Member>(c_stats, c_members[index].offset), cpp);
          }
        },
        client::detail::kCacheStatisticsFields[index].member);
  }
  nvecdclient_free_cache_statistics(c_stats);
}

//
// CONFIG command tests
//

TEST_F(NvecdClientCTest, GetConfigCommand) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  char* config_str = nullptr;
  int result = nvecdclient_get_config(client.get(), &config_str);
  ASSERT_EQ(result, 0) << "GetConfig failed: " << nvecdclient_get_last_error(client.get());
  ASSERT_NE(config_str, nullptr);

  nvecdclient_free_string(config_str);
}

//
// DEBUG commands tests
//

TEST_F(NvecdClientCTest, DebugCommands) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_debug_on(client.get()), 0);
  EXPECT_EQ(nvecdclient_debug_off(client.get()), 0);
}

//
// Raw command tests
//

TEST(NvecdClientCFramingTest, SendCommandReturnsTheReplyAndFailsOnAnErrorLine) {
  nvecd::testing::CannedResponseServer server({"OK CACHE_CLEARED\r\n", "ERROR NOTFOUND Item not found: x\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  char* reply = nullptr;
  ASSERT_EQ(nvecdclient_send_command(client.get(), "CACHE CLEAR", &reply), 0)
      << nvecdclient_get_last_error(client.get());
  ASSERT_NE(reply, nullptr);
  EXPECT_NE(std::string(reply).find("CACHE_CLEARED"), std::string::npos) << reply;
  nvecdclient_free_string(reply);

  auto* sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_send_command(client.get(), "VECDEL x", &sentinel), -1);
  EXPECT_EQ(sentinel, nullptr);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_NOT_FOUND);
}

//
// Memory management tests
//

TEST_F(NvecdClientCTest, MemoryManagement) {
  // Every free function accepts NULL.
  nvecdclient_free_search_response(nullptr);
  nvecdclient_free_context_states(nullptr);
  nvecdclient_free_server_info(nullptr);
  nvecdclient_free_dump_status(nullptr);
  nvecdclient_free_cache_statistics(nullptr);
  nvecdclient_free_string(nullptr);
}

TEST(NvecdClientCFailureTest, OverlongPasswordIsRejectedByTheClientLibrary) {
  ClientPtr client = CreateClient(1);
  ASSERT_NE(client, nullptr);

  const std::string password(5000, 'a');
  EXPECT_EQ(nvecdclient_auth(client.get(), password.c_str()), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_NE(std::string(nvecdclient_get_last_error(client.get())).find("Password exceeds"), std::string::npos);
}

TEST(NvecdClientCFailureTest, FailureOutputsAreAlwaysInitialized) {
  auto* sim_sentinel = reinterpret_cast<NvecdSearchResponse_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_sim(nullptr, "item", 1, NVECDCLIENT_MODE_VECTORS, nullptr, &sim_sentinel), -1);
  EXPECT_EQ(sim_sentinel, nullptr);

  auto* info_sentinel = reinterpret_cast<NvecdServerInfo_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_info(nullptr, &info_sentinel), -1);
  EXPECT_EQ(info_sentinel, nullptr);

  auto* string_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_get_config(nullptr, &string_sentinel), -1);
  EXPECT_EQ(string_sentinel, nullptr);

  auto* status_sentinel = reinterpret_cast<NvecdDumpStatus_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_get_dump_status(nullptr, &status_sentinel), -1);
  EXPECT_EQ(status_sentinel, nullptr);

  auto* stats_sentinel = reinterpret_cast<NvecdCacheStatistics_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_get_cache_statistics(nullptr, &stats_sentinel), -1);
  EXPECT_EQ(stats_sentinel, nullptr);

  auto* path_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  int completed = 7;  // NOLINT
  EXPECT_EQ(nvecdclient_save(nullptr, nullptr, &path_sentinel, &completed), -1);
  EXPECT_EQ(path_sentinel, nullptr);
  EXPECT_EQ(completed, 0);
}

TEST(NvecdClientCFailureTest, AllocationExceptionCannotEscapeCAbi) {
  const NvecdClientConfig_C config = MakeConfig(1);
  nvecd::client::testing::FailNextCAllocationForTest();
  EXPECT_EQ(nvecdclient_create(&config), nullptr);
}

TEST(NvecdClientCConcurrencyTest, SharedHandleSurvivesConcurrentFailures) {
  // A handle shared between threads must keep its error slots intact: the
  // message a caller reads may not be a half-written or already-freed string.
  ClientPtr client = CreateClient(1);  // Never connected, so every command fails and reports.
  ASSERT_NE(client, nullptr);

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 200;
  std::atomic<int> unreadable_messages{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
    threads.emplace_back([&client, &unreadable_messages]() {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        if (nvecdclient_event(client.get(), "ctx", NVECDCLIENT_EVENT_ADD, "item", 1, nullptr) != -1) {
          ++unreadable_messages;
          continue;
        }
        const char* message = nvecdclient_get_last_error(client.get());
        if (message == nullptr || std::string(message).empty() ||
            nvecdclient_get_last_error_code(client.get()) != NVECDCLIENT_ERR_NOT_CONNECTED) {
          ++unreadable_messages;
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(unreadable_messages.load(), 0);
}

TEST(NvecdClientCSaveTest, SaveReportsWhetherTheSnapshotIsComplete) {
  // Fork mode answers DUMP SAVE before the snapshot exists, so success alone
  // cannot tell a backup script the file is ready.
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_SAVED /tmp/nvecd-complete.dmp\r\n", "OK DUMP_SAVE_STARTED /tmp/nvecd-pending.dmp\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  char* completed_path = nullptr;
  int completed = 0;
  EXPECT_EQ(nvecdclient_save(client.get(), nullptr, &completed_path, &completed), 0)
      << nvecdclient_get_last_error(client.get());
  ASSERT_NE(completed_path, nullptr);
  EXPECT_STREQ(completed_path, "/tmp/nvecd-complete.dmp");
  EXPECT_EQ(completed, 1);
  nvecdclient_free_string(completed_path);

  char* pending_path = nullptr;
  completed = 1;
  EXPECT_EQ(nvecdclient_save(client.get(), nullptr, &pending_path, &completed), 0)
      << nvecdclient_get_last_error(client.get());
  ASSERT_NE(pending_path, nullptr);
  EXPECT_STREQ(pending_path, "/tmp/nvecd-pending.dmp");
  EXPECT_EQ(completed, 0);
  nvecdclient_free_string(pending_path);

  char* unused = nullptr;
  EXPECT_EQ(nvecdclient_save(client.get(), nullptr, &unused, nullptr), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
}

TEST(NvecdClientCFailureTest, EveryRejectedCallDescribesItselfInsteadOfLeavingAStaleMessage) {
  ClientPtr client = CreateClient(1);  // Never connected
  ASSERT_NE(client, nullptr);

  const float vec[3] = {1.0F, 0.0F, 0.0F};

  // A refused empty identifier is reported as such, not as the connection
  // failure that preceded it.
  EXPECT_EQ(nvecdclient_connect(client.get()), -1);
  const std::string connect_error = nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_vecset(client.get(), "", vec, 3), -1);
  const std::string empty_id_error = nvecdclient_get_last_error(client.get());
  EXPECT_NE(empty_id_error, connect_error);
  EXPECT_NE(empty_id_error.find("cannot be empty"), std::string::npos) << empty_id_error;
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  // Null arguments leave a current message as well.
  EXPECT_EQ(nvecdclient_vecset(client.get(), "item", nullptr, 3), -1);
  const std::string null_arg_error = nvecdclient_get_last_error(client.get());
  EXPECT_NE(null_arg_error, empty_id_error);
  EXPECT_FALSE(null_arg_error.empty());

  EXPECT_EQ(nvecdclient_connect(client.get()), -1);
  EXPECT_EQ(nvecdclient_vecdel(client.get(), nullptr), -1);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client.get())), null_arg_error);

  // Out-parameters are NULL after a rejection, never left as the caller had them.
  auto* sim_sentinel = reinterpret_cast<NvecdSearchResponse_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_sim(client.get(), "", 1, NVECDCLIENT_MODE_VECTORS, nullptr, &sim_sentinel), -1);
  EXPECT_EQ(sim_sentinel, nullptr);
  auto* string_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_dump_info(client.get(), nullptr, &string_sentinel), -1);
  EXPECT_EQ(string_sentinel, nullptr);
}

TEST(NvecdClientCConfigTest, ZeroTimeoutAndBufferSizeUseTheSameDefaultsAsTheCppClient) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = MakeConfig(server.Port());
  config.timeout_ms = 0;
  config.recv_buffer_bytes = 0;
  ClientPtr client(nvecdclient_create(&config), nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_cache_clear(client.get()), 0) << nvecdclient_get_last_error(client.get());
}

TEST(NvecdClientCFramingTest, CtxdelSendsTheCommand) {
  nvecd::testing::CannedResponseServer server({"OK CTXDEL\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_ctxdel(client.get(), "ctx-a"), 0) << nvecdclient_get_last_error(client.get());
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "CTXDEL ctx-a\r\n");
}

TEST(NvecdClientCFramingTest, CtxgetReadsTheStateBlock) {
  nvecd::testing::CannedResponseServer server(
      {"OK CTXGET 2\r\na 100 1700000000\r\nb 0 1700000005\r\nEND\r\n", "OK CTXGET 0\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdContextStates_C* states = nullptr;
  ASSERT_EQ(nvecdclient_ctxget(client.get(), "ctx-a", &states), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(states, nullptr);
  EXPECT_EQ(states->struct_size, sizeof(NvecdContextStates_C));
  ASSERT_EQ(states->count, 2U);
  EXPECT_STREQ(states->states[0].id, "a");
  EXPECT_EQ(states->states[0].score, 100);
  EXPECT_EQ(states->states[0].timestamp, 1700000000U);
  EXPECT_STREQ(states->states[1].id, "b");
  EXPECT_EQ(states->states[1].score, 0);
  EXPECT_EQ(states->states[1].timestamp, 1700000005U);
  nvecdclient_free_context_states(states);

  NvecdContextStates_C* empty = nullptr;
  ASSERT_EQ(nvecdclient_ctxget(client.get(), "unknown", &empty), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(empty, nullptr);
  EXPECT_EQ(empty->count, 0U);
  EXPECT_EQ(empty->states, nullptr);
  nvecdclient_free_context_states(empty);

  EXPECT_EQ(nvecdclient_vecdel(client.get(), "item"), 0) << "reply of the next command was misaligned";
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"CTXGET ctx-a\r\n", "CTXGET unknown\r\n", "VECDEL item\r\n"}));

  // NULL arguments are refused like nvecdclient_rec, and freeing NULL is a no-op.
  NvecdContextStates_C* untouched = nullptr;
  EXPECT_EQ(nvecdclient_ctxget(nullptr, "ctx-a", &untouched), -1);
  EXPECT_EQ(untouched, nullptr);
  EXPECT_EQ(nvecdclient_ctxget(client.get(), nullptr, &untouched), -1);
  EXPECT_EQ(untouched, nullptr);
  EXPECT_EQ(nvecdclient_ctxget(client.get(), "ctx-a", nullptr), -1);
  nvecdclient_free_context_states(nullptr);
}

TEST(NvecdClientCFramingTest, RecTopItemdelRoundTripThroughTheCApi) {
  nvecd::testing::CannedResponseServer server({
      "OK ITEMDEL\r\n",
      "OK RESULTS 2\r\nitem-a 0.9\r\nitem-b 0.8\r\nEND\r\n",
      "OK RESULTS 1\r\npopular 12.5\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_itemdel(client.get(), "obsolete-item"), 0) << nvecdclient_get_last_error(client.get());

  const char* const rec_exclude[] = {"seen", "blocked"};
  NvecdRecOptions_C rec_options;
  nvecdclient_rec_options_init(&rec_options);
  rec_options.filter = "category:books";
  rec_options.min_score = 0.125F;  // NOLINT
  rec_options.has_min_score = 1;
  rec_options.adaptive = 0;
  rec_options.has_adaptive = 1;
  rec_options.exclude = rec_exclude;
  rec_options.exclude_count = 2;
  rec_options.diversify_field = "category";
  rec_options.diversify_limit = 2;
  rec_options.has_diversify = 1;
  rec_options.max_seeds = 3;
  rec_options.has_max_seeds = 1;
  rec_options.exclude_seen = 0;
  rec_options.has_exclude_seen = 1;

  NvecdSearchResponse_C* rec_raw = nullptr;
  const int rec_status = nvecdclient_rec(client.get(), "reader", 3, NVECDCLIENT_MODE_FUSION, &rec_options, &rec_raw);
  ResponsePtr rec_response(rec_raw, nvecdclient_free_search_response);
  ASSERT_EQ(rec_status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(rec_response, nullptr);
  ASSERT_EQ(rec_response->count, 2U);
  EXPECT_STREQ(rec_response->results[0].id, "item-a");
  EXPECT_FLOAT_EQ(rec_response->results[0].score, 0.9F);
  EXPECT_STREQ(rec_response->results[1].id, "item-b");
  EXPECT_FLOAT_EQ(rec_response->results[1].score, 0.8F);

  const char* const top_exclude[] = {"hidden"};
  NvecdFilterOptions_C top_options;
  nvecdclient_filter_options_init(&top_options);
  top_options.filter = "active:true";
  top_options.exclude = top_exclude;
  top_options.exclude_count = 1;
  top_options.diversify_field = "topic";
  top_options.diversify_limit = 1;
  top_options.has_diversify = 1;

  NvecdSearchResponse_C* top_raw = nullptr;
  const int top_status = nvecdclient_top(client.get(), 1, &top_options, &top_raw);
  ResponsePtr top_response(top_raw, nvecdclient_free_search_response);
  ASSERT_EQ(top_status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(top_response, nullptr);
  ASSERT_EQ(top_response->count, 1U);
  EXPECT_STREQ(top_response->results[0].id, "popular");
  EXPECT_FLOAT_EQ(top_response->results[0].score, 12.5F);
  EXPECT_EQ(top_response->explain, nullptr);

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 3U);
  EXPECT_EQ(commands[0], "ITEMDEL obsolete-item\r\n");
  EXPECT_EQ(SortedWords(commands[1]),
            SortedWords("REC reader 3 mode=fusion adaptive=off filter=category:books min_score=0.125 "
                        "max_seeds=3 exclude_seen=off exclude=seen|blocked diversify=category:2"));
  EXPECT_EQ(SortedWords(commands[2]), SortedWords("TOP 1 filter=active:true exclude=hidden diversify=topic:1"));
}

TEST(NvecdClientCFramingTest, ReadsTheExploreBlock) {
  nvecd::testing::CannedResponseServer server({
      "OK RESULTS 1\r\nitem-a 0.9\r\n# EXPLORE 2\r\ncold-a 0.6\r\ncold-b 0.25\r\nEND\r\n",
      "OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n",
      "OK RESULTS 1\r\nitem-a 0.9\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdRecOptions_C options;
  nvecdclient_rec_options_init(&options);
  options.events_norm = NVECDCLIENT_EVENTS_NORM_POPULARITY;
  options.has_events_norm = 1;
  options.fusion_method = NVECDCLIENT_FUSION_RRF;
  options.has_fusion_method = 1;
  options.max_seeds = 2;
  options.has_max_seeds = 1;
  options.explore_ratio = 0.5F;           // NOLINT
  options.explore_max_popularity = 3.0F;  // NOLINT
  options.has_explore = 1;

  NvecdSearchResponse_C* raw = nullptr;
  int status = nvecdclient_rec(client.get(), "reader", 3, NVECDCLIENT_MODE_FUSION, &options, &raw);
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);
  ASSERT_EQ(response->count, 1U);
  EXPECT_STREQ(response->results[0].id, "item-a");
  ASSERT_EQ(response->explored_count, 2U);
  ASSERT_NE(response->explored, nullptr);
  EXPECT_STREQ(response->explored[0].id, "cold-a");
  EXPECT_FLOAT_EQ(response->explored[0].score, 0.6F);
  EXPECT_STREQ(response->explored[1].id, "cold-b");
  EXPECT_FLOAT_EQ(response->explored[1].score, 0.25F);

  // An empty block and an absent block both read as NULL and 0.
  raw = nullptr;
  status = nvecdclient_rec(client.get(), "nobody", 3, NVECDCLIENT_MODE_FUSION, &options, &raw);
  response.reset(raw);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(response->count, 0U);
  EXPECT_EQ(response->explored, nullptr);
  EXPECT_EQ(response->explored_count, 0U);

  // An initialized struct with nothing set sends no option, like NULL options.
  NvecdRecOptions_C unset;
  nvecdclient_rec_options_init(&unset);
  raw = nullptr;
  status = nvecdclient_rec(client.get(), "reader", 3, NVECDCLIENT_MODE_FUSION, &unset, &raw);
  response.reset(raw);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(response->explored, nullptr);
  EXPECT_EQ(response->explored_count, 0U);
  raw = nullptr;
  status = nvecdclient_rec(client.get(), "reader", 3, NVECDCLIENT_MODE_FUSION, nullptr, &raw);
  response.reset(raw);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 4U);
  const auto with_options =
      SortedWords("REC reader 3 mode=fusion max_seeds=2 explore=0.5:3 events_norm=popularity fusion_method=rrf");
  EXPECT_EQ(SortedWords(commands[0]), with_options);
  EXPECT_EQ(SortedWords(commands[1]),
            SortedWords("REC nobody 3 mode=fusion max_seeds=2 explore=0.5:3 events_norm=popularity fusion_method=rrf"));
  EXPECT_EQ(commands[2], commands[3]);
}

TEST(NvecdClientCFramingTest, ServerRefusalReportsItsClassAndText) {
  nvecd::testing::CannedResponseServer server({"ERROR SYNTAX Invalid SIMV option: adaptive=on\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  const float vec[1] = {1.0F};
  NvecdSearchResponse_C* raw = nullptr;
  const int status = nvecdclient_simv(client.get(), vec, 1, 1, nullptr, &raw);
  EXPECT_EQ(status, -1);
  EXPECT_EQ(raw, nullptr);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_SYNTAX);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "Invalid SIMV option: adaptive=on");
}

TEST(NvecdClientCFramingTest, DumpInfoReturnsTheWholeBlockAndKeepsTheStreamAligned) {
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  char* info = nullptr;
  ASSERT_EQ(nvecdclient_dump_info(client.get(), "/tmp/snap.dmp", &info), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(info, nullptr);
  EXPECT_NE(std::string(info).find("stores: 3"), std::string::npos) << info;
  nvecdclient_free_string(info);

  EXPECT_EQ(nvecdclient_vecdel(client.get(), "item"), 0) << nvecdclient_get_last_error(client.get());
}

TEST(NvecdClientCFailureTest, EveryFailureCarriesAClientErrorCode) {
  ClientPtr client = CreateClient(1);  // Never connected
  ASSERT_NE(client, nullptr);

  const auto expect_client_code = [&client]() {
    const int code = nvecdclient_get_last_error_code(client.get());
    EXPECT_GE(code, NVECDCLIENT_ERR_NOT_CONNECTED);
    EXPECT_LE(code, NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR);
    EXPECT_FALSE(std::string(nvecdclient_get_last_error(client.get())).empty());
  };

  // Null-argument rejection.
  EXPECT_EQ(nvecdclient_vecdel(client.get(), nullptr), -1);
  expect_client_code();
  // Transport failure.
  EXPECT_EQ(nvecdclient_connect(client.get()), -1);
  expect_client_code();
  // Command on a closed handle.
  EXPECT_EQ(nvecdclient_vecdel(client.get(), "item"), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_NOT_CONNECTED);
}

TEST(NvecdClientCSnapshotTest, LoadAndVerifyReportSuccessAndCorruption) {
  nvecd::testing::CannedResponseServer server({"OK DUMP_LOADED /tmp/snap.dmp\r\n", "OK DUMP_VERIFIED /tmp/snap.dmp\r\n",
                                               "ERROR CORRUPT snapshot is corrupt\r\n",
                                               "ERROR CORRUPT snapshot is corrupt\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  char* loaded = nullptr;
  ASSERT_EQ(nvecdclient_load(client.get(), "/tmp/snap.dmp", &loaded), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(loaded, nullptr);
  EXPECT_STREQ(loaded, "/tmp/snap.dmp");
  nvecdclient_free_string(loaded);

  EXPECT_EQ(nvecdclient_dump_verify(client.get(), "/tmp/snap.dmp"), 0) << nvecdclient_get_last_error(client.get());

  auto* load_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_load(client.get(), "/tmp/bad.dmp", &load_sentinel), -1);
  EXPECT_EQ(load_sentinel, nullptr);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_CORRUPT);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "snapshot is corrupt");

  EXPECT_EQ(nvecdclient_dump_verify(client.get(), "/tmp/bad.dmp"), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_CORRUPT);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "snapshot is corrupt");
}

TEST(NvecdClientCReadOnlyRetryTest, ConfigEnablesTheRetry) {
  using Session = nvecd::testing::CannedResponseServer::Session;
  nvecd::testing::CannedResponseServer server(std::vector<Session>{
      Session{{"ERROR READONLY Replica; writes go to the primary\r\n"}, true}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = MakeConfig(server.Port());
  config.readonly_retry_ms = 5000;  // NOLINT
  ClientPtr client(nvecdclient_create(&config), nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_vecdel(client.get(), "item1"), 0) << nvecdclient_get_last_error(client.get());
  nvecdclient_disconnect(client.get());

  EXPECT_EQ(server.Accepted(), 2U);
}

//
// Error slots
//

TEST_F(NvecdClientCTest, LastErrorCodeIsOkAfterSuccess) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);

  // A thread with no call on the handle yet reads OK and "".
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_OK);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "");

  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_vecdel(client.get(), nullptr), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_STRNE(nvecdclient_get_last_error(client.get()), "");

  EXPECT_EQ(nvecdclient_vecdel(client.get(), "item"), 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_OK);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "");
}

TEST_F(NvecdClientCTest, LastErrorCodeForANullHandle) {
  EXPECT_EQ(nvecdclient_get_last_error_code(nullptr), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_STRNE(nvecdclient_get_last_error(nullptr), "");
}

TEST_F(NvecdClientCTest, LastErrorCodeFollowsTheServerClass) {
  nvecd::testing::CannedResponseServer server({"ERROR NOTFOUND Item not found: x\r\n",
                                               "ERROR FUTURECLASS something new\r\n",
                                               "ERROR GONE Item deleted: x\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_vecdel(client.get(), "x"), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_NOT_FOUND);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "Item not found: x");

  // An unknown token keeps the token as the message's first word.
  EXPECT_EQ(nvecdclient_vecdel(client.get(), "x"), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()), "FUTURECLASS something new");

  EXPECT_EQ(nvecdclient_vecdel(client.get(), "x"), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_GONE);
}

TEST_F(NvecdClientCTest, LastErrorCodeIsPerThread) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  // This thread fails; its message must survive other threads' calls on the same handle.
  EXPECT_EQ(nvecdclient_vecdel(client.get(), nullptr), -1);
  const char* main_message = nvecdclient_get_last_error(client.get());
  const std::string main_copy = main_message;
  ASSERT_FALSE(main_copy.empty());

  int other_code_after_success = -1;
  int other_code_after_failure = -1;
  std::string other_message_after_success = "unset";
  std::thread other([&]() {
    if (nvecdclient_vecdel(client.get(), "item") == 0) {
      other_code_after_success = nvecdclient_get_last_error_code(client.get());
      other_message_after_success = nvecdclient_get_last_error(client.get());
    }
    for (int i = 0; i < 50; ++i) {  // NOLINT
      (void)nvecdclient_ctxdel(client.get(), nullptr);
    }
    other_code_after_failure = nvecdclient_get_last_error_code(client.get());
  });
  other.join();

  EXPECT_EQ(other_code_after_success, NVECDCLIENT_OK);
  EXPECT_EQ(other_message_after_success, "");
  EXPECT_EQ(other_code_after_failure, NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_EQ(std::string(main_message), main_copy);
  EXPECT_EQ(nvecdclient_get_last_error(client.get()), main_message);
}

//
// Versioned structs
//

TEST_F(NvecdClientCTest, StructSizeZeroIsRefused) {
  NvecdClientConfig_C config = MakeConfig(1);
  config.struct_size = 0;
  EXPECT_EQ(nvecdclient_create(&config), nullptr);
  EXPECT_EQ(nvecdclient_create(nullptr), nullptr);

  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdFilterOptions_C options;
  nvecdclient_filter_options_init(&options);
  options.struct_size = 0;
  NvecdSearchResponse_C* raw = nullptr;
  EXPECT_EQ(nvecdclient_top(client.get(), 1, &options, &raw), -1);
  EXPECT_EQ(raw, nullptr);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  NvecdEventOptions_C event_options;
  nvecdclient_event_options_init(&event_options);
  event_options.struct_size = 0;
  EXPECT_EQ(nvecdclient_event(client.get(), "c", NVECDCLIENT_EVENT_ADD, "a", 1, &event_options), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
  EXPECT_TRUE(server.Commands().empty());
}

TEST_F(NvecdClientCTest, StructSizeSmallerThanTheFirstLayoutIsRefused) {
  NvecdClientConfig_C config = MakeConfig(1);
  config.struct_size = sizeof(NvecdClientConfig_C) - 1;
  EXPECT_EQ(nvecdclient_create(&config), nullptr);

  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdSearchResponse_C* raw = nullptr;
  NvecdSimOptions_C sim_options;
  nvecdclient_sim_options_init(&sim_options);
  sim_options.struct_size = sizeof(size_t);
  EXPECT_EQ(nvecdclient_sim(client.get(), "item", 1, NVECDCLIENT_MODE_FUSION, &sim_options, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  NvecdSimvOptions_C simv_options;
  nvecdclient_simv_options_init(&simv_options);
  simv_options.struct_size = sizeof(NvecdSimvOptions_C) - 1;
  const float vec[1] = {1.0F};
  EXPECT_EQ(nvecdclient_simv(client.get(), vec, 1, 1, &simv_options, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  NvecdRecOptions_C rec_options;
  nvecdclient_rec_options_init(&rec_options);
  rec_options.struct_size = sizeof(NvecdSimOptions_C);
  EXPECT_EQ(nvecdclient_rec(client.get(), "ctx", 1, NVECDCLIENT_MODE_FUSION, &rec_options, &raw), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);

  EXPECT_EQ(raw, nullptr);
  EXPECT_TRUE(server.Commands().empty());
}

TEST_F(NvecdClientCTest, StructSizeEqualToTheLayoutIsRead) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  NvecdClientConfig_C config = MakeConfig(server.Port());
  ASSERT_EQ(config.struct_size, sizeof(NvecdClientConfig_C));
  ClientPtr client(nvecdclient_create(&config), nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdFilterOptions_C options;
  nvecdclient_filter_options_init(&options);
  ASSERT_EQ(options.struct_size, sizeof(NvecdFilterOptions_C));
  options.filter = "active:true";
  NvecdSearchResponse_C* raw = nullptr;
  EXPECT_EQ(nvecdclient_top(client.get(), 2, &options, &raw), 0) << nvecdclient_get_last_error(client.get());
  ResponsePtr response(raw, nvecdclient_free_search_response);
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"TOP 2 filter=active:true\r\n"}));
}

TEST_F(NvecdClientCTest, StructSizeLargerThanTheLayoutIgnoresTheExcess) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  // A caller built against a later header: the struct is longer and its tail is unknown here.
  constexpr size_t kExtra = 32;
  alignas(NvecdClientConfig_C) unsigned char config_bytes[sizeof(NvecdClientConfig_C) + kExtra];
  std::memset(config_bytes, 0xCD, sizeof(config_bytes));  // NOLINT
  NvecdClientConfig_C config = MakeConfig(server.Port());
  config.struct_size = sizeof(config_bytes);
  std::memcpy(config_bytes, &config, sizeof(config));
  ClientPtr client(nvecdclient_create(reinterpret_cast<const NvecdClientConfig_C*>(config_bytes)), nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  alignas(NvecdFilterOptions_C) unsigned char option_bytes[sizeof(NvecdFilterOptions_C) + kExtra];
  std::memset(option_bytes, 0xCD, sizeof(option_bytes));  // NOLINT
  NvecdFilterOptions_C options;
  nvecdclient_filter_options_init(&options);
  options.struct_size = sizeof(option_bytes);
  options.filter = "active:true";
  std::memcpy(option_bytes, &options, sizeof(options));
  NvecdSearchResponse_C* raw = nullptr;
  EXPECT_EQ(nvecdclient_top(client.get(), 2, reinterpret_cast<const NvecdFilterOptions_C*>(option_bytes), &raw), 0)
      << nvecdclient_get_last_error(client.get());
  ResponsePtr response(raw, nvecdclient_free_search_response);
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"TOP 2 filter=active:true\r\n"}));
}

//
// Typed accessors
//

TEST_F(NvecdClientCTest, TypedAccessorsCacheStatistics) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  NvecdCacheStatistics_C* stats = nullptr;
  ASSERT_EQ(nvecdclient_get_cache_statistics(client.get(), &stats), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(stats, nullptr);
  EXPECT_EQ(stats->struct_size, sizeof(NvecdCacheStatistics_C));
  EXPECT_EQ(stats->cache_enabled, config_->cache.enabled ? 1 : 0);
  EXPECT_EQ(stats->compression_enabled, config_->cache.compression_enabled ? 1 : 0);
  EXPECT_EQ(stats->ttl_sec, static_cast<uint64_t>(config_->cache.ttl_sec));
  EXPECT_EQ(stats->eviction_batch_size, static_cast<uint64_t>(config_->cache.eviction_batch_size));
  EXPECT_EQ(stats->max_memory_mb, config_->cache.max_memory_bytes / config::defaults::kBytesPerMB);
  EXPECT_DOUBLE_EQ(stats->min_query_cost_ms, config_->cache.min_query_cost_ms);
  nvecdclient_free_cache_statistics(stats);

  EXPECT_EQ(nvecdclient_get_cache_statistics(client.get(), nullptr), -1);
  EXPECT_EQ(nvecdclient_get_last_error_code(client.get()), NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT);
}

TEST_F(NvecdClientCTest, TypedAccessorsDumpStatusIdle) {
  ClientPtr client = ConnectedClient();
  ASSERT_NE(client, nullptr);

  NvecdDumpStatus_C* status = nullptr;
  ASSERT_EQ(nvecdclient_get_dump_status(client.get(), &status), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->struct_size, sizeof(NvecdDumpStatus_C));
  EXPECT_EQ(status->status, NVECDCLIENT_DUMP_IDLE);
  EXPECT_EQ(status->filepath, nullptr);
  EXPECT_EQ(status->error, nullptr);
  nvecdclient_free_dump_status(status);
}

TEST_F(NvecdClientCTest, TypedAccessorsDumpStatusStates) {
  // The replies the DUMP STATUS handler renders for each background state.
  nvecd::testing::CannedResponseServer server({
      "OK DUMP_STATUS\r\nstatus: in_progress\r\nfilepath: /tmp/a.dmp\r\npid: 4242\r\nstart_time: 1700000000\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: completed\r\nfilepath: /tmp/a.dmp\r\nstart_time: 1700000000\r\n"
      "end_time: 1700000009\r\nfile_size: 123456\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: failed\r\nfilepath: /tmp/a.dmp\r\nstart_time: 1700000000\r\n"
      "end_time: 1700000003\r\nerror: disk full\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdDumpStatus_C* status = nullptr;
  ASSERT_EQ(nvecdclient_get_dump_status(client.get(), &status), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->status, NVECDCLIENT_DUMP_IN_PROGRESS);
  EXPECT_STREQ(status->filepath, "/tmp/a.dmp");
  EXPECT_EQ(status->pid, 4242U);
  EXPECT_EQ(status->start_time, 1700000000U);
  EXPECT_EQ(status->end_time, 0U);
  EXPECT_EQ(status->error, nullptr);
  nvecdclient_free_dump_status(status);

  status = nullptr;
  ASSERT_EQ(nvecdclient_get_dump_status(client.get(), &status), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->status, NVECDCLIENT_DUMP_COMPLETED);
  EXPECT_EQ(status->end_time, 1700000009U);
  EXPECT_EQ(status->file_size, 123456U);
  EXPECT_EQ(status->pid, 0U);
  nvecdclient_free_dump_status(status);

  status = nullptr;
  ASSERT_EQ(nvecdclient_get_dump_status(client.get(), &status), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->status, NVECDCLIENT_DUMP_FAILED);
  EXPECT_STREQ(status->error, "disk full");
  EXPECT_EQ(status->end_time, 1700000003U);
  nvecdclient_free_dump_status(status);
}

TEST_F(NvecdClientCTest, TypedAccessorsExplainAndDebugArrays) {
  const std::string reply =
      "OK RESULTS 2\r\nitem-a 0.9\r\nitem-b 0.8\r\n# EXPLAIN 2\r\n"
      "item-a event_score=3 event_score_normalized=1 event_weight=0.4 vector_weight=0.6 seeds=s1|\"s|2\"\r\n"
      "item-b vector_score=0.8 vector_score_normalized=0.5 event_weight=0.4 vector_weight=0.6\r\n" +
      server::handlers::FormatSimDebugBlock("fusion", 0.5, 7, 2) + "END\r\n";  // NOLINT
  nvecd::testing::CannedResponseServer server({reply});
  ASSERT_GT(server.Port(), 0);
  ClientPtr client = CreateClient(server.Port());
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdRecOptions_C options;
  nvecdclient_rec_options_init(&options);
  options.explain = 1;
  NvecdSearchResponse_C* raw = nullptr;
  const int status = nvecdclient_rec(client.get(), "reader", 2, NVECDCLIENT_MODE_FUSION, &options, &raw);
  ResponsePtr response(raw, nvecdclient_free_search_response);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(response, nullptr);

  ASSERT_EQ(response->count, 2U);
  ASSERT_EQ(response->explain_count, 2U);
  ASSERT_NE(response->explain, nullptr);

  const NvecdExplain_C& first = response->explain[0];
  EXPECT_STREQ(first.id, "item-a");
  EXPECT_EQ(first.has_event_score, 1);
  EXPECT_FLOAT_EQ(first.event_score, 3.0F);
  EXPECT_EQ(first.has_event_score_normalized, 1);
  EXPECT_FLOAT_EQ(first.event_score_normalized, 1.0F);
  EXPECT_EQ(first.has_vector_score, 0);
  EXPECT_EQ(first.has_vector_score_normalized, 0);
  EXPECT_FLOAT_EQ(first.event_weight, 0.4F);
  EXPECT_FLOAT_EQ(first.vector_weight, 0.6F);
  ASSERT_EQ(first.seed_count, 2U);
  EXPECT_STREQ(first.seeds[0], "s1");
  EXPECT_STREQ(first.seeds[1], "s|2");

  const NvecdExplain_C& second = response->explain[1];
  EXPECT_STREQ(second.id, "item-b");
  EXPECT_EQ(second.has_event_score, 0);
  EXPECT_EQ(second.has_event_score_normalized, 0);
  EXPECT_EQ(second.has_vector_score, 1);
  EXPECT_FLOAT_EQ(second.vector_score, 0.8F);
  EXPECT_EQ(second.has_vector_score_normalized, 1);
  EXPECT_FLOAT_EQ(second.vector_score_normalized, 0.5F);
  EXPECT_EQ(second.seed_count, 0U);
  EXPECT_EQ(second.seeds, nullptr);

  EXPECT_EQ(response->has_debug, 1);
  EXPECT_STREQ(response->debug_mode, "fusion");
  EXPECT_EQ(response->debug_query_time_us, 500U);
  EXPECT_EQ(response->debug_candidates, 7U);
  EXPECT_EQ(response->debug_results, 2U);
}
