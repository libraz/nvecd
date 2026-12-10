/**
 * @file refusal_parity_e2e_test.cpp
 * @brief A refused request reads the same on TCP and HTTP: code, text, status and headers
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "../replication/replication_fixture.h"
#include "server/httplib_compat.h"

namespace nvecd::test {
namespace {

constexpr const char* kPassword = "s3cret";
constexpr const char* kChallenge = "Bearer realm=\"nvecd\"";
constexpr const char* kSeedVector = "VECSET seed 1.0 0.0 0.0";
constexpr const char* kTcpRead = "SIM seed 5 mode=vectors";
constexpr const char* kTcpWrite = "VECSET probe 0.0 1.0 0.0";
constexpr const char* kTcpDumpLoad = "DUMP LOAD missing.nvec";
constexpr const char* kHttpReadBody = R"({"id":"seed","top_k":5,"mode":"vectors"})";
constexpr const char* kHttpWriteBody = R"({"id":"probe","vector":[0.0,1.0,0.0]})";
constexpr const char* kHttpDumpLoadBody = R"({"filepath":"missing.nvec"})";

enum class State : uint8_t { kOpen, kSecured, kReplica, kSyncing, kMemory, kAcl, kMonitorOnly, kRate, kTooLarge };
enum class Surface : uint8_t { kTcp, kHttp };
enum class Creds : uint8_t { kNa, kNone, kWrong, kRight };
enum class Kind : uint8_t { kRead, kWrite, kDumpLoad };

struct Row {
  State state;
  Surface surface;
  Creds creds;
  Kind kind;
};

struct Refusal {
  const char* token;
  const char* text;
  int status;
  bool retry_after;
  bool challenge;
  bool tcp_closes;
};

constexpr Refusal kReplicaWrite{"READONLY", "Replica; writes go to the primary", 503, true, false, true};
constexpr Refusal kDumpLoadOnReplica{"CONFLICT", "DUMP LOAD is not allowed on a replica", 409, false, false, false};
constexpr Refusal kLoading{"LOADING", "Snapshot load in progress", 503, true, false, false};
constexpr Refusal kNoMemory{"NOMEMORY", "Memory limit reached; delete data or raise memory.limit_mb", 507, false, false,
                            false};
constexpr Refusal kNoAuth{"NOAUTH", "Authentication required", 401, false, true, false};
constexpr Refusal kWrongPass{"WRONGPASS", "Invalid password", 401, false, true, false};
// The same refusal whether it is sent at accept (an address in neither allow-list) or per route (a
// monitoring-only address asking for a route other than the probes and /metrics).
constexpr Refusal kAccessDenied{"NOPERM", "Access denied by network.allow_cidrs", 403, false, false, true};
constexpr Refusal kRateLimited{"RATELIMIT", "Rate limit exceeded", 429, true, false, false};
constexpr Refusal kTooLarge{"TOOLARGE", "Request too large", 413, false, false, true};

/// The smallest performance.max_query_bytes, and padding that takes any probe past it.
constexpr int kSmallestQueryLimit = 1024;
constexpr size_t kOversizePadding = 2048;

constexpr std::array<Row, 28> kRows = {{
    {State::kReplica, Surface::kTcp, Creds::kNa, Kind::kDumpLoad},
    {State::kReplica, Surface::kHttp, Creds::kNa, Kind::kDumpLoad},
    {State::kRate, Surface::kHttp, Creds::kNa, Kind::kRead},
    {State::kAcl, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kOpen, Surface::kTcp, Creds::kNa, Kind::kWrite},
    {State::kSecured, Surface::kTcp, Creds::kRight, Kind::kRead},
    {State::kAcl, Surface::kHttp, Creds::kNa, Kind::kWrite},
    {State::kSecured, Surface::kHttp, Creds::kNone, Kind::kRead},
    {State::kSyncing, Surface::kHttp, Creds::kNa, Kind::kWrite},
    {State::kReplica, Surface::kTcp, Creds::kNa, Kind::kWrite},
    {State::kMemory, Surface::kHttp, Creds::kNa, Kind::kWrite},
    {State::kRate, Surface::kTcp, Creds::kNa, Kind::kWrite},
    {State::kSecured, Surface::kHttp, Creds::kWrong, Kind::kWrite},
    {State::kSyncing, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kSecured, Surface::kTcp, Creds::kNone, Kind::kRead},
    {State::kSecured, Surface::kTcp, Creds::kWrong, Kind::kWrite},
    {State::kReplica, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kOpen, Surface::kHttp, Creds::kNa, Kind::kRead},
    {State::kMemory, Surface::kHttp, Creds::kNa, Kind::kRead},
    {State::kSecured, Surface::kHttp, Creds::kRight, Kind::kWrite},
    {State::kMemory, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kSecured, Surface::kTcp, Creds::kNone, Kind::kWrite},
    {State::kMonitorOnly, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kMonitorOnly, Surface::kHttp, Creds::kNa, Kind::kWrite},
    {State::kMonitorOnly, Surface::kHttp, Creds::kNa, Kind::kDumpLoad},
    {State::kTooLarge, Surface::kTcp, Creds::kNa, Kind::kRead},
    {State::kTooLarge, Surface::kHttp, Creds::kNa, Kind::kWrite},
    {State::kTooLarge, Surface::kHttp, Creds::kNa, Kind::kDumpLoad},
}};

std::optional<Refusal> ExpectedRefusal(const Row& row) {
  switch (row.state) {
    case State::kOpen:
      return std::nullopt;
    case State::kSecured:
      if (row.creds == Creds::kWrong) {
        return kWrongPass;
      }
      if (row.creds == Creds::kNone && row.kind == Kind::kWrite) {
        return kNoAuth;
      }
      return std::nullopt;
    case State::kReplica:
      if (row.kind == Kind::kWrite) {
        return kReplicaWrite;
      }
      if (row.kind == Kind::kDumpLoad) {
        return kDumpLoadOnReplica;
      }
      return std::nullopt;
    case State::kSyncing:
      return kLoading;
    case State::kMemory:
      return row.kind == Kind::kWrite ? std::optional<Refusal>(kNoMemory) : std::nullopt;
    case State::kAcl:
      return kAccessDenied;
    case State::kMonitorOnly:
      return kAccessDenied;
    case State::kRate:
      return kRateLimited;
    case State::kTooLarge:
      return kTooLarge;
  }
  return std::nullopt;
}

const char* StateName(State state) {
  switch (state) {
    case State::kOpen:
      return "Open";
    case State::kSecured:
      return "Secured";
    case State::kReplica:
      return "Replica";
    case State::kSyncing:
      return "Syncing";
    case State::kMemory:
      return "Memory";
    case State::kAcl:
      return "Acl";
    case State::kMonitorOnly:
      return "MonitorOnly";
    case State::kRate:
      return "Rate";
    case State::kTooLarge:
      return "TooLarge";
  }
  return "";
}

const char* CredsName(Creds creds) {
  switch (creds) {
    case Creds::kNa:
      return "";
    case Creds::kNone:
      return "NoCreds";
    case Creds::kWrong:
      return "WrongCreds";
    case Creds::kRight:
      return "RightCreds";
  }
  return "";
}

const char* KindName(Kind kind) {
  switch (kind) {
    case Kind::kRead:
      return "Read";
    case Kind::kWrite:
      return "Write";
    case Kind::kDumpLoad:
      return "DumpLoad";
  }
  return "";
}

std::string TcpLine(const Refusal& refusal) {
  return std::string("ERROR ") + refusal.token + " " + refusal.text + "\r\n";
}

/// Everything the server sends on a fresh connection until it closes.
std::string ReadUntilClose(uint16_t port) {
  const int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) {
    return {};
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  inet_pton(AF_INET, kLoopback, &address.sin_addr);
  timeval timeout{};
  timeout.tv_sec = 5;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  std::string received;
  if (connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
    char chunk[512];
    ssize_t count = 0;
    while ((count = recv(sock, chunk, sizeof(chunk), 0)) > 0) {
      received.append(chunk, static_cast<size_t>(count));
    }
  }
  close(sock);
  return received;
}

struct TcpObservation {
  std::string reply;
  bool closed_after = false;
};

struct HttpObservation {
  int status = 0;
  std::string body;
  std::string retry_after;
  std::string challenge;
  std::string connection;
};

class RefusalParityE2E : public ReplicationFixture, public ::testing::WithParamInterface<Row> {
 protected:
  void StartFor(State state, size_t& node) {
    switch (state) {
      case State::kOpen:
        node = AddNode(NodeRole::kStandalone);
        ASSERT_TRUE(StartNode(node));
        ASSERT_EQ(Send(node, kSeedVector), "OK VECSET\r\n");
        return;
      case State::kSecured: {
        node = AddNode(NodeRole::kStandalone);
        Node(node).config.security.requirepass = kPassword;
        ASSERT_TRUE(StartNode(node));
        auto client = Connect(node);
        ASSERT_EQ(client->SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
        ASSERT_EQ(client->SendCommand(kSeedVector), "OK VECSET\r\n");
        return;
      }
      case State::kReplica:
        node = AddNode(NodeRole::kPrimary);
        ASSERT_TRUE(StartNode(node));
        ASSERT_EQ(Send(node, kSeedVector), "OK VECSET\r\n");
        ASSERT_TRUE(RestartNode(node, NodeStart::kStandby));
        return;
      case State::kSyncing:
        node = AddNode(NodeRole::kReplica);
        ASSERT_TRUE(StartNode(node));
        return;
      case State::kMemory:
        node = AddNode(NodeRole::kStandalone);
        ASSERT_TRUE(StartNode(node));
        ASSERT_EQ(Send(node, kSeedVector), "OK VECSET\r\n");
        ASSERT_EQ(Send(node, "SET memory.limit_mb 1"), "OK SET\r\n");
        ASSERT_TRUE(WaitUntil([&] { return InfoField(node, "memory_limited") == "1"; }, kReplicationWaitDeadline,
                              "INFO memory_limited == 1"));
        return;
      case State::kAcl:
        node = AddNode(NodeRole::kStandalone);
        Node(node).config.network.allow_cidrs = {"10.0.0.0/8"};
        ASSERT_TRUE(StartNode(node));
        return;
      case State::kMonitorOnly:
        node = AddNode(NodeRole::kStandalone);
        Node(node).config.network.allow_cidrs = {"10.0.0.0/8"};
        Node(node).config.network.monitoring_allow_cidrs = {"127.0.0.0/8"};
        ASSERT_TRUE(StartNode(node));
        return;
      case State::kRate:
        node = AddNode(NodeRole::kStandalone);
        Node(node).config.api.rate_limiting.enabled = true;
        Node(node).config.api.rate_limiting.capacity = 1;
        Node(node).config.api.rate_limiting.refill_rate = 1;
        ASSERT_TRUE(StartNode(node));
        return;
      case State::kTooLarge:
        node = AddNode(NodeRole::kStandalone);
        Node(node).config.perf.max_query_bytes = kSmallestQueryLimit;
        ASSERT_TRUE(StartNode(node));
        return;
    }
  }

  TcpObservation ProbeTcp(size_t node, const Row& row) {
    TcpObservation observed;
    // The TCP listener does not consult the monitoring list, so both states refuse at accept.
    if (row.state == State::kAcl || row.state == State::kMonitorOnly) {
      observed.reply = ReadUntilClose(Node(node).tcp_port);
      observed.closed_after = true;
      return observed;
    }
    auto client = Connect(node);
    client->SetReceiveTimeout(kCommandReceiveDeadline);
    if (row.state == State::kRate) {
      client->SendCommand("INFO");
    }
    std::string command = row.kind == Kind::kRead ? kTcpRead : row.kind == Kind::kWrite ? kTcpWrite : kTcpDumpLoad;
    if (row.creds == Creds::kRight) {
      EXPECT_EQ(client->SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
    } else if (row.creds == Creds::kWrong) {
      command = "AUTH wrong";
    }
    // One send on loopback arrives in one read; a split line would draw the "(no newline detected)" text instead.
    if (row.state == State::kTooLarge) {
      command += " " + std::string(kOversizePadding, 'x');
    }
    observed.reply = client->SendCommand(command);
    observed.closed_after = client->SendCommand("INFO").empty();
    return observed;
  }

  HttpObservation ProbeHttp(size_t node, const Row& row) {
    // Refused at accept, before any request is read: read what arrives without sending.
    if (row.state == State::kAcl) {
      return ParseRawResponse(ReadUntilClose(Node(node).http_port));
    }
    httplib::Client http(kLoopback, Node(node).http_port);
    // Without keep-alive the client asks for Connection: close, which would hide whether the refusal closes.
    http.set_keep_alive(true);
    if (row.creds == Creds::kRight) {
      http.set_bearer_token_auth(kPassword);
    } else if (row.creds == Creds::kWrong) {
      http.set_bearer_token_auth("wrong");
    }
    if (row.state == State::kRate) {
      http.Get("/health/live");
    }
    const char* path = row.kind == Kind::kRead ? "/sim" : row.kind == Kind::kWrite ? "/vecset" : "/dump/load";
    std::string body = row.kind == Kind::kRead    ? kHttpReadBody
                       : row.kind == Kind::kWrite ? kHttpWriteBody
                                                  : kHttpDumpLoadBody;
    if (row.state == State::kTooLarge) {
      body += std::string(kOversizePadding, ' ');
    }
    HttpObservation observed;
    const auto result = http.Post(path, body, "application/json");
    if (result) {
      observed.status = result->status;
      observed.body = result->body;
      observed.retry_after = result->get_header_value("Retry-After");
      observed.challenge = result->get_header_value("WWW-Authenticate");
      observed.connection = result->get_header_value("Connection");
    }
    return observed;
  }

  /// Status, headers and body of one raw HTTP/1.1 response.
  static HttpObservation ParseRawResponse(const std::string& raw) {
    HttpObservation observed;
    const size_t head_end = raw.find("\r\n\r\n");
    if (raw.rfind("HTTP/1.1 ", 0) != 0 || head_end == std::string::npos) {
      observed.body = raw;
      return observed;
    }
    observed.status = std::stoi(raw.substr(9, 3));
    observed.body = raw.substr(head_end + 4);
    auto header = [&](const std::string& name) {
      const std::string key = "\r\n" + name + ": ";
      const size_t at = raw.find(key);
      if (at == std::string::npos || at > head_end) {
        return std::string();
      }
      const size_t value = at + key.size();
      return raw.substr(value, raw.find("\r\n", value) - value);
    };
    observed.retry_after = header("Retry-After");
    observed.challenge = header("WWW-Authenticate");
    observed.connection = header("Connection");
    return observed;
  }

  static void ExpectTcp(const std::optional<Refusal>& expected, const TcpObservation& observed) {
    if (!expected) {
      EXPECT_EQ(observed.reply.rfind("OK", 0), 0U) << observed.reply;
      return;
    }
    EXPECT_EQ(observed.reply, TcpLine(*expected));
    if (expected->tcp_closes) {
      EXPECT_TRUE(observed.closed_after) << "connection stayed open after " << expected->token;
    }
  }

  static void ExpectHttp(const std::optional<Refusal>& expected, const HttpObservation& observed) {
    if (!expected) {
      EXPECT_EQ(observed.status, 200) << observed.body;
      return;
    }
    EXPECT_EQ(observed.status, expected->status) << observed.body;
    const auto body = nlohmann::json::parse(observed.body, nullptr, false);
    ASSERT_TRUE(body.is_object()) << observed.body;
    ASSERT_TRUE(body.contains("code")) << observed.body;
    ASSERT_TRUE(body.contains("error")) << observed.body;
    EXPECT_EQ(body["code"], std::string(expected->token));
    EXPECT_EQ(body["error"], std::string(expected->text));
    EXPECT_EQ(observed.retry_after, std::string(expected->retry_after ? "1" : ""));
    EXPECT_EQ(observed.challenge, std::string(expected->challenge ? kChallenge : ""));
    // Every refusal is an error status, after which the HTTP library never keeps the connection.
    EXPECT_EQ(observed.connection, "close");
  }
};

TEST_P(RefusalParityE2E, StateIsAnsweredAlikeOnTcpAndHttp) {
  const Row row = GetParam();
  size_t node = 0;
  StartFor(row.state, node);
  ASSERT_FALSE(HasFailure());

  const std::optional<Refusal> expected = ExpectedRefusal(row);
  const Surface first = row.surface;
  const Surface second = first == Surface::kTcp ? Surface::kHttp : Surface::kTcp;
  for (const Surface surface : {first, second}) {
    SCOPED_TRACE(surface == Surface::kTcp ? "tcp" : "http");
    if (surface == Surface::kTcp) {
      ExpectTcp(expected, ProbeTcp(node, row));
    } else {
      ExpectHttp(expected, ProbeHttp(node, row));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(PairwiseStates, RefusalParityE2E, ::testing::ValuesIn(kRows),
                         [](const ::testing::TestParamInfo<Row>& info) {
                           const Row& row = info.param;
                           return std::to_string(info.index) + "_" + StateName(row.state) + CredsName(row.creds) +
                                  KindName(row.kind) + (row.surface == Surface::kTcp ? "TcpFirst" : "HttpFirst");
                         });

}  // namespace
}  // namespace nvecd::test
