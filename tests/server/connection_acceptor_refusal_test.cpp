/**
 * @file connection_acceptor_refusal_test.cpp
 * @brief What a refused connection reads before the acceptor closes it
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../utils/private_directory.h"
#include "log_capture.h"
#include "server/connection_acceptor.h"
#include "server/connection_budget.h"
#include "server/replication/protocol.h"
#include "server/replication/socket_io.h"
#include "server/send_once.h"
#include "server/server_types.h"
#include "utils/fd_guard.h"
#include "utils/log_words.h"
#include "utils/network_utils.h"

namespace fs = std::filesystem;

namespace {

using nvecd::server::ConnectionAcceptor;
using nvecd::server::ConnectionBudget;
using nvecd::server::ServerConfig;
namespace replication = nvecd::server::replication;

constexpr const char* kAclLine = "ERROR NOPERM Access denied by network.allow_cidrs\r\n";
constexpr const char* kBudgetLine = "ERROR SERVER_BUSY Too many connections (performance.max_connections)\r\n";
constexpr const char* kPerAddressLine =
    "ERROR SERVER_BUSY Too many connections from this address (performance.max_connections_per_ip)\r\n";
constexpr auto kWait = std::chrono::seconds(2);

/// Owns a client descriptor.
class Socket {
 public:
  explicit Socket(int fd) : fd_(fd) {}
  ~Socket() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  int fd() const { return fd_; }
  bool valid() const { return fd_ >= 0; }

  /// Everything received until the peer closes; "<timeout>" when it does not close in time.
  std::string ReadUntilClosed() const {
    std::string received;
    while (true) {
      pollfd poll_fd{fd_, POLLIN, 0};
      if (::poll(&poll_fd, 1, static_cast<int>(std::chrono::milliseconds(kWait).count())) <= 0) {
        return "<timeout>";
      }
      char buffer[256];  // NOLINT(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
      const ssize_t count = ::recv(fd_, buffer, sizeof(buffer), 0);
      if (count <= 0) {
        return received;
      }
      received.append(buffer, static_cast<size_t>(count));
    }
  }

 private:
  int fd_;
};

Socket ConnectTcp(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {  // NOLINT
    ::close(fd);
    return Socket(-1);
  }
  return Socket(fd);
}

Socket ConnectUnix(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {  // NOLINT
    ::close(fd);
    return Socket(-1);
  }
  return Socket(fd);
}

/// The writer the server installs on its replication listener.
void WriteReplicationRefusal(int client_fd, const nvecd::utils::Error& refusal) {
  const std::vector<uint8_t> bytes = replication::EncodeFrame(replication::AcceptRefusalFrame(refusal));
  nvecd::server::SendOnce(client_fd, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

class ConnectionAcceptorRefusal : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = fs::temp_directory_path() /
                 ("nvecd_refusal_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    nvecd::test::CreatePrivateDirectories(directory_);
    socket_path_ = (directory_ / "server.sock").string();
  }

  void TearDown() override { fs::remove_all(directory_); }

  static ServerConfig TcpConfig() {
    ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    config.allow_cidrs = {"127.0.0.1/32"};
    config.parsed_allow_cidrs = nvecd::utils::ParseCidrList(config.allow_cidrs);
    return config;
  }

  /// A budget with no free slot.
  static std::shared_ptr<ConnectionBudget> FullBudget() {
    auto budget = std::make_shared<ConnectionBudget>(1);
    EXPECT_TRUE(budget->TryAcquire());
    return budget;
  }

  /// Poll until @p condition holds, at most kWait.
  template <typename Condition>
  static bool WaitFor(Condition&& condition) {
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (!condition()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
  }

  /// The one frame a refused replica reads, then EOF.
  static void ExpectRefuseFrameThenClose(const Socket& client, replication::RefuseCode expected) {
    auto frame = replication::ReadFrame(client.fd(), std::chrono::steady_clock::now() + kWait);
    ASSERT_TRUE(frame.has_value()) << frame.error().message();
    ASSERT_EQ(frame->type, replication::FrameType::kRefuse);
    auto refuse = replication::DecodeRefuse(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(refuse.has_value()) << refuse.error().message();
    EXPECT_EQ(refuse->code, expected);
    EXPECT_EQ(client.ReadUntilClosed(), "");
  }

  std::string socket_path_;
  fs::path directory_;
};

}  // namespace

TEST_F(ConnectionAcceptorRefusal, AclDenialReadsTheNopermLineThenEof) {
  auto config = TcpConfig();
  config.allow_cidrs = {"10.0.0.0/8"};
  config.parsed_allow_cidrs = nvecd::utils::ParseCidrList(config.allow_cidrs);
  ConnectionAcceptor acceptor(config);
  std::atomic<int> handled{0};
  acceptor.SetReactorHandler([&handled](int) {
    ++handled;
    return false;
  });
  ASSERT_TRUE(acceptor.Start().has_value());

  const Socket client = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(client.valid());
  EXPECT_EQ(client.ReadUntilClosed(), kAclLine);
  EXPECT_EQ(handled.load(), 0);
  acceptor.Stop();
}

TEST_F(ConnectionAcceptorRefusal, FullConnectionBudgetReadsTheMaxConnectionsLineThenEof) {
  ConnectionAcceptor acceptor(TcpConfig());
  std::atomic<int> handled{0};
  acceptor.SetReactorHandler([&handled](int) {
    ++handled;
    return false;
  });
  acceptor.SetConnectionBudget(FullBudget());
  ASSERT_TRUE(acceptor.Start().has_value());

  const Socket client = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(client.valid());
  EXPECT_EQ(client.ReadUntilClosed(), kBudgetLine);
  EXPECT_EQ(handled.load(), 0);
  acceptor.Stop();
}

TEST_F(ConnectionAcceptorRefusal, PerAddressLimitReadsThePerAddressLineThenEof) {
  auto config = TcpConfig();
  config.max_connections_per_ip = 1;
  ConnectionAcceptor acceptor(config);
  std::atomic<int> entered{0};
  std::vector<nvecd::utils::FDGuard> held;
  acceptor.SetReactorHandler([&](int fd) {
    held.emplace_back(fd);
    ++entered;
    return true;
  });
  ASSERT_TRUE(acceptor.Start().has_value());

  // The handler runs only after the connection is counted against the address.
  const Socket holder = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(holder.valid());
  ASSERT_TRUE(WaitFor([&] { return entered.load() == 1; }));

  const Socket refused = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(refused.valid());
  EXPECT_EQ(refused.ReadUntilClosed(), kPerAddressLine);
  EXPECT_EQ(entered.load(), 1);

  acceptor.Stop();
}

TEST_F(ConnectionAcceptorRefusal, UnixSocketOverBudgetReadsTheMaxConnectionsLine) {
  ServerConfig config;
  config.unix_socket_path = socket_path_;
  config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  ConnectionAcceptor acceptor(config);
  acceptor.SetConnectionBudget(FullBudget());
  ASSERT_TRUE(acceptor.Start().has_value());

  const Socket client = ConnectUnix(socket_path_);
  ASSERT_TRUE(client.valid());
  EXPECT_EQ(client.ReadUntilClosed(), kBudgetLine);
  acceptor.Stop();
}

TEST_F(ConnectionAcceptorRefusal, ReplicationWriterSendsAnAclFrameWithoutWaitingForAHello) {
  auto config = TcpConfig();
  config.allow_cidrs = {"10.0.0.0/8"};
  config.parsed_allow_cidrs = nvecd::utils::ParseCidrList(config.allow_cidrs);
  ConnectionAcceptor acceptor(config);
  acceptor.SetRefusalWriter(WriteReplicationRefusal);
  ASSERT_TRUE(acceptor.Start().has_value());

  // The client sends nothing: the frame is unsolicited.
  const Socket client = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(client.valid());
  ExpectRefuseFrameThenClose(client, replication::RefuseCode::kAcl);
  acceptor.Stop();
}

TEST_F(ConnectionAcceptorRefusal, ReplicationWriterSendsACapacityFrameWhenTheBudgetIsFull) {
  ConnectionAcceptor acceptor(TcpConfig());
  acceptor.SetRefusalWriter(WriteReplicationRefusal);
  acceptor.SetConnectionBudget(FullBudget());
  ASSERT_TRUE(acceptor.Start().has_value());

  const Socket client = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(client.valid());
  ExpectRefuseFrameThenClose(client, replication::RefuseCode::kCapacity);
  acceptor.Stop();
}

namespace {

using nvecd::server::ServerStats;

/// Where the client listeners count their refusals.
constexpr ConnectionAcceptor::RefusalCounters kClientCounters{&ServerStats::connections_refused_limit,
                                                              &ServerStats::connections_refused_acl,
                                                              &ServerStats::connections_refused_per_ip};
/// Where the replication listener counts them.
constexpr ConnectionAcceptor::RefusalCounters kReplicationCounters{
    &ServerStats::replication_connections_refused_limit, &ServerStats::replication_connections_refused_acl, nullptr};

/// The JSON member a refusal line of @p type carries.
std::string TypeMember(nvecd::utils::LogType type) {
  return R"("type":")" + std::string(type.text) + "\"";
}

}  // namespace

TEST_F(ConnectionAcceptorRefusal, RepeatedRefusalFromOneAddressIsCountedEachTimeAndLoggedOnce) {
  struct Case {
    const char* name;
    bool unix_socket;
    bool full_budget;
    bool replication;
    nvecd::utils::LogType type;
    std::atomic<uint64_t> ServerStats::*counter;
  };
  const std::vector<Case> cases = {
      {"tcp limit", false, true, false, nvecd::utils::kLogConnectionLimitReached,
       &ServerStats::connections_refused_limit},
      {"unix limit", true, true, false, nvecd::utils::kLogConnectionLimitReached,
       &ServerStats::connections_refused_limit},
      {"tcp acl", false, false, false, nvecd::utils::kLogConnectionRejectedAcl, &ServerStats::connections_refused_acl},
      {"replication limit", false, true, true, nvecd::utils::kLogConnectionLimitReached,
       &ServerStats::replication_connections_refused_limit},
      {"replication acl", false, false, true, nvecd::utils::kLogConnectionRejectedAcl,
       &ServerStats::replication_connections_refused_acl},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    nvecd::test::DefaultLoggerSwap log;  // declared before the acceptor, so it outlives the accept thread
    ServerStats stats;
    ServerConfig config;
    if (test_case.unix_socket) {
      config.unix_socket_path = socket_path_;
      config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    } else {
      config = TcpConfig();
      if (!test_case.full_budget) {
        config.allow_cidrs = {"10.0.0.0/8"};
        config.parsed_allow_cidrs = nvecd::utils::ParseCidrList(config.allow_cidrs);
      }
    }
    ConnectionAcceptor acceptor(config);
    acceptor.SetRefusalCounters(&stats, test_case.replication ? kReplicationCounters : kClientCounters);
    if (test_case.replication) {
      acceptor.SetRefusalWriter(WriteReplicationRefusal);
    }
    if (test_case.full_budget) {
      acceptor.SetConnectionBudget(FullBudget());
    }
    ASSERT_TRUE(acceptor.Start().has_value());

    for (int attempt = 0; attempt < 2; ++attempt) {
      const Socket client = test_case.unix_socket ? ConnectUnix(socket_path_) : ConnectTcp(acceptor.GetPort());
      ASSERT_TRUE(client.valid());
      const std::string refusal = client.ReadUntilClosed();
      EXPECT_FALSE(refusal.empty() || refusal == "<timeout>") << refusal;
    }
    acceptor.Stop();

    EXPECT_EQ((stats.*test_case.counter).load(), 2U);
    const auto lines = log.LinesWith(TypeMember(test_case.type));
    ASSERT_EQ(lines.size(), 1U) << log.Logged();
    const std::string peer = test_case.unix_socket ? std::string(nvecd::server::kUnixPeer) : "127.0.0.1";
    EXPECT_NE(lines[0].find(R"("client_ip":")" + peer + "\""), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find(R"("suppressed_since_last_log":0)"), std::string::npos) << lines[0];
  }
}

TEST_F(ConnectionAcceptorRefusal, RepeatedPerAddressRefusalIsCountedEachTimeAndLoggedOnce) {
  nvecd::test::DefaultLoggerSwap log;  // declared before the acceptor, so it outlives the accept thread
  ServerStats stats;
  auto config = TcpConfig();
  config.max_connections_per_ip = 1;
  ConnectionAcceptor acceptor(config);
  acceptor.SetRefusalCounters(&stats, kClientCounters);
  std::atomic<int> entered{0};
  std::vector<nvecd::utils::FDGuard> held;
  acceptor.SetReactorHandler([&](int fd) {
    held.emplace_back(fd);
    ++entered;
    return true;
  });
  ASSERT_TRUE(acceptor.Start().has_value());

  const Socket holder = ConnectTcp(acceptor.GetPort());
  ASSERT_TRUE(holder.valid());
  ASSERT_TRUE(WaitFor([&] { return entered.load() == 1; }));
  for (int attempt = 0; attempt < 2; ++attempt) {
    const Socket refused = ConnectTcp(acceptor.GetPort());
    ASSERT_TRUE(refused.valid());
    EXPECT_EQ(refused.ReadUntilClosed(), kPerAddressLine);
  }
  acceptor.Stop();

  EXPECT_EQ(stats.connections_refused_per_ip.load(), 2U);
  const auto lines = log.LinesWith(TypeMember(nvecd::utils::kLogPerIpLimitReached));
  ASSERT_EQ(lines.size(), 1U) << log.Logged();
  EXPECT_NE(lines[0].find(R"("client_ip":"127.0.0.1")"), std::string::npos) << lines[0];
  EXPECT_NE(lines[0].find(R"("suppressed_since_last_log":0)"), std::string::npos) << lines[0];
}
