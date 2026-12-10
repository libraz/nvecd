/**
 * @file replication_handler_test.cpp
 * @brief Tests of the REPLICATION command handlers on the TCP and HTTP surfaces
 */

#include "server/handlers/replication_handler.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "server/error_reply.h"
#include "utils/error_class.h"

namespace {

using namespace nvecd;
using namespace nvecd::server;
using namespace nvecd::server::handlers;
using replication::ControlError;
using replication::ControlResult;

/// Control that records its calls and answers with a preset result.
class FakeControl : public replication::Control {
 public:
  replication::ReplicationStatus GetStatus() const override {
    ++status_calls;
    return status;
  }

  ControlResult Follow(const std::string& host, uint16_t port, bool discard) override {
    calls.push_back("follow " + host + " " + std::to_string(port) + (discard ? " discard" : ""));
    return result;
  }

  ControlResult Promote(bool force) override {
    calls.push_back(force ? "promote force" : "promote");
    return result;
  }

  ControlResult Handover(const std::string& host, uint16_t port, uint32_t timeout_ms) override {
    calls.push_back("handover " + host + " " + std::to_string(port) + " " + std::to_string(timeout_ms));
    return result;
  }

  utils::Expected<void, utils::Error> OnDatasetReplaced() override { return {}; }

  replication::ReplicationStatus status;
  ControlResult result;
  std::vector<std::string> calls;
  mutable int status_calls = 0;
};

class ReplicationHandlerTest : public ::testing::Test {
 protected:
  /// Context with @p control installed; nullptr leaves replication disabled.
  void Install(replication::Control* control) { ctx_.replication = control; }

  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  HandlerContext ctx_{nullptr, nullptr, nullptr,  nullptr,    nullptr, nullptr, nullptr,
                      stats_,  nullptr, loading_, read_only_, "",      "",      ""};
  FakeControl control_;
};

ControlResult Failure(ControlError error, const std::string& detail) {
  ControlResult result;
  result.error = error;
  result.detail = detail;
  return result;
}

TEST_F(ReplicationHandlerTest, PortEdgeRows) {
  struct Case {
    const char* port;
    bool valid;
  };
  const Case cases[] = {
      {"0", false},      {"1", true},     {"65535", true},       {"65536", false},      {"-0", false},
      {"-1", false},     {"+1", false},   {"2147483648", false}, {"4294967296", false}, {"18446744073709551616", false},
      {"8080.5", false}, {"true", false}, {"", false},           {"0x50", false},       {" 80", false},
  };
  Install(&control_);
  for (const auto& test_case : cases) {
    SCOPED_TRACE(std::string("port=") + test_case.port);
    control_.calls.clear();
    auto parsed = ParseReplicationPort(test_case.port);
    EXPECT_EQ(parsed.has_value(), test_case.valid);
    auto follow = HandleReplicationFollow(ctx_, "db1", test_case.port, false);
    auto handover = HandleReplicationHandover(ctx_, "db1", test_case.port, "1000");
    if (test_case.valid) {
      EXPECT_TRUE(follow.has_value());
      EXPECT_TRUE(handover.has_value());
      EXPECT_EQ(control_.calls.size(), 2U);
    } else {
      ASSERT_FALSE(follow.has_value());
      const std::string message = std::string("Invalid port: ") + test_case.port + " (must be 1 to 65535)";
      EXPECT_EQ(follow.error().message(), message);
      ASSERT_FALSE(handover.has_value());
      EXPECT_EQ(handover.error().message(), message);
      EXPECT_TRUE(control_.calls.empty());
    }
  }
}

TEST_F(ReplicationHandlerTest, TimeoutEdgeRows) {
  struct Case {
    const char* timeout_ms;
    bool valid;
  };
  const Case cases[] = {
      {"0", false},      {"1", true},           {"600000", true},
      {"600001", false}, {"-1", false},         {"", false},
      {"1.5", false},    {"4294967297", false}, {"18446744073709551616", false},
  };
  Install(&control_);
  for (const auto& test_case : cases) {
    SCOPED_TRACE(std::string("timeout_ms=") + test_case.timeout_ms);
    control_.calls.clear();
    EXPECT_EQ(ParseReplicationTimeout(test_case.timeout_ms).has_value(), test_case.valid);
    auto handover = HandleReplicationHandover(ctx_, "db1", "7000", test_case.timeout_ms);
    if (test_case.valid) {
      EXPECT_TRUE(handover.has_value());
      ASSERT_EQ(control_.calls.size(), 1U);
      EXPECT_EQ(control_.calls[0], std::string("handover db1 7000 ") + test_case.timeout_ms);
    } else {
      ASSERT_FALSE(handover.has_value());
      EXPECT_EQ(handover.error().message(),
                std::string("Invalid timeout_ms: ") + test_case.timeout_ms + " (must be 1 to 600000)");
      EXPECT_TRUE(control_.calls.empty());
    }
  }
}

TEST_F(ReplicationHandlerTest, HostEdgeRows) {
  struct Case {
    std::string host;
    bool valid;
  };
  const Case cases[] = {
      {"", false},
      {"a", true},
      {std::string(kMaxReplicationHostBytes, 'a'), true},
      {std::string(kMaxReplicationHostBytes + 1, 'a'), false},
      {"h\xC3\xA9te", false},
      {"a b", false},
      {"a\x7F", false},
      {"a\tb", false},
      {"[::1]", true},
  };
  Install(&control_);
  for (const auto& test_case : cases) {
    SCOPED_TRACE("host length " + std::to_string(test_case.host.size()));
    control_.calls.clear();
    EXPECT_EQ(ValidateReplicationHost(test_case.host).has_value(), test_case.valid);
    auto follow = HandleReplicationFollow(ctx_, test_case.host, "7000", false);
    auto handover = HandleReplicationHandover(ctx_, test_case.host, "7000", "1000");
    if (test_case.valid) {
      EXPECT_TRUE(follow.has_value());
      EXPECT_TRUE(handover.has_value());
    } else {
      ASSERT_FALSE(follow.has_value());
      const std::string message = "Invalid host: " + test_case.host + " (must be 1 to 255 printable ASCII bytes)";
      EXPECT_EQ(follow.error().message(), message);
      ASSERT_FALSE(handover.has_value());
      EXPECT_EQ(handover.error().message(), message);
      EXPECT_TRUE(control_.calls.empty());
    }
  }
}

TEST_F(ReplicationHandlerTest, NullControlReportsStatusAndRefusesRoleChangesOnEverySurface) {
  Install(nullptr);
  const std::string expected = "replication is not enabled";

  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_EQ(status->rfind("OK REPLICATION_STATUS\n\n# Replication\nrole: primary\n", 0), 0U) << *status;
  EXPECT_NE(status->find("replication_link_state: none\n"), std::string::npos) << *status;
  auto follow = HandleReplicationFollow(ctx_, "db1", "7000", true);
  ASSERT_FALSE(follow.has_value());
  EXPECT_EQ(follow.error().message(), expected);
  auto promote = HandleReplicationPromote(ctx_, false);
  ASSERT_FALSE(promote.has_value());
  EXPECT_EQ(promote.error().message(), expected);
  auto handover = HandleReplicationHandover(ctx_, "db1", "7000", "1000");
  ASSERT_FALSE(handover.has_value());
  EXPECT_EQ(handover.error().message(), expected);

  const auto http_status = HandleReplicationStatusHttp(ctx_);
  EXPECT_EQ(http_status.status, 200);
  EXPECT_EQ(http_status.body.value("role", ""), "primary");
  EXPECT_EQ(http_status.body.value("replication_link_state", ""), "none");

  const ReplicationHttpReply replies[] = {
      HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":7000})"),
      HandleReplicationPromoteHttp(ctx_, ""),
      HandleReplicationHandoverHttp(ctx_, R"({"host":"db1","port":7000,"timeout_ms":1000})"),
  };
  for (const auto& reply : replies) {
    SCOPED_TRACE(reply.body.dump());
    EXPECT_EQ(reply.status, 409);
    EXPECT_EQ(reply.body.value("error", ""), expected);
    EXPECT_EQ(reply.body.value("code", ""), "CONFLICT");
  }
}

