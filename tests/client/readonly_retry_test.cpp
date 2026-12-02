/**
 * @file readonly_retry_test.cpp
 * @brief The client's retry of writes refused by a role change, against scripted peers
 */

#include <gtest/gtest.h>

#include <chrono>
#include <regex>
#include <string>
#include <vector>

#include "canned_response_server.h"
#include "client/nvecdclient.h"

using nvecd::client::ClientConfig;
using nvecd::client::NvecdClient;
using nvecd::testing::CannedResponseServer;
using nvecd::utils::ErrorCode;
using Session = CannedResponseServer::Session;

namespace {

constexpr const char* kReplicaRefusal = "ERROR READONLY Replica; writes go to the primary\r\n";
constexpr const char* kRoleChangeRefusal = "ERROR READONLY Role change in progress\r\n";
constexpr int kWriteScore = 10;
constexpr const char* kWriteLine = "EVENT ctx1 ADD item1 10\r\n";
constexpr const char* kAuthLine = "AUTH secret\r\n";
constexpr const char* kDebugLine = "DEBUG ON\r\n";
constexpr uint32_t kGenerousRetryMs = 5000;

ClientConfig ConfigFor(const CannedResponseServer& server, uint32_t retry_ms, const std::string& unix_path = {}) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.unix_socket_path = unix_path;
  config.readonly_retry_ms = retry_ms;
  return config;
}

auto Write(const NvecdClient& client) {
  return client.Event("ctx1", "ADD", "item1", kWriteScore);
}

// One refused write, retried with the session restored before the resend.
void ExpectResentOnARestoredSession(bool replica_refusal, bool authenticated, bool debug, bool unix_socket) {
  std::vector<std::string> first;
  std::vector<std::string> second;
  std::vector<std::string> expected_commands;
  for (int connection = 0; connection < 2; ++connection) {
    auto& replies = connection == 0 ? first : second;
    if (authenticated) {
      replies.emplace_back("OK AUTH\r\n");
      expected_commands.emplace_back(kAuthLine);
    }
    if (debug) {
      replies.emplace_back("OK DEBUG_ON\r\n");
      expected_commands.emplace_back(kDebugLine);
    }
    expected_commands.emplace_back(kWriteLine);
  }
  first.emplace_back(replica_refusal ? kReplicaRefusal : kRoleChangeRefusal);
  second.emplace_back("OK\r\n");

  // The server closes after a replica refusal; after a role-change refusal the client closes.
  const std::string path = unix_socket ? CannedResponseServer::UniqueUnixSocketPath() : std::string();
  CannedResponseServer server({Session{first, replica_refusal}, Session{second, false}},
                              std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(server.Listening());

  NvecdClient client(ConfigFor(server, kGenerousRetryMs, path));
  ASSERT_TRUE(client.Connect().has_value());
  if (authenticated) {
    ASSERT_TRUE(client.Auth("secret").has_value());
  }
  if (debug) {
    ASSERT_TRUE(client.EnableDebug().has_value());
  }

  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  EXPECT_TRUE(client.IsConnected());
  client.Disconnect();

  EXPECT_EQ(server.Accepted(), 2U);
  EXPECT_EQ(server.Commands(), expected_commands);
}

}  // namespace

// Every combination of refusal kind, stored password, DEBUG and transport (16 cases).
TEST(ReadOnlyRetryTest, RefusedWriteIsResentOnARestoredSession) {
  for (const bool replica_refusal : {false, true}) {
    for (const bool authenticated : {false, true}) {
      for (const bool debug : {false, true}) {
        for (const bool unix_socket : {false, true}) {
          SCOPED_TRACE(::testing::Message() << "replica_refusal=" << replica_refusal << " authenticated="
                                            << authenticated << " debug=" << debug << " unix=" << unix_socket);
          ExpectResentOnARestoredSession(replica_refusal, authenticated, debug, unix_socket);
        }
      }
    }
  }
}

TEST(ReadOnlyRetryTest, DisabledByDefaultReturnsTheRefusal) {
  CannedResponseServer server({Session{{kRoleChangeRefusal}, false}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, 0));
  ASSERT_TRUE(client.Connect().has_value());
  const auto written = Write(client);
  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().code(), ErrorCode::kClientServerError);
  EXPECT_NE(written.error().message().find("READONLY Role change"), std::string::npos);
  EXPECT_TRUE(client.IsConnected());
  client.Disconnect();

  EXPECT_EQ(server.Accepted(), 1U);
}

