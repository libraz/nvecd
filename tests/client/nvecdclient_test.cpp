/**
 * @file nvecdclient_test.cpp
 * @brief Unit tests for nvecd C++ client library
 *
 * Note: This is an E2E integration test that requires a running nvecd server
 */

#include "client/nvecdclient.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <future>
#include <limits>
#include <locale>
#include <memory>
#include <string>
#include <thread>

#include "canned_response_server.h"
#include "client/protocol_transport.h"
#include "config/config.h"
#include "events/id_validation.h"
#include "server/command_parser.h"
#include "server/nvecd_server.h"
#include "utils/error_class.h"

using namespace nvecd;
using namespace nvecd::client;

namespace {

// Test server port (random high port to avoid conflicts)
constexpr uint16_t kTestPort = 0;  // Let OS assign random port

class CommaDecimalPunct final : public std::numpunct<char> {
 protected:
  char do_decimal_point() const override { return ','; }
};

class GlobalLocaleGuard {
 public:
  explicit GlobalLocaleGuard(const std::locale& replacement) : previous_(std::locale()) {
    std::locale::global(replacement);
  }

  ~GlobalLocaleGuard() { std::locale::global(previous_); }

  GlobalLocaleGuard(const GlobalLocaleGuard&) = delete;
  GlobalLocaleGuard& operator=(const GlobalLocaleGuard&) = delete;

 private:
  std::locale previous_;
};

ClientConfig CannedConfig(const nvecd::testing::CannedResponseServer& server) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = server.Port();
  return config;
}

/**
 * @brief Test fixture with embedded server
 */
class NvecdClientTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Create config
    config_ = std::make_unique<config::Config>();
    config_->api.tcp.port = kTestPort;  // Random port
    config_->api.http.enabled = false;
    config_->perf.thread_pool_size = 2;               // NOLINT
    config_->events.context_buffer_size = 100;        // NOLINT
    config_->events.decay_interval_sec = 60;          // NOLINT
    config_->events.decay_factor = 0.9;               // NOLINT
    config_->vectors.index_presize_dimension = 3;     // Small dimension for tests
    config_->network.allow_cidrs = {"127.0.0.1/32"};  // Allow localhost
    snapshot_dir_ = std::filesystem::temp_directory_path() / ("nvecd_client_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(snapshot_dir_);
    config_->snapshot.dir = snapshot_dir_.string();  // Isolated from parallel CTest processes
    config_->snapshot.mode = "lock";                 // Save/Load round-trip is synchronous

    // Create and start server (server owns stores)
    server_start_ = std::chrono::steady_clock::now();
    server_ = std::make_unique<server::NvecdServer>(*config_);
    auto start_result = server_->Start();
    ASSERT_TRUE(start_result) << "Failed to start server: " << start_result.error().message();

    // Get actual port (if we used port 0)
    port_ = server_->GetPort();
    ASSERT_GT(port_, 0) << "Server port is invalid";

    // Small delay to ensure server is ready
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
// Response framing tests (transport::CompleteResponseLength)
//
// These exercise the length-aware framing that fixes truncated multi-line
// SIM/SIMV responses delivered across multiple TCP segments. They are pure
// function tests and do not require a running server.
//

namespace {
bool IsComplete(const std::string& buffer) {
  return transport::CompleteResponseLength(buffer).has_value();
}
}  // namespace

TEST(NvecdClientFramingTest, SingleLineOkCompleteOnNewline) {
  EXPECT_FALSE(IsComplete("OK"));
  EXPECT_TRUE(IsComplete("OK\r\n"));
  EXPECT_TRUE(IsComplete("OK\n"));
}

TEST(NvecdClientFramingTest, SingleLineErrorCompleteOnNewline) {
  EXPECT_FALSE(IsComplete("ERROR Item not found"));
  EXPECT_TRUE(IsComplete("ERROR Item not found\r\n"));
}

TEST(NvecdClientFramingTest, ResultsHeaderAloneIsIncomplete) {
  // The header arrived (and ends in \r\n) but neither rows nor END have been read yet.
  EXPECT_FALSE(IsComplete("OK RESULTS 3\r\n"));
}

TEST(NvecdClientFramingTest, ResultsWithoutEndAreIncomplete) {
  EXPECT_FALSE(IsComplete("OK RESULTS 3\r\nitem789 0.9245\r\n"));
  EXPECT_FALSE(IsComplete("OK RESULTS 3\r\nitem789 0.9245\r\nitem101 0.8932\r\nitem202 0.8567\r\n"));
}

TEST(NvecdClientFramingTest, ResultsAreCompleteAtTheEndLine) {
  EXPECT_TRUE(IsComplete("OK RESULTS 3\r\nitem789 0.9245\r\nitem101 0.8932\r\nitem202 0.8567\r\nEND\r\n"));
  EXPECT_TRUE(IsComplete("OK RESULTS 0\r\nEND\r\n"));
  EXPECT_FALSE(IsComplete("OK RESULTS 0\r\n"));
}

TEST(NvecdClientFramingTest, ChunkedFeedCompletesOnlyWhenEndArrives) {
  // Simulate a response delivered across TCP segments: the header arrives first
  // (ending in \r\n), then each result row, then END.
  const std::vector<std::string> chunks = {"OK RESULTS 3\r\n", "item789 0.9245\r\n", "item101 0.8932\r\n",
                                           "item202 0.8567\r\n", "END\r\n"};
  std::string buffer;
  for (size_t i = 0; i < chunks.size(); ++i) {
    buffer += chunks[i];
    bool is_last = (i + 1 == chunks.size());
    EXPECT_EQ(IsComplete(buffer), is_last) << "after chunk " << i;
  }
}

TEST(NvecdClientFramingTest, MalformedCountStillWaitsForEnd) {
  // The row count plays no part in framing: the header word opens the block and only END closes it.
  EXPECT_FALSE(IsComplete("OK RESULTS abc\r\n"));
  EXPECT_TRUE(IsComplete("OK RESULTS abc\r\nEND\r\n"));
}

TEST(NvecdClientFramingTest, CompleteResponseLengthPreservesCoalescedNextResponse) {
  const std::string first = "OK RESULTS 1\r\nitem789 0.9245\r\nEND\r\n";
  const std::string second = "OK VECSET\r\n";
  const auto length = transport::CompleteResponseLength(first + second);
  ASSERT_TRUE(length.has_value());
  EXPECT_EQ(*length, first.size());
}

TEST(NvecdClientFramingTest, ResultRowStartingWithEndDoesNotEndTheReply) {
  const std::string prefix = "OK RESULTS 2\r\nEND 0.5\r\n";
  EXPECT_FALSE(transport::CompleteResponseLength(prefix).has_value());
  EXPECT_FALSE(transport::CompleteResponseLength(prefix + "END 0.25\r\n").has_value());
  const std::string whole = prefix + "END 0.25\r\nEND\r\n";
  EXPECT_EQ(transport::CompleteResponseLength(whole), whole.size());

  const std::string explore = "OK RESULTS 0\r\n# EXPLORE 1\r\nEND 1\r\n";
  EXPECT_FALSE(transport::CompleteResponseLength(explore).has_value());
  EXPECT_EQ(transport::CompleteResponseLength(explore + "END\r\n"), explore.size() + 5U);
}

TEST(NvecdClientFramingTest, RespLookingFirstLinesAreSingleLineReplies) {
  for (const std::string line : {"$5\r\n", "*2\r\n", "$-1\r\n"}) {
    const std::string next = "hello\r\n";
    EXPECT_EQ(transport::CompleteResponseLength(line), line.size()) << line;
    EXPECT_EQ(transport::CompleteResponseLength(line + next), line.size()) << line;
  }
}

TEST(NvecdClientFramingTest, PlusOkOpensABlockAndOkWordsAreSingleLines) {
  const std::string block = "+OK\n# section\nkey: 1\r\nEND\r\n";
  EXPECT_FALSE(transport::CompleteResponseLength("+OK\r\n").has_value());
  EXPECT_FALSE(transport::CompleteResponseLength(block.substr(0, block.size() - 5)).has_value());
  EXPECT_EQ(transport::CompleteResponseLength(block + "OK\r\n"), block.size());

  for (const std::string reply : {"OK SET\r\n", "OK AUTH\r\n", "OK AUTH no_password_required\r\n", "OK\r\n"}) {
    EXPECT_EQ(transport::CompleteResponseLength(reply + "OK\r\n"), reply.size()) << reply;
  }
}

TEST(NvecdClientFramingTest, ErrorReplyIsOneLine) {
  const std::string error = "ERROR NOTFOUND Unknown variable: x\r\n";
  EXPECT_EQ(transport::CompleteResponseLength(error + "OK\r\n"), error.size());
}

TEST(NvecdClientFramingTest, IncrementalScannerFindsTheSameFrameAtEverySplit) {
  const std::vector<std::string> cases = {
      "OK RESULTS 2\r\nitem1 0.9\r\nitem2 0.8\r\nEND\r\n",
      "OK RESULTS 1\r\nitem1 0.9\r\n# DEBUG 2\r\nmode: vectors\r\nquery_time_us: 4\r\nEND\r\n",
      "OK RESULTS 1\r\nEND 0.5\r\nEND\r\n",
      "OK INFO\r\nversion: 1\r\nEND\r\n",
      "+OK\nbody\r\nEND\r\n",
      "*2\r\n",
      "OK SET\r\n",
  };

  for (const auto& response : cases) {
    for (size_t split = 1; split < response.size(); ++split) {
      transport::ResponseScanner scanner;
      std::string accumulated = response.substr(0, split);
      EXPECT_FALSE(transport::ScanResponseLength(accumulated, scanner).has_value())
          << "reported complete at split " << split << " of " << response;
      accumulated.append(response.substr(split));
      EXPECT_EQ(transport::ScanResponseLength(accumulated, scanner), response.size())
          << "failed at split " << split << " of " << response;
    }

    transport::ResponseScanner scanner;
    std::string accumulated;
    for (size_t index = 0; index < response.size(); ++index) {
      accumulated.push_back(response[index]);
      const auto length = transport::ScanResponseLength(accumulated, scanner);
      if (index + 1 < response.size()) {
        EXPECT_FALSE(length.has_value()) << "reported complete after byte " << index << " of " << response;
      } else {
        EXPECT_EQ(length, response.size());
      }
    }
    EXPECT_EQ(scanner.scan_offset, response.size());
  }
}

TEST(NvecdClientFramingTest, CoalescedRepliesKeepTheirTrailingBytes) {
  const std::string search = "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 1\r\nmode: vectors\r\nEND\r\n";
  const std::string next = "OK RESULTS 0\r\nEND\r\n";
  transport::ResponseScanner scanner;
  EXPECT_EQ(transport::ScanResponseLength(search + next, scanner), search.size());
  EXPECT_EQ(transport::CompleteResponseLength(next), next.size());
}

TEST(NvecdClientFramingTest, FramingDoesNotDependOnTheCommandOrDebugState) {
  // The same bytes frame the same way whichever command produced them and whatever DEBUG state was set.
  const std::string with_debug = "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 1\r\nmode: vectors\r\nEND\r\n";
  const std::string without_debug = "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n";
  for (const std::string& reply : {with_debug, without_debug}) {
    EXPECT_FALSE(transport::CompleteResponseLength(reply.substr(0, reply.size() - 1)).has_value());
    EXPECT_EQ(transport::CompleteResponseLength(reply + "OK\r\n"), reply.size());
  }
}

TEST(NvecdClientFramingTest, IsLongRunningCommandClassifiesByVerbTokens) {
  using transport::IsLongRunningCommand;
  EXPECT_TRUE(IsLongRunningCommand("DUMP SAVE"));
  EXPECT_TRUE(IsLongRunningCommand("DUMP SAVE /tmp/snap.dmp"));
  EXPECT_TRUE(IsLongRunningCommand("DUMP LOAD /tmp/snap.dmp"));
  EXPECT_TRUE(IsLongRunningCommand("DUMP VERIFY /tmp/snap.dmp"));
  EXPECT_FALSE(IsLongRunningCommand("DUMP INFO /tmp/snap.dmp"));
  EXPECT_FALSE(IsLongRunningCommand("DUMP STATUS"));
  EXPECT_TRUE(IsLongRunningCommand("REPLICATION FOLLOW db1 7000"));
  EXPECT_TRUE(IsLongRunningCommand("REPLICATION PROMOTE"));
  EXPECT_TRUE(IsLongRunningCommand("REPLICATION PROMOTE FORCE"));
  EXPECT_TRUE(IsLongRunningCommand("REPLICATION HANDOVER db2 7001 600000"));
  EXPECT_FALSE(IsLongRunningCommand("REPLICATION STATUS"));
  EXPECT_FALSE(IsLongRunningCommand("SIM item 1"));
  EXPECT_FALSE(IsLongRunningCommand("INFO"));
  EXPECT_FALSE(IsLongRunningCommand(""));

  // Verb tokens are case-insensitive and tolerate extra whitespace.
  EXPECT_TRUE(IsLongRunningCommand("dump   save /tmp/snap.dmp"));
  EXPECT_TRUE(IsLongRunningCommand("  Dump\tLoad x"));
  EXPECT_FALSE(IsLongRunningCommand("dump   info /tmp/snap.dmp"));
  EXPECT_TRUE(IsLongRunningCommand("replication   follow db1 7000"));
  EXPECT_FALSE(IsLongRunningCommand("replication   status"));
}

TEST(NvecdClientFramingTest, LongRunningCommandsWaitAtLeastAnHourAndHonourALongerTimeout) {
  EXPECT_EQ(transport::AdminReceiveTimeoutMs(5000), transport::kAdminTimeoutMs);
  EXPECT_EQ(transport::AdminReceiveTimeoutMs(transport::kAdminTimeoutMs), transport::kAdminTimeoutMs);
  EXPECT_EQ(transport::AdminReceiveTimeoutMs(transport::kAdminTimeoutMs + 1), transport::kAdminTimeoutMs + 1);
}

TEST(NvecdClientFramingTest, InfoWithAnArgumentStaysAlignedWithTheNextReply) {
  nvecd::testing::CannedResponseServer server({"OK INFO\r\n\r\n# Server\r\nversion: 1\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto info = client.SendCommand("INFO server");
  ASSERT_TRUE(info) << info.error().message();
  EXPECT_NE(info->find("version: 1"), std::string::npos) << *info;
  EXPECT_TRUE(client.Vecdel("item")) << "second reply must not be left behind the INFO block";
}

TEST(NvecdClientFramingTest, DumpInfoBlockIsCompleteOnlyAtEndUnderSplitDelivery) {
  const std::string reply = "OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n";
  const std::string next = "OK\r\n";

  for (size_t split = 1; split < reply.size(); ++split) {
    EXPECT_FALSE(transport::CompleteResponseLength(reply.substr(0, split)).has_value())
        << "block reported complete after " << split << " bytes";
  }
  EXPECT_EQ(transport::CompleteResponseLength(reply), reply.size());
  EXPECT_EQ(transport::CompleteResponseLength(reply + next), reply.size());
}

TEST(NvecdClientFramingTest, CtxgetReadsTheStateBlock) {
  nvecd::testing::CannedResponseServer server(
      {"OK CTXGET 2\r\na 100 1700000000\r\nb 0 1700000005\r\nEND\r\n", "OK CTXGET 0\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto states = client.Ctxget("ctx-a");
  ASSERT_TRUE(states) << states.error().message();
  ASSERT_EQ(states->size(), 2U);
  EXPECT_EQ((*states)[0].id, "a");
  EXPECT_EQ((*states)[0].score, 100);
  EXPECT_EQ((*states)[0].timestamp, 1700000000U);
  EXPECT_EQ((*states)[1].id, "b");
  EXPECT_EQ((*states)[1].score, 0);
  EXPECT_EQ((*states)[1].timestamp, 1700000005U);

  auto empty = client.Ctxget("unknown");
  ASSERT_TRUE(empty) << empty.error().message();
  EXPECT_TRUE(empty->empty());

  EXPECT_TRUE(client.Vecdel("item")) << "reply of the next command was misaligned";
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"CTXGET ctx-a\r\n", "CTXGET unknown\r\n", "VECDEL item\r\n"}));
  client.Disconnect();
}

TEST(NvecdClientFramingTest, DumpInfoLeavesTheStreamAlignedForTheNextCommand) {
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n", "OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto info = client.DumpInfo("/tmp/snap.dmp");
  ASSERT_TRUE(info) << info.error().message();
  EXPECT_NE(info->find("version: 1"), std::string::npos) << *info;
  EXPECT_NE(info->find("stores: 3"), std::string::npos) << *info;
  EXPECT_EQ(info->substr(info->size() - 3), "END");

  EXPECT_TRUE(client.Vecdel("item")) << "reply of the next command was misaligned";
  client.Disconnect();
}

TEST(NvecdClientValidationTest, SendCommandPutsExactlyOneLineOnTheWire) {
  nvecd::testing::CannedResponseServer server({"OK first\r\n", "OK second\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  for (const char* command : {"INFO\r\nVECDEL victim", "INFO\nVECDEL victim", "INFO\rVECDEL victim"}) {
    auto rejected = client.SendCommand(command);
    ASSERT_FALSE(rejected) << command;
    EXPECT_EQ(rejected.error().code(), ErrorCode::kInvalidClientArgument);
  }
  auto nul = client.SendCommand(std::string("INFO\0VECDEL victim", 18));
  ASSERT_FALSE(nul);
  EXPECT_EQ(nul.error().code(), ErrorCode::kInvalidClientArgument);

  // None of the refused calls reached the peer, so the first scripted reply is
  // still waiting for this command.
  auto accepted = client.SendCommand("PING");
  ASSERT_TRUE(accepted) << accepted.error().message();
  EXPECT_EQ(*accepted, "OK first");
  client.Disconnect();
}

TEST(NvecdClientConfigTest, ZeroTimeoutAndBufferSizeFallBackToDefaults) {
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 0;
  config.recv_buffer_bytes = 0;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // A zero-length receive buffer would make recv() report a closed peer.
  auto reply = client.SendCommand("PING");
  ASSERT_TRUE(reply) << reply.error().message();
  EXPECT_EQ(*reply, "OK pong");
  client.Disconnect();
}

TEST(NvecdClientFramingTest, ConnectsOverAUnixSocket) {
  const std::string path = nvecd::testing::CannedResponseServer::UniqueUnixSocketPath();
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"}, false, std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(server.Listening());

  ClientConfig config;
  config.unix_socket_path = path;
  NvecdClient client(config);
  auto connected = client.Connect();
  ASSERT_TRUE(connected) << connected.error().message();

  auto reply = client.SendCommand("PING");
  ASSERT_TRUE(reply) << reply.error().message();
  EXPECT_EQ(*reply, "OK pong");
  ASSERT_EQ(server.Commands().size(), 1U);
  EXPECT_EQ(server.Commands()[0], "PING\r\n");
  client.Disconnect();
}

TEST(NvecdClientFramingTest, OverlongUnixSocketPathIsAnInvalidArgument) {
  ClientConfig config;
  config.unix_socket_path = "/tmp/" + std::string(300, 'a');
  NvecdClient client(config);
  auto connected = client.Connect();
  ASSERT_FALSE(connected);
  EXPECT_EQ(connected.error().message(), "Unix socket path is too long");
}

TEST(NvecdClientTransportTest, SendAllHandlesPartialWritesAndSuppressesSigpipe) {
  int sockets[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
  ASSERT_TRUE(transport::ConfigureNoSigpipe(sockets[0]));
  int small_buffer = 1024;
  ASSERT_EQ(::setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &small_buffer, sizeof(small_buffer)), 0);

  const std::string payload(1024U * 1024U, 'x');
  auto reader = std::async(std::launch::async, [&]() {
    std::string received;
    received.resize(payload.size());
    size_t offset = 0;
    while (offset < received.size()) {
      const ssize_t count = ::recv(sockets[1], received.data() + offset, received.size() - offset, 0);
      if (count <= 0) {
        break;
      }
      offset += static_cast<size_t>(count);
    }
    received.resize(offset);
    return received;
  });

  int io_error = 0;
  EXPECT_TRUE(transport::SendAll(sockets[0], payload, &io_error));
  EXPECT_EQ(reader.get(), payload);
  ::close(sockets[1]);

  EXPECT_FALSE(transport::SendAll(sockets[0], "after-close", &io_error));
  EXPECT_TRUE(io_error == EPIPE || io_error == ECONNRESET);
  ::close(sockets[0]);
}

TEST(NvecdClientTransportTest, PeerCloseClearsConnectedStateAndBufferedBytes) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listener, 0);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener, 1), 0);
  socklen_t address_length = sizeof(address);
  ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);

  auto peer = std::async(std::launch::async, [listener]() {
    const int accepted = ::accept(listener, nullptr, nullptr);
    if (accepted >= 0) {
      char byte = 0;
      (void)::recv(accepted, &byte, 1, 0);
      ::close(accepted);
    }
    ::close(listener);
  });

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = ntohs(address.sin_port);
  config.timeout_ms = 1000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  EXPECT_FALSE(client.Event("ctx", EventType::kAdd, "item", 1));
  EXPECT_FALSE(client.IsConnected());
  peer.get();
}