TEST_F(ReplicationHandlerTest, ArgumentsAreCheckedBeforeTheEnabledCheck) {
  Install(nullptr);
  EXPECT_EQ(HandleReplicationFollow(ctx_, "db1", "0", false).error().message(), "Invalid port: 0 (must be 1 to 65535)");
  EXPECT_EQ(HandleReplicationFollow(ctx_, "db1", "0", false).error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(HandleReplicationHandover(ctx_, "", "7000", "1000").error().message(),
            "Invalid host:  (must be 1 to 255 printable ASCII bytes)");
  EXPECT_EQ(HandleReplicationHandover(ctx_, "db1", "7000", "0").error().message(),
            "Invalid timeout_ms: 0 (must be 1 to 600000)");
  const auto reply = HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":0})");
  EXPECT_EQ(reply.status, 400);
  EXPECT_EQ(reply.body.value("error", ""), "Invalid port: 0 (must be 1 to 65535)");
  EXPECT_EQ(reply.body.value("code", ""), "ARG");
}

TEST_F(ReplicationHandlerTest, EveryControlErrorMapsToItsTextAndStatus) {
  struct Case {
    ControlError error;
    const char* detail;
    const char* message;
    int http_status;
  };
  const Case cases[] = {
      {ControlError::kNotEnabled, "", "replication is not enabled", 409},
      {ControlError::kBusy, "", "Role change in progress", 409},
      {ControlError::kInvalidState, "not primary", "not primary", 409},
      {ControlError::kCannotConnect, "db1:7000", "cannot connect: db1:7000", 502},
      {ControlError::kRefused, "config mismatch", "follow refused: config mismatch", 409},
      {ControlError::kSelf, "", "cannot follow self", 400},
      {ControlError::kTimeout, "", "handover timed out; still primary", 504},
      {ControlError::kRejected, "lagging", "handover rejected: lagging; still primary", 409},
      {ControlError::kUnresolved, "", "handover unresolved; this node is now a replica", 504},
      {ControlError::kShuttingDown, "", "Server is shutting down", 503},
  };
  // Class of each refusal: a caller mistake, a state conflict, or a failure of the peer or the link.
  const auto expected_code = [](ControlError error) {
    switch (error) {
      case ControlError::kSelf:
        return utils::ErrorCode::kInvalidArgument;
      case ControlError::kShuttingDown:
        return utils::ErrorCode::kServerShuttingDown;
      case ControlError::kCannotConnect:
      case ControlError::kTimeout:
      case ControlError::kUnresolved:
        return utils::ErrorCode::kInternalError;
      default:
        return utils::ErrorCode::kReplicationRoleConflict;
    }
  };
  Install(&control_);
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.message);
    const utils::ErrorCode code = expected_code(test_case.error);
    const std::string token = utils::ErrorClassToken(utils::ClassifyErrorCode(code));
    control_.result = Failure(test_case.error, test_case.detail);
    EXPECT_EQ(ControlErrorMessage(control_.result), test_case.message);
    EXPECT_EQ(ControlErrorHttpStatus(test_case.error), test_case.http_status);

    auto follow = HandleReplicationFollow(ctx_, "db1", "7000", false);
    ASSERT_FALSE(follow.has_value());
    EXPECT_EQ(follow.error().message(), test_case.message);
    EXPECT_EQ(follow.error().code(), code);
    auto promote = HandleReplicationPromote(ctx_, true);
    ASSERT_FALSE(promote.has_value());
    EXPECT_EQ(promote.error().message(), test_case.message);
    EXPECT_EQ(promote.error().code(), code);
    auto handover = HandleReplicationHandover(ctx_, "db1", "7000", "1000");
    ASSERT_FALSE(handover.has_value());
    EXPECT_EQ(handover.error().message(), test_case.message);
    EXPECT_EQ(handover.error().code(), code);

    const ReplicationHttpReply replies[] = {
        HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":7000})"),
        HandleReplicationPromoteHttp(ctx_, R"({"force":true})"),
        HandleReplicationHandoverHttp(ctx_, R"({"host":"db1","port":7000,"timeout_ms":1000})"),
    };
    for (const auto& reply : replies) {
      EXPECT_EQ(reply.status, test_case.http_status);
      EXPECT_EQ(reply.body.value("error", ""), test_case.message);
      EXPECT_EQ(reply.body.value("code", ""), token);
    }
  }
}

