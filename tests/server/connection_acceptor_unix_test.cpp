/**
 * @file connection_acceptor_unix_test.cpp
 * @brief Unit tests for Unix domain socket functionality in ConnectionAcceptor and NvecdServer
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../utils/private_directory.h"
#include "config/config.h"
#include "log_capture.h"
#include "server/connection_acceptor.h"
#include "server/connection_budget.h"
#include "server/nvecd_server.h"
#include "server/replication/protocol.h"
#include "server/server_types.h"
#include "storage/snapshot_format.h"
#include "storage/wal.h"
#include "utils/network_utils.h"

namespace fs = std::filesystem;

// ============================================================================
// Test fixture
// ============================================================================

class ConnectionAcceptorUnixTest : public ::testing::Test {
 protected:
  void SetUp() override {
    test_directory_ = fs::temp_directory_path() /
                      ("nvecd_uds_test_" + std::to_string(getpid()) + "_" + std::to_string(test_counter_++));
    nvecd::test::CreatePrivateDirectories(test_directory_);
    fs::permissions(test_directory_, fs::perms::owner_all, fs::perm_options::replace);
    socket_path_ = (test_directory_ / "server.sock").string();
  }

  void TearDown() override { fs::remove_all(test_directory_); }

  nvecd::server::ServerConfig MakeUdsConfig() {
    nvecd::server::ServerConfig config;
    config.unix_socket_path = socket_path_;
    config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    return config;
  }

  nvecd::server::ServerConfig MakeTcpConfig() {
    nvecd::server::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    return config;
  }

  /// Helper: connect to UDS and send a command, returning the response
  std::string SendUdsCommand(const std::string& path, const std::string& command) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) {
      return "";
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                sizeof(addr)) < 0) {
      close(sock);
      return "";
    }

    // Set recv timeout
    struct timeval tv {};
    tv.tv_sec = 5;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string request = command + "\r\n";
    send(sock, request.c_str(), request.length(), 0);

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers)
    char buffer[4096];
    ssize_t received = recv(sock, buffer, sizeof(buffer) - 1, 0);
    close(sock);

    if (received <= 0) {
      return "";
    }
    buffer[received] = '\0';
    return std::string(buffer);
  }

  int ConnectUds(const std::string& path) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                sizeof(addr)) < 0) {
      close(sock);
      return -1;
    }
    return sock;
  }

  int ConnectTcp(uint16_t port) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                sizeof(addr)) < 0) {
      close(sock);
      return -1;
    }
    return sock;
  }

  /// Everything the server sends until it closes the connection; empty when it never closes within the timeout.
  static std::string ReadUntilClosed(int sock) {
    std::string received;
    while (true) {
      pollfd poll_fd{sock, POLLIN, 0};
      if (poll(&poll_fd, 1, 2000) <= 0) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
        return "<timeout>";
      }
      char buffer[256];  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
      const ssize_t count = recv(sock, buffer, sizeof(buffer), 0);
      if (count <= 0) {
        return received;
      }
      received.append(buffer, static_cast<size_t>(count));
    }
  }

  static constexpr const char* kBudgetRefusal =
      "ERROR SERVER_BUSY Too many connections (performance.max_connections)\r\n";

  /// Send INFO and wait for any reply, proving the server registered the connection.
  static bool Roundtrip(int sock) {
    const std::string request = "INFO\r\n";
    if (send(sock, request.c_str(), request.length(), 0) < 0) {
      return false;
    }
    pollfd poll_fd{sock, POLLIN, 0};
    if (poll(&poll_fd, 1, 2000) <= 0) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
      return false;
    }
    char buffer[64];  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    return recv(sock, buffer, sizeof(buffer), 0) > 0;
  }

  std::string socket_path_;
  fs::path test_directory_;
  static int test_counter_;
};

int ConnectionAcceptorUnixTest::test_counter_ = 0;

// ============================================================================
// Test 1: StartAndStopUnixSocket
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, StartAndStopUnixSocket) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << "Start failed: " << result.error().message();

  EXPECT_TRUE(acceptor.IsRunning());
  EXPECT_TRUE(acceptor.IsUnixSocket());
  EXPECT_TRUE(fs::exists(socket_path_));

  acceptor.Stop();

  EXPECT_FALSE(acceptor.IsRunning());
  EXPECT_FALSE(fs::exists(socket_path_));
}

// ============================================================================
// Test 2: IsUnixSocket_True
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, IsUnixSocket_True) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << "Start failed: " << result.error().message();

  EXPECT_TRUE(acceptor.IsUnixSocket());

  acceptor.Stop();
}

// ============================================================================
// Test 3: IsUnixSocket_False
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, IsUnixSocket_False) {
  auto config = MakeTcpConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << "Start failed: " << result.error().message();

  EXPECT_FALSE(acceptor.IsUnixSocket());

  acceptor.Stop();
}

// ============================================================================
// Test 4: StaleSocketCleanup
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, RegularFileAtSocketPathIsPreservedAndRejected) {
  {
    std::ofstream ofs(socket_path_);
    ASSERT_TRUE(ofs.good()) << "Failed to create stale file at " << socket_path_;
  }
  ASSERT_TRUE(fs::exists(socket_path_));

  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(fs::exists(socket_path_));
  EXPECT_TRUE(fs::is_regular_file(socket_path_));
}

TEST_F(ConnectionAcceptorUnixTest, OwnedStaleSocketIsRemovedByIdentity) {
  const int stale_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  ASSERT_GE(stale_fd, 0);
  struct sockaddr_un stale_address {};
  stale_address.sun_family = AF_UNIX;
  std::strncpy(stale_address.sun_path, socket_path_.c_str(), sizeof(stale_address.sun_path) - 1);
  ASSERT_EQ(::bind(stale_fd, reinterpret_cast<sockaddr*>(&stale_address), sizeof(stale_address)), 0);
  ::close(stale_fd);

  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_TRUE(acceptor.IsRunning());
  EXPECT_TRUE(fs::is_socket(socket_path_));

  acceptor.Stop();
}

TEST_F(ConnectionAcceptorUnixTest, StopPreservesReplacementAtSocketPath) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);
  ASSERT_TRUE(acceptor.Start());

  ASSERT_EQ(::unlink(socket_path_.c_str()), 0);
  {
    std::ofstream replacement(socket_path_);
    ASSERT_TRUE(replacement.good());
    replacement << "preserve me";
  }
  acceptor.Stop();

  EXPECT_TRUE(fs::is_regular_file(socket_path_));
}

// ============================================================================
// Test 5: PathTooLongError
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, PathTooLongError) {
  // Create a path longer than sockaddr_un.sun_path (typically 104 on macOS, 108 on Linux)
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers)
  std::string long_path = "/tmp/" + std::string(200, 'x') + ".sock";

  nvecd::server::ServerConfig config;
  config.unix_socket_path = long_path;
  config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)

  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  EXPECT_FALSE(result.has_value()) << "Start should fail for path exceeding sun_path limit";
}

// ============================================================================
// Test 6: SocketFileRemovedOnStop
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, SocketFileRemovedOnStop) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << "Start failed: " << result.error().message();

  // Verify socket file exists while running
  ASSERT_TRUE(fs::exists(socket_path_));

  acceptor.Stop();

  // Verify socket file is removed after stop
  EXPECT_FALSE(fs::exists(socket_path_));
}

// ============================================================================
// Test 7: AcceptsUnixConnection
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, AcceptsUnixConnection) {
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.api.tcp.bind = "127.0.0.1";
  config.api.tcp.port = 0;
  config.api.unix_socket.path = socket_path_;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.perf.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;
  config.events.context_buffer_size = 100;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.default_top_k = 10;     // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.max_top_k = 100;        // NOLINT(cppcoreguidelines-avoid-magic-numbers)

  auto server = std::make_unique<nvecd::server::NvecdServer>(config);
  ASSERT_TRUE(server->Start().has_value());

  // Allow server to stabilize
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers)
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Send INFO command via Unix domain socket
  std::string response = SendUdsCommand(socket_path_, "INFO");
  EXPECT_FALSE(response.empty()) << "Expected non-empty response from UDS connection";
  EXPECT_NE(response.find("OK INFO"), std::string::npos) << "Response should contain 'OK INFO', got: " << response;

  server->Stop();
}

TEST_F(ConnectionAcceptorUnixTest, UnixConnectionsDoNotUseBogusIpRateLimitKey) {
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.api.tcp.port = 0;
  config.api.unix_socket.path = socket_path_;
  config.perf.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;
  config.events.context_buffer_size = 100;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.default_top_k = 10;     // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.max_top_k = 100;        // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.api.rate_limiting.enabled = true;
  config.api.rate_limiting.capacity = 1;
  config.api.rate_limiting.refill_rate = 1;
  config.api.rate_limiting.max_clients = 1;

  auto server = std::make_unique<nvecd::server::NvecdServer>(config);
  ASSERT_TRUE(server->Start().has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // UDS authorization is governed by the socket file permissions. It must not
  // be reinterpreted as a made-up IPv4 identity that exhausts a shared bucket.
  EXPECT_NE(SendUdsCommand(socket_path_, "INFO").find("OK INFO"), std::string::npos);
  EXPECT_NE(SendUdsCommand(socket_path_, "INFO").find("OK INFO"), std::string::npos);

  server->Stop();
}

// ============================================================================
// Test 8: SocketPermissions
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, SocketPermissions) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  auto result = acceptor.Start();
  ASSERT_TRUE(result.has_value()) << "Start failed: " << result.error().message();

  struct stat st {};
  ASSERT_EQ(stat(socket_path_.c_str(), &st), 0) << "Failed to stat socket file";

  // Check permission bits (mask with 0777 to get permission bits only)
  // Socket should be accessible by owner and group only (0770)
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers)
  EXPECT_EQ(st.st_mode & 0777, 0770) << "Socket permissions should be 0770, got: " << std::oct << (st.st_mode & 0777);

  acceptor.Stop();
}

// ============================================================================
// Test 9: Shared connection budget across listeners
// ============================================================================

TEST_F(ConnectionAcceptorUnixTest, SharedBudgetGatesAdmissionAndIsReturnedOnClose) {
  auto config = MakeUdsConfig();
  nvecd::server::ConnectionAcceptor acceptor(config);

  std::atomic<int> handled{0};
  acceptor.SetReactorHandler([&](int fd) {
    ++handled;
    close(fd);
    acceptor.RemoveConnection(fd);
    return true;
  });
  // Another listener already holds the whole budget.
  auto budget = std::make_shared<nvecd::server::ConnectionBudget>(2);
  ASSERT_TRUE(budget->TryAcquire());
  ASSERT_TRUE(budget->TryAcquire());
  acceptor.SetConnectionBudget(budget);
  ASSERT_TRUE(acceptor.Start().has_value());

  int refused = ConnectUds(socket_path_);
  ASSERT_GE(refused, 0);
  EXPECT_EQ(ReadUntilClosed(refused), kBudgetRefusal);
  close(refused);
  EXPECT_EQ(handled.load(), 0);

  budget->Release();
  int admitted = ConnectUds(socket_path_);
  ASSERT_GE(admitted, 0);
  auto wait_until = [](auto&& condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  };
  wait_until([&] { return handled.load() == 1; });
  close(admitted);
  EXPECT_EQ(handled.load(), 1);
  // The handler returned, so the slot it took is back; only the one held above remains.
  wait_until([&] { return budget->Used() == 1; });
  EXPECT_EQ(budget->Used(), 1U);

  acceptor.Stop();
}

TEST_F(ConnectionAcceptorUnixTest, RacingAcceptorsNeverExceedTheSharedBudget) {
  constexpr size_t kMax = 4;
  constexpr int kClients = 24;
  auto budget = std::make_shared<nvecd::server::ConnectionBudget>(kMax);

  std::atomic<int> current{0};
  std::atomic<int> peak{0};
  std::atomic<int> handled{0};
  // Admitted connections stay parked, holding their budget slot, until the end of the test.
  std::mutex parked_mutex;
  std::vector<std::pair<nvecd::server::ConnectionAcceptor*, int>> parked;
  auto make_handler = [&](nvecd::server::ConnectionAcceptor& acceptor) {
    return [&, acceptor_ptr = &acceptor](int fd) {
      const int now = ++current;
      int seen = peak.load();
      while (now > seen && !peak.compare_exchange_weak(seen, now)) {
      }
      ++handled;
      std::lock_guard<std::mutex> lock(parked_mutex);
      parked.emplace_back(acceptor_ptr, fd);
      return true;
    };
  };

  auto tcp_config = MakeTcpConfig();
  tcp_config.allow_cidrs = {"127.0.0.1/32"};
  tcp_config.parsed_allow_cidrs = nvecd::utils::ParseCidrList(tcp_config.allow_cidrs);
  nvecd::server::ConnectionAcceptor tcp(tcp_config);
  nvecd::server::ConnectionAcceptor uds(MakeUdsConfig());
  tcp.SetConnectionBudget(budget);
  uds.SetConnectionBudget(budget);
  tcp.SetReactorHandler(make_handler(tcp));
  uds.SetReactorHandler(make_handler(uds));
  ASSERT_TRUE(tcp.Start().has_value());
  ASSERT_TRUE(uds.Start().has_value());

  std::vector<int> sockets(kClients, -1);
  std::vector<std::thread> clients;
  for (int index = 0; index < kClients; ++index) {
    clients.emplace_back(
        [&, index] { sockets[index] = index % 2 == 0 ? ConnectTcp(tcp.GetPort()) : ConnectUds(socket_path_); });
  }
  for (auto& client : clients) {
    client.join();
  }
  // A SYN dropped on a full listen queue is retried after a second, so wait for the budget to fill.
  const auto fill_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (handled.load() < static_cast<int>(kMax) && std::chrono::steady_clock::now() < fill_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  EXPECT_EQ(handled.load(), static_cast<int>(kMax));
  EXPECT_LE(peak.load(), static_cast<int>(kMax));
  EXPECT_EQ(budget->Used(), kMax);

  for (int sock : sockets) {
    if (sock >= 0) {
      close(sock);
    }
  }
  {
    std::lock_guard<std::mutex> lock(parked_mutex);
    for (const auto& [acceptor, fd] : parked) {
      close(fd);
      acceptor->RemoveConnection(fd);
    }
  }
  tcp.Stop();
  uds.Stop();
}

TEST_F(ConnectionAcceptorUnixTest, ServerSharesMaxConnectionsBetweenTcpAndUnixListeners) {
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.api.tcp.port = 0;
  config.api.unix_socket.path = socket_path_;
  config.perf.max_connections = 2;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;
  config.events.context_buffer_size = 100;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.default_top_k = 10;     // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  config.similarity.max_top_k = 100;        // NOLINT(cppcoreguidelines-avoid-magic-numbers)

  auto server = std::make_unique<nvecd::server::NvecdServer>(config);
  ASSERT_TRUE(server->Start().has_value());

  int tcp = ConnectTcp(server->GetPort());
  ASSERT_GE(tcp, 0);
  ASSERT_TRUE(Roundtrip(tcp));
  int uds = ConnectUds(socket_path_);
  ASSERT_GE(uds, 0);
  ASSERT_TRUE(Roundtrip(uds));

  // Two connections fill the budget, so neither listener admits a third.
  int extra_uds = ConnectUds(socket_path_);
  ASSERT_GE(extra_uds, 0);
  EXPECT_EQ(ReadUntilClosed(extra_uds), kBudgetRefusal);
  int extra_tcp = ConnectTcp(server->GetPort());
  ASSERT_GE(extra_tcp, 0);
  EXPECT_EQ(ReadUntilClosed(extra_tcp), kBudgetRefusal);

  close(extra_uds);
  close(extra_tcp);
  close(uds);
  close(tcp);
  server->Stop();
}

namespace {

/// Listener a test connection goes through.
enum class Surface { kTcp, kUnix, kHttp };

const char* SurfaceName(Surface surface) {
  switch (surface) {
    case Surface::kTcp:
      return "tcp";
    case Surface::kUnix:
      return "unix";
    case Surface::kHttp:
      return "http";
  }
  return "";
}

constexpr const char* kBudgetText = "Too many connections (performance.max_connections)";
constexpr const char* kPerAddressText = "Too many connections from this address (performance.max_connections_per_ip)";

}  // namespace

/// A server with TCP, the Unix socket and HTTP all enabled, sharing one connection budget.
class SharedConnectionBudgetTest : public ConnectionAcceptorUnixTest {
 protected:
  std::unique_ptr<nvecd::server::NvecdServer> StartServer(int max_connections, int max_connections_per_ip,
                                                          std::vector<std::string> allow_cidrs = {"127.0.0.1/32"}) {
    nvecd::config::Config config;
    config.snapshot.dir = (test_directory_ / "snapshots").string();
    config.api.tcp.port = 0;
    config.api.http.enabled = true;
    config.api.http.port = 0;
    config.api.unix_socket.path = socket_path_;
    config.perf.max_connections = max_connections;
    config.perf.max_connections_per_ip = max_connections_per_ip;
    config.network.allow_cidrs = std::move(allow_cidrs);
    config.perf.thread_pool_size = 2;
    config.vectors.index_presize_dimension = 3;
    auto server = std::make_unique<nvecd::server::NvecdServer>(config);
    if (!server->Start().has_value()) {
      return nullptr;
    }
    return server;
  }

  int Connect(const nvecd::server::NvecdServer& server, Surface surface) {
    switch (surface) {
      case Surface::kTcp:
        return ConnectTcp(server.GetPort());
      case Surface::kUnix:
        return ConnectUds(socket_path_);
      case Surface::kHttp:
        return ConnectTcp(server.GetHttpPort());
    }
    return -1;
  }

  /// Send one request and return the first reply bytes; empty when none arrives.
  static std::string Exchange(int sock, Surface surface) {
    const std::string request =
        surface == Surface::kHttp ? "GET /health/live HTTP/1.1\r\nHost: localhost\r\n\r\n" : "INFO\r\n";
    if (send(sock, request.data(), request.size(), 0) < 0) {
      return "";
    }
    pollfd poll_fd{sock, POLLIN, 0};
    if (poll(&poll_fd, 1, 2000) <= 0) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
      return "";
    }
    char buffer[512];  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    const ssize_t count = recv(sock, buffer, sizeof(buffer), 0);
    return count > 0 ? std::string(buffer, static_cast<size_t>(count)) : std::string();
  }

  /// True when @p reply is the answer of an admitted connection rather than a refusal.
  static bool Served(const std::string& reply, Surface surface) {
    if (surface == Surface::kHttp) {
      return reply.rfind("HTTP/1.1 200", 0) == 0;
    }
    return !reply.empty() && reply.rfind("ERROR", 0) != 0;
  }

  /// Connect on @p surface and complete one request; the socket, or -1 when it was not served.
  int OpenServed(const nvecd::server::NvecdServer& server, Surface surface) {
    const int sock = Connect(server, surface);
    if (sock < 0) {
      return -1;
    }
    if (!Served(Exchange(sock, surface), surface)) {
      close(sock);
      return -1;
    }
    return sock;
  }

  /// Retry OpenServed() until a released slot reaches the listener; -1 when none does within two seconds.
  int OpenServedEventually(const nvecd::server::NvecdServer& server, Surface surface) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
      const int sock = OpenServed(server, surface);
      if (sock >= 0) {
        return sock;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    }
    return -1;
  }

  /// Connect on @p surface without sending and expect the refusal carrying @p text, then EOF.
  void ExpectRefused(const nvecd::server::NvecdServer& server, Surface surface, const std::string& text) {
    const int sock = Connect(server, surface);
    ASSERT_GE(sock, 0) << SurfaceName(surface);
    const std::string received = ReadUntilClosed(sock);
    close(sock);
    if (surface == Surface::kHttp) {
      EXPECT_EQ(received.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0U) << received;
      EXPECT_NE(received.find("\"error\":\"" + text + "\""), std::string::npos) << received;
      EXPECT_NE(received.find("Connection: close\r\n"), std::string::npos) << received;
    } else {
      EXPECT_EQ(received, "ERROR SERVER_BUSY " + text + "\r\n") << SurfaceName(surface);
    }
  }
};

TEST_F(SharedConnectionBudgetTest, ServerSharesMaxConnectionsAcrossTcpUnixAndHttp) {
  const std::vector<Surface> surfaces = {Surface::kTcp, Surface::kUnix, Surface::kHttp};
  // Every pair of open connections, repeats included, against a third connection on every surface.
  for (size_t first = 0; first < surfaces.size(); ++first) {
    for (size_t second = first; second < surfaces.size(); ++second) {
      for (const Surface third : surfaces) {
        const std::string label = std::string(SurfaceName(surfaces[first])) + "+" + SurfaceName(surfaces[second]) +
                                  " then " + SurfaceName(third);
        auto server = StartServer(2, 0);
        ASSERT_NE(server, nullptr) << label;

        const int held_first = OpenServed(*server, surfaces[first]);
        ASSERT_GE(held_first, 0) << label;
        const int held_second = OpenServed(*server, surfaces[second]);
        ASSERT_GE(held_second, 0) << label;

        ExpectRefused(*server, third, kBudgetText);

        // Closing one returns its slot, so the next connection is served.
        close(held_first);
        const int next = OpenServedEventually(*server, third);
        EXPECT_GE(next, 0) << label;
        if (next >= 0) {
          close(next);
        }
        close(held_second);
        server->Stop();
      }
    }
  }
}

TEST_F(SharedConnectionBudgetTest, TcpAtTheLimitRefusesTheHealthProbe) {
  auto server = StartServer(2, 0);
  ASSERT_NE(server, nullptr);
  const int first = OpenServed(*server, Surface::kTcp);
  ASSERT_GE(first, 0);
  const int second = OpenServed(*server, Surface::kTcp);
  ASSERT_GE(second, 0);

  // No slot is kept for monitoring: the probe's connection is refused like any other.
  ExpectRefused(*server, Surface::kHttp, kBudgetText);

  close(first);
  close(second);
  server->Stop();
}

TEST_F(SharedConnectionBudgetTest, ServerSharesPerAddressLimitBetweenTcpAndHttp) {
  auto server = StartServer(10, 1);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  ASSERT_NE(server, nullptr);

  const int tcp = OpenServed(*server, Surface::kTcp);
  ASSERT_GE(tcp, 0);
  ExpectRefused(*server, Surface::kHttp, kPerAddressText);
  close(tcp);

  const int http = OpenServedEventually(*server, Surface::kHttp);
  ASSERT_GE(http, 0);
  ExpectRefused(*server, Surface::kTcp, kPerAddressText);
  close(http);
  server->Stop();
}

TEST_F(SharedConnectionBudgetTest, UnixConnectionsAreNotCountedPerAddress) {
  auto server = StartServer(10, 1);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  ASSERT_NE(server, nullptr);

  const int first = OpenServed(*server, Surface::kUnix);
  ASSERT_GE(first, 0);
  const int second = OpenServed(*server, Surface::kUnix);
  EXPECT_GE(second, 0) << "a second Unix-socket connection was refused";
  // The address limit of 1 is still free for the loopback address.
  const int tcp = OpenServed(*server, Surface::kTcp);
  EXPECT_GE(tcp, 0) << "Unix-socket connections were counted against the TCP peer's address";

  for (const int sock : {first, second, tcp}) {
    if (sock >= 0) {
      close(sock);
    }
  }
  server->Stop();
}

namespace {

/// The accept-time check that refused a connection.
enum class Refusal { kLimit, kAcl, kPerIp };

const char* RefusalName(Refusal refusal) {
  switch (refusal) {
    case Refusal::kLimit:
      return "limit";
    case Refusal::kAcl:
      return "acl";
    case Refusal::kPerIp:
      return "per_ip";
  }
  return "";
}

/// The refused-connection counters in Refusal order.
std::vector<uint64_t> RefusalCounts(const nvecd::server::NvecdServer& server) {
  const auto& stats = server.GetStats();
  return {stats.connections_refused_limit.load(), stats.connections_refused_acl.load(),
          stats.connections_refused_per_ip.load()};
}

}  // namespace

TEST_F(SharedConnectionBudgetTest, RefusalsAreCountedOnceByReasonOnEveryListener) {
  struct Case {
    Surface surface;
    Refusal refusal;
  };
  // A Unix-socket peer has no address, so neither the allow-list nor the per-address limit applies to it.
  const std::vector<Case> cases = {
      {Surface::kTcp, Refusal::kLimit},  {Surface::kUnix, Refusal::kLimit}, {Surface::kHttp, Refusal::kLimit},
      {Surface::kTcp, Refusal::kAcl},    {Surface::kHttp, Refusal::kAcl},   {Surface::kTcp, Refusal::kPerIp},
      {Surface::kHttp, Refusal::kPerIp},
  };
  for (const Case& test_case : cases) {
    const std::string label = std::string(SurfaceName(test_case.surface)) + " " + RefusalName(test_case.refusal);
    std::unique_ptr<nvecd::server::NvecdServer> server;
    int held = -1;
    switch (test_case.refusal) {
      case Refusal::kLimit:
        server = StartServer(1, 0);
        ASSERT_NE(server, nullptr) << label;
        held = OpenServed(*server, Surface::kUnix);
        break;
      case Refusal::kAcl:
        server = StartServer(10, 0, {"10.0.0.0/8"});  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
        ASSERT_NE(server, nullptr) << label;
        break;
      case Refusal::kPerIp:
        server = StartServer(10, 1);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
        ASSERT_NE(server, nullptr) << label;
        held = OpenServed(*server, Surface::kTcp);
        break;
    }
    if (test_case.refusal != Refusal::kAcl) {
      ASSERT_GE(held, 0) << label;
    }
    // An admitted connection is not a refusal.
    EXPECT_EQ(RefusalCounts(*server), (std::vector<uint64_t>{0, 0, 0})) << label;

    const int refused = Connect(*server, test_case.surface);
    ASSERT_GE(refused, 0) << label;
    const std::string refusal = ReadUntilClosed(refused);
    EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << label << ": " << refusal;
    close(refused);

    std::vector<uint64_t> expected = {0, 0, 0};
    expected[static_cast<size_t>(test_case.refusal)] = 1;
    EXPECT_EQ(RefusalCounts(*server), expected) << label;

    if (held >= 0) {
      close(held);
    }
    server->Stop();
  }
}

TEST_F(SharedConnectionBudgetTest, ReplicationRefusalsAreCountedApartFromClientRefusals) {
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.wal.enabled = true;
  config.wal.dir = (test_directory_ / "wal").string();
  config.api.tcp.port = 0;
  config.api.http.enabled = true;
  config.api.http.port = 0;
  config.network.allow_cidrs = {"10.0.0.0/8"};
  config.replication.listen.enabled = true;
  config.replication.listen.bind = "127.0.0.1";
  config.replication.listen.port = 0;
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;
  auto server = std::make_unique<nvecd::server::NvecdServer>(config);
  auto started = server->Start();
  ASSERT_TRUE(started.has_value()) << started.error().message();
  ASSERT_NE(server->GetReplicationPort(), 0);

  const int sock = ConnectTcp(server->GetReplicationPort());
  ASSERT_GE(sock, 0);
  // The listener answers with a REFUSE frame and closes.
  const std::string refusal = ReadUntilClosed(sock);
  EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << refusal;
  close(sock);

  EXPECT_EQ(RefusalCounts(*server), (std::vector<uint64_t>{0, 0, 0}));
  EXPECT_EQ(server->GetStats().replication_connections_refused_acl.load(), 1U);
  server->Stop();
}

namespace {

/// Every refusal count INFO reports: the client listeners' three, the five request refusals, then the replication
/// listener's three.
const std::vector<std::string> kRefusalKeys = {
    "connections_refused_limit",
    "connections_refused_acl",
    "connections_refused_per_ip",
    "requests_refused_acl",
    "requests_refused_rate_limit",
    "requests_refused_buffer_limit",
    "requests_refused_busy",
    "requests_refused_auth",
    "replication_connections_refused_limit",
    "replication_connections_refused_acl",
    "replication_handshakes_refused",
};

/// "key: value" rows of a framed text reply (INFO, REPLICATION STATUS).
std::map<std::string, std::string> TextRows(const std::string& reply) {
  std::map<std::string, std::string> rows;
  std::istringstream lines(reply);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto colon = line.find(": ");
    if (colon != std::string::npos) {
      rows[line.substr(0, colon)] = line.substr(colon + 2);
    }
  }
  return rows;
}

/// Unlabelled "name value" samples of a /metrics body.
std::map<std::string, std::string> MetricSamples(const std::string& body) {
  std::map<std::string, std::string> samples;
  std::istringstream lines(body);
  std::string line;
  while (std::getline(lines, line)) {
    const auto space = line.find(' ');
    if (line.empty() || line[0] == '#' || space == std::string::npos) {
      continue;
    }
    samples[line.substr(0, space)] = line.substr(space + 1);
  }
  return samples;
}

/// The refusal counts @p expected names as 1, every other one 0, as text values.
std::map<std::string, std::string> ExpectedRefusalRows(const std::string& expected) {
  std::map<std::string, std::string> rows;
  for (const auto& key : kRefusalKeys) {
    rows[key] = key == expected ? "1" : "0";
  }
  return rows;
}

}  // namespace

/// Real refusals read back through the public surfaces, one reason per server.
class RefusalCountSurfaceTest : public SharedConnectionBudgetTest {
 protected:
  /// A server like StartServer() plus a WAL and the replication listener on loopback.
  std::unique_ptr<nvecd::server::NvecdServer> StartReplicationServer(
      std::vector<std::string> allow_cidrs, const std::function<void(nvecd::config::Config&)>& adjust = nullptr) {
    nvecd::config::Config config;
    config.snapshot.dir = (test_directory_ / "snapshots").string();
    config.wal.enabled = true;
    config.wal.dir = (test_directory_ / "wal").string();
    config.api.tcp.port = 0;
    config.api.http.enabled = true;
    config.api.http.port = 0;
    config.api.unix_socket.path = socket_path_;
    config.network.allow_cidrs = std::move(allow_cidrs);
    config.replication.listen.enabled = true;
    config.replication.listen.bind = "127.0.0.1";
    config.replication.listen.port = 0;
    config.perf.thread_pool_size = 2;
    config.vectors.index_presize_dimension = 3;
    if (adjust) {
      adjust(config);
    }
    auto server = std::make_unique<nvecd::server::NvecdServer>(config);
    if (!server->Start().has_value()) {
      return nullptr;
    }
    return server;
  }

  /// Wait until every client connection is gone, so the next one takes a free slot instead of being refused.
  static bool WaitIdle(const nvecd::server::NvecdServer& server) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
      const auto& stats = server.GetStats();
      if (stats.active_connections.load() == 0 && stats.http_active_connections.load() == 0) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    }
    return false;
  }

  /// Send one text command and read its reply up to @p terminator (the END line of a framed reply).
  std::string Command(const nvecd::server::NvecdServer& server, Surface surface, const std::string& command,
                      const std::string& terminator = "END\r\n") {
    const int sock = Connect(server, surface);
    if (sock < 0) {
      return "<no connection>";
    }
    const std::string request = command + "\r\n";
    std::string received;
    if (send(sock, request.data(), request.size(), 0) >= 0) {
      while (received.size() < terminator.size() ||
             received.compare(received.size() - terminator.size(), terminator.size(), terminator) != 0) {
        pollfd poll_fd{sock, POLLIN, 0};
        if (poll(&poll_fd, 1, 2000) <= 0) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
          break;
        }
        char buffer[4096];  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
        const ssize_t count = recv(sock, buffer, sizeof(buffer), 0);
        if (count <= 0) {
          break;
        }
        received.append(buffer, static_cast<size_t>(count));
      }
    }
    close(sock);
    return received;
  }

  /// GET @p path over HTTP and return the body; empty on any failure.
  std::string HttpGet(const nvecd::server::NvecdServer& server, const std::string& path) {
    const int sock = Connect(server, Surface::kHttp);
    if (sock < 0) {
      return "";
    }
    const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    if (send(sock, request.data(), request.size(), 0) < 0) {
      close(sock);
      return "";
    }
    const std::string received = ReadUntilClosed(sock);
    close(sock);
    if (received.rfind("HTTP/1.1 200", 0) != 0) {
      return "";
    }
    const auto body = received.find("\r\n\r\n");
    return body == std::string::npos ? "" : received.substr(body + 4);
  }

  /// The refusal counts on the text surfaces, GET /info, /metrics and, with @p replication_json, /replication/status.
  void ExpectRefusalCountsOverTcpAndHttp(const nvecd::server::NvecdServer& server, const std::string& expected,
                                         bool replication_json) {
    const auto want = ExpectedRefusalRows(expected);
    ASSERT_TRUE(WaitIdle(server));
    const auto info = TextRows(Command(server, Surface::kTcp, "INFO"));
    ASSERT_TRUE(WaitIdle(server));
    const auto replication_status = TextRows(Command(server, Surface::kTcp, "REPLICATION STATUS"));
    ASSERT_TRUE(WaitIdle(server));
    const auto info_json = nlohmann::json::parse(HttpGet(server, "/info"), nullptr, false);
    ASSERT_TRUE(WaitIdle(server));
    const auto metrics = MetricSamples(HttpGet(server, "/metrics"));
    nlohmann::json status_json;
    if (replication_json) {
      ASSERT_TRUE(WaitIdle(server));
      status_json = nlohmann::json::parse(HttpGet(server, "/replication/status"), nullptr, false);
    }
    ASSERT_FALSE(info_json.is_discarded());
    for (const auto& [key, value] : want) {
      SCOPED_TRACE(key);
      const bool replication_row = key.rfind("replication_", 0) == 0;
      EXPECT_EQ(info.count(key) != 0 ? info.at(key) : "<absent>", value) << "INFO";
      const auto& section = info_json[replication_row ? "replication" : "stats"];
      EXPECT_EQ(section.contains(key) ? section[key].dump() : "<absent>", value) << "GET /info";
      const std::string metric = "nvecd_" + key + "_total";
      EXPECT_EQ(metrics.count(metric) != 0 ? metrics.at(metric) : "<absent>", value) << "/metrics";
      if (replication_row) {
        EXPECT_EQ(replication_status.count(key) != 0 ? replication_status.at(key) : "<absent>", value)
            << "REPLICATION STATUS";
        if (replication_json) {
          EXPECT_EQ(status_json.contains(key) ? status_json[key].dump() : "<absent>", value)
              << "GET /replication/status";
        }
      }
    }
  }

  /// The refusal counts in INFO over the Unix socket, the one surface an allow-list refusal leaves readable.
  void ExpectRefusalCountsOverUnix(const nvecd::server::NvecdServer& server, const std::string& expected) {
    const auto info = TextRows(Command(server, Surface::kUnix, "INFO"));
    for (const auto& [key, value] : ExpectedRefusalRows(expected)) {
      EXPECT_EQ(info.count(key) != 0 ? info.at(key) : "<absent>", value) << key;
    }
  }
};

TEST_F(RefusalCountSurfaceTest, ClientListenerRefusalsReadTheSameOnEverySurface) {
  {
    SCOPED_TRACE("limit");
    auto server = StartServer(1, 0);
    ASSERT_NE(server, nullptr);
    const int held = OpenServed(*server, Surface::kUnix);
    ASSERT_GE(held, 0);
    ExpectRefused(*server, Surface::kTcp, kBudgetText);
    close(held);
    ExpectRefusalCountsOverTcpAndHttp(*server, "connections_refused_limit", false);
    server->Stop();
  }
  {
    SCOPED_TRACE("acl");
    auto server = StartServer(10, 0, {"10.0.0.0/8"});  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    ASSERT_NE(server, nullptr);
    const int refused = Connect(*server, Surface::kTcp);
    ASSERT_GE(refused, 0);
    EXPECT_NE(ReadUntilClosed(refused).find("ERROR"), std::string::npos);
    close(refused);
    // The allow-list refuses HTTP as well, so only the Unix socket can read the counts.
    ExpectRefusalCountsOverUnix(*server, "connections_refused_acl");
    server->Stop();
  }
  {
    SCOPED_TRACE("per_ip");
    auto server = StartServer(10, 1);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    ASSERT_NE(server, nullptr);
    const int held = OpenServed(*server, Surface::kTcp);
    ASSERT_GE(held, 0);
    ExpectRefused(*server, Surface::kTcp, kPerAddressText);
    close(held);
    ExpectRefusalCountsOverTcpAndHttp(*server, "connections_refused_per_ip", false);
    server->Stop();
  }
}

TEST_F(RefusalCountSurfaceTest, ReplicationListenerRefusalsReadTheSameOnEverySurface) {
  {
    SCOPED_TRACE("limit");
    auto server = StartReplicationServer({"127.0.0.1/32"});
    ASSERT_NE(server, nullptr);
    // Each held connection keeps its slot while the listener waits for its hello.
    std::vector<int> held;
    for (int i = 0; i < 16; ++i) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
      const int sock = ConnectTcp(server->GetReplicationPort());
      ASSERT_GE(sock, 0);
      held.push_back(sock);
    }
    const int refused = ConnectTcp(server->GetReplicationPort());
    ASSERT_GE(refused, 0);
    const std::string refusal = ReadUntilClosed(refused);
    EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << refusal;
    close(refused);
    ExpectRefusalCountsOverTcpAndHttp(*server, "replication_connections_refused_limit", true);
    for (const int sock : held) {
      close(sock);
    }
    server->Stop();
  }
  {
    SCOPED_TRACE("acl");
    auto server = StartReplicationServer({"10.0.0.0/8"});
    ASSERT_NE(server, nullptr);
    const int refused = ConnectTcp(server->GetReplicationPort());
    ASSERT_GE(refused, 0);
    const std::string refusal = ReadUntilClosed(refused);
    EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << refusal;
    close(refused);
    ExpectRefusalCountsOverUnix(*server, "replication_connections_refused_acl");
    server->Stop();
  }
  {
    SCOPED_TRACE("handshake");
    auto server = StartReplicationServer({"127.0.0.1/32"});
    ASSERT_NE(server, nullptr);
    // A stored vector fixes the primary's dimension at 3; a hello with 4 is refused.
    EXPECT_EQ(Command(*server, Surface::kTcp, "VECSET item 1 0 0", "\r\n").rfind("OK", 0), 0U);
    nvecd::server::replication::HelloFields hello;
    hello.run_id = nvecd::server::replication::RandomId128();
    hello.wal_ver_min = static_cast<uint16_t>(nvecd::storage::kWalVersion);
    hello.wal_ver_max = static_cast<uint16_t>(nvecd::storage::kWalVersion);
    hello.snap_ver_min = static_cast<uint16_t>(nvecd::storage::snapshot_format::kMinSupportedVersion);
    hello.snap_ver_max = static_cast<uint16_t>(nvecd::storage::snapshot_format::kMaxSupportedVersion);
    hello.dimension = 4;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    hello.node_version = "test";
    const std::vector<uint8_t> frame = nvecd::server::replication::EncodeFrame(hello);
    const int sock = ConnectTcp(server->GetReplicationPort());
    ASSERT_GE(sock, 0);
    ASSERT_EQ(send(sock, frame.data(), frame.size(), 0), static_cast<ssize_t>(frame.size()));
    const std::string refusal = ReadUntilClosed(sock);
    EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << refusal;
    close(sock);
    ExpectRefusalCountsOverTcpAndHttp(*server, "replication_handshakes_refused", true);
    server->Stop();
  }
}

TEST_F(RefusalCountSurfaceTest, BufferLimitRefusalsAreCountedOnEverySurfaceAndTransport) {
  // Declared before the server so it outlives every thread that logs.
  nvecd::test::DefaultLoggerSwap log;
  auto server = StartReplicationServer({"127.0.0.1/32"}, [](nvecd::config::Config& config) {
    config.perf.max_query_bytes = 1024;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    // The smallest budget config validation allows: 1 MiB.
    config.perf.reactor_max_total_buffered_bytes = static_cast<int>(nvecd::config::defaults::kBytesPerMB);
  });
  ASSERT_NE(server, nullptr);
  const auto& stats = server->GetStats();

  // Two over-limit requests, each on its own connection from one address.
  const uint64_t failed_before = stats.failed_commands.load();
  auto sim_failures = [&stats] {
    return stats.failed_by_group[nvecd::server::GroupIndex(nvecd::server::CommandGroup::kSim)].load();
  };
  const uint64_t sim_failed_before = sim_failures();
  for (int i = 0; i < 2; ++i) {
    const int sock = Connect(*server, Surface::kTcp);
    ASSERT_GE(sock, 0);
    // The second starts with blanks, which the verb is read past as on a parse error.
    const std::string request = std::string(i == 0 ? "" : "  ") + "SIM " + std::string(2000, 'x') +  // NOLINT
                                "\r\n";
    ASSERT_EQ(send(sock, request.data(), request.size(), 0), static_cast<ssize_t>(request.size()));
    EXPECT_NE(ReadUntilClosed(sock).find("Request too large"), std::string::npos);
    close(sock);
  }
  EXPECT_EQ(stats.failed_commands.load(), failed_before + 2);
  EXPECT_EQ(sim_failures(), sim_failed_before + 2) << "counted under the group SIM names";
  // The log keeps one line per address and type; the counter does not.
  EXPECT_EQ(log.LinesWith("request_buffer_limit_reached").size(), 1U);

  // The same refusal over HTTP: a body over the limit on POST /sim is a 413, counted and logged as on TCP.
  for (int i = 0; i < 2; ++i) {
    const int sock = Connect(*server, Surface::kHttp);
    ASSERT_GE(sock, 0);
    const std::string body(2000, ' ');  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    const std::string request =
        "POST /sim HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    ASSERT_EQ(send(sock, request.data(), request.size(), 0), static_cast<ssize_t>(request.size()));
    const std::string reply = ReadUntilClosed(sock);
    EXPECT_EQ(reply.rfind("HTTP/1.1 413", 0), 0U) << reply;
    close(sock);
  }
  EXPECT_EQ(stats.failed_commands.load(), failed_before + 4);
  EXPECT_EQ(sim_failures(), sim_failed_before + 4) << "counted under the group /sim names";
  // Each listener keeps its own window, so HTTP adds one line for the address.
  EXPECT_EQ(log.LinesWith("request_buffer_limit_reached").size(), 2U);
  // An oversized body to a route that is no command is still a refused request, though no failed command.
  {
    const int sock = Connect(*server, Surface::kHttp);
    ASSERT_GE(sock, 0);
    const std::string body(2000, ' ');  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    const std::string request =
        "GET /health/live HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    ASSERT_EQ(send(sock, request.data(), request.size(), 0), static_cast<ssize_t>(request.size()));
    const std::string reply = ReadUntilClosed(sock);
    EXPECT_EQ(reply.rfind("HTTP/1.1 413", 0), 0U) << reply;
    close(sock);
  }
  EXPECT_EQ(stats.failed_commands.load(), failed_before + 4);
  EXPECT_EQ(stats.requests_refused_buffer_limit.load(), 5U) << "a route that is no command counts too";
  EXPECT_EQ(log.LinesWith("request_buffer_limit_reached").size(), 2U) << "inside the address's log window";

  // Unread INFO replies pile up in the server until one passes the 1 MiB budget and its connection is closed;
  // one request at a time keeps the request bytes from hitting the budget before a reply does.
  const int slow_reader = Connect(*server, Surface::kTcp);
  ASSERT_GE(slow_reader, 0);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  const std::string info_request = "INFO\r\n";
  uint64_t sent = stats.total_commands.load();
  while (stats.connections_closed_response_buffer_limit.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    if (send(slow_reader, info_request.data(), info_request.size(), MSG_DONTWAIT) < 0) {
      break;
    }
    ++sent;
    while (stats.total_commands.load() < sent && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
  }
  EXPECT_EQ(stats.connections_closed_response_buffer_limit.load(), 1U);
  close(slow_reader);
  EXPECT_EQ(log.LinesWith("response_buffer_limit_reached").size(), 1U);

  ASSERT_TRUE(WaitIdle(*server));
  const auto info = TextRows(Command(*server, Surface::kTcp, "INFO"));
  ASSERT_TRUE(WaitIdle(*server));
  const auto info_json = nlohmann::json::parse(HttpGet(*server, "/info"), nullptr, false);
  ASSERT_TRUE(WaitIdle(*server));
  const auto metrics = MetricSamples(HttpGet(*server, "/metrics"));
  ASSERT_FALSE(info_json.is_discarded());
  const auto& json_stats = info_json["stats"];
  auto text = [&info](const std::string& key) { return info.count(key) != 0 ? info.at(key) : std::string("<absent>"); };
  auto json = [&json_stats](const std::string& key) {
    return json_stats.contains(key) ? json_stats[key].dump() : std::string("<absent>");
  };
  EXPECT_EQ(text("connections_closed_response_buffer_limit"), "1") << "INFO";
  EXPECT_EQ(json("connections_closed_response_buffer_limit"), "1") << "GET /info";
  const auto metric = metrics.find("nvecd_connections_closed_response_buffer_limit_total");
  EXPECT_EQ(metric != metrics.end() ? metric->second : "<absent>", "1") << "/metrics";
  EXPECT_EQ(text("requests_refused_buffer_limit"), "5") << "INFO";
  EXPECT_EQ(json("requests_refused_buffer_limit"), "5") << "GET /info";
  const auto refused_metric = metrics.find("nvecd_requests_refused_buffer_limit_total");
  EXPECT_EQ(refused_metric != metrics.end() ? refused_metric->second : "<absent>", "5") << "/metrics";
  // The four rejected command requests are the only failures.
  EXPECT_EQ(text("failed_commands"), std::to_string(failed_before + 4)) << "INFO";
  EXPECT_EQ(json("failed_commands"), std::to_string(failed_before + 4)) << "GET /info";
  server->Stop();
}

TEST_F(ConnectionAcceptorUnixTest, TcpDisabledServesOnlyTheUnixSocket) {
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.api.tcp.enabled = false;
  config.api.unix_socket.path = socket_path_;
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;

  auto server = std::make_unique<nvecd::server::NvecdServer>(config);
  ASSERT_TRUE(server->Start().has_value());
  EXPECT_TRUE(server->IsRunning());
  EXPECT_EQ(server->GetPort(), 0);

  int uds = ConnectUds(socket_path_);
  ASSERT_GE(uds, 0);
  EXPECT_TRUE(Roundtrip(uds));
  close(uds);

  server->Stop();
  EXPECT_FALSE(server->IsRunning());
}

TEST_F(ConnectionAcceptorUnixTest, TcpDisabledWithUnstartableUnixSocketFailsToStart) {
  std::ofstream(socket_path_) << "not a socket";
  nvecd::config::Config config;
  config.snapshot.dir = (test_directory_ / "snapshots").string();
  config.api.tcp.enabled = false;
  config.api.unix_socket.path = socket_path_;
  config.perf.thread_pool_size = 2;
  config.vectors.index_presize_dimension = 3;

  nvecd::server::NvecdServer server(config);
  auto started = server.Start();
  EXPECT_FALSE(started.has_value());
  EXPECT_FALSE(server.IsRunning());
  EXPECT_TRUE(fs::exists(socket_path_));
}
