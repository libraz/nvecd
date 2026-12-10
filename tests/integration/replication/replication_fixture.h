/**
 * @file replication_fixture.h
 * @brief Fixture that runs several in-process nodes for two-node replication tests
 *
 * Every node has its own snapshot and WAL directories under one per-test temp
 * root, its own config with the replication listener on unless the node is
 * standalone, and loopback TCP and HTTP ports. A restart reuses the node's
 * directories and ports, so a peer's persisted source and a proxy's upstream
 * stay valid. Waits poll REPLICATION STATUS against a deadline; no fixed sleep
 * stands in for synchronization.
 */

#pragma once

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../utils/private_directory.h"
#include "../test_tcp_client.h"
#include "config/config.h"
#include "server/httplib_compat.h"
#include "server/nvecd_server.h"
#include "state_equivalence.h"

namespace nvecd::test {

/// Default deadline for a wait helper.
inline constexpr std::chrono::milliseconds kReplicationWaitDeadline{30000};
inline constexpr std::chrono::milliseconds kReplicationPollInterval{20};
/// Deadline for a node's TCP listener to accept after Start().
inline constexpr std::chrono::milliseconds kNodeReadyDeadline{5000};
/// Receive deadline for one command; above the default replication.timeout_ms so a FOLLOW probe can finish.
inline constexpr std::chrono::milliseconds kCommandReceiveDeadline{30000};
inline constexpr int kDefaultTestDimension = 3;
inline constexpr const char* kLoopback = "127.0.0.1";

/// Role a node is configured with when it has no replication state file; kStandalone has no replication listener.
enum class NodeRole : uint8_t { kPrimary, kReplica, kStandalone };

/// How a node is started.
enum class NodeStart : uint8_t {
  kNormal,
  kStandby,  ///< As `--standby`: a replica with no source, whatever the state file says
};

/// One in-process node and everything it owns on disk.
struct ReplicationNode {
  std::string name;
  std::filesystem::path root;
  std::filesystem::path snapshot_dir;
  std::filesystem::path wal_dir;
  config::Config config;
  std::unique_ptr<server::NvecdServer> server;
  uint16_t tcp_port = 0;
  uint16_t http_port = 0;
  uint16_t replication_port = 0;
};

/// `key: value` lines of an INFO-framed reply (REPLICATION STATUS, INFO), `replica<N>` lines included.
inline std::map<std::string, std::string> ParseKeyValueSection(const std::string& reply) {
  std::map<std::string, std::string> fields;
  size_t pos = 0;
  while (pos < reply.size()) {
    size_t end = reply.find('\n', pos);
    if (end == std::string::npos) {
      end = reply.size();
    }
    std::string line = reply.substr(pos, end - pos);
    pos = end + 1;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#') {
      continue;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos || line.find(' ') < colon) {
      continue;  // Status line ("OK REPLICATION_STATUS") or END
    }
    std::string value = line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
      value.erase(0, 1);
    }
    fields[line.substr(0, colon)] = value;
  }
  return fields;
}

/// Fields of one `replica<N>:addr=...,state=...` value.
inline std::map<std::string, std::string> ParseReplicaLine(const std::string& value) {
  std::map<std::string, std::string> fields;
  size_t pos = 0;
  while (pos <= value.size()) {
    size_t end = value.find(',', pos);
    if (end == std::string::npos) {
      end = value.size();
    }
    const std::string item = value.substr(pos, end - pos);
    const size_t eq = item.find('=');
    if (eq != std::string::npos) {
      fields[item.substr(0, eq)] = item.substr(eq + 1);
    }
    pos = end + 1;
  }
  return fields;
}

/// HTTP reply reduced to what tests assert on; status 0 when the request did not complete.
struct HttpReply {
  int status = 0;
  std::string body;
  std::string retry_after;  ///< Retry-After header, empty when absent
};

/**
 * @brief Base fixture for multi-node replication tests
 *
 * AddNode() lays out a node and its config without starting it; tests adjust
 * Node(i).config before StartNode(i). Indices are stable for the test.
 */
class ReplicationFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<uint64_t> sequence{0};
    root_ = std::filesystem::temp_directory_path() /
            ("nvecd_repl_" + std::to_string(getpid()) + "_" + std::to_string(sequence.fetch_add(1)));
    std::filesystem::remove_all(root_);
    nvecd::test::CreatePrivateDirectories(root_);
  }

  void TearDown() override {
    for (size_t i = 0; i < nodes_.size(); ++i) {
      StopNode(i);
    }
    nodes_.clear();
    std::error_code ignored;
    std::filesystem::remove_all(root_, ignored);
  }

  /**
   * @brief Lay out a node: directories, ports and config for @p role
   * @return The node's index
   */
  size_t AddNode(NodeRole role, int dimension = kDefaultTestDimension) {
    ReplicationNode node;
    node.name = "node" + std::to_string(nodes_.size());
    node.root = root_ / node.name;
    node.snapshot_dir = node.root / "snapshots";
    node.wal_dir = node.root / "wal";
    nvecd::test::CreatePrivateDirectories(node.snapshot_dir);
    nvecd::test::CreatePrivateDirectories(node.wal_dir);
    node.config = BaseConfig(node, role, dimension);
    nodes_.push_back(std::move(node));
    return nodes_.size() - 1;
  }

  ReplicationNode& Node(size_t index) { return nodes_.at(index); }
  size_t NodeCount() const { return nodes_.size(); }

  /**
   * @brief Start a laid-out node and wait until its TCP listener accepts
   *
   * The ports bound on this start are written back into the node's config, so
   * a restart rebinds the same TCP, HTTP and replication ports.
   */
  ::testing::AssertionResult StartNode(size_t index, NodeStart start = NodeStart::kNormal) {
    auto& node = Node(index);
    if (node.server) {
      return ::testing::AssertionFailure() << node.name << " is already running";
    }
    if (auto launched = LaunchServer(node, start); !launched) {
      node.server.reset();
      return launched;
    }
    node.tcp_port = node.server->GetPort();
    node.http_port = node.server->GetHttpPort();
    node.config.api.tcp.port = node.tcp_port;
    node.config.api.http.port = node.http_port;
    if (node.config.replication.listen.enabled) {
      node.replication_port = ReadBackReplicationPort(node);
      node.config.replication.listen.port = node.replication_port;
      if (node.replication_port == 0) {
        return ::testing::AssertionFailure() << node.name << ": the server does not report its replication port";
      }
    }
    return WaitUntil(
        [&node] {
          try {
            TcpClient probe(kLoopback, node.tcp_port);
            return true;
          } catch (const std::exception&) {
            return false;
          }
        },
        kNodeReadyDeadline, node.name + " TCP listener");
  }

  /// Stop a node; its directories stay. No-op when it is not running.
  void StopNode(size_t index) {
    auto& node = Node(index);
    if (node.server) {
      node.server->Stop();
      node.server.reset();
    }
  }

  /// Stop and start again on the same directories and the same TCP, HTTP and replication ports.
  ::testing::AssertionResult RestartNode(size_t index, NodeStart start = NodeStart::kNormal) {
    StopNode(index);
    return StartNode(index, start);
  }

  /// Start node 0 as primary and node 1 as a replica following it, and wait until the link streams.
  ::testing::AssertionResult StartPrimaryAndReplica(int dimension = kDefaultTestDimension) {
    const size_t primary = AddNode(NodeRole::kPrimary, dimension);
    const size_t replica = AddNode(NodeRole::kReplica, dimension);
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
    return WaitForPrimarySeesStreaming(primary);
  }

  // ---- Commands -------------------------------------------------------------

  /**
   * @brief One command on a fresh TCP connection to @p index
   *
   * Fresh per command because a replica closes the connection after refusing
   * a write. Returns what arrived before a close or @p deadline; empty when
   * the connect fails.
   */
  std::string Send(size_t index, const std::string& command,
                   std::chrono::milliseconds deadline = kCommandReceiveDeadline) {
    try {
      TcpClient client(kLoopback, Node(index).tcp_port);
      client.SetReceiveTimeout(deadline);
      return client.SendCommand(command);
    } catch (const std::exception&) {
      return {};
    }
  }

  /// A persistent connection to @p index; throws when the connect fails.
  std::unique_ptr<TcpClient> Connect(size_t index) {
    return std::make_unique<TcpClient>(kLoopback, Node(index).tcp_port);
  }

  /// REPLICATION STATUS of @p index as key -> value; empty when the reply is not OK.
  std::map<std::string, std::string> ReplicationStatus(size_t index) {
    const std::string reply = Send(index, "REPLICATION STATUS");
    if (reply.rfind("OK", 0) != 0) {
      return {};
    }
    return ParseKeyValueSection(reply);
  }

  /// One REPLICATION STATUS field; empty when absent.
  std::string StatusField(size_t index, const std::string& key) {
    const auto status = ReplicationStatus(index);
    const auto it = status.find(key);
    return it == status.end() ? std::string() : it->second;
  }

  /// A numeric REPLICATION STATUS field; nullopt when absent or not a number.
  std::optional<uint64_t> StatusNumber(size_t index, const std::string& key) {
    const std::string text = StatusField(index, key);
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
      return std::nullopt;
    }
    return std::stoull(text);
  }

  /// One INFO field of @p index; empty when absent.
  std::string InfoField(size_t index, const std::string& key) {
    const std::string reply = Send(index, "INFO");
    if (reply.rfind("OK", 0) != 0) {
      return {};
    }
    const auto fields = ParseKeyValueSection(reply);
    const auto it = fields.find(key);
    return it == fields.end() ? std::string() : it->second;
  }

  /// REPLICATION FOLLOW from @p replica to @p primary's replication listener.
  std::string Follow(size_t replica, size_t primary, bool discard = false) {
    return Send(replica, "REPLICATION FOLLOW " + std::string(kLoopback) + " " +
                             std::to_string(Node(primary).replication_port) + (discard ? " DISCARD" : ""));
  }

  std::string Promote(size_t index, bool force = false) {
    return Send(index, force ? "REPLICATION PROMOTE FORCE" : "REPLICATION PROMOTE");
  }

  /// REPLICATION HANDOVER on @p primary toward @p target's replication listener.
  std::string Handover(size_t primary, size_t target, std::chrono::milliseconds timeout) {
    return Send(primary,
                "REPLICATION HANDOVER " + std::string(kLoopback) + " " + std::to_string(Node(target).replication_port) +
                    " " + std::to_string(timeout.count()),
                timeout + kCommandReceiveDeadline);
  }

  // ---- HTTP -----------------------------------------------------------------

  HttpReply HttpGet(size_t index, const std::string& path) {
    httplib::Client http(kLoopback, Node(index).http_port);
    return ToReply(http.Get(path));
  }

  HttpReply HttpPost(size_t index, const std::string& path, const std::string& json_body) {
    httplib::Client http(kLoopback, Node(index).http_port);
    return ToReply(http.Post(path, json_body, "application/json"));
  }

  // ---- Waits ----------------------------------------------------------------

  /// Poll @p predicate until it holds or @p deadline passes.
  static ::testing::AssertionResult WaitUntil(const std::function<bool()>& predicate,
                                              std::chrono::milliseconds deadline, const std::string& what) {
    const auto until = std::chrono::steady_clock::now() + deadline;
    while (true) {
      if (predicate()) {
        return ::testing::AssertionSuccess();
      }
      if (std::chrono::steady_clock::now() >= until) {
        return ::testing::AssertionFailure() << "timed out after " << deadline.count() << " ms waiting for " << what;
      }
      std::this_thread::sleep_for(kReplicationPollInterval);
    }
  }

  /// Wait until replication_link_state of @p index equals @p state (e.g. "streaming").
  ::testing::AssertionResult WaitForLinkState(size_t index, const std::string& state,
                                              std::chrono::milliseconds deadline = kReplicationWaitDeadline) {
    std::string last;
    auto result = WaitUntil(
        [&] {
          last = StatusField(index, "replication_link_state");
          return last == state;
        },
        deadline, Node(index).name + " replication_link_state == " + state);
    return result ? result : (result << " (last: '" << last << "')");
  }

  /// Wait until replication_applied_sequence of @p index reaches @p sequence.
  ::testing::AssertionResult WaitForAppliedSequence(size_t index, uint64_t sequence,
                                                    std::chrono::milliseconds deadline = kReplicationWaitDeadline) {
    std::optional<uint64_t> last;
    auto result = WaitUntil(
        [&] {
          last = StatusNumber(index, "replication_applied_sequence");
          return last && *last >= sequence;
        },
        deadline, Node(index).name + " replication_applied_sequence >= " + std::to_string(sequence));
    return result ? result : (result << " (last: " << (last ? std::to_string(*last) : "none") << ")");
  }

  /// Wait until @p replica has applied everything @p primary has written so far.
  ::testing::AssertionResult WaitForCaughtUp(size_t replica, size_t primary,
                                             std::chrono::milliseconds deadline = kReplicationWaitDeadline) {
    const auto target = StatusNumber(primary, "wal_sequence");
    if (!target) {
      return ::testing::AssertionFailure() << Node(primary).name << " reports no wal_sequence";
    }
    return WaitForAppliedSequence(replica, *target, deadline);
  }

  /**
   * @brief Wait until @p primary lists a replica in state "streaming"
   *
   * The primary marks a replica streaming only after its first ACK, later than
   * the replica's own link state; HANDOVER is refused before that.
   */
  ::testing::AssertionResult WaitForPrimarySeesStreaming(
      size_t primary, std::chrono::milliseconds deadline = kReplicationWaitDeadline) {
    return WaitUntil(
        [&] {
          for (const auto& [key, value] : ReplicationStatus(primary)) {
            if (key.rfind("replica", 0) == 0 && key.find_first_not_of("0123456789", 7) == std::string::npos &&
                ParseReplicaLine(value)["state"] == "streaming") {
              return true;
            }
          }
          return false;
        },
        deadline, Node(primary).name + " lists a streaming replica");
  }

  /// Wait until REPLICATION STATUS field @p key of @p index equals @p value.
  ::testing::AssertionResult WaitForStatusField(size_t index, const std::string& key, const std::string& value,
                                                std::chrono::milliseconds deadline = kReplicationWaitDeadline) {
    std::string last;
    auto result = WaitUntil(
        [&] {
          last = StatusField(index, key);
          return last == value;
        },
        deadline, Node(index).name + " " + key + " == " + value);
    return result ? result : (result << " (last: '" << last << "')");
  }

  // ---- Equivalence ----------------------------------------------------------

  /// Snapshot @p index with DUMP SAVE and read its stores back.
  utils::Expected<StoreContent, utils::Error> Capture(size_t index) {
    auto& node = Node(index);
    const std::string file = "equivalence-" + std::to_string(capture_sequence_++) + ".nvec";
    return CaptureNodeContent(node.tcp_port, node.snapshot_dir, file, node.config);
  }

  /// Content equivalence of two running nodes; on failure the message lists the first differences.
  ::testing::AssertionResult NodesEquivalent(size_t a, size_t b, size_t max_shown = kDefaultMaxReportedDifferences) {
    auto content_a = Capture(a);
    if (!content_a) {
      return ::testing::AssertionFailure() << Node(a).name << ": " << content_a.error().message();
    }
    auto content_b = Capture(b);
    if (!content_b) {
      return ::testing::AssertionFailure() << Node(b).name << ": " << content_b.error().message();
    }
    return StoreContentEquivalent(*content_a, *content_b, Node(a).name, Node(b).name, max_shown);
  }

  std::filesystem::path root_;
  std::vector<ReplicationNode> nodes_;

 private:
  /**
   * @brief Construct and start the node's server; the only place that knows how a standby start is requested
   *
   * A standby start goes through the server's own startup option, not a state
   * file written beforehand.
   */
  static ::testing::AssertionResult LaunchServer(ReplicationNode& node, NodeStart start) {
    server::ServerOptions options;
    options.standby = start == NodeStart::kStandby;
    node.server = std::make_unique<server::NvecdServer>(node.config, options);
    auto started = node.server->Start();
    if (!started) {
      return ::testing::AssertionFailure() << node.name << " failed to start: " << started.error().message();
    }
    return ::testing::AssertionSuccess();
  }

  /// Replication port the running server bound; the only place that asks the server for it. 0 = not reported.
  static uint16_t ReadBackReplicationPort(const ReplicationNode& node) { return node.server->GetReplicationPort(); }

  /// Config shared by every node, with the replication settings for @p role.
  static config::Config BaseConfig(const ReplicationNode& node, NodeRole role, int dimension) {
    config::Config config;
    config.api.tcp.bind = kLoopback;
    config.api.tcp.port = 0;
    config.api.http.enabled = true;
    config.api.http.bind = kLoopback;
    config.api.http.port = 0;
    config.network.allow_cidrs = {"127.0.0.1/32"};
    config.perf.max_connections = 64;
    config.perf.thread_pool_size = 4;

    // Lock mode makes DUMP SAVE synchronous; no scheduled snapshot runs behind a test.
    config.snapshot.dir = node.snapshot_dir.string();
    config.snapshot.mode = "lock";
    config.snapshot.interval_sec = 0;

    config.events.context_buffer_size = 100;
    config.events.decay_factor = 0.95;
    config.events.decay_interval_sec = 300;
    config.vectors.index_presize_dimension = static_cast<uint32_t>(dimension);

    // Replication streams WAL records, so the WAL must be on and carry vector bodies.
    config.wal.enabled = true;
    config.wal.dir = node.wal_dir.string();
    config.wal.include_vectors = true;

    config.replication.listen.enabled = role != NodeRole::kStandalone;
    config.replication.listen.bind = kLoopback;
    config.replication.listen.port = 0;
    config.replication.initial_role = role == NodeRole::kReplica ? "replica" : "primary";
    return config;
  }

  static HttpReply ToReply(const httplib::Result& result) {
    HttpReply reply;
    if (!result) {
      return reply;
    }
    reply.status = result->status;
    reply.body = result->body;
    reply.retry_after = result->get_header_value("Retry-After");
    return reply;
  }

  uint64_t capture_sequence_ = 0;
};

}  // namespace nvecd::test
