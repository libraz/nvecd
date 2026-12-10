/**
 * @file manager_test.cpp
 * @brief Replication manager: role transitions on one node, and follow / handover between two on loopback
 */

#include "server/replication/manager.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

#include "../../utils/private_directory.h"
#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/replication/protocol.h"
#include "server/replication/state_file.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_fork.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server::replication {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr uint32_t kReplicationTimeoutMs = 1000;
/// Upper bound for anything a test expects to happen; never reached when the code is right.
constexpr milliseconds kWait{15000};
constexpr uint64_t kSyncedRecords = 3;

bool WaitFor(const std::function<bool()>& condition, milliseconds wait = kWait) {
  const auto deadline = Clock::now() + wait;
  while (!condition()) {
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(milliseconds(5));
  }
  return true;
}

std::array<uint8_t, 16> MakeId(uint8_t base) {
  std::array<uint8_t, 16> id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<uint8_t>(base + i);
  }
  return id;
}

/// A loopback port nothing listens on.
uint16_t ClosedPort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  ::close(fd);
  return ntohs(addr.sin_port);
}

Command Vecset(const std::string& id, std::vector<float> vector) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = id;
  cmd.vector = std::move(vector);
  return cmd;
}

/**
 * @brief One node: stores, WAL, fork writer, a replication listener and the manager under test
 *
 * The listener hands each accepted descriptor to Manager::AcceptReplica, as the
 * server's replication acceptor does.
 */
class Node {
 public:
  explicit Node(const fs::path& root) : root_(root) {
    fs::remove_all(root_);
    nvecd::test::CreatePrivateDirectories(root_ / "wal");
    nvecd::test::CreatePrivateDirectories(root_ / "snapshots");
    config_.wal.enabled = true;
    config_.wal.dir = (root_ / "wal").string();
    config_.snapshot.dir = (root_ / "snapshots").string();
    config_.snapshot.mode = "fork";
    config_.replication.timeout_ms = kReplicationTimeoutMs;
    event_store_ = std::make_unique<events::EventStore>(config_.events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_.vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_.similarity, config_.vectors, metadata_store_.get());
    cache_ = std::make_unique<cache::SimilarityCache>(1024 * 1024, 0, 0);
    auto variables = config::RuntimeVariableManager::Create(config_);
    EXPECT_TRUE(variables.has_value());
    variable_manager_ = std::move(*variables);
    ctx_.reset(new HandlerContext{event_store_.get(),  // NOLINT(cppcoreguidelines-owning-memory)
                                  co_index_.get(),
                                  vector_store_.get(),
                                  metadata_store_.get(),
                                  similarity_engine_.get(),
                                  {},
                                  variable_manager_.get(),
                                  stats_,
                                  &config_,
                                  loading_,
                                  read_only_,
                                  root_.string(),
                                  "",
                                  ""});
    ctx_->cache.store(cache_.get(), std::memory_order_release);
    ctx_->write_serialization_gate = &gate_;
    ctx_->fork_snapshot_writer = &fork_writer_;
  }