TEST(ReadOnlyRetryTest, ASnapshotInProgressRefusalIsRetried) {
  constexpr const char* kSnapshotRefusal = "ERROR READONLY Snapshot in progress\r\n";
  CannedResponseServer server({Session{{kSnapshotRefusal}, false}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  client.Disconnect();

  EXPECT_EQ(server.Accepted(), 2U);
  const std::vector<std::string> expected = {kWriteLine, kWriteLine};
  EXPECT_EQ(server.Commands(), expected);
}

TEST(ReadOnlyRetryTest, RefusalsThatDoNotClearByWaitingAreReturnedAtOnce) {
  for (const char* refusal :
       {"ERROR PERSISTENCE Writes are refused until restart\r\n", "ERROR LOADING Snapshot load in progress\r\n"}) {
    CannedResponseServer server({Session{{refusal}, false}, Session{{"OK\r\n"}, false}});
    ASSERT_GT(server.Port(), 0);

    NvecdClient client(ConfigFor(server, kGenerousRetryMs));
    ASSERT_TRUE(client.Connect().has_value());
    const auto written = Write(client);
    ASSERT_FALSE(written.has_value()) << refusal;
    EXPECT_EQ(written.error().code(), ErrorCode::kClientServerError) << refusal;
    client.Disconnect();

    EXPECT_EQ(server.Accepted(), 1U) << refusal;
  }
}

TEST(ReadOnlyRetryTest, DeadlineReturnsClientReadOnlyAndLeavesTheClientDisconnected) {
  // Attempts at 0, 50, 150, 350 ms, then the 400 ms backoff is clipped to the deadline for a fifth.
  constexpr uint32_t kRetryMs = 400;
  constexpr size_t kMoreSessionsThanAttempts = 8;
  std::vector<Session> sessions(kMoreSessionsThanAttempts, Session{{kReplicaRefusal}, true});
  CannedResponseServer server(sessions);
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  const auto started = std::chrono::steady_clock::now();
  const auto written = Write(client);
  const auto elapsed = std::chrono::steady_clock::now() - started;

  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().code(), ErrorCode::kClientReadOnly);
  const std::string message = written.error().message();
  EXPECT_NE(message.find("READONLY Replica; writes go to the primary"), std::string::npos) << message;
  const std::regex deadline_message(R"(^Still refused at the read-only retry deadline: .* \(retried for [0-9]+ ms\)$)");
  EXPECT_TRUE(std::regex_search(message, deadline_message)) << message;
  EXPECT_FALSE(client.IsConnected());
  EXPECT_GE(elapsed, std::chrono::milliseconds(kRetryMs));
  EXPECT_EQ(server.Accepted(), 5U);
}

TEST(ReadOnlyRetryTest, ARejectedReauthIsReturnedWithoutRetrying) {
  CannedResponseServer server({Session{{"OK AUTH\r\n", kReplicaRefusal}, true},
                               Session{{"ERROR WRONGPASS Invalid password\r\n"}, false},
                               Session{{"OK AUTH\r\n", "OK\r\n"}}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  ASSERT_TRUE(client.Auth("secret").has_value());
  const auto written = Write(client);

  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().code(), ErrorCode::kClientServerError);
  EXPECT_NE(written.error().message().find("Invalid password"), std::string::npos);
  EXPECT_FALSE(client.IsConnected());
  EXPECT_EQ(server.Accepted(), 2U);
}

TEST(ReadOnlyRetryTest, AReauthLostInTransitIsRetriedLikeAFailedReconnect) {
  CannedResponseServer server({Session{{"OK AUTH\r\n", kReplicaRefusal}, true}, Session{{""}, true},
                               Session{{"OK AUTH\r\n", "OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  ASSERT_TRUE(client.Auth("secret").has_value());
  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  client.Disconnect();

  const std::vector<std::string> expected = {kAuthLine, kWriteLine, kAuthLine, kAuthLine, kWriteLine};
  EXPECT_EQ(server.Commands(), expected);
}

TEST(ReadOnlyRetryTest, AFailedDebugRestoreIsRetriedLikeAFailedReconnect) {
  CannedResponseServer server({Session{{"OK DEBUG_ON\r\n", kRoleChangeRefusal}, false},
                               Session{{"ERROR SYNTAX Unknown command\r\n"}, false},
                               Session{{"OK DEBUG_ON\r\n", "OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  ASSERT_TRUE(client.EnableDebug().has_value());
  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  client.Disconnect();

  const std::vector<std::string> expected = {kDebugLine, kWriteLine, kDebugLine, kDebugLine, kWriteLine};
  EXPECT_EQ(server.Commands(), expected);
}

TEST(ReadOnlyRetryTest, ATransportFailureAfterTheResendIsNotRetried) {
  CannedResponseServer server({Session{{kReplicaRefusal}, true}, Session{{""}, true}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  const auto written = Write(client);

  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().code(), ErrorCode::kClientConnectionClosed);
  EXPECT_EQ(server.Accepted(), 2U);
}

TEST(ReadOnlyRetryTest, TheSetterTakesEffectFromTheNextCommand) {
  CannedResponseServer server({Session{{kRoleChangeRefusal}, false}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, 0));
  ASSERT_TRUE(client.Connect().has_value());
  const auto refused = Write(client);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), ErrorCode::kClientServerError);

  client.SetReadOnlyRetryMs(kGenerousRetryMs);
  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  client.Disconnect();

  EXPECT_EQ(server.Accepted(), 2U);
}

TEST(ReadOnlyRetryTest, ConnectAndDisconnectForgetThePassword) {
  CannedResponseServer server(
      {Session{{"OK AUTH\r\n"}, false}, Session{{kReplicaRefusal}, true}, Session{{"OK\r\n"}, false}});
  ASSERT_GT(server.Port(), 0);

  NvecdClient client(ConfigFor(server, kGenerousRetryMs));
  ASSERT_TRUE(client.Connect().has_value());
  ASSERT_TRUE(client.Auth("secret").has_value());
  client.Disconnect();
  ASSERT_TRUE(client.Connect().has_value());
  const auto written = Write(client);
  EXPECT_TRUE(written.has_value()) << written.error().message();
  client.Disconnect();

  const std::vector<std::string> expected = {kAuthLine, kWriteLine, kWriteLine};
  EXPECT_EQ(server.Commands(), expected);
}

TEST(ReadOnlyRetryTest, AMovedFromClientIgnoresTheSetter) {
  NvecdClient client{ClientConfig{}};
  NvecdClient moved(std::move(client));
  client.SetReadOnlyRetryMs(kGenerousRetryMs);  // NOLINT(bugprone-use-after-move) - the moved-from contract
  EXPECT_FALSE(client.IsConnected());           // NOLINT(bugprone-use-after-move)
}
