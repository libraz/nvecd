/**
 * @file support_test.cpp
 * @brief Self-tests of the replication test support: the switching proxy and state equivalence
 *
 * Runs against standalone nodes with no replication listener; the negative controls prove
 * the equivalence check can fail and that its report names the differing key.
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "replication_fixture.h"
#include "state_equivalence.h"
#include "switching_proxy.h"

namespace nvecd::test {
namespace {

constexpr std::chrono::milliseconds kSocketReceiveTimeout{5000};
constexpr std::chrono::milliseconds kCounterWaitDeadline{5000};
constexpr char kCaseFlip = 0x20;
constexpr size_t kLargePayloadBytes = 32 * 1024;

/**
 * @brief Loopback upstream that echoes every byte XOR @p mask
 *
 * Two upstreams with different masks tell apart which one a proxied
 * connection reached, however the bytes are segmented.
 */
class EchoUpstream {
 public:
  explicit EchoUpstream(char mask) : mask_(mask) {}
  ~EchoUpstream() { Stop(); }

  EchoUpstream(const EchoUpstream&) = delete;
  EchoUpstream& operator=(const EchoUpstream&) = delete;

  bool Start() {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (listen_fd_ < 0 || bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(listen_fd_, 16) < 0 || getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0 ||
        pipe(wake_.data()) < 0) {
      return false;
    }
    port_ = ntohs(addr.sin_port);
    accept_thread_ = std::thread([this] { AcceptLoop(); });
    return true;
  }

  void Stop() {
    if (accept_thread_.joinable()) {
      const char wake = 1;
      (void)write(wake_[1], &wake, 1);
      accept_thread_.join();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const int fd : fds_) {
        shutdown(fd, SHUT_RDWR);
      }
    }
    for (auto& worker : workers_) {
      worker.join();
    }
    workers_.clear();
    for (const int fd : fds_) {
      close(fd);
    }
    fds_.clear();
    for (int* fd : {&listen_fd_, &wake_[0], &wake_[1]}) {
      if (*fd >= 0) {
        close(*fd);
        *fd = -1;
      }
    }
  }

  uint16_t port() const { return port_; }

 private:
  void AcceptLoop() {
    std::array<pollfd, 2> fds{pollfd{listen_fd_, POLLIN, 0}, pollfd{wake_[0], POLLIN, 0}};
    while (poll(fds.data(), fds.size(), -1) >= 0 && fds[1].revents == 0) {
      const int fd = accept(listen_fd_, nullptr, nullptr);
      if (fd < 0) {
        continue;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      fds_.push_back(fd);
      workers_.emplace_back([this, fd] { Echo(fd); });
    }
  }

  void Echo(int fd) const {
    std::array<char, 4096> buffer{};
    while (true) {
      const ssize_t received = recv(fd, buffer.data(), buffer.size(), 0);
      if (received <= 0) {
        return;
      }
      for (ssize_t i = 0; i < received; ++i) {
        buffer[static_cast<size_t>(i)] = static_cast<char>(buffer[static_cast<size_t>(i)] ^ mask_);
      }
      if (send(fd, buffer.data(), static_cast<size_t>(received), 0) != received) {
        return;
      }
    }
  }

  char mask_;
  int listen_fd_ = -1;
  std::array<int, 2> wake_{-1, -1};
  uint16_t port_ = 0;
  std::thread accept_thread_;
  std::mutex mutex_;
  std::vector<int> fds_;
  std::list<std::thread> workers_;
};

