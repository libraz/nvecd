/**
 * @file replica_link_test.cpp
 * @brief Replica link and replicated snapshot install against a fake primary on loopback
 */

#include "server/replication/replica_link.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../../utils/private_directory.h"
#include "../log_capture.h"
#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/dump_handler.h"
#include "server/replication/protocol.h"
#include "server/replication/socket_io.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_format_v1.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "utils/fd_guard.h"
#include "utils/log_words.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

#ifndef NVECD_REPLICATION_STREAM_V1_FIXTURE
#define NVECD_REPLICATION_STREAM_V1_FIXTURE ""
#endif

namespace nvecd::server::replication {
namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr uint32_t kTimeoutMs = 400;
/// Upper bound for anything a test expects to happen; never reached when the code is right.
constexpr milliseconds kWait{10000};
/// How long a test watches for something that must not happen (a reconnect after the link stopped).
constexpr milliseconds kQuietWindow{1500};
constexpr uint64_t kTimestampSec = 1700000000ULL;

std::array<uint8_t, 16> MakeId(uint8_t base) {
  std::array<uint8_t, 16> id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<uint8_t>(base + i);
  }
  return id;
}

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

void PutLe(Bytes* out, uint64_t value, size_t bytes) {
  for (size_t i = 0; i < bytes; ++i) {
    out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFU));
  }
}

/// One WAL record in its on-disk framing, as RECORDS carries it.
Bytes EncodeWalRecord(uint64_t seq, const Command& cmd) {
  const Bytes payload = EncodeCommand(cmd);
  Bytes body;
  PutLe(&body, seq, sizeof(uint64_t));
  PutLe(&body, kTimestampSec * 1000000ULL, sizeof(uint64_t));
  body.push_back(static_cast<uint8_t>(WalOpForCommand(cmd)));
  body.insert(body.end(), payload.begin(), payload.end());
  Bytes framed;
  PutLe(&framed, body.size(), sizeof(uint32_t));
  PutLe(&framed, storage::snapshot_v1::CalculateCRC32(body.data(), body.size()), sizeof(uint32_t));
  framed.insert(framed.end(), body.begin(), body.end());
  return framed;
}

Command Vecset(const std::string& id, std::vector<float> vector) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = id;
  cmd.vector = std::move(vector);
  return cmd;
}

/// RECORDS frame holding VECSET v<seq> for each sequence in [first, last].
Bytes RecordsFor(uint64_t first, uint64_t last, uint32_t dimension = 2) {
  RecordsFrame records;
  records.first_seq = first;
  for (uint64_t seq = first; seq <= last; ++seq) {
    std::vector<float> vector(dimension, 0.0F);
    vector[0] = static_cast<float>(seq);
    const Bytes one = EncodeWalRecord(seq, Vecset("v" + std::to_string(seq), vector));
    records.raw.insert(records.raw.end(), one.begin(), one.end());
    ++records.count;
  }
  return EncodeFrame(records);
}

Bytes ReadFileBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// The primary's end of one accepted connection.
class Peer {
 public:
  explicit Peer(int fd) : fd_(fd) { ConfigureSocket(fd, kTimeoutMs * 10); }

  int fd() const { return fd_.Get(); }

  utils::Expected<Frame, utils::Error> Read(milliseconds wait = kWait) { return ReadFrame(fd(), Clock::now() + wait); }

  /// Next frame that is not an ACK.
  utils::Expected<Frame, utils::Error> ReadSkippingAcks(milliseconds wait = kWait) {
    const auto deadline = Clock::now() + wait;
    while (true) {
      auto frame = ReadFrame(fd(), deadline);
      if (!frame || frame->type != FrameType::kAck) {
        return frame;
      }
    }
  }

  HelloFields ReadHello() {
    auto frame = Read();
    EXPECT_TRUE(frame.has_value());
    if (!frame || frame->type != FrameType::kHello) {
      ADD_FAILURE() << "expected HELLO";
      return {};
    }
    auto hello = DecodeHello(frame->payload.data(), frame->payload.size());
    EXPECT_TRUE(hello.has_value());
    return hello ? *hello : HelloFields{};
  }

  /// Wait for an ACK reporting at least @p seq.
  bool AwaitAck(uint64_t seq, milliseconds wait = kWait) {
    const auto deadline = Clock::now() + wait;
    while (Clock::now() < deadline) {
      auto frame = ReadFrame(fd(), deadline);
      if (!frame) {
        return false;
      }
      if (frame->type != FrameType::kAck) {
        continue;
      }
      auto ack = DecodeAck(frame->payload.data(), frame->payload.size());
      if (ack && ack->applied_seq >= seq) {
        return true;
      }
    }
    return false;
  }

  bool Send(const Bytes& bytes) { return SendAll(fd(), bytes).has_value(); }

  void SendHeartbeat(uint64_t durable_seq) {
    HeartbeatFrame heartbeat;
    heartbeat.durable_seq = durable_seq;
    heartbeat.send_time_us = 42;
    EXPECT_TRUE(Send(EncodeFrame(heartbeat)));
  }

  void SendContinue(uint64_t start_seq, uint64_t durable_seq, const std::vector<LineageEntry>& lineage,
                    uint64_t events_fingerprint = 0) {
    ContinueFrame frame;
    frame.run_id = MakeId(0x20);
    frame.events_fingerprint = events_fingerprint;
    frame.start_seq = start_seq;
    frame.durable_seq = durable_seq;
    frame.lineage = lineage;
    EXPECT_TRUE(Send(EncodeFrame(frame)));
  }