  ~Node() {
    StopListener();
    if (manager_) {
      manager_->Stop();
    }
    manager_.reset();
    fork_writer_.WaitForChild();
    wal_.Close();
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  Node(Node&&) = delete;
  Node& operator=(Node&&) = delete;

  /// Write the state file the next Open() reads.
  void WriteState(const std::function<void(ReplicationState&)>& mutate) {
    auto store = StateStore::Open(config_.wal.dir);
    ASSERT_TRUE(store.has_value()) << store.error().message();
    ASSERT_TRUE(store->Update(mutate).has_value());
  }

  /// Read the state file as a restart would.
  ReplicationState ReadState() const {
    auto store = StateStore::Open(config_.wal.dir);
    EXPECT_TRUE(store.has_value());
    return store ? store->Get() : ReplicationState{};
  }

  void OpenWal() {
    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = config_.wal.dir;
    wal_config.sync_on_write = true;
    ASSERT_TRUE(wal_.Open(wal_config, 0).has_value());
    fork_writer_.SetWal(&wal_);
  }

  void AppendVecset(const std::string& id, float first) {
    const Command cmd = Vecset(id, {first, 1.0F});
    const auto payload = EncodeCommand(cmd);
    ASSERT_TRUE(wal_.Append(WalOpForCommand(cmd), payload.data(), payload.size()).has_value());
  }

  /// Open the manager (as the server does before recovery), the WAL, the listener, then Start().
  utils::Expected<void, utils::Error> Boot(bool standby = false, bool listen = true) {
    config_.replication.listen.enabled = listen;
    ManagerOptions options;
    options.standby = standby;
    options.listen_port = [this] { return listen_port_.load(); };
    options.set_decay_enabled = [this](bool enabled) { decay_enabled_.store(enabled); };
    options.release_connection = [](int /*fd*/) {};
    options.node_version = "test";
    auto opened = Manager::Open(ctx_.get(), std::move(options));
    if (!opened) {
      return utils::MakeUnexpected(opened.error());
    }
    manager_ = std::move(*opened);
    if (!wal_.IsOpen()) {
      OpenWal();
    }
    ctx_->wal = &wal_;
    if (listen) {
      StartListener();
    }
    return manager_->Start();
  }

  uint16_t port() const { return listen_port_.load(); }
  Manager& manager() { return *manager_; }
  HandlerContext& ctx() { return *ctx_; }
  config::Config& config() { return config_; }
  storage::WriteAheadLog& wal() { return wal_; }
  vectors::VectorStore& vectors() { return *vector_store_; }
  bool decay_enabled() const { return decay_enabled_.load(); }
  const fs::path& root() const { return root_; }

 private:
  void StartListener() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(listen_fd_, 16), 0);
    socklen_t len = sizeof(addr);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    listen_port_.store(ntohs(addr.sin_port));
    accept_thread_ = std::thread([this] {
      while (!stop_listener_.load()) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        if (::poll(&pfd, 1, 20) <= 0) {
          continue;
        }
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
          continue;
        }
        if (!manager_->AcceptReplica(fd, "127.0.0.1")) {
          ::close(fd);
        }
      }
    });
  }

  void StopListener() {
    stop_listener_.store(true);
    if (accept_thread_.joinable()) {
      accept_thread_.join();
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  fs::path root_;
  config::Config config_;
  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex gate_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCache> cache_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;
  std::unique_ptr<HandlerContext> ctx_;
  storage::WriteAheadLog wal_;
  storage::ForkSnapshotWriter fork_writer_;
  std::unique_ptr<Manager> manager_;
  std::atomic<bool> decay_enabled_{true};
  int listen_fd_ = -1;
  std::atomic<uint16_t> listen_port_{0};
  std::atomic<bool> stop_listener_{false};
  std::thread accept_thread_;
};

fs::path TempRoot(const std::string& tag) {
  static std::atomic<int> counter{0};
  return fs::temp_directory_path() /
         ("nvecd_manager_" + std::to_string(::getpid()) + "_" + tag + "_" + std::to_string(counter.fetch_add(1)));
}

class ReplicationManagerTest : public ::testing::Test {
 protected:
  /// A primary holding vector a, and a replica with no source, both listening.
  void BootPair() {
    primary_ = std::make_unique<Node>(TempRoot("pair_primary"));
    replica_ = std::make_unique<Node>(TempRoot("pair_replica"));
    ASSERT_TRUE(primary_->vectors().SetVector("a", {1.0F, 0.0F}).has_value());
    ASSERT_TRUE(primary_->Boot().has_value());
    replica_->WriteState([](ReplicationState& state) { state.role = Role::kReplica; });
    ASSERT_TRUE(replica_->Boot().has_value());
  }

  void TearDown() override {
    replica_.reset();
    primary_.reset();
  }

  /// FOLLOW the primary and wait until the replica streams with vector a installed.
  void FollowAndStream() {
    const ControlResult followed = replica_->manager().Follow("127.0.0.1", primary_->port(), false);
    ASSERT_EQ(followed.error, ControlError::kNone) << followed.detail;
    EXPECT_EQ(followed.detail, "fullsync");
    ASSERT_TRUE(WaitFor([&] { return replica_->manager().GetStatus().replication_link_state == "streaming"; }))
        << replica_->manager().GetStatus().replication_link_state;
    EXPECT_TRUE(replica_->vectors().HasVector("a"));
    EXPECT_FALSE(replica_->ctx().loading.load());
    EXPECT_EQ(replica_->manager().GetStatus().replication_full_syncs, 1U);
    EXPECT_TRUE(WaitFor([&] { return primary_->manager().GetStatus().replication_full_syncs == 1; }));
    // The primary counts the session as streaming once its first ACK arrives.
    ASSERT_TRUE(WaitFor([&] {
      const auto replicas = primary_->manager().GetStatus().replicas;
      return replicas.size() == 1 && replicas[0].state == "streaming";
    }));
  }

  std::unique_ptr<Node> primary_;
  std::unique_ptr<Node> replica_;
};

// ---------------------------------------------------------------------------
// Role-change table on one node
// ---------------------------------------------------------------------------

// Model (pairwise, role x flag x command raised to 3-wise; 37 rows):
//   role:    primary, replica
//   history: none, synced, sync_pending
//   flag:    none, handover_unresolved, durability_failed, snapshot_running
//   source:  none, unreachable
//   command: follow, promote, promote_force, handover, dump_load
// Constraints:
//   IF role = primary THEN history = synced
//   IF role = primary THEN flag != handover_unresolved
//   IF role = primary THEN source = none
//   IF flag = handover_unresolved THEN source = unreachable
// FOLLOW and HANDOVER aim at a closed loopback port, so the table never needs a peer.

enum class History : uint8_t { kNone, kSynced, kSyncPending };
enum class Flag : uint8_t { kNone, kHandoverUnresolved, kDurabilityFailed, kSnapshotRunning };
enum class Cmd : uint8_t { kFollow, kPromote, kPromoteForce, kHandover, kDumpLoad };

struct TransitionCase {
  Role role;
  History history;
  Flag flag;
  bool source;
  Cmd command;
};

std::ostream& operator<<(std::ostream& out, const TransitionCase& c) {
  static const char* const kHistory[] = {"none", "synced", "sync_pending"};
  static const char* const kFlag[] = {"none", "handover_unresolved", "durability_failed", "snapshot_running"};
  static const char* const kCmd[] = {"follow", "promote", "promote_force", "handover", "dump_load"};
  return out << (c.role == Role::kPrimary ? "primary" : "replica") << "/" << kHistory[static_cast<int>(c.history)]
             << "/" << kFlag[static_cast<int>(c.flag)] << "/" << (c.source ? "unreachable" : "none") << "/"
             << kCmd[static_cast<int>(c.command)];
}

constexpr Role P = Role::kPrimary;
constexpr Role R = Role::kReplica;

const TransitionCase kTransitions[] = {
    {P, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kDumpLoad},
    {R, History::kSyncPending, Flag::kDurabilityFailed, true, Cmd::kPromote},
    {R, History::kSyncPending, Flag::kNone, false, Cmd::kHandover},
    {R, History::kSynced, Flag::kSnapshotRunning, true, Cmd::kPromote},
    {R, History::kSyncPending, Flag::kSnapshotRunning, false, Cmd::kPromoteForce},
    {R, History::kNone, Flag::kHandoverUnresolved, true, Cmd::kFollow},
    {P, History::kSynced, Flag::kSnapshotRunning, false, Cmd::kFollow},
    {R, History::kNone, Flag::kDurabilityFailed, false, Cmd::kPromoteForce},
    {R, History::kSyncPending, Flag::kHandoverUnresolved, true, Cmd::kDumpLoad},
    {P, History::kSynced, Flag::kNone, false, Cmd::kPromoteForce},
    {R, History::kSynced, Flag::kHandoverUnresolved, true, Cmd::kHandover},
    {R, History::kSynced, Flag::kHandoverUnresolved, true, Cmd::kPromoteForce},
    {R, History::kNone, Flag::kNone, true, Cmd::kPromote},
    {R, History::kNone, Flag::kSnapshotRunning, true, Cmd::kDumpLoad},
    {R, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kHandover},
    {R, History::kSyncPending, Flag::kHandoverUnresolved, true, Cmd::kPromote},
    {R, History::kNone, Flag::kNone, false, Cmd::kPromote},
    {R, History::kSynced, Flag::kNone, true, Cmd::kDumpLoad},
    {R, History::kSynced, Flag::kDurabilityFailed, true, Cmd::kDumpLoad},
    {P, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kPromote},
    {R, History::kSyncPending, Flag::kNone, true, Cmd::kFollow},
    {R, History::kSyncPending, Flag::kSnapshotRunning, false, Cmd::kHandover},
    {R, History::kNone, Flag::kDurabilityFailed, false, Cmd::kFollow},
    {P, History::kSynced, Flag::kNone, false, Cmd::kDumpLoad},
    {R, History::kSynced, Flag::kSnapshotRunning, true, Cmd::kFollow},
    {R, History::kNone, Flag::kNone, true, Cmd::kHandover},
    {P, History::kSynced, Flag::kNone, false, Cmd::kHandover},
    {R, History::kSynced, Flag::kNone, true, Cmd::kPromoteForce},
    {P, History::kSynced, Flag::kSnapshotRunning, false, Cmd::kHandover},
    {P, History::kSynced, Flag::kSnapshotRunning, false, Cmd::kDumpLoad},
    {P, History::kSynced, Flag::kNone, false, Cmd::kFollow},
    {P, History::kSynced, Flag::kSnapshotRunning, false, Cmd::kPromote},
    {P, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kFollow},
    {P, History::kSynced, Flag::kSnapshotRunning, false, Cmd::kPromoteForce},
    {P, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kHandover},
    {P, History::kSynced, Flag::kNone, false, Cmd::kPromote},
    {P, History::kSynced, Flag::kDurabilityFailed, false, Cmd::kPromoteForce},
};

/// What a row must produce: an error and its text, or success (error kNone, empty text).
struct Expected {
  ControlError error = ControlError::kNone;
  std::string text;
};

/// Refusal text of the flag that blocks every role change, if any.
std::optional<std::string> Blocker(Flag flag) {
  if (flag == Flag::kDurabilityFailed) {
    return "cannot change role: durability failed";
  }
  if (flag == Flag::kSnapshotRunning) {
    return "cannot change role: snapshot in progress";
  }
  return std::nullopt;
}

Expected Oracle(const TransitionCase& c, uint16_t handover_port) {
  const auto invalid = [](std::string text) { return Expected{ControlError::kInvalidState, std::move(text)}; };
  switch (c.command) {
    case Cmd::kFollow:
      if (auto blocker = Blocker(c.flag)) {
        return invalid(*blocker);
      }
      return {ControlError::kCannotConnect, ""};
    case Cmd::kHandover:
      return invalid(c.role == P ? "handover target is not a streaming replica" : "not primary");
    case Cmd::kDumpLoad:
      return c.role == P ? Expected{} : invalid("DUMP LOAD is not allowed on a replica");
    case Cmd::kPromote:
    case Cmd::kPromoteForce:
      if (c.role == P) {
        return invalid("already primary");
      }
      if (c.command == Cmd::kPromote && c.flag == Flag::kHandoverUnresolved) {
        return invalid("handover unresolved; promote 127.0.0.1:" + std::to_string(handover_port) + " or use FORCE");
      }
      if (auto blocker = Blocker(c.flag)) {
        return invalid(*blocker);
      }
      if (c.history == History::kSyncPending) {
        return invalid("cannot promote: loading");
      }
      return {};
  }
  return {};
}

/// Run one table row on a fresh node.
void RunTransition(const TransitionCase& c) {
  Node node(TempRoot("table"));
  const uint16_t dead_port = ClosedPort();
  const auto base_id = MakeId(0x10);

  node.WriteState([&](ReplicationState& state) {
    state.role = c.role;
    if (c.history != History::kNone) {
      state.lineage = {LineageEntry{base_id, 1}};
    }
    state.sync_pending = c.history == History::kSyncPending;
    if (c.source) {
      state.source_host = "127.0.0.1";
      state.source_port = dead_port;
    }
    if (c.flag == Flag::kHandoverUnresolved) {
      state.handover_host = "127.0.0.1";
      state.handover_port = dead_port;
    }
  });
  if (c.history != History::kNone) {
    node.OpenWal();
    for (uint64_t i = 0; i < kSyncedRecords; ++i) {
      node.AppendVecset("v" + std::to_string(i), static_cast<float>(i));
    }
  }
  ASSERT_TRUE(node.Boot().has_value());

  // Start() discards an interrupted sync's data and holds the load session while there is no usable data.
  const bool holds_load = c.role == R && c.history != History::kSynced;
  EXPECT_EQ(node.ctx().loading.load(), holds_load);
  EXPECT_EQ(node.ctx().replica_role.load(), c.role == R);
  EXPECT_EQ(node.decay_enabled(), c.role == P);
  const uint64_t seq = node.wal().CurrentSequence();
  EXPECT_EQ(seq, c.history == History::kSynced ? kSyncedRecords : 0U);

  if (c.flag == Flag::kDurabilityFailed) {
    node.ctx().durability_failed.store(true);
  } else if (c.flag == Flag::kSnapshotRunning) {
    node.ctx().read_only.store(true);
  }
  const ReplicationState before = node.ReadState();

  ControlResult result;
  switch (c.command) {
    case Cmd::kFollow:
      result = node.manager().Follow("127.0.0.1", dead_port, false);
      break;
    case Cmd::kPromote:
      result = node.manager().Promote(false);
      break;
    case Cmd::kPromoteForce:
      result = node.manager().Promote(true);
      break;
    case Cmd::kHandover:
      result = node.manager().Handover("127.0.0.1", dead_port, 1000);
      break;
    case Cmd::kDumpLoad: {
      auto replaced = node.manager().OnDatasetReplaced();
      if (!replaced) {
        result.error = ControlError::kInvalidState;
        result.detail = replaced.error().message();
      }
      break;
    }
  }

  const Expected expected = Oracle(c, dead_port);
  EXPECT_EQ(result.error, expected.error);
  if (!expected.text.empty()) {
    EXPECT_EQ(result.detail, expected.text);
  }
  EXPECT_FALSE(node.ctx().role_change.load());

  const ReplicationState after = node.ReadState();
  if (expected.error != ControlError::kNone) {
    EXPECT_EQ(after.role, before.role);
    EXPECT_EQ(after.lineage.size(), before.lineage.size());
    EXPECT_EQ(after.source_host, before.source_host);
    EXPECT_EQ(after.handover_host, before.handover_host);
    EXPECT_EQ(node.ctx().replica_role.load(), c.role == R);
    EXPECT_EQ(node.ctx().loading.load(), holds_load);
    // A refused role change leaves a primary's decay as it was and keeps a replica's off.
    EXPECT_EQ(node.decay_enabled(), c.role == P);
    return;
  }

  ASSERT_EQ(after.role, Role::kPrimary);
  ASSERT_FALSE(after.lineage.empty());
  if (c.command == Cmd::kDumpLoad) {
    ASSERT_EQ(after.lineage.size(), 1U);
    EXPECT_NE(after.lineage.back().history_id, base_id);
    EXPECT_EQ(after.lineage.back().first_seq, seq + 1);
    return;
  }
  // PROMOTE: a new history entry, starting at 1 on a node that had none.
  EXPECT_EQ(after.lineage.size(), before.lineage.size() + 1);
  EXPECT_EQ(after.lineage.back().first_seq, before.lineage.empty() ? 1U : seq + 1);
  EXPECT_EQ(result.sequence, after.lineage.back().first_seq);
  EXPECT_EQ(result.detail, IdToHex(after.lineage.back().history_id));
  EXPECT_TRUE(after.source_host.empty());
  EXPECT_TRUE(after.handover_host.empty());
  EXPECT_FALSE(node.ctx().replica_role.load());
  EXPECT_FALSE(node.ctx().loading.load());
  EXPECT_TRUE(node.decay_enabled());
  const ReplicationStatus status = node.manager().GetStatus();
  EXPECT_EQ(status.role, "primary");
  EXPECT_EQ(status.replication_link_state, "none");
}

TEST_F(ReplicationManagerTest, RoleChangeTable) {
  for (const TransitionCase& c : kTransitions) {
    SCOPED_TRACE(::testing::PrintToString(c));
    RunTransition(c);
  }
}

// ---------------------------------------------------------------------------
// Start-up
// ---------------------------------------------------------------------------

TEST_F(ReplicationManagerTest, NoStateFileTakesTheInitialRole) {
  Node primary(TempRoot("initial_primary"));
  ASSERT_TRUE(primary.Boot().has_value());
  const ReplicationState state = primary.ReadState();
  EXPECT_EQ(state.role, Role::kPrimary);
  ASSERT_EQ(state.lineage.size(), 1U);
  EXPECT_EQ(state.lineage[0].first_seq, 1U);
  EXPECT_EQ(primary.manager().GetStatus().replication_history_id, IdToHex(state.lineage[0].history_id));
}

TEST_F(ReplicationManagerTest, WalOnlyNodeWritesNoStateFileUntilItFollows) {
  primary_ = std::make_unique<Node>(TempRoot("wal_only_primary"));
  ASSERT_TRUE(primary_->vectors().SetVector("a", {1.0F, 0.0F}).has_value());
  ASSERT_TRUE(primary_->Boot().has_value());
  replica_ = std::make_unique<Node>(TempRoot("wal_only"));
  ASSERT_TRUE(replica_->Boot(/*standby=*/false, /*listen=*/false).has_value());
  const fs::path state_file = replica_->root() / "wal" / kStateFileName;

  EXPECT_FALSE(fs::exists(state_file));
  ReplicationStatus status = replica_->manager().GetStatus();
  EXPECT_EQ(status.role, "primary");
  EXPECT_EQ(status.replication_history_id, "");

  ASSERT_TRUE(replica_->manager().OnDatasetReplaced().has_value());
  EXPECT_FALSE(fs::exists(state_file));
  const ControlResult promoted = replica_->manager().Promote(false);
  EXPECT_NE(promoted.error, ControlError::kNone);
  EXPECT_FALSE(fs::exists(state_file));
  EXPECT_EQ(replica_->manager().GetStatus().replication_history_id, "");

  const ControlResult followed = replica_->manager().Follow("127.0.0.1", primary_->port(), false);
  ASSERT_EQ(followed.error, ControlError::kNone) << followed.detail;
  ASSERT_TRUE(fs::exists(state_file));
  const ReplicationState state = replica_->ReadState();
  EXPECT_EQ(state.role, Role::kReplica);
  EXPECT_EQ(state.source_port, primary_->port());
  ASSERT_TRUE(WaitFor([&] { return replica_->manager().GetStatus().replication_link_state == "streaming"; }));
  EXPECT_EQ(replica_->manager().GetStatus().replication_history_id,
            IdToHex(primary_->ReadState().lineage.back().history_id));
}

TEST_F(ReplicationManagerTest, SyncPendingDropsSidecarsAndResetsTheWal) {
  Node node(TempRoot("sync_pending"));
  node.WriteState([](ReplicationState& state) {
    state.role = Role::kReplica;
    state.lineage = {LineageEntry{MakeId(0x20), 1}};
    state.sync_pending = true;
  });
  node.OpenWal();
  node.AppendVecset("x", 1.0F);
  const fs::path sidecar = node.root() / "snapshots" / (std::string("auto.nvec") + storage::kWalCheckpointSuffix);
  { std::ofstream(sidecar) << "7"; }
  ASSERT_TRUE(node.Boot().has_value());
  EXPECT_FALSE(fs::exists(sidecar));
  EXPECT_EQ(node.wal().CurrentSequence(), 0U);
  EXPECT_TRUE(node.ctx().loading.load());
  EXPECT_TRUE(node.ctx().replica_role.load());
  // The pending sync survives until a full sync completes.
  EXPECT_TRUE(node.ReadState().sync_pending);
}

TEST_F(ReplicationManagerTest, StandbyOverwritesACorruptStateAsASourcelessReplica) {
  Node node(TempRoot("standby"));
  { std::ofstream(node.root() / "wal" / "replication.state", std::ios::binary) << "not a state file"; }
  Node plain(TempRoot("standby_refused"));
  { std::ofstream(plain.root() / "wal" / "replication.state", std::ios::binary) << "not a state file"; }
  EXPECT_FALSE(plain.Boot().has_value());

  ASSERT_TRUE(node.Boot(/*standby=*/true).has_value());
  const ReplicationState state = node.ReadState();
  EXPECT_EQ(state.role, Role::kReplica);
  EXPECT_TRUE(state.source_host.empty());
  EXPECT_TRUE(state.sync_pending);
  EXPECT_TRUE(node.ctx().replica_role.load());
  EXPECT_TRUE(node.ctx().loading.load());
  EXPECT_EQ(node.manager().GetStatus().replication_link_state, "none");
}

TEST_F(ReplicationManagerTest, StateWriteFailureLatchesDurabilityAndKeepsTheRole) {
  Node node(TempRoot("persist_fail"));
  node.WriteState([](ReplicationState& state) {
    state.role = Role::kReplica;
    state.lineage = {LineageEntry{MakeId(0x40), 1}};
  });
  ASSERT_TRUE(node.Boot().has_value());
  const fs::path wal_dir = node.root() / "wal";
  ASSERT_EQ(::chmod(wal_dir.c_str(), 0500), 0);
  const ControlResult result = node.manager().Promote(false);
  ::chmod(wal_dir.c_str(), 0700);
  EXPECT_EQ(result.error, ControlError::kInvalidState);
  EXPECT_EQ(result.detail.rfind("cannot promote: ", 0), 0U) << result.detail;
  EXPECT_TRUE(node.ctx().durability_failed.load());
  EXPECT_TRUE(node.ctx().replica_role.load());
  EXPECT_FALSE(node.ctx().role_change.load());
  EXPECT_EQ(node.ReadState().role, Role::kReplica);
}

// ---------------------------------------------------------------------------
// Two nodes on loopback
// ---------------------------------------------------------------------------

TEST_F(ReplicationManagerTest, FollowFullSyncsThenStreamsAndTheStatusListsTheReplica) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  FollowAndStream();
  primary_->AppendVecset("b", 2.0F);
  ASSERT_TRUE(WaitFor([&] { return replica_->vectors().HasVector("b"); }));

  const std::string replica_addr = "127.0.0.1:" + std::to_string(replica_->port());
  ASSERT_TRUE(WaitFor([&] {
    const ReplicationStatus status = primary_->manager().GetStatus();
    return status.replicas.size() == 1 && status.replicas[0].state == "streaming" &&
           status.replicas[0].acked_sequence == primary_->wal().CurrentSequence();
  }));
  const ReplicationStatus status = primary_->manager().GetStatus();
  EXPECT_EQ(status.role, "primary");
  EXPECT_EQ(status.replication_replicas, 1U);
  EXPECT_EQ(status.replicas[0].addr, replica_addr);
  EXPECT_EQ(status.replicas[0].lag_records, 0U);

  const ReplicationState state = replica_->ReadState();
  EXPECT_EQ(state.source_port, primary_->port());
  const auto primary_lineage = primary_->ReadState().lineage;
  ASSERT_EQ(state.lineage.size(), primary_lineage.size());
  EXPECT_EQ(state.lineage.back().history_id, primary_lineage.back().history_id);
}