namespace {

/**
 * @brief Create a loopback listener whose peer behaviour a test scripts itself.
 *
 * @param port Receives the port the listener was bound to.
 * @return Listening descriptor, or -1 on failure. The caller closes it.
 */
int MakeLoopbackListener(uint16_t* port) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) {
    return -1;
  }
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener, 1) != 0) {
    ::close(listener);
    return -1;
  }
  socklen_t address_length = sizeof(address);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length);
  *port = ntohs(address.sin_port);
  return listener;
}

// Close so the peer sees a reset. An orderly shutdown would give the client a
// clean end of stream, which is a different outcome from an I/O failure.
void CloseWithReset(int connection) {
  struct linger reset = {};
  reset.l_onoff = 1;
  reset.l_linger = 0;
  (void)::setsockopt(connection, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
  ::close(connection);
}

}  // namespace

//
// Socket I/O classification tests
//
// A caller that retries a timeout but fails fast on everything else needs the
// three outcomes apart without reading strerror text out of the message.
//

TEST(NvecdClientIoClassificationTest, ASilentPeerTimesOutInsteadOfFailingToReceive) {
  uint16_t port = 0;
  const int listener = MakeLoopbackListener(&port);
  ASSERT_GE(listener, 0);

  auto peer = std::async(std::launch::async, [listener]() {
    const int connection = ::accept(listener, nullptr, nullptr);
    if (connection >= 0) {
      char byte = 0;
      (void)::recv(connection, &byte, 1, 0);  // Take the command, answer nothing
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      ::close(connection);
    }
    ::close(listener);
  });

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port;
  config.timeout_ms = 200;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto result = client.SendCommand("PING");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kTimeout) << result.error().message();
  peer.get();
}

TEST(NvecdClientIoClassificationTest, AResetWhileWaitingIsAReceiveFailure) {
  uint16_t port = 0;
  const int listener = MakeLoopbackListener(&port);
  ASSERT_GE(listener, 0);

  auto peer = std::async(std::launch::async, [listener]() {
    const int connection = ::accept(listener, nullptr, nullptr);
    if (connection >= 0) {
      char byte = 0;
      (void)::recv(connection, &byte, 1, 0);
      CloseWithReset(connection);
    }
    ::close(listener);
  });

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port;
  config.timeout_ms = 5000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto result = client.SendCommand("PING");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kReceiveFailed) << result.error().message();
  peer.get();
}

TEST(NvecdClientIoClassificationTest, ASendOntoAResetConnectionIsASendFailure) {
  uint16_t port = 0;
  const int listener = MakeLoopbackListener(&port);
  ASSERT_GE(listener, 0);

  auto peer = std::async(std::launch::async, [listener]() {
    const int connection = ::accept(listener, nullptr, nullptr);
    if (connection >= 0) {
      char buffer[64] = {};
      (void)::recv(connection, buffer, sizeof(buffer), 0);
      const std::string reply = "OK\r\n";
      (void)::send(connection, reply.data(), reply.size(), 0);
      CloseWithReset(connection);
    }
    ::close(listener);
  });

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port;
  config.timeout_ms = 5000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // The first round trip completes, so the reset that follows it is already on
  // its way when the second command is written.
  ASSERT_TRUE(client.SendCommand("PING"));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const auto result = client.SendCommand("PING");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kSendFailed) << result.error().message();
  peer.get();
}

TEST(NvecdClientValidationTest, RejectsWhitespaceInTokenArgumentsInsteadOfQuoting) {
  NvecdClient client(ClientConfig{});
  EXPECT_FALSE(client.Vecset("item with space", {1.0F, 0.0F, 0.0F}));
  EXPECT_FALSE(client.Save("/tmp/snapshot with space.dmp"));
}

namespace {

// An unconnected client validates its arguments before it needs a socket, so
// the error code says whether the argument itself was refused.
bool ClientRejectsArgument(const Expected<void>& result) {
  return !result && result.error().code() == ErrorCode::kInvalidClientArgument;
}

// Byte sequences that sit on the boundary of "what the line protocol can
// carry": framing bytes, non-framing control bytes, and ordinary text.
const std::vector<std::string>& BoundaryByteSamples() {
  static const std::vector<std::string> samples = {"plain",
                                                   "tab\there",
                                                   "\tleading",
                                                   "bell\x01here",
                                                   "delete\x7Fhere",
                                                   "high\xC3\xA9"
                                                   "byte",
                                                   " ",
                                                   "carriage\rreturn",
                                                   "line\nfeed",
                                                   std::string("nul\0byte", 8)};
  return samples;
}

}  // namespace

TEST(NvecdClientValidationTest, PasswordByteRuleMatchesTheWireProtocol) {
  // The client must not refuse a password the server would have accepted: a
  // caller cannot see the client-side rule and has no way to work around it.
  // Both sides are driven from one table, so tightening or loosening either
  // one alone fails here.
  NvecdClient client(ClientConfig{});
  for (const auto& password : BoundaryByteSamples()) {
    const bool wire_accepts = server::ParseCommand("AUTH " + password).has_value();
    const bool client_accepts = !ClientRejectsArgument(client.Auth(password));
    EXPECT_EQ(client_accepts, wire_accepts) << "AUTH password disagreement for sample: " << password;
  }
}

TEST(NvecdClientValidationTest, PasswordOverTheSharedCapIsRejectedBeforeAnythingIsSent) {
  NvecdClient client(ClientConfig{});

  const auto too_long = client.Auth(std::string(transport::kMaxPasswordBytes + 1, 'a'));
  ASSERT_FALSE(too_long);
  EXPECT_EQ(too_long.error().code(), ErrorCode::kInvalidClientArgument);

  // At the cap the password is accepted, so the failure is only the missing connection.
  const auto at_cap = client.Auth(std::string(transport::kMaxPasswordBytes, 'a'));
  ASSERT_FALSE(at_cap);
  EXPECT_EQ(at_cap.error().code(), ErrorCode::kNotConnected);
}

TEST(NvecdClientValidationTest, AcceptsEveryIdentifierTheEventLayerAccepts) {
  // Identifiers are checked again server-side (events::ValidateIdentifier), so
  // the client only has to avoid being stricter than that rule.
  NvecdClient client(ClientConfig{});
  for (const auto& id : BoundaryByteSamples()) {
    if (!events::ValidateIdentifier("ID", id)) {
      continue;
    }
    EXPECT_FALSE(ClientRejectsArgument(client.Vecset(id, {1.0F, 0.0F, 0.0F})))
        << "client refused an identifier the server accepts: " << id;
  }
}

TEST(NvecdClientValidationTest, EmptyIdentifiersAreRejectedBeforeAnythingIsSent) {
  // An unconnected client reports kNotConnected for anything it would
  // have sent, so kInvalidClientArgument proves the argument itself was refused.
  NvecdClient client(ClientConfig{});
  EXPECT_TRUE(ClientRejectsArgument(client.Event("", EventType::kAdd, "item", 1)));
  EXPECT_TRUE(ClientRejectsArgument(client.Event("ctx", EventType::kAdd, "", 1)));
  EXPECT_TRUE(ClientRejectsArgument(client.Vecset("", {1.0F, 0.0F, 0.0F})));
  EXPECT_TRUE(ClientRejectsArgument(client.Vecdel("")));
  EXPECT_TRUE(ClientRejectsArgument(client.Metaset("", Metadata{{"category", std::string("books")}})));
  EXPECT_TRUE(ClientRejectsArgument(client.Event("ctx", EventType::kAdd, "bell\x01id", 1)));

  const auto sim = client.Sim("", 5, SearchMode::kVectors);
  ASSERT_FALSE(sim);
  EXPECT_EQ(sim.error().code(), ErrorCode::kInvalidClientArgument);
  EXPECT_TRUE(ClientRejectsArgument(client.Auth("")));
}

