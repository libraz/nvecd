/**
 * @file nvecdclient_c_test.cpp
 * @brief Unit tests for nvecd C API client library
 */

#include "client/nvecdclient_c.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "canned_response_server.h"
#include "config/config.h"
#include "server/nvecd_server.h"

using namespace nvecd;

namespace nvecd::client::testing {
void FailNextCAllocationForTest();
}

namespace {

constexpr uint16_t kTestPort = 0;  // Let OS assign random port

/**
 * @brief Test fixture with embedded server
 */
class NvecdClientCTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Create config
    config_ = std::make_unique<config::Config>();
    config_->api.tcp.port = kTestPort;
    config_->api.http.enabled = false;
    config_->perf.thread_pool_size = 2;               // NOLINT
    config_->events.context_buffer_size = 100;        // NOLINT
    config_->events.decay_interval_sec = 60;          // NOLINT
    config_->events.decay_factor = 0.9;               // NOLINT
    config_->vectors.index_presize_dimension = 3;     // Small dimension for tests
    config_->network.allow_cidrs = {"127.0.0.1/32"};  // Allow localhost
    snapshot_dir_ = std::filesystem::temp_directory_path() / ("nvecd_client_c_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(snapshot_dir_);
    config_->snapshot.dir = snapshot_dir_.string();  // Isolated from parallel CTest processes

    // Create and start server (server owns stores)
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

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<server::NvecdServer> server_;
  uint64_t SecondsSinceServerStart() const {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - server_start_).count());
  }

  std::chrono::steady_clock::time_point server_start_;
  std::filesystem::path snapshot_dir_;
  uint16_t port_ = 0;
};

}  // namespace

//
// Connection tests
//

TEST_F(NvecdClientCTest, CreateAndConnect) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;
  config.timeout_ms = 5000;         // NOLINT
  config.recv_buffer_size = 65536;  // NOLINT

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
  NvecdClientConfig_C config = {};
  config.host = "localhost";
  config.port = port_;
  config.timeout_ms = 5000;         // NOLINT
  config.recv_buffer_size = 65536;  // NOLINT

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_connect(client), 0) << "Connect failed: " << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_is_connected(client), 1);

  nvecdclient_destroy(client);
}

TEST(NvecdClientCConnectTest, UnresolvableHostReportsTheResolutionFailure) {
  // The .invalid top-level domain is reserved precisely so it never resolves.
  NvecdClientConfig_C config = {};
  config.host = "nvecd-no-such-host.invalid";
  config.port = 11017;       // NOLINT
  config.timeout_ms = 1000;  // NOLINT

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  EXPECT_EQ(nvecdclient_connect(client), -1);
  const std::string message = nvecdclient_get_last_error(client);
  EXPECT_NE(message.find("Failed to resolve host"), std::string::npos) << message;
  EXPECT_EQ(message.find("Invalid address"), std::string::npos) << message;
  EXPECT_EQ(nvecdclient_is_connected(client), 0);

  nvecdclient_destroy(client);
}

//
// EVENT command tests
//

TEST_F(NvecdClientCTest, EventCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  int result = nvecdclient_event(client, "ctx123", "ADD", "vec456", 95);  // NOLINT
  EXPECT_EQ(result, 0) << "Event failed: " << nvecdclient_get_last_error(client);

  nvecdclient_destroy(client);
}

//
// VECSET command tests
//

TEST_F(NvecdClientCTest, VecsetCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  float vector[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  int result = nvecdclient_vecset(client, "vec1", vector, 3);
  EXPECT_EQ(result, 0) << "Vecset failed: " << nvecdclient_get_last_error(client);

  nvecdclient_destroy(client);
}

TEST_F(NvecdClientCTest, VecdelCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  float vector[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "delete_me", vector, 3), 0);
  EXPECT_EQ(nvecdclient_vecdel(client, "delete_me"), 0) << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_vecdel(client, "delete_me"), 0) << nvecdclient_get_last_error(client);

  nvecdclient_destroy(client);
}

//
// SIM command tests
//