TEST_F(ReplicationManagerTest, EventsConfigMismatchIsReportedOnBothSidesUntilTheLinkEnds) {
  primary_ = std::make_unique<Node>(TempRoot("mismatch_primary"));
  replica_ = std::make_unique<Node>(TempRoot("mismatch_replica"));
  ASSERT_TRUE(primary_->vectors().SetVector("a", {1.0F, 0.0F}).has_value());
  ASSERT_TRUE(primary_->Boot().has_value());
  replica_->config().events.min_support = primary_->config().events.min_support + 1;
  replica_->WriteState([](ReplicationState& state) { state.role = Role::kReplica; });
  ASSERT_TRUE(replica_->Boot().has_value());
  EXPECT_EQ(replica_->manager().GetStatus().replication_config_mismatch, 0U);

  FollowAndStream();
  EXPECT_EQ(replica_->manager().GetStatus().replication_config_mismatch, 1U);
  EXPECT_EQ(primary_->manager().GetStatus().replication_config_mismatch, 1U);

  const ControlResult promoted = replica_->manager().Promote(true);
  ASSERT_EQ(promoted.error, ControlError::kNone) << promoted.detail;
  EXPECT_EQ(replica_->manager().GetStatus().replication_config_mismatch, 0U);
}

TEST_F(ReplicationManagerTest, FollowingItselfIsRefused) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  const ControlResult result = primary_->manager().Follow("127.0.0.1", primary_->port(), false);
  EXPECT_EQ(result.error, ControlError::kSelf);
  EXPECT_FALSE(primary_->ctx().replica_role.load());
  EXPECT_EQ(primary_->ReadState().role, Role::kPrimary);
  EXPECT_TRUE(primary_->decay_enabled());
}