  /// FULLSYNC for @p snapshot, the snapshot in two chunks, then SNAPSHOT_END.
  void SendFullSync(uint64_t checkpoint, const std::vector<LineageEntry>& lineage, const Bytes& snapshot) {
    FullSyncFrame frame;
    frame.header.run_id = MakeId(0x20);
    frame.header.start_seq = checkpoint + 1;
    frame.header.durable_seq = checkpoint;
    frame.header.lineage = lineage;
    frame.checkpoint_seq = checkpoint;
    frame.snapshot_size = snapshot.size();
    EXPECT_TRUE(Send(EncodeFrame(frame)));
    const size_t half = snapshot.size() / 2;
    for (const auto& [offset, end] : {std::pair<size_t, size_t>{0, half}, {half, snapshot.size()}}) {
      SnapshotChunkFrame chunk;
      chunk.offset = offset;
      chunk.data.assign(snapshot.begin() + static_cast<std::ptrdiff_t>(offset),
                        snapshot.begin() + static_cast<std::ptrdiff_t>(end));
      EXPECT_TRUE(Send(EncodeFrame(chunk)));
    }
    SnapshotEndFrame end_frame;
    end_frame.total = snapshot.size();
    EXPECT_TRUE(Send(EncodeFrame(end_frame)));
  }

  /// True once the replica closed its end (a read sees EOF or an error).
  bool AwaitClosed(milliseconds wait = kWait) {
    const auto deadline = Clock::now() + wait;
    while (Clock::now() < deadline) {
      auto frame = ReadFrame(fd(), deadline);
      if (!frame) {
        return frame.error().code() == utils::ErrorCode::kReplicationLinkLost && Clock::now() < deadline;
      }
    }
    return false;
  }

 private:
  utils::FDGuard fd_;
};

/// A listening socket on loopback standing in for the primary.
class FakePrimary {
 public:
  FakePrimary() {
    listen_fd_ = utils::FDGuard(::socket(AF_INET, SOCK_STREAM, 0));
    const int reuse = 1;
    (void)::setsockopt(listen_fd_.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(listen_fd_.Get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    EXPECT_EQ(::listen(listen_fd_.Get(), 8), 0);
    socklen_t length = sizeof(address);
    EXPECT_EQ(::getsockname(listen_fd_.Get(), reinterpret_cast<sockaddr*>(&address), &length), 0);
    port_ = ntohs(address.sin_port);
  }

  uint16_t port() const { return port_; }

  /// The next connection, or nullptr when none arrives within @p wait.
  std::unique_ptr<Peer> Accept(milliseconds wait = kWait) {
    pollfd pfd{listen_fd_.Get(), POLLIN, 0};
    if (::poll(&pfd, 1, static_cast<int>(wait.count())) <= 0) {
      return nullptr;
    }
    const int fd = ::accept(listen_fd_.Get(), nullptr, nullptr);
    return fd < 0 ? nullptr : std::make_unique<Peer>(fd);
  }

 private:
  utils::FDGuard listen_fd_;
  uint16_t port_ = 0;
};

/// Manager stand-in: persistent state in memory, a load slot and a scripted PROMOTE answer.
struct FakeManager {
  std::mutex mutex;
  ReplicationState persisted;
  bool fail_updates = false;
  int updates = 0;
  std::optional<SnapshotCoordinator::Load> slot;
  std::function<PromoteReply(uint64_t, const std::array<uint8_t, 16>&, const std::function<bool()>&)> promote;
  std::function<void()> on_update;

  ReplicationState Get() {
    const std::lock_guard<std::mutex> lock(mutex);
    return persisted;
  }

  int Updates() {
    const std::lock_guard<std::mutex> lock(mutex);
    return updates;
  }

  LinkCallbacks Callbacks() {
    LinkCallbacks callbacks;
    callbacks.state = [this] { return Get(); };
    callbacks.update_state =
        [this](const std::function<void(ReplicationState&)>& mutate) -> utils::Expected<void, utils::Error> {
      if (on_update) {
        on_update();
      }
      const std::lock_guard<std::mutex> lock(mutex);
      if (fail_updates) {
        return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kStorageWriteError, "state write failed"));
      }
      mutate(persisted);
      ++updates;
      return {};
    };
    callbacks.on_promote = [this](uint64_t final_seq, const std::array<uint8_t, 16>& history,
                                  const std::function<bool()>& alive) {
      return promote ? promote(final_seq, history, alive) : PromoteReply{};
    };
    callbacks.hello = [] {
      HelloFields hello;
      hello.run_id = MakeId(0x10);
      hello.wal_ver_min = 1;
      hello.wal_ver_max = 1;
      hello.snap_ver_min = 1;
      hello.snap_ver_max = 3;
      hello.listen_port = 11019;
      return hello;
    };
    callbacks.load_slot = [this]() -> std::optional<SnapshotCoordinator::Load>& { return slot; };
    return callbacks;
  }
};

class ReplicaLinkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    root_ = fs::temp_directory_path() /
            ("nvecd_replica_link_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    fs::remove_all(root_);
    nvecd::test::CreatePrivateDirectories(root_ / "wal");
    nvecd::test::CreatePrivateDirectories(root_ / "snapshots");

    config_ = std::make_unique<config::Config>();
    config_->snapshot.dir = (root_ / "snapshots").string();
    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());
    cache_ = std::make_unique<cache::SimilarityCache>(1024 * 1024, 0, 0);
    auto manager = config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager.has_value());
    variable_manager_ = std::move(*manager);
    ctx_.reset(new HandlerContext{event_store_.get(),  // NOLINT(cppcoreguidelines-owning-memory)
                                  co_index_.get(),
                                  vector_store_.get(),
                                  metadata_store_.get(),
                                  similarity_engine_.get(),
                                  {},
                                  variable_manager_.get(),
                                  stats_,
                                  config_.get(),
                                  loading_,
                                  read_only_,
                                  root_.string(),
                                  "",
                                  ""});
    ctx_->cache.store(cache_.get(), std::memory_order_release);
    ctx_->write_serialization_gate = &gate_;
    ctx_->replica_role.store(true);

    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = (root_ / "wal").string();
    ASSERT_TRUE(wal_.Open(wal_config).has_value());
    ctx_->wal = &wal_;
  }

  void TearDown() override {
    link_.reset();
    manager_.slot.reset();
    wal_.Close();
    fs::remove_all(root_);
  }

  void StartLink() {
    link_ = std::make_unique<ReplicaLink>(ctx_.get(), manager_.Callbacks(), kTimeoutMs);
    link_->Start("127.0.0.1", primary_.port());
  }

  bool AwaitState(const std::string& state, milliseconds wait = kWait) {
    return WaitFor([&] { return link_->Status().state == state; }, wait);
  }

  /// The states the replication_link_state_changed lines in @p log name, in order.
  static std::vector<std::string> LoggedLinkStates(test::DefaultLoggerSwap& log) {
    const std::string state_field = "\"" + std::string(utils::kLogFieldReplicationLinkState.text) + "\":\"";
    std::vector<std::string> states;
    for (const auto& line : log.LinesWith(R"("event":")" + std::string(utils::kLogReplicationLinkStateChanged.text))) {
      const size_t at = line.find(state_field);
      if (at != std::string::npos) {
        const size_t begin = at + state_field.size();
        states.push_back(line.substr(begin, line.find('"', begin) - begin));
      }
    }
    return states;
  }

  /// A snapshot of a dataset holding vectors a and b, written by the real writer.
  Bytes BuildSnapshot() {
    config::Config cfg;
    events::EventStore events(cfg.events);
    events::CoOccurrenceIndex co_index;
    vectors::VectorStore vectors(cfg.vectors);
    vectors::MetadataStore metadata;
    EXPECT_TRUE(vectors.SetVector("a", {1.0F, 0.0F}).has_value());
    EXPECT_TRUE(vectors.SetVector("b", {0.0F, 1.0F}).has_value());
    const fs::path file = root_ / "source.nvec";
    EXPECT_TRUE(storage::snapshot_v1::WriteSnapshotV1(file.string(), cfg, events, co_index, vectors, nullptr, nullptr,
                                                      &metadata)
                    .has_value());
    return ReadFileBytes(file);
  }

  fs::path TempPath() const { return root_ / "snapshots" / ".replica-sync.tmp"; }

  /// Write @p snapshot to TempPath() at 0600, as the link's receiver creates it, whatever the umask.
  void WriteTempSnapshot(const Bytes& snapshot) const {
    {
      std::ofstream out(TempPath(), std::ios::binary);
      out.write(reinterpret_cast<const char*>(snapshot.data()), static_cast<std::streamsize>(snapshot.size()));
    }
    fs::permissions(TempPath(), fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
  }

  fs::path root_;
  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex gate_;
  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCache> cache_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;
  std::unique_ptr<HandlerContext> ctx_;
  storage::WriteAheadLog wal_;
  FakePrimary primary_;
  FakeManager manager_;
  std::unique_ptr<ReplicaLink> link_;
};

const std::vector<LineageEntry> kPrimaryLineage = {LineageEntry{MakeId(0x30), 1}};

// ---------------------------------------------------------------------------
// Probe
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, ProbeReportsEachDecisionAndSendsTheProbeFlag) {
  for (const FrameType answer : {FrameType::kContinue, FrameType::kFullSync, FrameType::kRefuse}) {
    std::thread primary([&] {
      auto peer = primary_.Accept();
      ASSERT_NE(peer, nullptr);
      const HelloFields hello = peer->ReadHello();
      EXPECT_NE(hello.flags & kHelloFlagProbe, 0);
      peer->SendHeartbeat(0);  // heartbeats may precede the decision
      if (answer == FrameType::kContinue) {
        peer->SendContinue(1, 0, kPrimaryLineage);
      } else if (answer == FrameType::kFullSync) {
        FullSyncFrame full;
        full.header.start_seq = 1;
        EXPECT_TRUE(peer->Send(EncodeFrame(full)));
      } else {
        RefuseFrame refuse;
        refuse.code = RefuseCode::kNotPrimary;
        refuse.detail = "10.0.0.9:11019";
        EXPECT_TRUE(peer->Send(EncodeFrame(refuse)));
      }
    });
    const ProbeResult result =
        ReplicaLink::Probe("127.0.0.1", primary_.port(), manager_.Callbacks().hello(), kTimeoutMs);
    primary.join();
    switch (answer) {
      case FrameType::kContinue:
        EXPECT_EQ(result.kind, ProbeResult::kContinue);
        break;
      case FrameType::kFullSync:
        EXPECT_EQ(result.kind, ProbeResult::kFullSync);
        break;
      default:
        EXPECT_EQ(result.kind, ProbeResult::kRefused);
        EXPECT_EQ(result.refuse_code, static_cast<uint8_t>(RefuseCode::kNotPrimary));
        EXPECT_EQ(result.detail, "10.0.0.9:11019");
        break;
    }
  }
}