TEST(NvecdClientMovedFromTest, MovedFromClientIsSafeAndReportsNotConnected) {
  NvecdClient source(ClientConfig{});
  NvecdClient moved(std::move(source));

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move) - the
  // moved-from state is exactly what this test pins down.
  EXPECT_FALSE(source.IsConnected());
  source.Disconnect();  // Must stay a no-op rather than dereferencing nothing.

  EXPECT_EQ(source.Connect().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Event("ctx", EventType::kAdd, "item", 1).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Vecset("item", {1.0F, 0.0F, 0.0F}).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Vecdel("item").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Itemdel("item").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Ctxdel("ctx").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Ctxget("ctx").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Metaset("item", Metadata{{"category", std::string("books")}}).error().code(),
            ErrorCode::kNotConnected);
  // The moved-from state outranks an argument the client would refuse, as it does for the other commands.
  EXPECT_EQ(source.Sim("", 1, SearchMode::kFusion).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Metaset("item", Metadata{{"price", std::nan("")}}).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Sim("item", 1, SearchMode::kFusion).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Simv({1.0F, 0.0F, 0.0F}, 1).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Rec("ctx", 1, SearchMode::kFusion).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Top(1).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Auth("secret").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Info().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.GetConfig().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Save().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.Load("/tmp/snapshot.dmp").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.DumpVerify("/tmp/snapshot.dmp").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.DumpInfo("/tmp/snapshot.dmp").error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.DumpStatus().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.GetDumpStatus().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.CacheStats().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.GetCacheStatistics().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.CacheClear().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.CacheEnable().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.CacheDisable().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.EnableDebug().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.DisableDebug().error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(source.SendCommand("INFO").error().code(), ErrorCode::kNotConnected);

  // Move assignment leaves the same state, and the target keeps working.
  NvecdClient target(ClientConfig{});
  target = std::move(moved);
  EXPECT_FALSE(moved.IsConnected());
  EXPECT_EQ(moved.Info().error().code(), ErrorCode::kNotConnected);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(target.IsConnected());
}