TEST_F(NvecdClientCTest, SimCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  // Register vectors
  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client, "vec2", vec2, 3), 0);

  // Search
  NvecdSimResponse_C* response = nullptr;
  int result = nvecdclient_sim(client, "vec1", 10, "vectors", &response);  // NOLINT
  ASSERT_EQ(result, 0) << "Sim failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(response, nullptr);

  EXPECT_GE(response->count, 1);
  EXPECT_STREQ(response->mode, "vectors");
  if (response->count > 0) {
    EXPECT_STREQ(response->results[0].id, "vec2");  // vec2 should be most similar (self is skipped)
  }

  nvecdclient_free_sim_response(response);
  nvecdclient_destroy(client);
}

//
// SIMV command tests
//

TEST_F(NvecdClientCTest, SimvCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  // Register vector
  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "vec1", vec1, 3), 0);

  // Search by vector
  float query[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  NvecdSimResponse_C* response = nullptr;
  int result = nvecdclient_simv(client, query, 3, 10, "vectors", &response);  // NOLINT
  ASSERT_EQ(result, 0) << "Simv failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(response, nullptr);

  EXPECT_GE(response->count, 1);
  if (response->count > 0) {
    EXPECT_STREQ(response->results[0].id, "vec1");
  }

  nvecdclient_free_sim_response(response);
  nvecdclient_destroy(client);
}

//
// METASET command tests
//

TEST_F(NvecdClientCTest, MetasetCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  float vec[] = {0.1F, 0.2F, 0.3F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "item1", vec, 3), 0);

  EXPECT_EQ(nvecdclient_metaset(client, "item1", "category:books,active:true"), 0)
      << "Metaset failed: " << nvecdclient_get_last_error(client);

  // An item without a vector accepts metadata too.
  EXPECT_EQ(nvecdclient_metaset(client, "ghost", "category:books"), 0)
      << "Metaset failed: " << nvecdclient_get_last_error(client);

  nvecdclient_destroy(client);
}

//
// AUTH command tests
//

TEST_F(NvecdClientCTest, AuthCommand) {
  // No requirepass configured: the server returns "OK AUTH no_password_required".
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  EXPECT_EQ(nvecdclient_auth(client, "anything"), 0) << "Auth failed: " << nvecdclient_get_last_error(client);

  nvecdclient_destroy(client);
}

//
// SIM/SIMV options tests
//

TEST_F(NvecdClientCTest, SimExWithFilter) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.9F, 0.1F, 0.0F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client, "vec2", vec2, 3), 0);
  ASSERT_EQ(nvecdclient_metaset(client, "vec2", "category:books"), 0);

  NvecdSearchOptions_C options = {};
  options.filter = "category:music";  // vec2 does not match

  NvecdSimResponse_C* response = nullptr;
  int result = nvecdclient_sim_ex(client, "vec1", 10, "vectors", &options, &response);  // NOLINT
  ASSERT_EQ(result, 0) << "sim_ex failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(response, nullptr);
  for (size_t i = 0; i < response->count; ++i) {
    EXPECT_STRNE(response->results[i].id, "vec2");
  }

  nvecdclient_free_sim_response(response);
  nvecdclient_destroy(client);
}

TEST_F(NvecdClientCTest, SimvExWithMinScore) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  float vec1[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  float vec2[] = {0.0F, 1.0F, 0.0F};  // NOLINT - orthogonal
  ASSERT_EQ(nvecdclient_vecset(client, "vec1", vec1, 3), 0);
  ASSERT_EQ(nvecdclient_vecset(client, "vec2", vec2, 3), 0);

  float query[] = {1.0F, 0.0F, 0.0F};  // NOLINT
  NvecdSearchOptions_C options = {};
  options.min_score = 0.99F;  // NOLINT
  options.has_min_score = 1;

  NvecdSimResponse_C* response = nullptr;
  int result = nvecdclient_simv_ex(client, query, 3, 10, "vectors", &options, &response);  // NOLINT
  ASSERT_EQ(result, 0) << "simv_ex failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(response, nullptr);
  for (size_t i = 0; i < response->count; ++i) {
    EXPECT_GE(response->results[i].score, 0.99F);
    EXPECT_STRNE(response->results[i].id, "vec2");
  }

  nvecdclient_free_sim_response(response);
  nvecdclient_destroy(client);
}

//
// CACHE command tests
//