TEST_F(ReplicaLinkTest, ProbeWithoutAnAnswerCannotConnect) {
  // Nobody accepts: the connection queues in the backlog and no decision ever comes.
  const auto started = Clock::now();
  const ProbeResult silent = ReplicaLink::Probe("127.0.0.1", primary_.port(), HelloFields{}, kTimeoutMs);
  EXPECT_EQ(silent.kind, ProbeResult::kCannotConnect);
  EXPECT_LT(Clock::now() - started, milliseconds(kTimeoutMs * 3));

  // Port 1 on loopback has no listener: the connect itself is refused.
  const ProbeResult refused_port = ReplicaLink::Probe("127.0.0.1", 1, HelloFields{}, kTimeoutMs);
  EXPECT_EQ(refused_port.kind, ProbeResult::kCannotConnect);
  EXPECT_FALSE(refused_port.detail.empty());
}

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, ContinuePersistsTheLineageBeforeTheFirstRecordAndStreams) {
  std::mutex wal_at_update_mutex;
  std::vector<uint64_t> wal_at_update;
  manager_.on_update = [&] {
    const std::lock_guard<std::mutex> lock(wal_at_update_mutex);
    wal_at_update.push_back(wal_.CurrentSequence());
  };
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  const HelloFields hello = peer->ReadHello();
  EXPECT_EQ(hello.flags & kHelloFlagProbe, 0);
  EXPECT_EQ(hello.flags & kHelloFlagHasLocalData, 0);
  EXPECT_EQ(hello.run_id, MakeId(0x10));

  peer->SendContinue(1, 3, kPrimaryLineage);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 3)));
  peer->SendHeartbeat(3);
  ASSERT_TRUE(peer->AwaitAck(3));

  {
    const std::lock_guard<std::mutex> lock(wal_at_update_mutex);
    EXPECT_EQ(wal_at_update, std::vector<uint64_t>{0});
  }
  ASSERT_EQ(manager_.Get().lineage.size(), 1U);
  EXPECT_EQ(manager_.Get().lineage[0].history_id, MakeId(0x30));
  EXPECT_EQ(wal_.CurrentSequence(), 3U);
  EXPECT_TRUE(vector_store_->HasVector("v3"));
  ASSERT_TRUE(WaitFor([&] { return link_->Status().lag_records == 0 && link_->Status().state == "streaming"; }));
  EXPECT_EQ(link_->Status().applied_seq, 3U);
  EXPECT_EQ(link_->Status().lag_ms, 0U);
}

TEST_F(ReplicaLinkTest, UnchangedLineageIsNotWrittenAgain) {
  manager_.persisted.lineage = kPrimaryLineage;
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  EXPECT_EQ(peer->ReadHello().lineage.size(), 1U);
  peer->SendContinue(1, 0, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  EXPECT_EQ(manager_.Updates(), 0);
}

TEST_F(ReplicaLinkTest, AcceptedContinueConsumesDiscardWithTheLineage) {
  manager_.persisted.discard_pending = true;
  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  EXPECT_NE(first->ReadHello().flags & kHelloFlagDiscard, 0);
  first->SendContinue(1, 2, kPrimaryLineage);
  ASSERT_TRUE(first->Send(RecordsFor(1, 2)));
  ASSERT_TRUE(first->AwaitAck(2));

  EXPECT_EQ(manager_.Updates(), 1);
  EXPECT_FALSE(manager_.Get().discard_pending);
  ASSERT_EQ(manager_.Get().lineage.size(), 1U);

  // A later divergence is refused rather than discarded: the reconnect no longer asks for DISCARD.
  ASSERT_TRUE(first->AwaitClosed());
  auto second = primary_.Accept();
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->ReadHello().flags & kHelloFlagDiscard, 0);
}

TEST_F(ReplicaLinkTest, AcceptedContinueConsumesDiscardOnAnUnchangedLineage) {
  manager_.persisted.lineage = kPrimaryLineage;
  manager_.persisted.discard_pending = true;
  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  EXPECT_NE(first->ReadHello().flags & kHelloFlagDiscard, 0);
  first->SendContinue(1, 0, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));

  EXPECT_EQ(manager_.Updates(), 1);
  EXPECT_FALSE(manager_.Get().discard_pending);

  ASSERT_TRUE(first->AwaitClosed());
  auto second = primary_.Accept();
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->ReadHello().flags & kHelloFlagDiscard, 0);
}

TEST_F(ReplicaLinkTest, LineageWriteFailureStopsTheLinkBeforeAnyRecord) {
  manager_.fail_updates = true;
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  (void)peer->Send(RecordsFor(1, 1));

  ASSERT_TRUE(AwaitState("failed_durability"));
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_EQ(wal_.CurrentSequence(), 0U);
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr) << "a durability failure must not reconnect";
}

TEST_F(ReplicaLinkTest, HeartbeatsBeforeTheDecisionKeepTheConnection) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  for (int i = 0; i < 6; ++i) {  // three timeouts' worth of silence, broken by heartbeats
    std::this_thread::sleep_for(milliseconds(kTimeoutMs / 2));
    peer->SendHeartbeat(0);
  }
  peer->SendContinue(1, 0, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  EXPECT_EQ(primary_.Accept(milliseconds(0)), nullptr);
}

TEST_F(ReplicaLinkTest, SilenceDropsTheConnectionAndTheLinkReconnects) {
  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  first->ReadHello();
  first->SendContinue(1, 2, kPrimaryLineage);
  ASSERT_TRUE(first->Send(RecordsFor(1, 2)));
  ASSERT_TRUE(first->AwaitAck(2));

  // No heartbeat follows: the link gives up after timeout_ms and comes back with its position.
  ASSERT_TRUE(first->AwaitClosed());
  auto second = primary_.Accept();
  ASSERT_NE(second, nullptr);
  const HelloFields hello = second->ReadHello();
  EXPECT_EQ(hello.applied_seq, 2U);
  EXPECT_NE(hello.flags & kHelloFlagHasLocalData, 0);
  ASSERT_EQ(hello.lineage.size(), 1U);
  EXPECT_EQ(hello.lineage[0].history_id, MakeId(0x30));
}