TEST_F(ReplicationHandlerTest, ShuttingDownIsShutdownWhileACollisionStaysConflict) {
  Install(&control_);

  control_.result = Failure(ControlError::kShuttingDown, "");
  auto tcp = HandleReplicationPromote(ctx_, false);
  ASSERT_FALSE(tcp.has_value());
  EXPECT_EQ(tcp.error().code(), utils::ErrorCode::kServerShuttingDown);
  EXPECT_EQ(FormatErrorReply(tcp.error()), "ERROR SHUTDOWN Server is shutting down\r\n");
  const auto http = HandleReplicationPromoteHttp(ctx_, "{}");
  EXPECT_EQ(http.status, 503);
  EXPECT_EQ(http.body.value("code", ""), "SHUTDOWN");
  EXPECT_EQ(http.body.value("error", ""), "Server is shutting down");

  control_.result = Failure(ControlError::kBusy, "");
  auto busy = HandleReplicationPromote(ctx_, false);
  ASSERT_FALSE(busy.has_value());
  EXPECT_EQ(busy.error().code(), utils::ErrorCode::kReplicationRoleConflict);
  EXPECT_EQ(FormatErrorReply(busy.error()), "ERROR CONFLICT Role change in progress\r\n");
  EXPECT_EQ(HandleReplicationPromoteHttp(ctx_, "{}").status, 409);

  control_.result = Failure(ControlError::kInvalidState, "cannot change role: snapshot in progress");
  EXPECT_EQ(FormatErrorReply(HandleReplicationPromote(ctx_, false).error()),
            "ERROR CONFLICT cannot change role: snapshot in progress\r\n");
}