/// Blocking loopback client with a receive timeout, so a missing reply fails instead of hanging.
class RawClient {
 public:
  explicit RawClient(uint16_t port) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
      close(fd_);
      fd_ = -1;
      return;
    }
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(kSocketReceiveTimeout.count() / 1000);
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    const int enable = 1;
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof(enable));
#endif
  }
  ~RawClient() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  RawClient(const RawClient&) = delete;
  RawClient& operator=(const RawClient&) = delete;

  bool connected() const { return fd_ >= 0; }

  /// Send @p data and read back exactly as many bytes; empty when the peer closes or times out first.
  std::string RoundTrip(const std::string& data) {
    if (send(fd_, data.data(), data.size(), 0) != static_cast<ssize_t>(data.size())) {
      return {};
    }
    std::string reply;
    std::array<char, 4096> buffer{};
    while (reply.size() < data.size()) {
      const ssize_t received = recv(fd_, buffer.data(), buffer.size(), 0);
      if (received <= 0) {
        return {};
      }
      reply.append(buffer.data(), static_cast<size_t>(received));
    }
    return reply;
  }

  /// Send @p data, then read until the peer closes; empty plus timed_out when the receive timeout passes first.
  std::string SendAndReceiveUntilClose(const std::string& data, bool& timed_out) {
    timed_out = false;
    if (send(fd_, data.data(), data.size(), 0) != static_cast<ssize_t>(data.size())) {
      return {};
    }
    std::string reply;
    std::array<char, 4096> buffer{};
    while (true) {
      const ssize_t received = recv(fd_, buffer.data(), buffer.size(), 0);
      if (received > 0) {
        reply.append(buffer.data(), static_cast<size_t>(received));
        continue;
      }
      timed_out = received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
      return reply;
    }
  }

  /// True when the next receive reports EOF or a reset, not data and not a timeout.
  bool SeesClose() {
    char byte = 0;
    const ssize_t received = recv(fd_, &byte, 1, 0);
    return received == 0 || (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
  }

 private:
  int fd_ = -1;
};

std::string Flipped(std::string text) {
  for (auto& c : text) {
    c = static_cast<char>(c ^ kCaseFlip);
  }
  return text;
}

class ReplicationSupportTest : public ReplicationFixture {
 protected:
  /// A running node with no replication listener.
  size_t StartStandaloneNode() {
    const size_t index = AddNode(NodeRole::kStandalone);
    EXPECT_TRUE(StartNode(index));
    return index;
  }

  /// Send each command and expect OK.
  void Feed(size_t index, const std::vector<std::string>& commands) {
    auto client = Connect(index);
    for (const auto& command : commands) {
      const std::string reply = client->SendCommand(command);
      EXPECT_TRUE(ContainsOK(reply)) << command << " -> " << reply;
    }
  }

  StoreContent CaptureOrFail(size_t index) {
    auto content = Capture(index);
    EXPECT_TRUE(content.has_value()) << (content ? "" : content.error().message());
    return content ? *content : StoreContent{};
  }

  /// Contexts, vectors, metadata and edges, with explicit timestamps so two nodes store identical events.
  static std::vector<std::string> BaseCommands() {
    return {
        "EVENT ctx1 ADD item1 100 timestamp=1700000000",
        "EVENT ctx1 ADD item2 90 timestamp=1700000001",
        "EVENT ctx1 ADD item3 80 timestamp=1700000002",
        "EVENT ctx2 ADD item2 70 timestamp=1700000003",
        "EVENT ctx2 ADD item3 60 timestamp=1700000004",
        "VECSET item1 1.0 0.0 0.0",
        "VECSET item2 0.9 0.1 0.0",
        "VECSET item3 0.0 1.0 0.0",
        "METASET item1 status:active",
        "METASET item2 status:draft",
    };
  }

  /// Feed two nodes the base commands plus one differing command each, and return the failure message.
  std::string DifferenceMessage(const std::string& on_a, const std::string& on_b) {
    const size_t a = StartStandaloneNode();
    const size_t b = StartStandaloneNode();
    auto commands_a = BaseCommands();
    auto commands_b = BaseCommands();
    commands_a.push_back(on_a);
    commands_b.push_back(on_b);
    Feed(a, commands_a);
    Feed(b, commands_b);
    const auto result = StoreContentEquivalent(CaptureOrFail(a), CaptureOrFail(b), "a", "b");
    EXPECT_FALSE(result);
    return result.message();
  }
};

// ---- SwitchingProxy ---------------------------------------------------------

TEST_F(ReplicationSupportTest, ProxyPumpsBytesBothWays) {
  EchoUpstream upstream(0);
  ASSERT_TRUE(upstream.Start());
  SwitchingProxy proxy;
  ASSERT_TRUE(proxy.Start());
  ASSERT_NE(proxy.port(), 0);
  proxy.SetUpstream(kLoopback, upstream.port());

  RawClient client(proxy.port());
  ASSERT_TRUE(client.connected());
  EXPECT_EQ(client.RoundTrip("hello"), "hello");
  const std::string large(kLargePayloadBytes, 'x');
  EXPECT_EQ(client.RoundTrip(large), large);
}