TEST(NvecdClientDebugModeTest, ARefusedDebugCommandLeavesTheNextSearchReadable) {
  // Every error spelling counts as a refusal; the search after it is framed by
  // its own first line, so it is read whole whatever the DEBUG state is.
  nvecd::testing::CannedResponseServer server({"(error) debug refused\r\n", "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 500;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  EXPECT_FALSE(client.EnableDebug());

  auto search = client.Simv({1.0F, 0.0F, 0.0F}, 1);
  ASSERT_TRUE(search) << search.error().message();
  ASSERT_EQ(search->results.size(), 1U);
  EXPECT_EQ(search->results[0].id, "item");

  client.Disconnect();
}

TEST(NvecdClientDebugModeTest, DebugStateFollowsExactRepliesAcrossWhitespaceVariants) {
  nvecd::testing::CannedResponseServer server({
      "OK DEBUG_ON\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 1\r\nmode: vectors\r\nEND\r\n",
      "OK DEBUG_OFF\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 500;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto enabled = client.SendCommand("dEbUg\tON");
  ASSERT_TRUE(enabled) << enabled.error().message();
  EXPECT_EQ(*enabled, "OK DEBUG_ON");
  auto debug_search = client.Simv({1.0F}, 1);
  ASSERT_TRUE(debug_search) << debug_search.error().message();
  ASSERT_EQ(debug_search->results.size(), 1U);

  auto disabled = client.SendCommand("DEBUG  OFF");
  ASSERT_TRUE(disabled) << disabled.error().message();
  EXPECT_EQ(*disabled, "OK DEBUG_OFF");
  auto plain_search = client.Simv({1.0F}, 1);
  ASSERT_TRUE(plain_search) << plain_search.error().message();
  ASSERT_EQ(plain_search->results.size(), 1U);

  client.Disconnect();
}

TEST(NvecdClientDebugModeTest, SuccessfulLookingButNonExactDebugReplyDoesNotLatch) {
  nvecd::testing::CannedResponseServer server({"OK DEBUG_ON extra\r\n", "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 500;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  EXPECT_EQ(client.SendCommand("DEBUG ON").value(), "OK DEBUG_ON extra");
  auto search = client.Simv({1.0F}, 1);
  ASSERT_TRUE(search) << search.error().message();
  ASSERT_EQ(search->results.size(), 1U);

  client.Disconnect();
}

TEST(NvecdClientDebugModeTest, DebugTogglesFailUnlessTheReplyConfirmsTheNewState) {
  nvecd::testing::CannedResponseServer server(
      {"OK DEBUG_ON extra\r\n", "OK\r\n", "OK DEBUG_ON\r\n", "OK DEBUG_OFF\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 500;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto unconfirmed_on = client.EnableDebug();
  ASSERT_FALSE(unconfirmed_on);
  EXPECT_EQ(unconfirmed_on.error().code(), ErrorCode::kProtocolError);
  auto unconfirmed_off = client.DisableDebug();
  ASSERT_FALSE(unconfirmed_off);
  EXPECT_EQ(unconfirmed_off.error().code(), ErrorCode::kProtocolError);
  EXPECT_TRUE(client.EnableDebug());
  EXPECT_TRUE(client.DisableDebug());

  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, RejectsMalformedCountsRowsAndNonFiniteScores) {
  const std::vector<std::pair<std::string, bool>> replies = {
      {"OK RESULTS nope\r\nEND\r\n", false},          {"OK RESULTS 1 extra\r\nitem 0.9\r\nEND\r\n", false},
      {"OK RESULTS 2\r\nitem 0.9\r\nEND\r\n", false}, {"OK RESULTS 1\r\nitem 0.9 extra\r\nEND\r\n", false},
      {"OK RESULTS 1\r\nitem nan\r\nEND\r\n", false}, {"OK RESULTS 1\r\nitem inf\r\nEND\r\n", false},
      {"OK RESULTS 2\r\nitem 0.9\r\n", true},
  };

  for (const auto& [reply, close_after_script] : replies) {
    nvecd::testing::CannedResponseServer server({reply}, close_after_script);
    ASSERT_GT(server.Port(), 0);

    ClientConfig config = CannedConfig(server);
    config.timeout_ms = 1000;
    NvecdClient client(config);
    ASSERT_TRUE(client.Connect());

    auto result = client.Simv({1.0F}, 1);
    ASSERT_FALSE(result) << reply;
    EXPECT_EQ(result.error().code(), ErrorCode::kProtocolError) << reply;
    client.Disconnect();
  }
}

TEST(NvecdClientSimProtocolTest, AServerClosingMidFrameIsReportedAsAnIncompleteResponse) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 2\r\nitem 0.9\r\n"}, true);
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 1000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Simv({1.0F}, 1);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kProtocolError);
  EXPECT_EQ(result.error().message(), "Server closed during an incomplete response");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, AReplyPastTheBufferLimitIsRefusedWithTheLimitInMiB) {
  nvecd::testing::FloodingPeer peer(transport::kMaxBufferedResponseBytes);
  ASSERT_GT(peer.Port(), 0);

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = peer.Port();
  config.timeout_ms = 5000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Simv({1.0F}, 1);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kProtocolError);
  EXPECT_EQ(result.error().message(), "Response exceeds 64 MiB limit");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, SharedParserRejectsExtraResultRowsAndMalformedDebugBlocks) {
  for (const std::string_view response : {
           "OK RESULTS 0\r\nextra 0.9",
           "OK RESULTS 0\r\nextra 0.9\r\nEND\r\n",
           "OK RESULTS 1\r\nitem 0.9\r\nextra 0.8",
           "OK RESULTS 1\r\nitem 0.9\r\nextra 0.8\r\nEND\r\n",
           "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 1\r\nfield: 1\r\nextra: 2",
           "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 1\r\nfield: 1\r\nextra: 2\r\nEND\r\n",
           "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG bad\r\n",
           "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG bad\r\nEND\r\n",
       }) {
    EXPECT_FALSE(transport::ParseSearchResponse(response)) << response;
  }
}

TEST(NvecdClientSimProtocolTest, ParseSearchResponseRequiresTheEndLineLastAndOnce) {
  EXPECT_TRUE(transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\nEND\r\n"));
  EXPECT_TRUE(transport::ParseSearchResponse("OK RESULTS 0\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\nEND\r\nOK\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\nEND\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\nEND 0.5\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 0\r\n"));
}

TEST(NvecdClientSimProtocolTest, ParseSearchResponseKeepsRowsNamedEnd) {
  const auto parsed = transport::ParseSearchResponse("OK RESULTS 1\r\nEND 0.5\r\nEND\r\n");
  ASSERT_TRUE(parsed);
  ASSERT_EQ(parsed->results.size(), 1U);
  EXPECT_EQ(parsed->results[0].id, "END");
  EXPECT_FLOAT_EQ(parsed->results[0].score, 0.5F);

  const auto explored = transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 1\r\nEND 1\r\nEND\r\n");
  ASSERT_TRUE(explored);
  ASSERT_EQ(explored->explored.size(), 1U);
  EXPECT_EQ(explored->explored[0].id, "END");
  EXPECT_FLOAT_EQ(explored->explored[0].score, 1.0F);
}

TEST(NvecdClientSimProtocolTest, RecBuildsTheWireCommand) {
  nvecd::testing::CannedResponseServer server(
      {"OK RESULTS 1\r\nitem 0.75\r\n# EXPLAIN 1\r\nitem event_score=0.75\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  RecOptions options;
  options.filter = "category:books";
  options.min_score = 0.125F;
  options.adaptive = false;
  options.exclude = {"seen", "private"};
  options.diversify = Diversify{"category", 2};
  options.explain = true;
  options.max_seeds = 4;
  options.exclude_seen = false;
  const auto result = client.Rec("reader", 3, SearchMode::kFusion, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->results.size(), 1U);
  EXPECT_EQ(result->results[0].id, "item");
  EXPECT_FLOAT_EQ(result->results[0].score, 0.75F);
  ASSERT_EQ(result->explain.size(), 1U);
  EXPECT_EQ(result->explain[0].id, "item");
  EXPECT_EQ(result->explain[0].event_score, 0.75F);
  EXPECT_FALSE(result->explain[0].vector_score.has_value());

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0],
            "REC reader 3 mode=fusion adaptive=off filter=category:books min_score=0.125 max_seeds=4 "
            "exclude_seen=off exclude=seen|private diversify=category:2 explain=on\r\n");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, TopBuildsTheWireCommand) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 1\r\npopular 12.5\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  FilterOptions options;
  options.filter = "active:true";
  options.exclude = {"seen", "blocked"};
  options.diversify = Diversify{"topic", 3};
  const auto result = client.Top(5, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->results.size(), 1U);
  EXPECT_EQ(result->results[0].id, "popular");
  EXPECT_FLOAT_EQ(result->results[0].score, 12.5F);

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "TOP 5 filter=active:true exclude=seen|blocked diversify=topic:3\r\n");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, FilterIsSentVerbatim) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Quoting inside a filter is the caller's, so a quoted value with a space goes out as written.
  SimvOptions options;
  options.filter = "category:\"two words\"";
  const auto result = client.Simv({1.0F}, 1, options);
  ASSERT_TRUE(result) << result.error().message();
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"SIMV 1 filter=category:\"two words\" 1\r\n"}));
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, ItemdelBuildsTheWireCommand) {
  nvecd::testing::CannedResponseServer server({"OK ITEMDEL\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto result = client.Itemdel("obsolete-item");
  ASSERT_TRUE(result) << result.error().message();
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "ITEMDEL obsolete-item\r\n");
  client.Disconnect();
}

TEST(NvecdClientFramingTest, CtxdelSendsTheCommand) {
  nvecd::testing::CannedResponseServer server({"OK CTXDEL\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto result = client.Ctxdel("ctx-a");
  ASSERT_TRUE(result) << result.error().message();
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "CTXDEL ctx-a\r\n");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, SearchOptionsSerializeExcludeDiversifyExplain) {
  nvecd::testing::CannedResponseServer server(
      {"OK RESULTS 1\r\nitem 0.9\r\n# EXPLAIN 1\r\nitem event_score=3.0\r\nEND\r\n", "OK RESULTS 0\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  SimOptions options;
  options.filter = "category:books";
  options.min_score = 0.25F;
  options.adaptive = false;
  options.exclude = {"seen", "private"};
  options.diversify = Diversify{"category", 2};
  options.explain = true;
  const auto result = client.Sim("item", 4, SearchMode::kFusion, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->results.size(), 1U);
  EXPECT_EQ(result->results[0].id, "item");
  ASSERT_EQ(result->explain.size(), 1U);
  EXPECT_EQ(result->explain[0].id, "item");
  EXPECT_EQ(result->explain[0].event_score, 3.0F);

  // '|' separates exclude members on the wire, so an id containing it is quoted.
  SimOptions piped;
  piped.exclude = {"a|b"};
  const auto quoted = client.Sim("item", 4, SearchMode::kFusion, piped);
  ASSERT_TRUE(quoted) << quoted.error().message();

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0],
            "SIM item 4 mode=fusion filter=category:books min_score=0.25 adaptive=off "
            "exclude=seen|private diversify=category:2 explain=on\r\n");
  EXPECT_EQ(commands[1], "SIM item 4 mode=fusion exclude=\"a|b\"\r\n");
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, SendsRankingOptions) {
  nvecd::testing::CannedResponseServer server({
      "OK RESULTS 1\r\nitem 0.9\r\nEND\r\n",
      "OK RESULTS 1\r\nitem 0.5\r\n# EXPLORE 0\r\nEND\r\n",
      "ERROR ARG Invalid explore value: nan:1 (expected <ratio>:<max_popularity>)\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  SimOptions sim_options;
  sim_options.events_norm = EventsNorm::kPopularity;
  sim_options.fusion_method = FusionMethod::kRrf;
  const auto sim = client.Sim("item", 4, SearchMode::kFusion, sim_options);
  ASSERT_TRUE(sim) << sim.error().message();
  EXPECT_TRUE(sim->explored.empty());

  // Values with no effect, such as explore=0:0 or the defaults, are still sent as written.
  RecOptions rec_options;
  rec_options.events_norm = EventsNorm::kNone;
  rec_options.fusion_method = FusionMethod::kLinear;
  rec_options.max_seeds = 2;
  rec_options.explore = Explore{0.0F, 0.0F};
  const auto rec = client.Rec("reader", 3, SearchMode::kFusion, rec_options);
  ASSERT_TRUE(rec) << rec.error().message();
  ASSERT_EQ(rec->results.size(), 1U);
  EXPECT_EQ(rec->results[0].id, "item");
  EXPECT_TRUE(rec->explored.empty());

  // The client does no range or number check; the server refuses the value.
  RecOptions not_a_number;
  not_a_number.explore = Explore{std::numeric_limits<float>::quiet_NaN(), 1.0F};
  const auto refused_by_server = client.Rec("reader", 3, SearchMode::kFusion, not_a_number);
  ASSERT_FALSE(refused_by_server);
  EXPECT_EQ(refused_by_server.error().code(), ErrorCode::kArg);
  EXPECT_EQ(refused_by_server.error().message(), "Invalid explore value: nan:1 (expected <ratio>:<max_popularity>)");

  EXPECT_EQ(server.Commands(),
            (std::vector<std::string>{
                "SIM item 4 mode=fusion events_norm=popularity fusion_method=rrf\r\n",
                "REC reader 3 mode=fusion max_seeds=2 explore=0:0 events_norm=none fusion_method=linear\r\n",
                "REC reader 3 mode=fusion explore=nan:1\r\n",
            }));
  client.Disconnect();
}

TEST(NvecdClientFramingTest, ParsesExplainBlock) {
  const std::string response =
      "OK RESULTS 2\r\nitem7 0.8421\r\nitem3 0.5010\r\n# EXPLAIN 2\r\n"
      "item7 event_score=12.5\r\nitem3 vector_score=0.9\r\n# DEBUG 2\r\nmode: fusion\r\nquery_time_us: 4\r\nEND\r\n";
  const auto parsed = transport::ParseSearchResponse(response);
  ASSERT_TRUE(parsed);
  ASSERT_EQ(parsed->results.size(), 2U);
  EXPECT_EQ(parsed->results[0].id, "item7");
  EXPECT_FLOAT_EQ(parsed->results[0].score, 0.8421F);
  EXPECT_EQ(parsed->results[1].id, "item3");
  EXPECT_FLOAT_EQ(parsed->results[1].score, 0.5010F);
  ASSERT_EQ(parsed->explain.size(), 2U);
  EXPECT_EQ(parsed->explain[0], "item7 event_score=12.5");
  EXPECT_EQ(parsed->explain[1], "item3 vector_score=0.9");
  EXPECT_EQ(parsed->explain_block, "# EXPLAIN 2\r\nitem7 event_score=12.5\r\nitem3 vector_score=0.9\r\n");
  EXPECT_EQ(parsed->debug_block, "# DEBUG 2\r\nmode: fusion\r\nquery_time_us: 4\r\n");

  const auto empty_explain = transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLAIN 0\r\nEND\r\n");
  ASSERT_TRUE(empty_explain);
  EXPECT_TRUE(empty_explain->results.empty());
  EXPECT_TRUE(empty_explain->explain.empty());
  EXPECT_EQ(empty_explain->explain_block, "# EXPLAIN 0\r\n");

  nvecd::testing::CannedResponseServer server({"OK DEBUG_ON\r\n", response});
  ASSERT_GT(server.Port(), 0);
  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.EnableDebug());
  SimOptions options;
  options.explain = true;
  const auto result = client.Sim("reader", 2, SearchMode::kFusion, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->explain.size(), 2U);
  EXPECT_EQ(result->explain[0].id, "item7");
  EXPECT_EQ(result->explain[0].event_score, 12.5F);
  EXPECT_FALSE(result->explain[0].vector_score.has_value());
  EXPECT_EQ(result->explain[1].id, "item3");
  EXPECT_EQ(result->explain[1].vector_score, 0.9F);
  EXPECT_FALSE(result->explain[1].event_score.has_value());
  ASSERT_TRUE(result->debug.has_value());
  EXPECT_EQ(result->debug->mode, "fusion");
  EXPECT_EQ(result->debug->query_time_us, 4U);
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0], "DEBUG ON\r\n");
  EXPECT_EQ(commands[1], "SIM reader 2 mode=fusion explain=on\r\n");
  client.Disconnect();
}

TEST(NvecdClientFramingTest, ReadsTheExploreBlock) {
  const std::string response =
      "OK RESULTS 1\r\nitem7 0.8421\r\n# EXPLAIN 1\r\nitem7 event_score=12.5\r\n"
      "# EXPLORE 2\r\ncold1 0.61\r\ncold2 0.4\r\n# DEBUG 1\r\nmode: fusion\r\nEND\r\n";
  const auto parsed = transport::ParseSearchResponse(response);
  ASSERT_TRUE(parsed);
  ASSERT_EQ(parsed->results.size(), 1U);
  EXPECT_EQ(parsed->results[0].id, "item7");
  EXPECT_EQ(parsed->explain_block, "# EXPLAIN 1\r\nitem7 event_score=12.5\r\n");
  EXPECT_TRUE(parsed->explore_block);
  ASSERT_EQ(parsed->explored.size(), 2U);
  EXPECT_EQ(parsed->explored[0].id, "cold1");
  EXPECT_FLOAT_EQ(parsed->explored[0].score, 0.61F);
  EXPECT_EQ(parsed->explored[1].id, "cold2");
  EXPECT_FLOAT_EQ(parsed->explored[1].score, 0.4F);
  EXPECT_EQ(parsed->debug_block, "# DEBUG 1\r\nmode: fusion\r\n");

  // A context without seeds answers with an empty block, which is distinct from no block.
  const auto empty_block = transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n");
  ASSERT_TRUE(empty_block);
  EXPECT_TRUE(empty_block->explore_block);
  EXPECT_TRUE(empty_block->explored.empty());
  const auto no_block = transport::ParseSearchResponse("OK RESULTS 0\r\nEND\r\n");
  ASSERT_TRUE(no_block);
  EXPECT_FALSE(no_block->explore_block);

  // Rows are held to the result-row shape, and the block never precedes EXPLAIN.
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 2\r\ncold1 0.6\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 1\r\ncold1 nan\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 1\r\ncold1\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse("OK RESULTS 0\r\n# EXPLORE 1\r\ncold1 0.6\r\nextra 0.1\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse(
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLORE 0\r\n# EXPLAIN 1\r\nitem event_score=1\r\nEND\r\n"));

  // The reply after the block stays aligned with the next command.
  const std::string rec_reply =
      "OK RESULTS 1\r\nitem7 0.8421\r\n# EXPLAIN 1\r\nitem7 event_score=12.5\r\n"
      "# EXPLORE 2\r\ncold1 0.61\r\ncold2 0.4\r\nEND\r\n";
  nvecd::testing::CannedResponseServer server({rec_reply, "OK RESULTS 1\r\npopular 12.5\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);
  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  RecOptions options;
  options.explain = true;
  options.explore = Explore{0.5F, 3.0F};
  const auto rec = client.Rec("reader", 3, SearchMode::kFusion, options);
  ASSERT_TRUE(rec) << rec.error().message();
  ASSERT_EQ(rec->results.size(), 1U);
  EXPECT_EQ(rec->results[0].id, "item7");
  ASSERT_EQ(rec->explain.size(), 1U);
  EXPECT_EQ(rec->explain[0].id, "item7");
  EXPECT_EQ(rec->explain[0].event_score, 12.5F);
  ASSERT_EQ(rec->explored.size(), 2U);
  EXPECT_EQ(rec->explored[0].id, "cold1");
  EXPECT_FLOAT_EQ(rec->explored[0].score, 0.61F);
  EXPECT_EQ(rec->explored[1].id, "cold2");
  EXPECT_FLOAT_EQ(rec->explored[1].score, 0.4F);
  const auto top = client.Top(1);
  ASSERT_TRUE(top) << top.error().message();
  ASSERT_EQ(top->results.size(), 1U);
  EXPECT_EQ(top->results[0].id, "popular");
  EXPECT_TRUE(top->explored.empty());
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{
                                   "REC reader 3 mode=fusion explore=0.5:3 explain=on\r\n",
                                   "TOP 1\r\n",
                               }));
  client.Disconnect();
}

TEST(NvecdClientSimProtocolTest, ExplainOffDoesNotWaitForABlock) {
  const std::string response = "OK RESULTS 1\r\nitem 0.9\r\nEND\r\n";
  nvecd::testing::CannedResponseServer server({response, response});
  ASSERT_GT(server.Port(), 0);
  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto duplicate_result = client.SendCommand("SIM item 1 explain=on explain=off");
  ASSERT_TRUE(duplicate_result) << duplicate_result.error().message();
  EXPECT_EQ(*duplicate_result, response.substr(0, response.size() - 2));

  const auto result = client.Sim("explain=on", 1, SearchMode::kVectors);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->results.size(), 1U);
  EXPECT_EQ(result->results[0].id, "item");
  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0], "SIM item 1 explain=on explain=off\r\n");
  EXPECT_EQ(commands[1], "SIM explain=on 1 mode=vectors\r\n");
  client.Disconnect();
}