TEST_F(NvecdClientCTest, CacheCommands) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  char* stats = nullptr;
  ASSERT_EQ(nvecdclient_cache_stats(client, &stats), 0) << "cache_stats failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(stats, nullptr);
  nvecdclient_free_string(stats);

  EXPECT_EQ(nvecdclient_cache_clear(client), 0);
  EXPECT_EQ(nvecdclient_cache_enable(client), 0);
  EXPECT_EQ(nvecdclient_cache_disable(client), 0);

  nvecdclient_destroy(client);
}

//
// DUMP STATUS command tests
//

TEST_F(NvecdClientCTest, DumpStatusCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  char* status = nullptr;
  ASSERT_EQ(nvecdclient_dump_status(client, &status), 0)
      << "dump_status failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(status, nullptr);
  EXPECT_NE(std::string(status).find("status:"), std::string::npos);
  nvecdclient_free_string(status);

  nvecdclient_destroy(client);
}

//
// INFO command tests
//

TEST_F(NvecdClientCTest, InfoCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  // Drive some traffic so the correctly named INFO fields become non-zero.
  // Two distinct items in one context register a co-occurrence pair (tracked_ids).
  float vec[] = {0.5F, 0.5F, 0.5F};  // NOLINT
  ASSERT_EQ(nvecdclient_vecset(client, "metric_item", vec, 3), 0);
  ASSERT_EQ(nvecdclient_event(client, "ctxA", "ADD", "metric_item", 50), 0);   // NOLINT
  ASSERT_EQ(nvecdclient_event(client, "ctxA", "ADD", "metric_item2", 60), 0);  // NOLINT
  // A deleted item, and one event the server drops because of it.
  ASSERT_EQ(nvecdclient_event(client, "ctxB", "ADD", "metric_doomed", 40), 0);  // NOLINT
  ASSERT_EQ(nvecdclient_itemdel(client, "metric_doomed"), 0);
  ASSERT_EQ(nvecdclient_event(client, "ctxB", "ADD", "metric_doomed", 40), 0);  // NOLINT

  NvecdServerInfo_C* info = nullptr;
  int result = nvecdclient_info(client, &info);
  ASSERT_EQ(result, 0) << "Info failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(info, nullptr);

  EXPECT_NE(info->version, nullptr);
  // Uptime is counted from server start, so it cannot exceed the time since the fixture began starting it.
  EXPECT_LE(info->uptime_seconds, SecondsSinceServerStart());
  EXPECT_GT(info->total_commands_processed, 0U);
  EXPECT_GT(info->vectors, 0U);
  EXPECT_GT(info->tracked_ids, 0U);
  EXPECT_EQ(info->deleted_items, 1U);
  EXPECT_EQ(info->deleted_item_events_dropped, 1U);

  nvecdclient_free_server_info(info);
  nvecdclient_destroy(client);
}

//
// CONFIG command tests
//

TEST_F(NvecdClientCTest, GetConfigCommand) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  char* config_str = nullptr;
  int result = nvecdclient_get_config(client, &config_str);
  ASSERT_EQ(result, 0) << "GetConfig failed: " << nvecdclient_get_last_error(client);
  ASSERT_NE(config_str, nullptr);

  nvecdclient_free_string(config_str);
  nvecdclient_destroy(client);
}

//
// DEBUG commands tests
//

TEST_F(NvecdClientCTest, DebugCommands) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0);

  EXPECT_EQ(nvecdclient_debug_on(client), 0);
  EXPECT_EQ(nvecdclient_debug_off(client), 0);

  nvecdclient_destroy(client);
}

//
// Memory management tests
//

TEST_F(NvecdClientCTest, MemoryManagement) {
  // Ensure all free functions handle NULL gracefully
  nvecdclient_free_sim_response(nullptr);
  nvecdclient_free_server_info(nullptr);
  nvecdclient_free_string(nullptr);
  // Should not crash
}

TEST(NvecdClientCFailureTest, OverlongPasswordIsRejectedByTheClientLibrary) {
  NvecdClientConfig_C config = {};
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  const std::string password(5000, 'a');
  EXPECT_EQ(nvecdclient_auth(client, password.c_str()), -1);
  EXPECT_NE(std::string(nvecdclient_get_last_error(client)).find("Password exceeds"), std::string::npos);

  nvecdclient_destroy(client);
}

