/**
 * @file handover_e2e_test.cpp
 * @brief Client traffic survives a planned handover
 *
 * Writers reach the cluster only through SwitchingProxy, as they would through
 * a virtual IP: retrying TCP clients (readonly_retry_ms), HTTP clients that
 * honour Retry-After, and one raw TCP client that records every refusal. The
 * primary hands over to its replica within a 5000 ms HANDOVER timeout, the test
 * moves the proxy upstream on OK REPLICATION_HANDED_OVER, and every acknowledged
 * write must be on the new primary. The only refusals allowed are READONLY
 * Replica and READONLY Role change, and a replica closes the TCP or HTTP
 * connection after the former.
 * Searches go directly to both nodes and must never fail.
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "client/nvecdclient.h"
#include "replication_fixture.h"
#include "server/httplib_compat.h"
#include "switching_proxy.h"

namespace nvecd::test {
namespace {

constexpr const char* kReplicaRefusal = "ERROR READONLY Replica; writes go to the primary\r\n";
constexpr const char* kRoleChangeRefusal = "ERROR READONLY Role change in progress\r\n";
constexpr std::chrono::milliseconds kHandoverTimeout{5000};
constexpr uint32_t kReadOnlyRetryMs = 10000;
/// Acknowledged writes needed on either side of the switch.
constexpr size_t kWritesPerPhase = 100;
constexpr size_t kRetryingTcpWriters = 2;
constexpr size_t kHttpWriters = 2;
constexpr size_t kSearchThreads = 4;
constexpr int kSeedCount = 8;

/// What every client thread saw.
struct TrafficLog {
  std::mutex mutex;
  std::set<std::string> acknowledged;
  std::vector<std::string> failures;  ///< Anything the contract does not allow
  std::atomic<size_t> acknowledged_count{0};
  std::atomic<size_t> refusals_seen{0};
  std::atomic<size_t> reads_ok{0};

  void Acknowledge(const std::string& id) {
    const std::lock_guard<std::mutex> lock(mutex);
    acknowledged.insert(id);
    acknowledged_count.fetch_add(1);
  }
  void Fail(const std::string& what) {
    const std::lock_guard<std::mutex> lock(mutex);
    failures.push_back(what);
  }
};

std::vector<float> VectorFor(uint64_t n) {
  return {static_cast<float>(n % 97 + 1), 0.5F, 1.0F};
}

/// One HTTP/1.1 keep-alive connection driven by hand, so a server-side close shows as EOF instead of a reconnect.
class RawHttpConnection {
 public:
  explicit RawHttpConnection(uint16_t port) {
    signal(SIGPIPE, SIG_IGN);  // NOLINT(cert-err33-c)
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, kLoopback, &addr.sin_addr);
    if (fd_ >= 0 && connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      close(fd_);
      fd_ = -1;
    }
  }
  ~RawHttpConnection() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  RawHttpConnection(const RawHttpConnection&) = delete;
  RawHttpConnection& operator=(const RawHttpConnection&) = delete;

  bool connected() const { return fd_ >= 0; }

  /// A keep-alive JSON POST; the whole response (head and Content-Length body), or what arrived before EOF/timeout.
  std::string Post(const std::string& path, const std::string& body) {
    const std::string request = "POST " + path + " HTTP/1.1\r\nHost: " + kLoopback +
                                "\r\nConnection: keep-alive\r\nContent-Type: application/json\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" + body;
    if (send(fd_, request.data(), request.size(), 0) != static_cast<ssize_t>(request.size())) {
      return "";
    }
    const auto until = std::chrono::steady_clock::now() + kReplicationWaitDeadline;
    while (true) {
      const size_t head_end = buffer_.find("\r\n\r\n");
      if (head_end != std::string::npos) {
        const size_t total = head_end + 4 + ContentLength(buffer_.substr(0, head_end));
        if (buffer_.size() >= total) {
          std::string response = buffer_.substr(0, total);
          buffer_.erase(0, total);
          return response;
        }
      }
      if (Receive(until) <= 0) {
        return std::exchange(buffer_, std::string());
      }
    }
  }

  /// True when the server closes the connection before @p deadline without sending anything more.
  bool ClosedWithin(std::chrono::milliseconds deadline) {
    if (!buffer_.empty()) {
      return false;
    }
    errno = 0;
    const ssize_t received = Receive(std::chrono::steady_clock::now() + deadline);
    return received == 0 || (received < 0 && errno == ECONNRESET);
  }

 private:
  static size_t ContentLength(const std::string& head) {
    constexpr const char* kHeader = "\r\nContent-Length: ";
    const size_t at = head.find(kHeader);
    return at == std::string::npos ? 0 : std::stoul(head.substr(at + std::char_traits<char>::length(kHeader)));
  }

  /// One recv appended to the buffer: >0 bytes read, 0 on EOF, <0 on error or when @p until passes first.
  ssize_t Receive(std::chrono::steady_clock::time_point until) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
    pollfd watched{fd_, POLLIN, 0};
    if (left.count() <= 0 || poll(&watched, 1, static_cast<int>(left.count())) <= 0) {
      return -1;
    }
    char chunk[4096];
    const ssize_t received = recv(fd_, chunk, sizeof(chunk), 0);
    if (received > 0) {
      buffer_.append(chunk, static_cast<size_t>(received));
    }
    return received;
  }

  int fd_ = -1;
  std::string buffer_;
};

class HandoverE2ETest : public ReplicationFixture {
 protected:
  void TearDown() override {
    StopTraffic();
    tcp_proxy_.Stop();
    http_proxy_.Stop();
    ReplicationFixture::TearDown();
  }

  /// Primary and replica with @p index_type, linked, seeded, with both proxies pointed at the primary.
  ::testing::AssertionResult StartClusterBehindProxies(const std::string& index_type) {
    const size_t primary = AddNode(NodeRole::kPrimary);
    const size_t replica = AddNode(NodeRole::kReplica);
    Node(primary).config.similarity.index_type = index_type;
    Node(replica).config.similarity.index_type = index_type;
    if (auto ok = StartNode(primary); !ok) {
      return ok;
    }
    if (auto ok = StartNode(replica); !ok) {
      return ok;
    }
    const std::string reply = Follow(replica, primary);
    if (reply.rfind("OK REPLICATION_FOLLOWING", 0) != 0) {
      return ::testing::AssertionFailure() << "REPLICATION FOLLOW failed: " << reply;
    }
    if (auto ok = WaitForLinkState(replica, "streaming"); !ok) {
      return ok;
    }
    for (int i = 0; i < kSeedCount; ++i) {
      const std::string id = "seed" + std::to_string(i);
      for (const std::string& command :
           {"VECSET " + id + " " + std::to_string(i + 1) + ".0 1.0 0.5",
            "EVENT seedctx ADD " + id + " " + std::to_string(i * 10 + 10) + " timestamp=" + std::to_string(1000 + i)}) {
        if (const std::string seeded = Send(primary, command); seeded.rfind("OK", 0) != 0) {
          return ::testing::AssertionFailure() << command << ": " << seeded;
        }
      }
    }
    if (auto ok = WaitForCaughtUp(replica, primary); !ok) {
      return ok;
    }
    if (!tcp_proxy_.Start() || !http_proxy_.Start()) {
      return ::testing::AssertionFailure() << "proxy failed to start";
    }
    PointProxiesAt(primary);
    return ::testing::AssertionSuccess();
  }

  void PointProxiesAt(size_t index) {
    tcp_proxy_.SetUpstream(kLoopback, Node(index).tcp_port);
    http_proxy_.SetUpstream(kLoopback, Node(index).http_port);
  }

  void StartWriters() {
    for (size_t i = 0; i < kRetryingTcpWriters; ++i) {
      threads_.emplace_back([this, i] { RetryingTcpWriter(i); });
    }
    threads_.emplace_back([this] { ObservingTcpWriter(); });
    for (size_t i = 0; i < kHttpWriters; ++i) {
      threads_.emplace_back([this, i] { HttpWriter(i); });
    }
  }

  /// Searches that alternate SIM and REC, each thread connected directly to node (thread % 2).
  void StartDirectSearchers(size_t count) {
    for (size_t i = 0; i < count; ++i) {
      threads_.emplace_back([this, i] { DirectSearcher(i, i % 2); });
    }
  }

  void StopTraffic() {
    stop_.store(true);
    for (auto& thread : threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
    threads_.clear();
  }

  ::testing::AssertionResult WaitForAcknowledged(size_t count) {
    return WaitUntil([&] { return log_.acknowledged_count.load() >= count; }, kReplicationWaitDeadline,
                     std::to_string(count) + " acknowledged writes");
  }

  /// Hand node 0 over to node 1 within kHandoverTimeout, then move both proxies.
  void HandOverAndSwitch() {
    ASSERT_TRUE(WaitForPrimarySeesStreaming(0));
    const std::string reply = Handover(0, 1, kHandoverTimeout);
    ASSERT_EQ(reply.rfind("OK REPLICATION_HANDED_OVER final_sequence=", 0), 0U) << reply;
    PointProxiesAt(1);
  }

  /// Writers on either side of the switch, then the traffic and data checks.
  void RunHandoverUnderTraffic() {
    ASSERT_TRUE(WaitForAcknowledged(kWritesPerPhase));
    HandOverAndSwitch();
    const size_t at_switch = log_.acknowledged_count.load();
    ASSERT_TRUE(WaitForAcknowledged(at_switch + kWritesPerPhase));
    StopTraffic();
    ExpectContractHeld();
  }

  /// No client failure, every acknowledged write on the new primary, and the old primary following it.
  void ExpectContractHeld() {
    {
      const std::lock_guard<std::mutex> lock(log_.mutex);
      EXPECT_TRUE(log_.failures.empty()) << log_.failures.size() << " client failures, first: '"
                                         << log_.failures.front() << "'";
    }
    auto content = Capture(1);
    ASSERT_TRUE(content) << content.error().message();
    size_t missing = 0;
    std::string first_missing;
    for (const auto& id : log_.acknowledged) {
      if (content->vectors.count(id) == 0 && missing++ == 0) {
        first_missing = id;
      }
    }
    EXPECT_EQ(missing, 0U) << "acknowledged writes missing on the new primary, first: " << first_missing;

    EXPECT_EQ(StatusField(1, "role"), "primary");
    EXPECT_EQ(StatusField(0, "role"), "replica");
    ASSERT_TRUE(WaitForLinkState(0, "streaming"));
    ASSERT_TRUE(WaitForCaughtUp(0, 1));
    EXPECT_TRUE(NodesEquivalent(1, 0));
  }

  SwitchingProxy tcp_proxy_;
  SwitchingProxy http_proxy_;
  TrafficLog log_;

 private:
  /// The client retries READONLY refusals for kReadOnlyRetryMs; any error it returns is a failure.
  void RetryingTcpWriter(size_t writer) {
    client::ClientConfig config;
    config.host = kLoopback;
    config.port = tcp_proxy_.port();
    config.readonly_retry_ms = kReadOnlyRetryMs;
    client::NvecdClient client(config);
    if (auto connected = client.Connect(); !connected) {
      log_.Fail("retrying TCP connect: " + connected.error().message());
      return;
    }
    for (uint64_t n = 0; !stop_.load(); ++n) {
      const std::string id = "tcp" + std::to_string(writer) + "_" + std::to_string(n);
      auto written = client.Vecset(id, VectorFor(n));
      if (written) {
        log_.Acknowledge(id);
        continue;
      }
      log_.Fail("retrying TCP VECSET " + id + ": " + written.error().message());
      if (!client.IsConnected()) {
        (void)client.Connect();
      }
    }
  }

  /// Raw client that sees every refusal: only the two READONLY replies, and a replica closes after its own.
  void ObservingTcpWriter() {
    std::unique_ptr<TcpClient> client;
    for (uint64_t n = 0; !stop_.load();) {
      const std::string id = "raw" + std::to_string(n);
      if (!client) {
        try {
          client = std::make_unique<TcpClient>(kLoopback, tcp_proxy_.port());
        } catch (const std::exception&) {
          log_.Fail("raw TCP connect through the proxy failed");
          std::this_thread::sleep_for(kReplicationPollInterval);
          continue;
        }
      }
      const auto vector = VectorFor(n);
      const std::string reply = client->SendCommand("VECSET " + id + " " + std::to_string(vector[0]) + " 0.5 1.0");
      if (reply == "OK VECSET\r\n") {
        log_.Acknowledge(id);
        ++n;
        continue;
      }
      if (reply == kReplicaRefusal) {
        log_.refusals_seen.fetch_add(1);
        if (const std::string after = client->SendCommand("INFO"); !after.empty()) {
          log_.Fail("connection stayed open after READONLY Replica: " + after);
        }
      } else if (reply == kRoleChangeRefusal) {
        log_.refusals_seen.fetch_add(1);
      } else {
        log_.Fail("raw TCP VECSET " + id + ": '" + reply + "'");
      }
      client.reset();
      std::this_thread::sleep_for(kReplicationPollInterval);
    }
  }

  /// HTTP client that waits Retry-After seconds on a 503 carrying it; anything else is a failure.
  void HttpWriter(size_t writer) {
    for (uint64_t n = 0; !stop_.load();) {
      const std::string id = "http" + std::to_string(writer) + "_" + std::to_string(n);
      httplib::Client http(kLoopback, http_proxy_.port());
      const auto result =
          http.Post("/vecset", R"({"id":")" + id + R"(","vector":[)" + std::to_string(VectorFor(n)[0]) + ",0.5,1.0]}",
                    "application/json");
      if (!result) {
        log_.Fail("HTTP /vecset " + id + ": transport error " + httplib::to_string(result.error()));
        ++n;
        continue;
      }
      if (result->status == 200) {
        log_.Acknowledge(id);
        ++n;
        continue;
      }
      const std::string retry_after = result->get_header_value("Retry-After");
      if (result->status == 503 && !retry_after.empty() &&
          retry_after.find_first_not_of("0123456789") == std::string::npos) {
        std::this_thread::sleep_for(std::chrono::seconds(std::stoi(retry_after)));
        continue;
      }
      log_.Fail("HTTP /vecset " + id + ": " + std::to_string(result->status) + " " + result->body);
      ++n;
    }
  }

  void DirectSearcher(size_t thread, size_t node) {
    std::unique_ptr<TcpClient> client;
    try {
      client = std::make_unique<TcpClient>(kLoopback, Node(node).tcp_port);
    } catch (const std::exception&) {
      log_.Fail("searcher " + std::to_string(thread) + " could not connect to " + Node(node).name);
      return;
    }
    for (uint64_t n = 0; !stop_.load(); ++n) {
      const std::string command = n % 2 == 0
                                      ? "SIM seed" + std::to_string((thread + n) % kSeedCount) + " 5 mode=vectors"
                                      : std::string("REC seedctx 5");
      const std::string reply = client->SendCommand(command);
      if (reply.rfind("OK RESULTS", 0) == 0) {
        log_.reads_ok.fetch_add(1);
      } else {
        log_.Fail(Node(node).name + " " + command + ": '" + reply + "'");
        if (reply.empty()) {
          return;
        }
      }
    }
  }

  std::atomic<bool> stop_{false};
  std::vector<std::thread> threads_;
};

TEST_F(HandoverE2ETest, AcknowledgedTcpAndHttpWritesSurviveHandoverBehindProxy) {
  ASSERT_TRUE(StartClusterBehindProxies("flat"));
  StartWriters();
  RunHandoverUnderTraffic();
}

TEST_F(HandoverE2ETest, HnswSearchesOnBothNodesNeverFailAcrossHandover) {
  ASSERT_TRUE(StartClusterBehindProxies("hnsw"));
  StartWriters();
  StartDirectSearchers(kSearchThreads);
  const size_t reads_before = log_.reads_ok.load();
  RunHandoverUnderTraffic();
  EXPECT_GT(log_.reads_ok.load(), reads_before);
}

// The new primary keeps the same kind of connection open across two writes, so
// the close seen on the old primary is its answer to READONLY Replica.
TEST_F(HandoverE2ETest, ReplicaClosesHttpKeepAliveConnectionAfterReadOnlyRefusal) {
  ASSERT_TRUE(StartClusterBehindProxies("flat"));
  HandOverAndSwitch();

  RawHttpConnection to_primary(Node(1).http_port);
  ASSERT_TRUE(to_primary.connected());
  for (const char* id : {"kept0", "kept1"}) {
    const std::string written =
        to_primary.Post("/vecset", std::string(R"({"id":")") + id + R"(","vector":[1.0,0.5,1.0]})");
    EXPECT_EQ(written.rfind("HTTP/1.1 200", 0), 0U) << written;
  }

  RawHttpConnection to_replica(Node(0).http_port);
  ASSERT_TRUE(to_replica.connected());
  const std::string refused = to_replica.Post("/vecset", R"({"id":"refused0","vector":[1.0,0.5,1.0]})");
  EXPECT_EQ(refused.rfind("HTTP/1.1 503", 0), 0U) << refused;
  EXPECT_NE(refused.find("\r\nRetry-After: 1\r\n"), std::string::npos) << refused;
  EXPECT_NE(refused.find("\r\nConnection: close\r\n"), std::string::npos) << refused;
  EXPECT_NE(refused.find("Replica; writes go to the primary"), std::string::npos) << refused;
  EXPECT_NE(refused.find("\"READONLY\""), std::string::npos) << refused;
  EXPECT_TRUE(to_replica.ClosedWithin(kReplicationWaitDeadline))
      << "HTTP connection stayed open after READONLY Replica";
}

}  // namespace
}  // namespace nvecd::test