TEST(NvecdClientFramingTest, RecAndTopRepliesAreReadWholeWithAndWithoutBlocks) {
  nvecd::testing::CannedResponseServer server({
      "OK DEBUG_ON\r\n",
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLAIN 1\r\nitem event_score=0.75\r\n# DEBUG 1\r\nmode: events\r\nEND\r\n",
      "OK RESULTS 0\r\n# EXPLAIN 0\r\n# DEBUG 0\r\nEND\r\n",
      "OK RESULTS 0\r\n# DEBUG 1\r\nmode: popularity\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.EnableDebug());

  RecOptions explained_options;
  explained_options.explain = true;
  const auto rec = client.Rec("reader", 2, SearchMode::kEvents, explained_options);
  ASSERT_TRUE(rec) << rec.error().message();
  ASSERT_EQ(rec->results.size(), 1U);
  ASSERT_EQ(rec->explain.size(), 1U);
  EXPECT_EQ(rec->explain[0].id, "item");
  EXPECT_EQ(rec->explain[0].event_score, 0.75F);
  ASSERT_TRUE(rec->debug.has_value());
  EXPECT_EQ(rec->debug->mode, "events");

  const auto empty_rec = client.Rec("reader", 2, SearchMode::kEvents, explained_options);
  ASSERT_TRUE(empty_rec) << empty_rec.error().message();
  EXPECT_TRUE(empty_rec->results.empty());
  EXPECT_TRUE(empty_rec->explain.empty());

  const auto top = client.Top(4);
  ASSERT_TRUE(top) << top.error().message();
  EXPECT_TRUE(top->results.empty());
  ASSERT_TRUE(top->debug.has_value());
  EXPECT_EQ(top->debug->mode, "popularity");

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 4U);
  EXPECT_EQ(commands[0], "DEBUG ON\r\n");
  EXPECT_EQ(commands[1], "REC reader 2 mode=events explain=on\r\n");
  EXPECT_EQ(commands[2], "REC reader 2 mode=events explain=on\r\n");
  EXPECT_EQ(commands[3], "TOP 4\r\n");
  client.Disconnect();
}

TEST(NvecdClientConfigTest, NumericWireAndResponseParsingIgnoreGlobalDecimalLocale) {
  const std::locale comma_locale(std::locale::classic(), new CommaDecimalPunct());
  GlobalLocaleGuard restore_locale(comma_locale);
  nvecd::testing::CannedResponseServer server({"OK VECSET\r\n", "OK RESULTS 1\r\nitem 0.75\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  ASSERT_TRUE(client.Vecset("item", {0.25F}));
  SimvOptions options;
  options.min_score = 0.375F;
  const auto result = client.Simv({0.5F}, 1, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->results.size(), 1U);
  EXPECT_FLOAT_EQ(result->results[0].score, 0.75F);

  const auto commands = server.Commands();
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0], "VECSET item 0.25\r\n");
  EXPECT_EQ(commands[1], "SIMV 1 min_score=0.375 0.5\r\n");
  client.Disconnect();
}

TEST(NvecdClientSaveTest, KeepsStartedSaveDistinctFromCompletedSave) {
  // A started save names a file that does not exist yet; a completed save
  // names one that is ready to load. Backup automation cannot tell the
  // difference if the client reports both the same way.
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_SAVED /tmp/nvecd-complete.dmp\r\n", "OK DUMP_SAVE_STARTED /tmp/nvecd-pending.dmp\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto completed = client.Save();
  ASSERT_TRUE(completed) << completed.error().message();
  EXPECT_EQ(completed->filepath, "/tmp/nvecd-complete.dmp");
  EXPECT_TRUE(completed->completed);

  auto started = client.Save();
  ASSERT_TRUE(started) << started.error().message();
  EXPECT_EQ(started->filepath, "/tmp/nvecd-pending.dmp");
  EXPECT_FALSE(started->completed);

  client.Disconnect();
}

TEST(NvecdClientSaveTest, SnapshotCommandsOutlastTheConfiguredTimeoutAndRestoreIt) {
  // DUMP LOAD can run far longer than a query, so the receive deadline is
  // raised for it alone; the next ordinary command is back on the configured one.
  nvecd::testing::CannedResponseServer server({"OK DUMP_LOADED /tmp/slow.dmp\r\n", "END\r\n"},
                                              /*close_after_script=*/false, std::chrono::milliseconds(600));
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 200;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto loaded = client.Load("/tmp/slow.dmp");
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_EQ(*loaded, "/tmp/slow.dmp");

  const auto info = client.SendCommand("INFO");
  ASSERT_FALSE(info);
  EXPECT_EQ(info.error().code(), ErrorCode::kTimeout) << info.error().message();
}

TEST(NvecdClientErrorParsingTest, ErrorBodyKeepsRepliesWithoutTheErrorPrefixWhole) {
  EXPECT_EQ(transport::ErrorBody("ERROR NOTFOUND Item not found"), "NOTFOUND Item not found");
  EXPECT_EQ(transport::ErrorBody("ERROR"), "ERROR");
  EXPECT_EQ(transport::ErrorBody("-ERR unauthorized"), "-ERR unauthorized");
}

TEST(NvecdClientErrorParsingTest, EveryMethodSurvivesTheDocumentedErrorShapes) {
  // A bare "ERROR" is five bytes. Taking the body as substr(6) threw
  // std::out_of_range straight out of a library whose contract is to report
  // failures through Expected and never throw - across the C ABI that is
  // undefined behaviour. A reply without a known class token reaches the
  // caller as kUnknownServerError with its first word as the context,
  // whichever method parsed it, so that a non-conforming peer or a corrupted
  // stream cannot make one method behave differently from another.
  nvecd::testing::CannedResponseServer server(
      {"ERROR\r\n", "-ERR unauthorized\r\n", "(error) broken\r\n", "ERROR\r\n", "ERROR NOTFOUND Item not found\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 2000;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto vecset = client.Vecset("item", {1.0F, 0.0F, 0.0F});
  ASSERT_FALSE(vecset);
  EXPECT_EQ(vecset.error().code(), ErrorCode::kUnknownServerError);
  EXPECT_EQ(vecset.error().message(), "ERROR") << "a body-less error keeps its text instead of reading past the end";
  EXPECT_EQ(vecset.error().context(), "ERROR");

  const auto info = client.Info();
  ASSERT_FALSE(info);
  EXPECT_EQ(info.error().code(), ErrorCode::kUnknownServerError)
      << "-ERR is a documented error shape, not a protocol error";
  EXPECT_EQ(info.error().message(), "-ERR unauthorized");
  EXPECT_EQ(info.error().context(), "-ERR");

  const auto get_config = client.GetConfig();
  ASSERT_FALSE(get_config);
  EXPECT_EQ(get_config.error().code(), ErrorCode::kUnknownServerError);
  EXPECT_EQ(get_config.error().message(), "(error) broken");
  EXPECT_EQ(get_config.error().context(), "(error)");

  const auto save = client.Save();
  ASSERT_FALSE(save);
  EXPECT_EQ(save.error().code(), ErrorCode::kUnknownServerError);
  EXPECT_EQ(save.error().message(), "ERROR");

  // The ordinary shape maps its class token to a code and keeps only the text after it.
  const auto vecdel = client.Vecdel("item");
  ASSERT_FALSE(vecdel);
  EXPECT_EQ(vecdel.error().code(), ErrorCode::kNotFound);
  EXPECT_EQ(vecdel.error().message(), "Item not found");
  EXPECT_TRUE(vecdel.error().context().empty());

  client.Disconnect();
}

//
// Connection tests
//

TEST_F(NvecdClientTest, ConnectSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  auto result = client.Connect();
  ASSERT_TRUE(result) << "Connect failed: " << result.error().message();
  EXPECT_TRUE(client.IsConnected());

  client.Disconnect();
  EXPECT_FALSE(client.IsConnected());
}

TEST_F(NvecdClientTest, ConnectInvalidPort) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = 1;  // Invalid port

  NvecdClient client(config);
  auto result = client.Connect();
  EXPECT_FALSE(result);
  EXPECT_FALSE(client.IsConnected());
}

TEST_F(NvecdClientTest, ConnectAcceptsAHostnameAsWellAsANumericAddress) {
  // The documented host parameter is a hostname or a numeric address, and the
  // header's own example passes "localhost". Both spellings reach the same
  // server, so neither can be refused before a connection is attempted.
  ClientConfig config;
  config.host = "localhost";
  config.port = port_;

  NvecdClient client(config);
  auto result = client.Connect();
  ASSERT_TRUE(result) << "Connect failed: " << result.error().message();
  EXPECT_TRUE(client.IsConnected());
  EXPECT_TRUE(client.Info()) << "A hostname connection must carry commands like a numeric one";

  client.Disconnect();
}

TEST(NvecdClientConnectTest, UnresolvableHostFailsAsAConnectionFailure) {
  // The .invalid top-level domain is reserved precisely so it never resolves.
  ClientConfig config;
  config.host = "nvecd-no-such-host.invalid";
  config.port = 11017;
  config.timeout_ms = 1000;

  NvecdClient client(config);
  auto result = client.Connect();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kConnectionFailed);
  // The message has to name the resolution failure: a caller that reads
  // "invalid address" looks for a typo in an address it never supplied.
  EXPECT_NE(result.error().message().find("Failed to resolve host"), std::string::npos)
      << "message was: " << result.error().message();
  EXPECT_EQ(result.error().message().find("Invalid address"), std::string::npos)
      << "message was: " << result.error().message();
  EXPECT_FALSE(client.IsConnected());
}

TEST(NvecdClientAuthTest, AuthPreservesWhitespacePassword) {
  config::Config server_config;
  server_config.api.tcp.port = 0;
  server_config.api.http.enabled = false;
  server_config.network.allow_cidrs = {"127.0.0.1/32"};
  server_config.security.requirepass = " leading  and trailing ";
  const auto snapshot_dir =
      std::filesystem::temp_directory_path() / ("nvecd_client_auth_snapshots_" + std::to_string(::getpid()));
  std::filesystem::remove_all(snapshot_dir);
  server_config.snapshot.dir = snapshot_dir.string();

  server::NvecdServer server(server_config);
  ASSERT_TRUE(server.Start());

  ClientConfig client_config;
  client_config.host = "127.0.0.1";
  client_config.port = server.GetPort();
  NvecdClient client(client_config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Auth(server_config.security.requirepass));
  EXPECT_TRUE(client.Vecset("authorized", {1.0F, 0.0F, 0.0F}));

  client.Disconnect();
  server.Stop();
  std::filesystem::remove_all(snapshot_dir);
}

//
// EVENT command tests
//

TEST_F(NvecdClientTest, EventSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Event("ctx123", EventType::kAdd, "vec456", 95);  // NOLINT
  EXPECT_TRUE(result) << "Event failed: " << result.error().message();
}

TEST_F(NvecdClientTest, EventInvalidScore) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Event("ctx123", EventType::kAdd, "vec456", 150);  // NOLINT - invalid score
  EXPECT_FALSE(result);
}