TEST_F(ReplicaLinkTest, AnOutageIsLoggedOnceHoweverManyRetriesItTakes) {
  test::DefaultLoggerSwap log;  // declared before the link, so it outlives the link's thread
  // Backoff is 1 s and then 2 s, so each reconnect is awaited past it.
  constexpr milliseconds kReconnectWait{4000};

  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  first->ReadHello();
  first->SendContinue(1, 2, kPrimaryLineage);
  ASSERT_TRUE(AwaitState(kLinkStateStreaming));

  // The primary goes away, and the first retry is dropped too: two disconnected sessions.
  first.reset();
  ASSERT_TRUE(AwaitState(kLinkStateDisconnected));
  auto retry = primary_.Accept(kReconnectWait);
  ASSERT_NE(retry, nullptr);
  retry->ReadHello();
  retry.reset();

  auto recovered = primary_.Accept(kReconnectWait);
  ASSERT_NE(recovered, nullptr);
  recovered->ReadHello();
  recovered->SendContinue(1, 2, kPrimaryLineage);
  ASSERT_TRUE(AwaitState(kLinkStateStreaming));

  EXPECT_EQ(LoggedLinkStates(log),
            (std::vector<std::string>{kLinkStateStreaming, kLinkStateDisconnected, kLinkStateStreaming}))
      << log.Logged();

  // The link's thread is announced when it starts and when it has returned.
  const std::string component = R"("component":")" + std::string(utils::kLogComponentReplicationLink.text) + "\"";
  auto component_lines = [&log, &component](const utils::LogEvent& event) {
    size_t count = 0;
    for (const auto& line : log.LinesWith(R"("event":")" + std::string(event.text) + "\"")) {
      count += line.find(component) != std::string::npos ? 1 : 0;
    }
    return count;
  };
  EXPECT_EQ(component_lines(utils::kLogComponentStarted), 1U) << log.Logged();
  EXPECT_EQ(component_lines(utils::kLogComponentStopped), 0U) << log.Logged();
  link_.reset();
  EXPECT_EQ(component_lines(utils::kLogComponentStopped), 1U) << log.Logged();
}

TEST_F(ReplicaLinkTest, EachInterruptedFullSyncLogsSyncingAndDisconnectedOnce) {
  test::DefaultLoggerSwap log;  // declared before the link, so it outlives the link's thread
  // Backoff is 1 s and then 2 s, so each reconnect is awaited past it.
  constexpr milliseconds kReconnectWait{4000};
  constexpr size_t kAttempts = 3;

  StartLink();
  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    SCOPED_TRACE(attempt);
    auto peer = primary_.Accept(kReconnectWait);
    ASSERT_NE(peer, nullptr);
    peer->ReadHello();
    // A FULLSYNC whose snapshot never arrives: the session drops mid-transfer.
    FullSyncFrame frame;
    frame.header.run_id = MakeId(0x20);
    frame.header.start_seq = 4;
    frame.header.durable_seq = 3;
    frame.header.lineage = kPrimaryLineage;
    frame.checkpoint_seq = 3;
    frame.snapshot_size = 64;
    ASSERT_TRUE(peer->Send(EncodeFrame(frame)));
    peer.reset();
    ASSERT_TRUE(AwaitState(kLinkStateDisconnected));
  }

  // The two states alternate, so every attempt logs both; only a repeat of the last logged state is suppressed.
  std::vector<std::string> expected;
  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    expected.emplace_back(kLinkStateSyncing);
    expected.emplace_back(kLinkStateDisconnected);
  }
  EXPECT_EQ(LoggedLinkStates(log), expected) << log.Logged();
}

TEST_F(ReplicaLinkTest, FingerprintMismatchIsReportedPerSessionWithoutRefusingTheStream) {
  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->ReadHello().events_fingerprint, 0U);
  first->SendContinue(1, 2, kPrimaryLineage, /*events_fingerprint=*/7);
  ASSERT_TRUE(first->Send(RecordsFor(1, 2)));
  ASSERT_TRUE(first->AwaitAck(2));
  EXPECT_TRUE(link_->Status().config_mismatch);
  EXPECT_EQ(link_->Status().state, "streaming");

  // The next session's decision carries a matching fingerprint and clears it.
  ASSERT_TRUE(first->AwaitClosed());
  auto second = primary_.Accept();
  ASSERT_NE(second, nullptr);
  second->ReadHello();
  second->SendContinue(3, 2, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  EXPECT_FALSE(link_->Status().config_mismatch);
}

TEST_F(ReplicaLinkTest, RefusalIsReportedAndRetried) {
  StartLink();
  auto first = primary_.Accept();
  ASSERT_NE(first, nullptr);
  first->ReadHello();
  RefuseFrame refuse;
  refuse.code = RefuseCode::kUnknownHistory;
  ASSERT_TRUE(first->Send(EncodeFrame(refuse)));
  ASSERT_TRUE(AwaitState("refused_unknown_history"));
  first.reset();
  EXPECT_NE(primary_.Accept(), nullptr);
}

/// A refusal the primary wrote at accept, before reading the HELLO, with the socket left open.
struct RefuseRow {
  RefuseCode code;
  const char* state;
};

class ReplicaLinkRefuseTest : public ReplicaLinkTest, public ::testing::WithParamInterface<RefuseRow> {};

TEST_P(ReplicaLinkRefuseTest, UnsolicitedFrameIsReportedInTheLinkState) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  RefuseFrame refuse;
  refuse.code = GetParam().code;
  ASSERT_TRUE(peer->Send(EncodeFrame(refuse)));

  EXPECT_TRUE(AwaitState(GetParam().state)) << link_->Status().state;
  EXPECT_STREQ(RefuseCodeName(GetParam().code), GetParam().state + std::string("refused_").size());
}

INSTANTIATE_TEST_SUITE_P(Codes, ReplicaLinkRefuseTest,
                         ::testing::Values(RefuseRow{RefuseCode::kAcl, "refused_acl"},
                                           RefuseRow{RefuseCode::kCapacity, "refused_capacity"}),
                         [](const ::testing::TestParamInfo<RefuseRow>& info) {
                           return std::string(RefuseCodeName(info.param.code));
                         });

TEST_F(ReplicaLinkTest, SyncPendingHelloClaimsNoHistoryAndDiscardIsSent) {
  manager_.persisted.lineage = kPrimaryLineage;
  manager_.persisted.sync_pending = true;
  manager_.persisted.discard_pending = true;
  ASSERT_TRUE(vector_store_->SetVector("left_over", {1.0F, 0.0F}).has_value());
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  const HelloFields hello = peer->ReadHello();
  EXPECT_TRUE(hello.lineage.empty());
  EXPECT_EQ(hello.applied_seq, 0U);
  EXPECT_EQ(hello.flags & kHelloFlagHasLocalData, 0);
  EXPECT_NE(hello.flags & kHelloFlagDiscard, 0);
}

