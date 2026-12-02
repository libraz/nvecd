/**
 * @file crash_failover_e2e_test.cpp
 * @brief Failover after the primary process is killed with SIGKILL
 *
 * The primary runs as the real server binary in a child process, so its end
 * skips every shutdown step; the replica runs in-process and follows it
 * through a proxy. The proxy cuts the replica off while writes continue, and
 * the primary is killed while a client is still writing, so it dies holding a
 * tail the replica never received. The promoted replica holds exactly the
 * writes it applied, a prefix of what the client sent. The old primary,
 * restarted with --standby on its own directories, is refused as diverged
 * until FOLLOW discards that tail, and then converges with the new primary.
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "replication_fixture.h"
#include "switching_proxy.h"

#ifndef NVECD_BINARY
#error "NVECD_BINARY must name the server binary"
#endif

namespace nvecd::test {
namespace {

namespace fs = std::filesystem;

/// Writes the replica applies before it is cut off, and the primary acknowledges after that.
constexpr uint64_t kAppliedBeforeCut = 100;
constexpr uint64_t kAcknowledgedAfterCut = 50;
constexpr std::chrono::milliseconds kChildReadyDeadline{10000};

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

/// An ephemeral loopback port that was free a moment ago.
uint16_t FreePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  ::inet_pton(AF_INET, kLoopback, &address.sin_addr);
  socklen_t length = sizeof(address);
  uint16_t port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
    port = ntohs(address.sin_port);
  }
  ::close(fd);
  return port;
}

class CrashFailoverE2ETest : public ReplicationFixture {
 protected:
  void TearDown() override {
    StopWriter();
    KillChild();
    proxy_.Stop();
    ReplicationFixture::TearDown();
  }

  /// Lay out the node the child process serves: fixed free ports and a config file written from its config.
  size_t AddChildNode() {
    const size_t index = AddNode(NodeRole::kPrimary);
    auto& node = Node(index);
    node.tcp_port = FreePort();
    node.replication_port = FreePort();
    node.config.api.tcp.port = node.tcp_port;
    node.config.api.http.enabled = false;
    node.config.replication.listen.port = node.replication_port;
    const auto& c = node.config;
    std::ofstream(ChildConfigPath(index))
        << "api:\n  tcp:\n    bind: \"" << c.api.tcp.bind << "\"\n    port: " << c.api.tcp.port
        << "\n  http:\n    enabled: false\n"
        << "network:\n  allow_cidrs: [\"127.0.0.1/32\"]\n"
        << "performance:\n  thread_pool_size: " << c.perf.thread_pool_size
        << "\n  max_connections: " << c.perf.max_connections << "\n"
        << "snapshot:\n  dir: \"" << c.snapshot.dir << "\"\n  mode: \"" << c.snapshot.mode
        << "\"\n  interval_sec: " << c.snapshot.interval_sec << "\n"
        << "events:\n  context_buffer_size: " << c.events.context_buffer_size
        << "\n  decay_factor: " << c.events.decay_factor << "\n  decay_interval_sec: " << c.events.decay_interval_sec
        << "\n"
        << "vectors:\n  index_presize_dimension: " << c.vectors.index_presize_dimension << "\n"
        << "wal:\n  enabled: true\n  dir: \"" << c.wal.dir << "\"\n  include_vectors: true\n"
        << "replication:\n  listen:\n    enabled: true\n    bind: \"" << c.replication.listen.bind
        << "\"\n    port: " << c.replication.listen.port << "\n  initial_role: \"primary\"\n"
        << "logging:\n  file: \"" << (node.root / "server.log").string() << "\"\n";
    return index;
  }

  fs::path ChildConfigPath(size_t index) { return Node(index).root / "config.yaml"; }

  /// Run the server binary on @p index's config file and wait until its TCP listener accepts.
  ::testing::AssertionResult SpawnChild(size_t index, bool standby) {
    if (child_ > 0) {
      return ::testing::AssertionFailure() << "a child server is already running";
    }
    const std::string config = ChildConfigPath(index).string();
    const std::string output = (Node(index).root / "stdout.log").string();
    const pid_t child = ::fork();
    if (child < 0) {
      return ::testing::AssertionFailure() << "fork failed";
    }
    if (child == 0) {
      const int fd = ::open(output.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
      if (fd >= 0) {
        ::dup2(fd, STDOUT_FILENO);
        ::dup2(fd, STDERR_FILENO);
        ::close(fd);
      }
      if (standby) {
        ::execl(NVECD_BINARY, NVECD_BINARY, "-c", config.c_str(), "--standby", static_cast<char*>(nullptr));
      } else {
        ::execl(NVECD_BINARY, NVECD_BINARY, "-c", config.c_str(), static_cast<char*>(nullptr));
      }
      _exit(127);
    }
    child_ = child;
    bool exited = false;
    const uint16_t port = Node(index).tcp_port;
    auto ready = WaitUntil(
        [&] {
          int status = 0;
          if (::waitpid(child_, &status, WNOHANG) == child_) {
            exited = true;
            child_ = -1;
            return true;
          }
          try {
            TcpClient probe(kLoopback, port);
            return true;
          } catch (const std::exception&) {
            return false;
          }
        },
        kChildReadyDeadline, Node(index).name + " child TCP listener");
    if (exited) {
      return ::testing::AssertionFailure() << Node(index).name << " exited before accepting; see " << output;
    }
    return ready;
  }

  /// SIGKILL the child and reap it; the wait status, or -1 when none was running.
  int KillChild() {
    if (child_ <= 0) {
      return -1;
    }
    ::kill(child_, SIGKILL);
    int status = 0;
    ::waitpid(child_, &status, 0);
    child_ = -1;
    return status;
  }

  /// One client writing VECSETs to @p index until stopped or refused; every id is recorded before it is sent.
  void StartWriter(size_t index) {
    const uint16_t port = Node(index).tcp_port;
    writer_ = std::thread([this, port] {
      try {
        TcpClient client(kLoopback, port);
        for (uint64_t n = 0; !stop_writer_.load(); ++n) {
          const std::string id = "crash" + std::to_string(n);
          {
            const std::lock_guard<std::mutex> lock(mutex_);
            sent_.push_back(id);
          }
          if (client.SendCommand("VECSET " + id + " 1.0 0.5 0.25") != "OK VECSET\r\n") {
            return;
          }
          acknowledged_.fetch_add(1);
        }
      } catch (const std::exception&) {
        return;
      }
    });
  }

  void StopWriter() {
    stop_writer_.store(true);
    if (writer_.joinable()) {
      writer_.join();
    }
  }

  std::vector<std::string> Sent() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return sent_;
  }

  SwitchingProxy proxy_;
  pid_t child_ = -1;
  std::thread writer_;
  std::atomic<bool> stop_writer_{false};
  std::atomic<uint64_t> acknowledged_{0};
  std::mutex mutex_;
  std::vector<std::string> sent_;
};

TEST_F(CrashFailoverE2ETest, KilledPrimaryIsReplacedByItsReplicaAndRejoinsAfterDiscardingItsTail) {
  const size_t old_primary = AddChildNode();
  ASSERT_TRUE(SpawnChild(old_primary, /*standby=*/false));
  const size_t replica = AddNode(NodeRole::kReplica);
  ASSERT_TRUE(StartNode(replica));
  ASSERT_TRUE(proxy_.Start());
  proxy_.SetUpstream(kLoopback, Node(old_primary).replication_port);
  ASSERT_TRUE(
      StartsWith(Send(replica, "REPLICATION FOLLOW " + std::string(kLoopback) + " " + std::to_string(proxy_.port())),
                 "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
  const auto base = StatusNumber(old_primary, "wal_sequence");
  ASSERT_TRUE(base.has_value());

  // Records reach the replica, then it is cut off while the primary keeps acknowledging writes.
  StartWriter(old_primary);
  ASSERT_TRUE(WaitForAppliedSequence(replica, *base + kAppliedBeforeCut));
  proxy_.SetUpstream(kLoopback, 0);
  proxy_.DropAll();
  const uint64_t acknowledged_at_cut = acknowledged_.load();
  ASSERT_TRUE(WaitUntil([&] { return acknowledged_.load() >= acknowledged_at_cut + kAcknowledgedAfterCut; },
                        kReplicationWaitDeadline, "writes acknowledged after the cut"));

  const int status = KillChild();
  ASSERT_TRUE(WIFSIGNALED(status));
  ASSERT_EQ(WTERMSIG(status), SIGKILL);
  StopWriter();

  ASSERT_TRUE(WaitUntil([&] { return StatusField(replica, "replication_link_state") != "streaming"; },
                        kReplicationWaitDeadline, "the replica to notice the primary is gone"));
  const auto applied = StatusNumber(replica, "replication_applied_sequence");
  ASSERT_TRUE(applied.has_value());
  const std::string promoted = Promote(replica);
  ASSERT_TRUE(StartsWith(promoted, "OK REPLICATION_PROMOTED replication_history_id=")) << promoted;

  // One writer and nothing else written: write n carries sequence base + n + 1, so the replica holds a prefix.
  const std::vector<std::string> sent = Sent();
  const uint64_t held = *applied - *base;
  ASSERT_GE(held, kAppliedBeforeCut);
  ASSERT_LT(held, sent.size());
  ASSERT_GE(acknowledged_.load(), held + kAcknowledgedAfterCut);
  {
    auto content = Capture(replica);
    ASSERT_TRUE(content) << content.error().message();
    std::vector<std::string> missing;
    std::vector<std::string> unexpected;
    for (uint64_t n = 0; n < sent.size(); ++n) {
      const bool present = content->vectors.count(sent[n]) != 0;
      if (n < held && !present) {
        missing.push_back(sent[n]);
      } else if (n >= held && present) {
        unexpected.push_back(sent[n]);
      }
    }
    EXPECT_TRUE(missing.empty()) << missing.size() << " applied writes missing, first: " << missing.front();
    EXPECT_TRUE(unexpected.empty()) << unexpected.size()
                                    << " writes past the applied sequence present, first: " << unexpected.front();
  }
  for (int n = 0; n < 5; ++n) {
    EXPECT_EQ(Send(replica, "VECSET after_promote" + std::to_string(n) + " 0.0 1.0 0.0"), "OK VECSET\r\n");
  }

  // The old primary comes back on its own directories holding writes the new history does not have.
  ASSERT_TRUE(SpawnChild(old_primary, /*standby=*/true));
  EXPECT_EQ(StatusField(old_primary, "role"), "replica");
  const auto old_tail = StatusNumber(old_primary, "wal_sequence");
  ASSERT_TRUE(old_tail.has_value());
  ASSERT_GE(*old_tail, *base + held + kAcknowledgedAfterCut);
  EXPECT_EQ(Follow(old_primary, replica), "ERROR CONFLICT follow refused: diverged\r\n");
  EXPECT_EQ(StatusField(old_primary, "role"), "replica");

  ASSERT_TRUE(StartsWith(Follow(old_primary, replica, /*discard=*/true), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(old_primary, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(old_primary, replica));
  EXPECT_TRUE(NodesEquivalent(replica, old_primary));
  EXPECT_EQ(Send(old_primary, "SIM " + sent[held] + " 5 mode=vectors"), "OK RESULTS 0\r\nEND\r\n");
}

}  // namespace
}  // namespace nvecd::test