//
// VECSET command tests
//

TEST_F(NvecdClientTest, VecsetSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  std::vector<float> vec = {0.1F, 0.2F, 0.3F};
  auto result = client.Vecset("vec1", vec);
  EXPECT_TRUE(result) << "Vecset failed: " << result.error().message();
}

TEST_F(NvecdClientTest, VecsetEmptyVector) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  std::vector<float> vec;
  auto result = client.Vecset("vec1", vec);
  EXPECT_FALSE(result);
}

TEST_F(NvecdClientTest, VecdelRemovesVector) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Vecset("delete_me", {1.0F, 0.0F, 0.0F}));
  EXPECT_TRUE(client.Vecdel("delete_me"));
  EXPECT_TRUE(client.Vecdel("delete_me"));
}

//
// SIM command tests
//

TEST_F(NvecdClientTest, SimSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Register vectors
  std::vector<float> vec1 = {1.0F, 0.0F, 0.0F};
  std::vector<float> vec2 = {0.9F, 0.1F, 0.0F};  // NOLINT
  auto vec1_result = client.Vecset("vec1", vec1);
  ASSERT_TRUE(vec1_result) << "Vecset vec1 failed: " << vec1_result.error().message();

  auto vec2_result = client.Vecset("vec2", vec2);
  ASSERT_TRUE(vec2_result) << "Vecset vec2 failed: " << vec2_result.error().message();

  // Search
  auto result = client.Sim("vec1", 10, SearchMode::kVectors);  // NOLINT
  ASSERT_TRUE(result) << "Sim failed: " << result.error().message();

  EXPECT_GE(result->results.size(), 1) << "Expected at least vec2 in results";
  if (!result->results.empty()) {
    EXPECT_EQ(result->results[0].id, "vec2");  // vec2 should be most similar (self is skipped)
  }
}

TEST_F(NvecdClientTest, SimUnknownIdIsEmpty) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Sim("nonexistent", 10, SearchMode::kVectors);  // NOLINT
  ASSERT_TRUE(result) << result.error().message();
  EXPECT_TRUE(result->results.empty());
}

//
// SIMV command tests
//

TEST_F(NvecdClientTest, SimvSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Register vectors
  std::vector<float> vec1 = {1.0F, 0.0F, 0.0F};
  auto vec1_result = client.Vecset("vec1", vec1);
  ASSERT_TRUE(vec1_result) << "Vecset vec1 failed: " << vec1_result.error().message();

  // Search by vector
  std::vector<float> query = {0.9F, 0.1F, 0.0F};  // NOLINT
  auto result = client.Simv(query, 10);           // NOLINT
  ASSERT_TRUE(result) << "Simv failed: " << result.error().message();

  EXPECT_GE(result->results.size(), 1);
  if (!result->results.empty()) {
    EXPECT_EQ(result->results[0].id, "vec1");
  }
}

//
// METASET command tests
//

TEST_F(NvecdClientTest, MetasetSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // The item must exist before metadata can be attached.
  std::vector<float> vec = {0.1F, 0.2F, 0.3F};
  ASSERT_TRUE(client.Vecset("item1", vec));

  auto result = client.Metaset("item1", Metadata{{"category", std::string("electronics")}, {"active", true}});
  EXPECT_TRUE(result) << "Metaset failed: " << result.error().message();
}

TEST_F(NvecdClientTest, MetasetWithoutVectorSucceeds) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Metadata belongs to the item, so no VECSET is required first.
  auto result = client.Metaset("ghost", Metadata{{"category", std::string("electronics")}});
  EXPECT_TRUE(result) << "Metaset failed: " << result.error().message();
}

TEST_F(NvecdClientTest, MetasetEnablesFilteredSim) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  std::vector<float> vec1 = {1.0F, 0.0F, 0.0F};
  std::vector<float> vec2 = {0.9F, 0.1F, 0.0F};  // NOLINT
  ASSERT_TRUE(client.Vecset("vec1", vec1));
  ASSERT_TRUE(client.Vecset("vec2", vec2));
  ASSERT_TRUE(client.Metaset("vec2", Metadata{{"category", std::string("books")}}));

  // Filter to a category vec2 does not have — vec2 must be excluded.
  SimOptions options;
  options.filter = "category:music";
  auto result = client.Sim("vec1", 10, SearchMode::kVectors, options);  // NOLINT
  ASSERT_TRUE(result) << "Sim failed: " << result.error().message();
  for (const auto& item : result->results) {
    EXPECT_NE(item.id, "vec2") << "vec2 should be filtered out by category:music";
  }

  // The matching filter must return vec2, which fails if METASET stored nothing.
  options.filter = "category:books";
  auto matching = client.Sim("vec1", 10, SearchMode::kVectors, options);  // NOLINT
  ASSERT_TRUE(matching) << "Sim failed: " << matching.error().message();
  ASSERT_EQ(matching->results.size(), 1U);
  EXPECT_EQ(matching->results[0].id, "vec2");
}

//
// AUTH command tests
//

TEST_F(NvecdClientTest, AuthNoPasswordConfigured) {
  // The test server has no requirepass set, so AUTH returns "OK AUTH no_password_required".
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Auth("anything");
  EXPECT_TRUE(result) << "Auth failed: " << result.error().message();
}

TEST_F(NvecdClientTest, ConcurrentCallsOnOneClientRemainResponseAligned) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  constexpr size_t kCallerCount = 24;
  std::vector<std::future<bool>> calls;
  calls.reserve(kCallerCount);
  for (size_t index = 0; index < kCallerCount; ++index) {
    calls.emplace_back(std::async(std::launch::async, [&client]() {
      const auto info = client.Info();
      return info.has_value() && !info->version.empty();
    }));
  }
  for (auto& call : calls) {
    EXPECT_TRUE(call.get());
  }
  EXPECT_TRUE(client.IsConnected());
}

//
// CACHE command tests
//

TEST_F(NvecdClientTest, CacheCommands) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto stats = client.CacheStats();
  ASSERT_TRUE(stats) << "CacheStats failed: " << stats.error().message();
  EXPECT_NE(stats->find("CACHE_STATS"), std::string::npos);
  auto typed_stats = client.GetCacheStatistics();
  ASSERT_TRUE(typed_stats) << "GetCacheStatistics failed: " << typed_stats.error().message();

  EXPECT_TRUE(client.CacheClear()) << "CacheClear failed";
  EXPECT_TRUE(client.CacheEnable()) << "CacheEnable failed";
  EXPECT_TRUE(client.CacheDisable()) << "CacheDisable failed";
}