TEST_F(ReplicationHandlerTest, TcpSuccessShapes) {
  Install(&control_);

  control_.result = ControlResult{};
  control_.result.detail = "incremental";
  auto follow = HandleReplicationFollow(ctx_, "db1.local", "7000", true);
  ASSERT_TRUE(follow.has_value()) << follow.error().message();
  EXPECT_EQ(*follow, "OK REPLICATION_FOLLOWING source=db1.local:7000 sync=incremental\r\n");

  control_.result = ControlResult{};
  control_.result.detail = "0123456789abcdef0123456789abcdef";
  control_.result.sequence = 42;
  auto promote = HandleReplicationPromote(ctx_, false);
  ASSERT_TRUE(promote.has_value()) << promote.error().message();
  EXPECT_EQ(*promote,
            "OK REPLICATION_PROMOTED replication_history_id=0123456789abcdef0123456789abcdef first_sequence=42\r\n");

  control_.result = ControlResult{};
  control_.result.sequence = 99;
  auto handover = HandleReplicationHandover(ctx_, "db2", "7001", "5000");
  ASSERT_TRUE(handover.has_value()) << handover.error().message();
  EXPECT_EQ(*handover, "OK REPLICATION_HANDED_OVER final_sequence=99 primary=db2:7001 follow_blocked=false\r\n");

  control_.result.follow_version_blocked = true;
  auto blocked = HandleReplicationHandover(ctx_, "db2", "7001", "5000");
  ASSERT_TRUE(blocked.has_value()) << blocked.error().message();
  EXPECT_EQ(*blocked, "OK REPLICATION_HANDED_OVER final_sequence=99 primary=db2:7001 follow_blocked=true\r\n");

  const std::vector<std::string> expected_calls = {"follow db1.local 7000 discard", "promote", "handover db2 7001 5000",
                                                   "handover db2 7001 5000"};
  EXPECT_EQ(control_.calls, expected_calls);
}

TEST_F(ReplicationHandlerTest, TcpStatusIsFramedLikeInfo) {
  Install(&control_);
  control_.status.role = "replica";
  control_.status.wal_sequence = 12;
  control_.status.replication_source = "db1:7000";
  control_.status.replication_records_skipped = 3;
  control_.status.replication_full_syncs = 2;
  control_.status.replication_connections_refused_limit = 4;
  control_.status.replication_connections_refused_acl = 5;
  control_.status.replication_handshakes_refused = 6;

  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_EQ(status->rfind("OK REPLICATION_STATUS\n\n# Replication\n", 0), 0U);
  EXPECT_NE(status->find("role: replica\n"), std::string::npos);
  EXPECT_NE(status->find("wal_sequence: 12\n"), std::string::npos);
  EXPECT_NE(status->find("replication_source: db1:7000\n"), std::string::npos);
  EXPECT_NE(status->find("replication_records_skipped: 3\nreplication_full_syncs: 2\n"
                         "replication_connections_refused_limit: 4\nreplication_connections_refused_acl: 5\n"
                         "replication_handshakes_refused: 6\n"),
            std::string::npos);
  EXPECT_EQ(status->substr(status->size() - 5), "END\r\n");
  EXPECT_EQ(control_.status_calls, 1);
  EXPECT_EQ(HandleReplicationStatusHttp(ctx_).body["replication_full_syncs"], 2);
}