// ---------------------------------------------------------------------------
// Streaming
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, AcksKeepFlowingWhileApplyIsBlocked) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));

  std::unique_lock<std::mutex> held(gate_);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 1)));
  int stalled_acks = 0;
  int echoed = 0;
  const auto until = Clock::now() + milliseconds(kTimeoutMs * 3);
  while (Clock::now() < until) {
    peer->SendHeartbeat(1);
    auto frame = peer->Read(milliseconds(kTimeoutMs));
    ASSERT_TRUE(frame.has_value()) << frame.error().message();
    if (frame->type == FrameType::kAck) {
      auto ack = DecodeAck(frame->payload.data(), frame->payload.size());
      ASSERT_TRUE(ack.has_value());
      EXPECT_EQ(ack->applied_seq, 0U);
      // An ACK sent before the first heartbeat arrived has nothing to echo yet.
      EXPECT_TRUE(ack->echo_time_us == 0U || ack->echo_time_us == 42U) << ack->echo_time_us;
      echoed += ack->echo_time_us == 42U ? 1 : 0;
      ++stalled_acks;
    }
  }
  EXPECT_GE(stalled_acks, 4);
  EXPECT_GE(echoed, 3);
  EXPECT_GT(link_->Status().lag_records, 0U);
  held.unlock();
  EXPECT_TRUE(peer->AwaitAck(1));
}

TEST_F(ReplicaLinkTest, RecordAfterPromotionStopsTheLinkQuietly) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  ctx_->replica_role.store(false);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 1)));

  ASSERT_TRUE(peer->AwaitClosed());
  EXPECT_EQ(link_->Status().state, "disconnected");
  EXPECT_FALSE(ctx_->durability_failed.load());
  EXPECT_EQ(wal_.CurrentSequence(), 0U);
  EXPECT_FALSE(manager_.Get().sync_pending);
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr) << "a promoted node must not follow again by itself";
}

TEST_F(ReplicaLinkTest, RecordAfterADurabilityFailureFailsTheLink) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  ctx_->durability_failed.store(true);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 1)));

  ASSERT_TRUE(peer->AwaitClosed());
  EXPECT_TRUE(AwaitState("failed_durability")) << link_->Status().state;
  EXPECT_EQ(wal_.CurrentSequence(), 0U);
  EXPECT_FALSE(manager_.Get().sync_pending);
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr) << "a failed link must not reconnect by itself";
}

TEST_F(ReplicaLinkTest, ApplyFailureAfterAppendPersistsSyncPendingAndStops) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 2, kPrimaryLineage);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 1, /*dimension=*/2)));
  ASSERT_TRUE(peer->AwaitAck(1));
  ASSERT_TRUE(peer->Send(RecordsFor(2, 2, /*dimension=*/3)));

  ASSERT_TRUE(AwaitState("failed_durability"));
  EXPECT_TRUE(manager_.Get().sync_pending);
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_EQ(wal_.CurrentSequence(), 2U);
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr);
}

TEST_F(ReplicaLinkTest, CorruptRecordFailsBeforeAppend) {
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  RecordsFrame records;
  records.first_seq = 1;
  records.count = 1;
  records.raw = EncodeWalRecord(1, Vecset("v1", {1.0F, 0.0F}));
  records.raw.back() ^= 0xFFU;  // body no longer matches its CRC
  ASSERT_TRUE(peer->Send(EncodeFrame(records)));

  ASSERT_TRUE(AwaitState("failed_durability"));
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_EQ(wal_.CurrentSequence(), 0U);
  EXPECT_FALSE(manager_.Get().sync_pending);
}

// ---------------------------------------------------------------------------
// PROMOTE
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, PromotedAnswerEndsTheLink) {
  std::atomic<bool> alive_during_promote{false};
  manager_.promote = [&](uint64_t final_seq, const std::array<uint8_t, 16>& history,
                         const std::function<bool()>& alive) {
    EXPECT_EQ(final_seq, 1U);
    EXPECT_EQ(history, MakeId(0x30));
    alive_during_promote = alive();
    PromoteReply reply;
    reply.outcome = PromoteReply::kPromoted;
    reply.new_history_id = MakeId(0x50);
    reply.first_seq = 2;
    return reply;
  };
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 1, kPrimaryLineage);
  ASSERT_TRUE(peer->Send(RecordsFor(1, 1)));
  ASSERT_TRUE(peer->AwaitAck(1));
  PromoteFrame promote;
  promote.final_seq = 1;
  promote.history_id = MakeId(0x30);
  promote.window_ms = 2000;
  ASSERT_TRUE(peer->Send(EncodeFrame(promote)));

  auto reply = peer->ReadSkippingAcks();
  ASSERT_TRUE(reply.has_value());
  ASSERT_EQ(reply->type, FrameType::kPromoted);
  auto promoted = DecodePromoted(reply->payload.data(), reply->payload.size());
  ASSERT_TRUE(promoted.has_value());
  EXPECT_EQ(promoted->new_history_id, MakeId(0x50));
  EXPECT_EQ(promoted->first_seq, 2U);
  EXPECT_TRUE(alive_during_promote.load());
  ASSERT_TRUE(AwaitState("none"));
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr);
}