TEST(NvecdClientSimpleResponseTest, AuthAcceptsOkAuthReplies) {
  for (const std::string& reply : {std::string("OK AUTH\r\n"), std::string("OK AUTH no_password_required\r\n")}) {
    nvecd::testing::CannedResponseServer server({reply});
    ASSERT_GT(server.Port(), 0);

    ClientConfig config = CannedConfig(server);
    NvecdClient client(config);
    ASSERT_TRUE(client.Connect());

    const auto result = client.Auth("secret");
    EXPECT_TRUE(result) << reply << ": " << (result ? "" : result.error().message());
    client.Disconnect();
  }
}

TEST(NvecdClientSimpleResponseTest, PlusOkIsNotASuccessStatus) {
  nvecd::testing::CannedResponseServer server({"+OK\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  ClientConfig config = CannedConfig(server);
  config.timeout_ms = 1000;
  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  const auto result = client.Auth("secret");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), ErrorCode::kProtocolError);
  client.Disconnect();
}

TEST(NvecdClientSimpleResponseTest, SuccessStatusRequiresATokenBoundary) {
  for (const std::string& reply : {std::string("OKAY\r\n"), std::string("OKsuffix\r\n"), std::string("+OKAY\r\n")}) {
    nvecd::testing::CannedResponseServer server({reply});
    ASSERT_GT(server.Port(), 0);

    ClientConfig config = CannedConfig(server);
    NvecdClient client(config);
    ASSERT_TRUE(client.Connect());

    const auto result = client.Vecdel("item");
    ASSERT_FALSE(result) << reply;
    EXPECT_EQ(result.error().code(), ErrorCode::kProtocolError) << reply;
    client.Disconnect();
  }
}

//
// DUMP STATUS command tests
//

TEST_F(NvecdClientTest, DumpStatusSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.DumpStatus();
  ASSERT_TRUE(result) << "DumpStatus failed: " << result.error().message();
  EXPECT_NE(result->find("status:"), std::string::npos);

  auto typed = client.GetDumpStatus();
  ASSERT_TRUE(typed) << "GetDumpStatus failed: " << typed.error().message();
  EXPECT_EQ(typed->status, DumpState::kIdle) << "lock mode has no background writer";
}

//
// SIMV options / float precision tests
//

TEST_F(NvecdClientTest, SimvWithMinScoreOption) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  std::vector<float> vec1 = {1.0F, 0.0F, 0.0F};
  std::vector<float> vec2 = {0.0F, 1.0F, 0.0F};  // Orthogonal to the query
  ASSERT_TRUE(client.Vecset("vec1", vec1));
  ASSERT_TRUE(client.Vecset("vec2", vec2));

  // A high min_score must exclude the orthogonal/low-score item. This only
  // works if the client actually serialized "min_score=" into the SIMV command.
  std::vector<float> query = {1.0F, 0.0F, 0.0F};
  SimvOptions options;
  options.min_score = 0.99F;                      // NOLINT
  auto result = client.Simv(query, 10, options);  // NOLINT
  ASSERT_TRUE(result) << "Simv failed: " << result.error().message();
  for (const auto& item : result->results) {
    EXPECT_GE(item.score, 0.99F) << "min_score filter was not applied server-side";
    EXPECT_NE(item.id, "vec2") << "orthogonal vec2 should be excluded by min_score";
  }
  bool found_vec1 = false;
  for (const auto& item : result->results) {
    found_vec1 = found_vec1 || item.id == "vec1";
  }
  EXPECT_TRUE(found_vec1) << "the identical vec1 must survive the min_score filter";
}

TEST_F(NvecdClientTest, FloatPrecisionRoundTrips) {
  // A value whose 9th significant digit matters: 6-digit serialization would
  // perturb the stored vector. With round-trippable precision, a self-query
  // against the identical stored vector yields a near-perfect score.
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  std::vector<float> precise = {0.123456789F, 0.987654321F, 0.135792468F};
  ASSERT_TRUE(client.Vecset("precise1", precise));

  // Query with the exact same components. If serialization round-trips, the
  // normalized self-similarity is ~1.0.
  auto result = client.Simv(precise, 5);  // NOLINT
  ASSERT_TRUE(result) << "Simv failed: " << result.error().message();
  ASSERT_FALSE(result->results.empty());
  bool found = false;
  for (const auto& item : result->results) {
    if (item.id == "precise1") {
      found = true;
      EXPECT_NEAR(item.score, 1.0F, 1e-4F) << "stored vector was perturbed during serialization";
    }
  }
  EXPECT_TRUE(found) << "precise1 should be returned for its own query vector";
}

//
// INFO command tests
//

TEST_F(NvecdClientTest, InfoSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.Info();
  ASSERT_TRUE(result) << "Info failed: " << result.error().message();

  EXPECT_FALSE(result->version.empty());
  // Uptime is counted from server start, so it cannot exceed the time since the fixture began starting it.
  EXPECT_LE(result->uptime_seconds, SecondsSinceServerStart());
}

TEST_F(NvecdClientTest, InfoParsesRealKeysToNonZero) {
  // Regression for the key-name drift: the client previously read keys the
  // server never emits (total_requests / co_occurrence_entries), leaving the
  // fields at 0. Drive some traffic and confirm the correctly named fields are
  // populated from the server's actual INFO output.
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Generate commands and an indexed item so tracked_ids/command counters move.
  std::vector<float> vec = {0.5F, 0.5F, 0.5F};
  ASSERT_TRUE(client.Vecset("metric_item", vec));
  // Two distinct items in one context register a co-occurrence pair, so
  // tracked_ids becomes non-zero.
  ASSERT_TRUE(client.Event("ctxA", EventType::kAdd, "metric_item", 50));   // NOLINT
  ASSERT_TRUE(client.Event("ctxA", EventType::kAdd, "metric_item2", 60));  // NOLINT
  // A deleted item, and one event the server drops because of it.
  ASSERT_TRUE(client.Event("ctxB", EventType::kAdd, "metric_doomed", 40));  // NOLINT
  ASSERT_TRUE(client.Itemdel("metric_doomed"));
  ASSERT_TRUE(client.Event("ctxB", EventType::kAdd, "metric_doomed", 40));  // NOLINT

  auto result = client.Info();
  ASSERT_TRUE(result) << "Info failed: " << result.error().message();

  EXPECT_GT(result->total_commands_processed, 0U) << "total_commands_processed should be parsed from INFO";
  EXPECT_GT(result->vectors, 0U) << "vectors should reflect the registered vector";
  EXPECT_GT(result->tracked_ids, 0U) << "tracked_ids should reflect co-occurrence IDs";
  EXPECT_EQ(result->deleted_items, 1U) << "deleted_items should be parsed from INFO";
  EXPECT_EQ(result->deleted_item_events_dropped, 1U) << "deleted_item_events_dropped should be parsed from INFO";
}

//
// CONFIG command tests
//

TEST_F(NvecdClientTest, GetConfigSuccess) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto result = client.GetConfig();
  ASSERT_TRUE(result) << "GetConfig failed: " << result.error().message();
  EXPECT_FALSE(result->empty());
}

//
// DEBUG command tests
//

TEST_F(NvecdClientTest, DebugCommands) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  auto enable_result = client.EnableDebug();
  EXPECT_TRUE(enable_result) << "EnableDebug failed: " << enable_result.error().message();

  auto disable_result = client.DisableDebug();
  EXPECT_TRUE(disable_result) << "DisableDebug failed: " << disable_result.error().message();
}

TEST_F(NvecdClientTest, DebugSimilarityConsumesBlockBeforeNextCommand) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Vecset("debug_a", {1.0F, 0.0F, 0.0F}));
  ASSERT_TRUE(client.Vecset("debug_b", {0.9F, 0.1F, 0.0F}));
  ASSERT_TRUE(client.EnableDebug());

  auto similarity = client.Sim("debug_a", 1, SearchMode::kVectors);
  ASSERT_TRUE(similarity) << similarity.error().message();
  ASSERT_EQ(similarity->results.size(), 1U);

  // This command used to consume the first leftover DEBUG line as its reply.
  EXPECT_TRUE(client.Vecset("after_debug", {0.0F, 1.0F, 0.0F}));
  EXPECT_TRUE(client.DisableDebug());
}

//
// DUMP command tests (basic smoke tests)
//

TEST_F(NvecdClientTest, DumpCommandsBasic) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());

  // Save with default filename. This fixture runs the server in lock mode, so
  // the snapshot is complete by the time the command returns.
  auto save_result = client.Save("");
  ASSERT_TRUE(save_result) << "Save failed: " << save_result.error().message();
  EXPECT_FALSE(save_result->filepath.empty());
  EXPECT_EQ(save_result->filepath.find("OK DUMP_SAVED"), std::string::npos);
  EXPECT_TRUE(save_result->completed) << "lock mode finishes the snapshot before replying";

  // A returned save path is directly consumable by Load(); both APIs strip
  // their protocol status prefixes rather than leaking them to callers.
  auto load_result = client.Load(save_result->filepath);
  ASSERT_TRUE(load_result) << "Load failed: " << load_result.error().message();
  EXPECT_EQ(load_result->find("OK DUMP_LOADED"), std::string::npos);
  EXPECT_TRUE(std::filesystem::equivalent(*load_result, save_result->filepath));
}

TEST_F(NvecdClientTest, VerifyAcceptsAValidSnapshotAndRejectsAMissingFile) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = port_;

  NvecdClient client(config);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Vecset("verify_item", {1.0F, 0.0F, 0.0F}));

  auto save_result = client.Save("");
  ASSERT_TRUE(save_result) << save_result.error().message();
  ASSERT_TRUE(save_result->completed);

  auto verified = client.DumpVerify(save_result->filepath);
  ASSERT_TRUE(verified) << verified.error().message();

  auto missing = client.DumpVerify("no_such_snapshot.dmp");
  ASSERT_FALSE(missing);
  ASSERT_EQ(utils::ClassifyErrorCode(utils::ErrorCode::kStorageFileNotFound), utils::ErrorClass::kNotFound);
  EXPECT_EQ(missing.error().code(), ErrorCode::kNotFound) << missing.error().message();
}