TEST_F(ReplicationManagerTest, RoleChangesAfterStopAreRefusedAsShuttingDown) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  primary_->manager().Stop();

  EXPECT_EQ(primary_->manager().Follow("127.0.0.1", replica_->port(), false).error, ControlError::kShuttingDown);
  EXPECT_EQ(primary_->manager().Promote(true).error, ControlError::kShuttingDown);
  EXPECT_EQ(primary_->manager().Handover("127.0.0.1", replica_->port(), 1000).error, ControlError::kShuttingDown);
  EXPECT_FALSE(primary_->ctx().role_change.load());
  EXPECT_FALSE(primary_->ctx().replica_role.load());
  EXPECT_EQ(primary_->ReadState().role, Role::kPrimary);
}

TEST_F(ReplicationManagerTest, HandoverSwapsTheRolesAndTheOldPrimaryFollows) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  FollowAndStream();
  primary_->AppendVecset("b", 2.0F);
  const uint64_t final_seq = primary_->wal().CurrentSequence();

  const ControlResult result = primary_->manager().Handover("127.0.0.1", replica_->port(), 5000);
  ASSERT_EQ(result.error, ControlError::kNone) << result.detail;
  EXPECT_EQ(result.sequence, final_seq);
  EXPECT_FALSE(result.follow_version_blocked);
  EXPECT_TRUE(replica_->vectors().HasVector("b"));

  // The target is primary of a new history starting after the final record.
  const ReplicationState promoted = replica_->ReadState();
  EXPECT_EQ(promoted.role, Role::kPrimary);
  ASSERT_FALSE(promoted.lineage.empty());
  EXPECT_EQ(promoted.lineage.back().first_seq, final_seq + 1);
  EXPECT_FALSE(replica_->ctx().replica_role.load());
  EXPECT_TRUE(replica_->decay_enabled());

  // The old primary follows the target.
  const ReplicationState demoted = primary_->ReadState();
  EXPECT_EQ(demoted.role, Role::kReplica);
  EXPECT_EQ(demoted.source_port, replica_->port());
  EXPECT_TRUE(demoted.handover_host.empty());
  EXPECT_TRUE(primary_->ctx().replica_role.load());
  EXPECT_FALSE(primary_->decay_enabled());
  ASSERT_TRUE(WaitFor([&] { return primary_->manager().GetStatus().replication_link_state == "streaming"; }))
      << primary_->manager().GetStatus().replication_link_state;
  EXPECT_EQ(primary_->manager().GetStatus().replication_last_handover_result.rfind(kHandoverResultOk, 0), 0U);

  replica_->AppendVecset("c", 3.0F);
  EXPECT_TRUE(WaitFor([&] { return primary_->vectors().HasVector("c"); }));
  // The old primary resumed on the shared history: no second full sync on either side.
  EXPECT_EQ(primary_->manager().GetStatus().replication_full_syncs, 1U);
  EXPECT_EQ(replica_->manager().GetStatus().replication_full_syncs, 1U);
}