TEST(NvecdClientCFailureTest, FailureOutputsAreAlwaysInitialized) {
  auto* sim_sentinel = reinterpret_cast<NvecdSimResponse_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_sim(nullptr, "item", 1, "vectors", &sim_sentinel), -1);
  EXPECT_EQ(sim_sentinel, nullptr);

  auto* info_sentinel = reinterpret_cast<NvecdServerInfo_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_info(nullptr, &info_sentinel), -1);
  EXPECT_EQ(info_sentinel, nullptr);

  auto* string_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_get_config(nullptr, &string_sentinel), -1);
  EXPECT_EQ(string_sentinel, nullptr);
}

TEST(NvecdClientCFailureTest, AllocationExceptionCannotEscapeCAbi) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  nvecd::client::testing::FailNextCAllocationForTest();
  EXPECT_EQ(nvecdclient_create(&config), nullptr);
}

TEST(NvecdClientCConcurrencyTest, SharedHandleSurvivesConcurrentFailures) {
  // A handle shared between threads must keep its error slot intact: the
  // message a caller reads may not be a half-written or already-freed string.
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = 1;  // Never connected, so every command fails and reports.

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 200;
  std::atomic<int> unreadable_messages{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
    threads.emplace_back([client, &unreadable_messages]() {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        if (nvecdclient_event(client, "ctx", "ADD", "item", 1) != -1) {
          ++unreadable_messages;
          continue;
        }
        const char* message = nvecdclient_get_last_error(client);
        if (message == nullptr || std::string(message).empty()) {
          ++unreadable_messages;
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(unreadable_messages.load(), 0);
  nvecdclient_destroy(client);
}

TEST(NvecdClientCSaveTest, StartedSaveGetsItsOwnReturnCode) {
  // Fork mode answers DUMP SAVE before the snapshot exists. Reporting that as
  // a plain success would tell a backup script to copy a file that is missing
  // or still holds the previous snapshot.
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_SAVED /tmp/nvecd-complete.dmp\r\n", "OK DUMP_SAVE_STARTED /tmp/nvecd-pending.dmp\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;

  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0) << nvecdclient_get_last_error(client);

  char* completed_path = nullptr;
  EXPECT_EQ(nvecdclient_save(client, nullptr, &completed_path), 0);
  ASSERT_NE(completed_path, nullptr);
  EXPECT_STREQ(completed_path, "/tmp/nvecd-complete.dmp");
  nvecdclient_free_string(completed_path);

  char* pending_path = nullptr;
  EXPECT_EQ(nvecdclient_save(client, nullptr, &pending_path), 1);
  ASSERT_NE(pending_path, nullptr);
  EXPECT_STREQ(pending_path, "/tmp/nvecd-pending.dmp");
  nvecdclient_free_string(pending_path);

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
}

TEST(NvecdClientCFailureTest, EveryRejectedCallDescribesItselfInsteadOfLeavingAStaleMessage) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = 1;  // Never connected
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  const float vec[3] = {1.0F, 0.0F, 0.0F};

  // A refused empty identifier is reported as such, not as the connection
  // failure that preceded it.
  EXPECT_EQ(nvecdclient_connect(client), -1);
  const std::string connect_error = nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_vecset(client, "", vec, 3), -1);
  const std::string empty_id_error = nvecdclient_get_last_error(client);
  EXPECT_NE(empty_id_error, connect_error);
  EXPECT_NE(empty_id_error.find("cannot be empty"), std::string::npos) << empty_id_error;

  // Null arguments leave a current message as well.
  EXPECT_EQ(nvecdclient_vecset(client, "item", nullptr, 3), -1);
  const std::string null_arg_error = nvecdclient_get_last_error(client);
  EXPECT_NE(null_arg_error, empty_id_error);
  EXPECT_FALSE(null_arg_error.empty());

  EXPECT_EQ(nvecdclient_connect(client), -1);
  EXPECT_EQ(nvecdclient_vecdel(client, nullptr), -1);
  EXPECT_EQ(std::string(nvecdclient_get_last_error(client)), null_arg_error);

  // Out-parameters are NULL after a rejection, never left as the caller had them.
  auto* sim_sentinel = reinterpret_cast<NvecdSimResponse_C*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_sim(client, "", 1, "vectors", &sim_sentinel), -1);
  EXPECT_EQ(sim_sentinel, nullptr);
  auto* string_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_dump_info(client, nullptr, &string_sentinel), -1);
  EXPECT_EQ(string_sentinel, nullptr);

  nvecdclient_destroy(client);
}