TEST_F(ReplicaLinkTest, RejectedAnswerKeepsStreamingAndNoReplySendsNothing) {
  std::atomic<int> calls{0};
  manager_.promote = [&](uint64_t, const std::array<uint8_t, 16>&, const std::function<bool()>&) {
    PromoteReply reply;
    reply.outcome = ++calls == 1 ? PromoteReply::kRejected : PromoteReply::kNoReply;
    reply.reject_code = static_cast<uint8_t>(RejectCode::kPositionMismatch);
    return reply;
  };
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendContinue(1, 0, kPrimaryLineage);
  ASSERT_TRUE(AwaitState("streaming"));
  PromoteFrame promote;
  promote.final_seq = 5;
  promote.window_ms = 1000;
  ASSERT_TRUE(peer->Send(EncodeFrame(promote)));

  auto reply = peer->ReadSkippingAcks();
  ASSERT_TRUE(reply.has_value());
  ASSERT_EQ(reply->type, FrameType::kReject);
  auto reject = DecodeReject(reply->payload.data(), reply->payload.size());
  ASSERT_TRUE(reject.has_value());
  EXPECT_EQ(reject->code, RejectCode::kPositionMismatch);
  EXPECT_EQ(reject->applied_seq, 0U);

  ASSERT_TRUE(peer->Send(EncodeFrame(promote)));
  peer->SendHeartbeat(0);
  ASSERT_TRUE(WaitFor([&] { return calls.load() == 2; }));
  const auto until = Clock::now() + milliseconds(kTimeoutMs);
  while (Clock::now() < until) {
    peer->SendHeartbeat(0);
    auto frame = peer->Read(milliseconds(kTimeoutMs));
    ASSERT_TRUE(frame.has_value()) << frame.error().message();
    EXPECT_EQ(frame->type, FrameType::kAck);
  }
  EXPECT_EQ(link_->Status().state, "streaming");
}

// ---------------------------------------------------------------------------
// Full sync
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, FullSyncInstallsTheSnapshotThenStreams) {
  ASSERT_TRUE(vector_store_->SetVector("stale", {1.0F, 1.0F}).has_value());
  const fs::path old_snapshot = root_ / "snapshots" / "old.nvec";
  std::ofstream(old_snapshot) << "old";
  ASSERT_TRUE(storage::WriteWalCheckpoint(old_snapshot.string(), 0).has_value());
  const Bytes snapshot = BuildSnapshot();

  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  EXPECT_NE(peer->ReadHello().flags & kHelloFlagHasLocalData, 0);
  peer->SendFullSync(5, kPrimaryLineage, snapshot);
  ASSERT_TRUE(peer->AwaitAck(5));
  ASSERT_TRUE(peer->Send(RecordsFor(6, 7)));
  ASSERT_TRUE(peer->AwaitAck(7));

  EXPECT_FALSE(vector_store_->HasVector("stale"));
  EXPECT_TRUE(vector_store_->HasVector("a"));
  EXPECT_TRUE(vector_store_->HasVector("v7"));
  EXPECT_EQ(wal_.CurrentSequence(), 7U);
  const ReplicationState state = manager_.Get();
  EXPECT_FALSE(state.sync_pending);
  ASSERT_EQ(state.lineage.size(), 1U);
  EXPECT_EQ(state.lineage[0].history_id, MakeId(0x30));
  EXPECT_FALSE(manager_.slot.has_value());
  EXPECT_FALSE(loading_.load());
  EXPECT_FALSE(fs::exists(TempPath()));
  EXPECT_FALSE(fs::exists(storage::WalCheckpointPath(old_snapshot.string())));
  const auto bases = storage::ListRecoveryCandidates(config_->snapshot.dir, /*require_checkpoint=*/true);
  ASSERT_FALSE(bases.empty());
  auto checkpoint = storage::RecoveryCheckpoint(bases.front(), /*require_checkpoint=*/true);
  ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
  EXPECT_EQ(*checkpoint, 5U);
  EXPECT_EQ(link_->Status().state, "streaming");
}

TEST_F(ReplicaLinkTest, FullSyncOfAnEmptyNodeRefusesReadsWhileReceiving) {
  const Bytes snapshot = BuildSnapshot();
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  FullSyncFrame frame;
  frame.header.start_seq = 1;
  frame.header.lineage = kPrimaryLineage;
  frame.snapshot_size = snapshot.size();
  ASSERT_TRUE(peer->Send(EncodeFrame(frame)));
  ASSERT_TRUE(AwaitState("syncing"));
  EXPECT_TRUE(WaitFor([&] { return loading_.load(); })) << "an empty node must take the load session first";
}

TEST_F(ReplicaLinkTest, FullSyncOfANodeWithDataServesReadsWhileReceiving) {
  ASSERT_TRUE(vector_store_->SetVector("kept", {1.0F, 1.0F}).has_value());
  const Bytes snapshot = BuildSnapshot();
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  FullSyncFrame frame;
  frame.header.start_seq = 1;
  frame.header.lineage = kPrimaryLineage;
  frame.snapshot_size = snapshot.size();
  ASSERT_TRUE(peer->Send(EncodeFrame(frame)));
  ASSERT_TRUE(AwaitState("syncing"));
  std::this_thread::sleep_for(milliseconds(kTimeoutMs / 2));
  EXPECT_FALSE(loading_.load());
  EXPECT_FALSE(manager_.slot.has_value());
}

TEST_F(ReplicaLinkTest, UnverifiableSnapshotFailsWithoutTouchingTheDataset) {
  ASSERT_TRUE(vector_store_->SetVector("kept", {1.0F, 1.0F}).has_value());
  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  peer->SendFullSync(3, kPrimaryLineage, Bytes(64, 0xAB));

  ASSERT_TRUE(AwaitState("failed_snapshot_verify"));
  EXPECT_TRUE(vector_store_->HasVector("kept"));
  EXPECT_FALSE(manager_.Get().sync_pending);
  EXPECT_FALSE(fs::exists(TempPath()));
  EXPECT_EQ(primary_.Accept(kQuietWindow), nullptr) << "the full-sync retry waits 30 s";
}