TEST_F(ReplicationSupportTest, ProxySetUpstreamAffectsOnlyNewConnections) {
  EchoUpstream old_upstream(0);
  EchoUpstream new_upstream(kCaseFlip);
  ASSERT_TRUE(old_upstream.Start());
  ASSERT_TRUE(new_upstream.Start());
  SwitchingProxy proxy;
  ASSERT_TRUE(proxy.Start());
  proxy.SetUpstream(kLoopback, old_upstream.port());

  RawClient before(proxy.port());
  ASSERT_EQ(before.RoundTrip("ping"), "ping");

  proxy.SetUpstream(kLoopback, new_upstream.port());
  RawClient after(proxy.port());
  EXPECT_EQ(after.RoundTrip("ping"), Flipped("ping"));
  EXPECT_EQ(before.RoundTrip("again"), "again");
}

TEST_F(ReplicationSupportTest, ProxyDropAllClosesLiveConnections) {
  EchoUpstream upstream(0);
  ASSERT_TRUE(upstream.Start());
  SwitchingProxy proxy;
  ASSERT_TRUE(proxy.Start());
  proxy.SetUpstream(kLoopback, upstream.port());

  RawClient first(proxy.port());
  RawClient second(proxy.port());
  ASSERT_EQ(first.RoundTrip("a"), "a");
  ASSERT_EQ(second.RoundTrip("b"), "b");
  EXPECT_EQ(proxy.ActiveConnections(), 2U);

  proxy.DropAll();
  EXPECT_EQ(proxy.ActiveConnections(), 0U);
  EXPECT_TRUE(first.SeesClose());
  EXPECT_TRUE(second.SeesClose());

  RawClient third(proxy.port());
  EXPECT_EQ(third.RoundTrip("c"), "c");
}

TEST_F(ReplicationSupportTest, ProxyStopIsIdempotent) {
  SwitchingProxy never_started;
  never_started.Stop();
  EXPECT_EQ(never_started.port(), 0);

  EchoUpstream upstream(0);
  ASSERT_TRUE(upstream.Start());
  {
    SwitchingProxy proxy;
    ASSERT_TRUE(proxy.Start());
    proxy.SetUpstream(kLoopback, upstream.port());
    RawClient client(proxy.port());
    ASSERT_EQ(client.RoundTrip("x"), "x");
    proxy.Stop();
    EXPECT_TRUE(client.SeesClose());
    EXPECT_EQ(proxy.ActiveConnections(), 0U);
    proxy.Stop();
  }  // Destructor runs Stop a third time.
}

TEST_F(ReplicationSupportTest, ProxyCountersAreConsistent) {
  EchoUpstream upstream(0);
  ASSERT_TRUE(upstream.Start());
  SwitchingProxy proxy;
  ASSERT_TRUE(proxy.Start());
  EXPECT_EQ(proxy.TotalAccepted(), 0U);

  // No upstream: the client is accepted, counted, and closed at once.
  {
    RawClient orphan(proxy.port());
    EXPECT_TRUE(orphan.SeesClose());
  }
  EXPECT_EQ(proxy.TotalAccepted(), 1U);
  EXPECT_EQ(proxy.ActiveConnections(), 0U);

  proxy.SetUpstream(kLoopback, upstream.port());
  auto first = std::make_unique<RawClient>(proxy.port());
  RawClient second(proxy.port());
  ASSERT_EQ(first->RoundTrip("1"), "1");
  ASSERT_EQ(second.RoundTrip("2"), "2");
  EXPECT_EQ(proxy.TotalAccepted(), 3U);
  EXPECT_EQ(proxy.ActiveConnections(), 2U);

  first.reset();
  EXPECT_TRUE(WaitUntil([&] { return proxy.ActiveConnections() == 1U; }, kCounterWaitDeadline,
                        "one active connection after a client closes"));
  EXPECT_EQ(proxy.TotalAccepted(), 3U);
}