TEST(NvecdClientCConfigTest, ZeroTimeoutAndBufferSizeUseTheSameDefaultsAsTheCppClient) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0) << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_cache_clear(client), 0) << nvecdclient_get_last_error(client);
  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
}

TEST(NvecdClientCFramingTest, CtxdelSendsTheCommand) {
  nvecd::testing::CannedResponseServer server({"OK CTXDEL\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)> client(nvecdclient_create(&config),
                                                                        nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_ctxdel(client.get(), "ctx-a"), 0) << nvecdclient_get_last_error(client.get());
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "CTXDEL ctx-a\r\n");
  nvecdclient_disconnect(client.get());
}

TEST(NvecdClientCFramingTest, CtxgetReadsTheStateBlock) {
  nvecd::testing::CannedResponseServer server(
      {"OK CTXGET 2\r\na 100 1700000000\r\nb 0 1700000005\r\nEND\r\n", "OK CTXGET 0\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)> client(nvecdclient_create(&config),
                                                                        nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdContextStates_C* states = nullptr;
  ASSERT_EQ(nvecdclient_ctxget(client.get(), "ctx-a", &states), 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(states, nullptr);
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
  nvecdclient_disconnect(client.get());
}

TEST(NvecdClientCFramingTest, RecTopItemdelRoundTripThroughTheCApi) {
  nvecd::testing::CannedResponseServer server({
      "OK ITEMDEL\r\n",
      "OK RESULTS 2\r\nitem-a 0.9\r\nitem-b 0.8\r\n# EXPLAIN 2\r\n"
      "item-a event_score=3.0\r\nitem-b vector_score=0.8\r\nEND\r\n",
      "OK RESULTS 1\r\npopular 12.5\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)> client(nvecdclient_create(&config),
                                                                        nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  EXPECT_EQ(nvecdclient_itemdel(client.get(), "obsolete-item"), 0) << nvecdclient_get_last_error(client.get());

  NvecdRecOptions_C rec_options = {};
  rec_options.search.filter = "category:books";
  rec_options.search.min_score = 0.125F;
  rec_options.search.has_min_score = 1;
  rec_options.search.adaptive = 0;
  rec_options.search.has_adaptive = 1;
  rec_options.search.exclude = "seen|blocked";
  rec_options.search.diversify = "category:2";
  rec_options.search.explain = 1;
  rec_options.seeds = 3;
  rec_options.has_seeds = 1;
  rec_options.exclude_seen = 0;
  rec_options.has_exclude_seen = 1;

  NvecdSimResponse_C* rec_raw = nullptr;
  const int rec_status = nvecdclient_rec(client.get(), "reader", 3, "fusion", &rec_options, &rec_raw);
  std::unique_ptr<NvecdSimResponse_C, decltype(&nvecdclient_free_sim_response)> rec_response(
      rec_raw, nvecdclient_free_sim_response);
  ASSERT_EQ(rec_status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(rec_response, nullptr);
  ASSERT_EQ(rec_response->count, 2U);
  EXPECT_STREQ(rec_response->mode, "fusion");
  EXPECT_STREQ(rec_response->results[0].id, "item-a");
  EXPECT_FLOAT_EQ(rec_response->results[0].score, 0.9F);
  EXPECT_STREQ(rec_response->results[1].id, "item-b");
  EXPECT_FLOAT_EQ(rec_response->results[1].score, 0.8F);
  ASSERT_NE(rec_response->explain, nullptr);
  EXPECT_STREQ(rec_response->explain[0], "item-a event_score=3.0");
  EXPECT_STREQ(rec_response->explain[1], "item-b vector_score=0.8");

  NvecdSearchOptions_C top_options = {};
  top_options.filter = "active:true";
  top_options.exclude = "hidden";
  top_options.diversify = "topic:1";

  NvecdSimResponse_C* top_raw = nullptr;
  const int top_status = nvecdclient_top(client.get(), 1, &top_options, &top_raw);
  std::unique_ptr<NvecdSimResponse_C, decltype(&nvecdclient_free_sim_response)> top_response(
      top_raw, nvecdclient_free_sim_response);
  ASSERT_EQ(top_status, 0) << nvecdclient_get_last_error(client.get());
  ASSERT_NE(top_response, nullptr);
  ASSERT_EQ(top_response->count, 1U);
  EXPECT_STREQ(top_response->mode, "popularity");
  EXPECT_STREQ(top_response->results[0].id, "popular");
  EXPECT_FLOAT_EQ(top_response->results[0].score, 12.5F);
  EXPECT_EQ(top_response->explain, nullptr);

  EXPECT_EQ(server.Commands(),
            (std::vector<std::string>{
                "ITEMDEL obsolete-item\r\n",
                "REC reader 3 mode=fusion adaptive=off filter=category:books min_score=0.125 "
                "max_seeds=3 exclude_seen=off exclude=seen|blocked diversify=category:2 explain=on\r\n",
                "TOP 1 filter=active:true exclude=hidden diversify=topic:1\r\n",
            }));
}

TEST(NvecdClientCFramingTest, ReadsTheExploreBlock) {
  nvecd::testing::CannedResponseServer server({
      "OK RESULTS 1\r\nitem-a 0.9\r\n# EXPLORE 2\r\ncold-a 0.6\r\ncold-b 0.25\r\nEND\r\n",
      "OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n",
      "OK RESULTS 1\r\nitem-a 0.9\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)> client(nvecdclient_create(&config),
                                                                        nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdRecOptions_C options = {};
  options.search.events_norm = "popularity";
  options.search.fusion = "rrf";
  options.seeds = 2;
  options.has_seeds = 1;
  options.explore = "0.5:3";

  NvecdSimResponse_C* raw = nullptr;
  int status = nvecdclient_rec(client.get(), "reader", 3, "fusion", &options, &raw);
  std::unique_ptr<NvecdSimResponse_C, decltype(&nvecdclient_free_sim_response)> response(raw,
                                                                                         nvecdclient_free_sim_response);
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
  status = nvecdclient_rec(client.get(), "nobody", 3, "fusion", &options, &raw);
  response.reset(raw);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(response->count, 0U);
  EXPECT_EQ(response->explored, nullptr);
  EXPECT_EQ(response->explored_count, 0U);

  // A zero-initialized struct, or empty strings, send nothing new.
  NvecdRecOptions_C empty = {};
  empty.search.events_norm = "";
  empty.explore = "";
  raw = nullptr;
  status = nvecdclient_rec(client.get(), "reader", 3, "fusion", &empty, &raw);
  response.reset(raw);
  ASSERT_EQ(status, 0) << nvecdclient_get_last_error(client.get());
  EXPECT_EQ(response->explored, nullptr);
  EXPECT_EQ(response->explored_count, 0U);

  EXPECT_EQ(server.Commands(),
            (std::vector<std::string>{
                "REC reader 3 mode=fusion max_seeds=2 explore=0.5:3 events_norm=popularity fusion_method=rrf\r\n",
                "REC nobody 3 mode=fusion max_seeds=2 explore=0.5:3 events_norm=popularity fusion_method=rrf\r\n",
                "REC reader 3 mode=fusion\r\n",
            }));
}

TEST(NvecdClientCFramingTest, SimvExForwardsAdaptive) {
  nvecd::testing::CannedResponseServer server({"ERROR SYNTAX Invalid SIMV option: adaptive=on\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  std::unique_ptr<NvecdClient_C, decltype(&nvecdclient_destroy)> client(nvecdclient_create(&config),
                                                                        nvecdclient_destroy);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client.get()), 0) << nvecdclient_get_last_error(client.get());

  NvecdSearchOptions_C options = {};
  options.adaptive = 1;
  options.has_adaptive = 1;
  const float vec[1] = {1.0F};

  NvecdSimResponse_C* raw = nullptr;
  const int status = nvecdclient_simv_ex(client.get(), vec, 1, 1, "vectors", &options, &raw);
  EXPECT_NE(status, 0);
  EXPECT_EQ(raw, nullptr);
  EXPECT_STREQ(nvecdclient_get_last_error(client.get()),
               "[Server error (7010)] SYNTAX Invalid SIMV option: adaptive=on");

  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"SIMV 1 adaptive=on 1\r\n"}));
}

TEST(NvecdClientCFramingTest, DumpInfoReturnsTheWholeBlockAndKeepsTheStreamAligned) {
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0) << nvecdclient_get_last_error(client);

  char* info = nullptr;
  ASSERT_EQ(nvecdclient_dump_info(client, "/tmp/snap.dmp", &info), 0) << nvecdclient_get_last_error(client);
  ASSERT_NE(info, nullptr);
  EXPECT_NE(std::string(info).find("stores: 3"), std::string::npos) << info;
  nvecdclient_free_string(info);

  EXPECT_EQ(nvecdclient_vecdel(client, "item"), 0) << nvecdclient_get_last_error(client);
  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
}

TEST(NvecdClientCFailureTest, EveryStoredErrorMessageCarriesAClientErrorCode) {
  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = 1;  // Never connected
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);

  const auto expect_client_code = [](const std::string& message) {
    const auto open = message.find('(');
    const auto close = message.find(')', open);
    ASSERT_NE(open, std::string::npos) << message;
    ASSERT_NE(close, std::string::npos) << message;
    const int code = std::stoi(message.substr(open + 1, close - open - 1));
    EXPECT_GE(code, 7000) << message;
    EXPECT_LT(code, 8000) << message;
  };

  // Null-argument rejection.
  EXPECT_EQ(nvecdclient_vecdel(client, nullptr), -1);
  expect_client_code(nvecdclient_get_last_error(client));
  // Transport failure.
  EXPECT_EQ(nvecdclient_connect(client), -1);
  expect_client_code(nvecdclient_get_last_error(client));

  nvecdclient_destroy(client);
}

TEST(NvecdClientCSnapshotTest, LoadAndVerifyReturnOwnedStringsAndLeaveOutputNullOnError) {
  nvecd::testing::CannedResponseServer server({"OK DUMP_LOADED /tmp/snap.dmp\r\n", "OK DUMP_VERIFIED /tmp/snap.dmp\r\n",
                                               "ERROR CORRUPT snapshot is corrupt\r\n",
                                               "ERROR CORRUPT snapshot is corrupt\r\n"});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  ASSERT_EQ(nvecdclient_connect(client), 0) << nvecdclient_get_last_error(client);

  char* loaded = nullptr;
  ASSERT_EQ(nvecdclient_load(client, "/tmp/snap.dmp", &loaded), 0) << nvecdclient_get_last_error(client);
  ASSERT_NE(loaded, nullptr);
  EXPECT_STREQ(loaded, "/tmp/snap.dmp");
  nvecdclient_free_string(loaded);

  char* verified = nullptr;
  ASSERT_EQ(nvecdclient_verify(client, "/tmp/snap.dmp", &verified), 0) << nvecdclient_get_last_error(client);
  ASSERT_NE(verified, nullptr);
  EXPECT_NE(std::string(verified).find("DUMP_VERIFIED"), std::string::npos) << verified;
  nvecdclient_free_string(verified);

  auto* load_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_load(client, "/tmp/bad.dmp", &load_sentinel), -1);
  EXPECT_EQ(load_sentinel, nullptr);
  EXPECT_NE(std::string(nvecdclient_get_last_error(client)).find("snapshot is corrupt"), std::string::npos);

  auto* verify_sentinel = reinterpret_cast<char*>(std::uintptr_t{1});
  EXPECT_EQ(nvecdclient_verify(client, "/tmp/bad.dmp", &verify_sentinel), -1);
  EXPECT_EQ(verify_sentinel, nullptr);
  EXPECT_NE(std::string(nvecdclient_get_last_error(client)).find("snapshot is corrupt"), std::string::npos);

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
}

TEST(NvecdClientCReadOnlyRetryTest, SetterEnablesTheRetryAndRejectsANullHandle) {
  EXPECT_EQ(nvecdclient_set_readonly_retry_ms(nullptr, 1000), -1);

  using Session = nvecd::testing::CannedResponseServer::Session;
  nvecd::testing::CannedResponseServer server(std::vector<Session>{
      Session{{"ERROR READONLY Replica; writes go to the primary\r\n"}, true}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClientConfig_C config = {};
  config.host = "127.0.0.1";
  config.port = server.Port();
  NvecdClient_C* client = nvecdclient_create(&config);
  ASSERT_NE(client, nullptr);
  EXPECT_EQ(nvecdclient_set_readonly_retry_ms(client, 5000), 0);
  ASSERT_EQ(nvecdclient_connect(client), 0) << nvecdclient_get_last_error(client);
  EXPECT_EQ(nvecdclient_vecdel(client, "item1"), 0) << nvecdclient_get_last_error(client);
  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);

  EXPECT_EQ(server.Accepted(), 2U);
}