TEST_F(ReplicationHandlerTest, ReplicaLinesFollowTheScalarKeysInSessionOrder) {
  Install(&control_);
  control_.status.role = "primary";
  control_.status.replicas = {{"10.0.0.2:7001", "streaming", 40, 2, 15}, {"10.0.0.3:7002", "syncing", 0, 42, 900}};

  const std::string section = FormatReplicationSection(control_.status);
  const std::string lines =
      "replication_last_handover_result: \n"
      "replica0: addr=10.0.0.2:7001,state=streaming,acked_sequence=40,lag_records=2,lag_ms=15\n"
      "replica1: addr=10.0.0.3:7002,state=syncing,acked_sequence=0,lag_records=42,lag_ms=900\n";
  ASSERT_GE(section.size(), lines.size());
  EXPECT_EQ(section.substr(section.size() - lines.size()), lines);

  auto status = HandleReplicationStatus(ctx_);
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_EQ(*status, "OK REPLICATION_STATUS\n\n" + section + "END\r\n");

  const auto http = HandleReplicationStatusHttp(ctx_);
  EXPECT_EQ(http.status, 200);
  const nlohmann::json expected = nlohmann::json::array({
      {{"addr", "10.0.0.2:7001"}, {"state", "streaming"}, {"acked_sequence", 40}, {"lag_records", 2}, {"lag_ms", 15}},
      {{"addr", "10.0.0.3:7002"}, {"state", "syncing"}, {"acked_sequence", 0}, {"lag_records", 42}, {"lag_ms", 900}},
  });
  EXPECT_EQ(http.body["replicas"], expected);
  ASSERT_TRUE(http.body["replicas"][0]["acked_sequence"].is_number_unsigned());
}

TEST_F(ReplicationHandlerTest, NoReplicasPrintsNoLinesAndAnEmptyArray) {
  Install(&control_);
  control_.status.role = "replica";

  const std::string section = FormatReplicationSection(control_.status);
  EXPECT_EQ(section.find("replica0: "), std::string::npos);
  EXPECT_EQ(section.substr(section.size() - 35), "replication_last_handover_result: \n");

  const auto http = HandleReplicationStatusHttp(ctx_);
  ASSERT_TRUE(http.body.contains("replicas"));
  EXPECT_EQ(http.body["replicas"], nlohmann::json::array());
}

TEST_F(ReplicationHandlerTest, HttpSuccessShapes) {
  Install(&control_);
  control_.status.role = "primary";
  control_.status.wal_durable_sequence = 7;

  const auto status = HandleReplicationStatusHttp(ctx_);
  EXPECT_EQ(status.status, 200);
  EXPECT_EQ(status.body.value("role", ""), "primary");
  ASSERT_TRUE(status.body["wal_durable_sequence"].is_number_unsigned());
  EXPECT_EQ(status.body["wal_durable_sequence"].get<uint64_t>(), 7U);

  control_.result = ControlResult{};
  control_.result.detail = "full";
  const auto follow = HandleReplicationFollowHttp(ctx_, R"({"host":"db1","port":7000,"discard":true})");
  EXPECT_EQ(follow.status, 200);
  EXPECT_EQ(follow.body,
            (nlohmann::json{{"status", "ok"}, {"source", {{"host", "db1"}, {"port", 7000}}}, {"sync", "full"}}));

  control_.result = ControlResult{};
  control_.result.detail = "ffffffffffffffffffffffffffffffff";
  control_.result.sequence = 5;
  const auto promote = HandleReplicationPromoteHttp(ctx_, "");
  EXPECT_EQ(promote.status, 200);
  EXPECT_EQ(promote.body, (nlohmann::json{{"status", "ok"},
                                          {"replication_history_id", "ffffffffffffffffffffffffffffffff"},
                                          {"first_sequence", 5}}));

  control_.result = ControlResult{};
  control_.result.sequence = 8;
  const auto handover = HandleReplicationHandoverHttp(ctx_, R"({"host":"db2","port":7001,"timeout_ms":600000})");
  EXPECT_EQ(handover.status, 200);
  EXPECT_EQ(handover.body, (nlohmann::json{{"status", "ok"},
                                           {"final_sequence", 8},
                                           {"primary", {{"host", "db2"}, {"port", 7001}}},
                                           {"follow_blocked", false}}));

  control_.result.follow_version_blocked = true;
  const auto blocked = HandleReplicationHandoverHttp(ctx_, R"({"host":"db2","port":7001,"timeout_ms":1})");
  EXPECT_EQ(blocked.body["follow_blocked"], true);

  const std::vector<std::string> expected_calls = {"follow db1 7000 discard", "promote", "handover db2 7001 600000",
                                                   "handover db2 7001 1"};
  EXPECT_EQ(control_.calls, expected_calls);
}