TEST_F(ReplicationSupportTest, ProxyDropAfterUpstreamBytesCutsAtTheOffsetThenPartitionsUntilSetUpstream) {
  EchoUpstream upstream(0);
  ASSERT_TRUE(upstream.Start());
  SwitchingProxy proxy;
  ASSERT_TRUE(proxy.Start());
  proxy.SetUpstream(kLoopback, upstream.port());
  proxy.DropAfterUpstreamBytes(10);
  EXPECT_FALSE(proxy.DropTripped());

  RawClient cut(proxy.port());
  ASSERT_EQ(cut.RoundTrip("abcdef"), "abcdef");
  bool timed_out = false;
  EXPECT_EQ(cut.SendAndReceiveUntilClose("ghijklmn", timed_out), "ghij");
  EXPECT_FALSE(timed_out);
  EXPECT_TRUE(proxy.DropTripped());
  ASSERT_EQ(proxy.UpstreamBytesPerConnection().size(), 1U);
  EXPECT_EQ(proxy.UpstreamBytesPerConnection()[0], 10U);

  // Partitioned: a new client is closed on accept.
  {
    RawClient refused(proxy.port());
    EXPECT_TRUE(refused.SeesClose());
  }

  // SetUpstream ends the partition; the cut was one-shot, so the new connection is not cut.
  proxy.SetUpstream(kLoopback, upstream.port());
  RawClient after(proxy.port());
  const std::string large(kLargePayloadBytes, 'y');
  EXPECT_EQ(after.RoundTrip(large), large);
  const auto bytes = proxy.UpstreamBytesPerConnection();
  ASSERT_EQ(bytes.size(), 2U);
  EXPECT_EQ(bytes[1], kLargePayloadBytes);
}

// ---- State equivalence ------------------------------------------------------

TEST_F(ReplicationSupportTest, NodeCapturedTwiceIsEquivalentToItself) {
  const size_t node = StartStandaloneNode();
  Feed(node, BaseCommands());
  const auto first = CaptureOrFail(node);
  const auto second = CaptureOrFail(node);

  // Non-empty content in every compared category, so the comparison is not vacuous.
  EXPECT_EQ(first.contexts.size(), 2U);
  EXPECT_EQ(first.vectors.size(), 3U);
  EXPECT_EQ(first.metadata.size(), 2U);
  EXPECT_FALSE(first.edges.empty());
  EXPECT_FALSE(first.popularity.empty());
  EXPECT_TRUE(StoreContentEquivalent(first, second, "first", "second"));
}

TEST_F(ReplicationSupportTest, IndependentNodesFedSameCommandsAreEquivalent) {
  const size_t a = StartStandaloneNode();
  const size_t b = StartStandaloneNode();
  Feed(a, BaseCommands());
  Feed(b, BaseCommands());
  const auto content_a = CaptureOrFail(a);
  EXPECT_FALSE(content_a.edges.empty());
  EXPECT_TRUE(StoreContentEquivalent(content_a, CaptureOrFail(b), "a", "b"));
}

TEST_F(ReplicationSupportTest, DifferingVectorValueIsReportedWithItsKey) {
  const std::string message = DifferenceMessage("VECSET item4 0.5 0.5 0.0", "VECSET item4 0.5 0.4 0.0");
  EXPECT_NE(message.find("vector 'item4'"), std::string::npos) << message;
}

TEST_F(ReplicationSupportTest, DifferingEdgeValueIsReportedWithItsKey) {
  // An edge weighs the product of the two scores, so item4's score in ctx1 changes its edge to item1.
  const std::string message =
      DifferenceMessage("EVENT ctx1 ADD item4 50 timestamp=1700000010", "EVENT ctx1 ADD item4 40 timestamp=1700000010");
  EXPECT_NE(message.find("edge 'item1' -> 'item4'"), std::string::npos) << message;
}

TEST_F(ReplicationSupportTest, DifferingMetadataValueIsReportedWithItsKey) {
  const std::string message = DifferenceMessage("METASET item3 status:active", "METASET item3 status:draft");
  EXPECT_NE(message.find("metadata 'item3'"), std::string::npos) << message;
}

}  // namespace
}  // namespace nvecd::test