TEST_F(ReplicationManagerTest, HandoverToAnUnknownTargetKeepsThePrimary) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  FollowAndStream();
  const ControlResult result = primary_->manager().Handover("127.0.0.1", ClosedPort(), 1000);
  EXPECT_EQ(result.error, ControlError::kInvalidState);
  EXPECT_EQ(result.detail, "handover target is not a streaming replica");
  EXPECT_EQ(primary_->ReadState().role, Role::kPrimary);
  EXPECT_FALSE(primary_->ctx().role_change.load());
  EXPECT_EQ(primary_->manager().GetStatus().replication_last_handover_result, kHandoverResultNotStreamingReplica);
}

TEST_F(ReplicationManagerTest, HandoverWhoseFinalRecordIsNeverAckedTimesOutAndKeepsThePrimary) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  FollowAndStream();
  {
    // A held lock save stops the replica applying, so its acked sequence stays behind the final record.
    auto held = replica_->ctx().snapshot_coordinator.BeginLockSave(nullptr);
    ASSERT_TRUE(held.has_value());
    primary_->AppendVecset("b", 2.0F);
    const ControlResult result = primary_->manager().Handover("127.0.0.1", replica_->port(), 200);
    EXPECT_EQ(result.error, ControlError::kTimeout);
  }
  EXPECT_EQ(primary_->ReadState().role, Role::kPrimary);
  EXPECT_FALSE(primary_->ctx().role_change.load());
  EXPECT_FALSE(primary_->ctx().replica_role.load());
  EXPECT_EQ(primary_->manager().GetStatus().replication_last_handover_result, kHandoverResultTimedOut);
}

TEST_F(ReplicationManagerTest, DatasetReplacementStartsANewHistoryAndDropsReplicas) {
  ASSERT_NO_FATAL_FAILURE(BootPair());
  FollowAndStream();
  const auto old_lineage = primary_->ReadState().lineage;
  ASSERT_TRUE(primary_->manager().OnDatasetReplaced().has_value());
  const auto lineage = primary_->ReadState().lineage;
  ASSERT_EQ(lineage.size(), 1U);
  EXPECT_NE(lineage[0].history_id, old_lineage.back().history_id);
  // The replica reconnects with a history the primary no longer has.
  EXPECT_TRUE(WaitFor([&] { return replica_->manager().GetStatus().replication_link_state.rfind("refused_", 0) == 0; }))
      << replica_->manager().GetStatus().replication_link_state;
}

}  // namespace
}  // namespace nvecd::server::replication