TEST_F(ReplicationHandlerTest, HttpPromoteAcceptsForce) {
  Install(&control_);
  EXPECT_EQ(HandleReplicationPromoteHttp(ctx_, R"({"force":true})").status, 200);
  EXPECT_EQ(HandleReplicationPromoteHttp(ctx_, "{}").status, 200);
  const std::vector<std::string> expected_calls = {"promote force", "promote"};
  EXPECT_EQ(control_.calls, expected_calls);
}

TEST_F(ReplicationHandlerTest, HttpBodyErrorsAreBadRequests) {
  struct Case {
    const char* route;
    const char* body;
    const char* message;
  };
  const Case cases[] = {
      {"follow", R"({"port":7000})", "Missing field: host"},
      {"follow", R"({"host":"db1"})", "Missing field: port"},
      {"follow", R"({"host":"db1","port":"7000"})", R"(Invalid port: "7000" (must be 1 to 65535))"},
      {"follow", R"({"host":"db1","port":7000.5})", "Invalid port: 7000.5 (must be 1 to 65535)"},
      {"follow", R"({"host":"db1","port":-1})", "Invalid port: -1 (must be 1 to 65535)"},
      {"follow", R"({"host":"db1","port":true})", "Invalid port: true (must be 1 to 65535)"},
      {"follow", R"({"host":"db1","port":65536})", "Invalid port: 65536 (must be 1 to 65535)"},
      {"follow", R"({"host":"","port":7000})", "Invalid host:  (must be 1 to 255 printable ASCII bytes)"},
      {"follow", R"({"host":"db1","port":7000,"discard":1})", "Field 'discard' must be a boolean"},
      {"follow", R"({"host":"db1","port":7000,"password":"x"})", "Unknown field: password"},
      {"promote", R"({"force":"yes"})", "Field 'force' must be a boolean"},
      {"promote", R"({"discard":true})", "Unknown field: discard"},
      {"handover", R"({"host":"db1","port":7000})", "Missing field: timeout_ms"},
      {"handover", R"({"host":"db1","port":7000,"timeout_ms":"5000"})",
       R"(Invalid timeout_ms: "5000" (must be 1 to 600000))"},
      {"handover", R"({"host":"db1","port":7000,"timeout_ms":600001})",
       "Invalid timeout_ms: 600001 (must be 1 to 600000)"},
      {"handover", R"({"host":"db1","port":7000,"timeout_ms":0})", "Invalid timeout_ms: 0 (must be 1 to 600000)"},
      {"handover", R"({"host":"db1","port":7000,"timeout_ms":1000,"force":true})", "Unknown field: force"},
  };
  Install(&control_);
  for (const auto& test_case : cases) {
    SCOPED_TRACE(std::string(test_case.route) + " " + test_case.body);
    const std::string route = test_case.route;
    ReplicationHttpReply reply;
    if (route == "follow") {
      reply = HandleReplicationFollowHttp(ctx_, test_case.body);
    } else if (route == "promote") {
      reply = HandleReplicationPromoteHttp(ctx_, test_case.body);
    } else {
      reply = HandleReplicationHandoverHttp(ctx_, test_case.body);
    }
    EXPECT_EQ(reply.status, 400);
    EXPECT_EQ(reply.body.value("error", ""), test_case.message);
    // A body of the wrong shape is a syntax error; a well-formed value that is refused is an argument error.
    const std::string message = test_case.message;
    const bool shape = message.rfind("Missing field: ", 0) == 0 || message.rfind("Unknown field: ", 0) == 0;
    EXPECT_EQ(reply.body.value("code", ""), shape ? "SYNTAX" : "ARG");
  }
  EXPECT_TRUE(control_.calls.empty());

  EXPECT_EQ(HandleReplicationFollowHttp(ctx_, "not json").status, 400);
  EXPECT_EQ(HandleReplicationFollowHttp(ctx_, "").status, 400);
  EXPECT_EQ(HandleReplicationHandoverHttp(ctx_, "[1]").status, 400);
  EXPECT_TRUE(control_.calls.empty());
}

}  // namespace