TEST_F(ReplicaLinkTest, GoldenStreamApplies) {
  const fs::path fixture(NVECD_REPLICATION_STREAM_V1_FIXTURE);
  // The fixture is committed; its absence means a broken checkout, not a reason to skip.
  ASSERT_TRUE(!fixture.empty() && fs::exists(fixture) && fs::file_size(fixture) > 0)
      << "golden stream missing: " << fixture;
  const Bytes stream = ReadFileBytes(fixture);
  // Everything after the HELLO is what a primary sends.
  auto header = DecodeFrameHeader(stream.data());
  ASSERT_TRUE(header.has_value());
  ASSERT_EQ(header->type, FrameType::kHello);
  const size_t after_hello = kFrameHeaderSize + header->length;

  StartLink();
  auto peer = primary_.Accept();
  ASSERT_NE(peer, nullptr);
  peer->ReadHello();
  ASSERT_TRUE(peer->Send(Bytes(stream.begin() + static_cast<std::ptrdiff_t>(after_hello), stream.end())));
  ASSERT_TRUE(peer->AwaitAck(8));

  EXPECT_EQ(wal_.CurrentSequence(), 8U);
  EXPECT_TRUE(vector_store_->HasVector("item3"));
  EXPECT_FALSE(vector_store_->HasVector("item2"));
  ASSERT_EQ(manager_.Get().lineage.size(), 1U);
  EXPECT_EQ(manager_.Get().lineage[0].history_id, MakeId(0x30));
  ASSERT_TRUE(WaitFor([&] { return link_->Status().lag_records == 0; }));
  EXPECT_EQ(link_->Status().applied_seq, 8U);
}

// ---------------------------------------------------------------------------
// LoadReplicatedSnapshot
// ---------------------------------------------------------------------------

TEST_F(ReplicaLinkTest, LoadStepsRunInOrderAndEndTheLoadSession) {
  const Bytes snapshot = BuildSnapshot();
  WriteTempSnapshot(snapshot);
  manager_.persisted.discard_pending = true;
  std::vector<int> steps;
  std::vector<bool> sync_pending_after;
  handlers::ReplicatedLoadHooks hooks;
  hooks.after_step = [&](int step) {
    steps.push_back(step);
    sync_pending_after.push_back(manager_.Get().sync_pending);
  };

  auto loaded = handlers::LoadReplicatedSnapshot(*ctx_, TempPath().string(), 9, kPrimaryLineage, manager_.Callbacks(),
                                                 manager_.slot, hooks);

  ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
  EXPECT_EQ(steps, (std::vector<int>{2, 3, 4, 5, 6, 7, 8, 9}));
  EXPECT_EQ(sync_pending_after, (std::vector<bool>{false, true, true, true, true, true, false, false}));
  EXPECT_FALSE(manager_.slot.has_value());
  EXPECT_FALSE(loading_.load());
  EXPECT_EQ(wal_.CurrentSequence(), 9U);
  EXPECT_FALSE(manager_.Get().discard_pending);
  EXPECT_TRUE(vector_store_->HasVector("a"));
}

TEST_F(ReplicaLinkTest, LoadUsesASessionAlreadyInTheSlot) {
  const Bytes snapshot = BuildSnapshot();
  WriteTempSnapshot(snapshot);
  auto taken = ctx_->snapshot_coordinator.BeginLoad(nullptr);
  ASSERT_TRUE(taken.has_value());
  manager_.slot.emplace(std::move(*taken));

  auto loaded = handlers::LoadReplicatedSnapshot(*ctx_, TempPath().string(), 4, kPrimaryLineage, manager_.Callbacks(),
                                                 manager_.slot);

  ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
  EXPECT_FALSE(manager_.slot.has_value());
  EXPECT_FALSE(loading_.load());
}

TEST_F(ReplicaLinkTest, LoadFailureAtStepSixKeepsTheSessionAndSyncPending) {
  ASSERT_TRUE(vector_store_->SetVector("old", {1.0F, 1.0F}).has_value());
  std::ofstream(TempPath(), std::ios::binary) << "not a snapshot";
  std::vector<int> steps;
  handlers::ReplicatedLoadHooks hooks;
  hooks.after_step = [&](int step) { steps.push_back(step); };

  auto loaded = handlers::LoadReplicatedSnapshot(*ctx_, TempPath().string(), 9, kPrimaryLineage, manager_.Callbacks(),
                                                 manager_.slot, hooks);

  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(steps, (std::vector<int>{2, 3, 4, 5}));
  EXPECT_TRUE(manager_.slot.has_value());
  EXPECT_TRUE(loading_.load());
  EXPECT_TRUE(manager_.Get().sync_pending);
  EXPECT_FALSE(ctx_->durability_failed.load());
  EXPECT_FALSE(vector_store_->HasVector("old"));
}

TEST_F(ReplicaLinkTest, LoadStateWriteFailureLatchesDurability) {
  const Bytes snapshot = BuildSnapshot();
  WriteTempSnapshot(snapshot);
  manager_.fail_updates = true;
  std::vector<int> steps;
  handlers::ReplicatedLoadHooks hooks;
  hooks.after_step = [&](int step) { steps.push_back(step); };

  auto loaded = handlers::LoadReplicatedSnapshot(*ctx_, TempPath().string(), 9, kPrimaryLineage, manager_.Callbacks(),
                                                 manager_.slot, hooks);

  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(steps, std::vector<int>{2});
  EXPECT_TRUE(ctx_->durability_failed.load());
  EXPECT_TRUE(manager_.slot.has_value());
}

TEST_F(ReplicaLinkTest, LoadWaitsForARunningSnapshotSession) {
  const Bytes snapshot = BuildSnapshot();
  WriteTempSnapshot(snapshot);
  auto save = ctx_->snapshot_coordinator.BeginLockSave(nullptr);
  ASSERT_TRUE(save.has_value());
  std::optional<SnapshotCoordinator::LockSave> held(std::move(*save));

  auto loading = std::async(std::launch::async, [&] {
    return handlers::LoadReplicatedSnapshot(*ctx_, TempPath().string(), 9, kPrimaryLineage, manager_.Callbacks(),
                                            manager_.slot);
  });
  EXPECT_EQ(loading.wait_for(milliseconds(1200)), std::future_status::timeout);
  held.reset();
  ASSERT_EQ(loading.wait_for(kWait), std::future_status::ready);
  auto loaded = loading.get();
  EXPECT_TRUE(loaded.has_value()) << loaded.error().message();
}

}  // namespace
}  // namespace nvecd::server::replication
