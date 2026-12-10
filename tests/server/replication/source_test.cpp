/**
 * @file source_test.cpp
 * @brief Replication sender against a fake replica on the other end of a socketpair
 */

#include "server/replication/source.h"

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../../utils/private_directory.h"
#include "../log_capture.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/replication/protocol.h"
#include "server/server_types.h"
#include "storage/snapshot_fork.h"
#include "storage/snapshot_format.h"
#include "storage/snapshot_format_v1.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "storage/wal_reader.h"
#include "utils/log_words.h"
#include "vectors/vector_store.h"

namespace nvecd::server::replication {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr uint32_t kTimeoutMs = 400;
/// Upper bound for anything a test expects to happen; never reached when the code is right.
constexpr milliseconds kWait{10000};

// 8 + 17 + 100 = 125 bytes per record on disk, so a 508-byte segment holds four records.
constexpr uint32_t kPayloadSize = 100;
constexpr uint64_t kSmallSegmentBytes =
    storage::kWalFileHeaderSize + 4 * (8 + storage::kWalRecordHeaderSize + kPayloadSize);

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

struct Frame {
  FrameType type = FrameType::kHello;
  std::vector<uint8_t> payload;
};

/// The replica's end of a socketpair, speaking raw frames.
class FakeReplica {
 public:
  explicit FakeReplica(int fd) : fd_(fd) {
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    (void)::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  }
  FakeReplica(FakeReplica&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  FakeReplica& operator=(FakeReplica&&) = delete;
  FakeReplica(const FakeReplica&) = delete;
  FakeReplica& operator=(const FakeReplica&) = delete;
  ~FakeReplica() { Close(); }

  void Close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  bool Send(const std::vector<uint8_t>& bytes) const {
    size_t offset = 0;
    while (offset < bytes.size()) {
      const ssize_t sent = ::send(fd_, bytes.data() + offset, bytes.size() - offset, kSendFlags);
      if (sent <= 0) {
        return false;
      }
      offset += static_cast<size_t>(sent);
    }
    return true;
  }

  bool Ack(uint64_t applied_seq) const {
    AckFrame ack;
    ack.applied_seq = applied_seq;
    return Send(EncodeFrame(ack));
  }

  /// Next frame of any type; nullopt on EOF, a bad frame or the timeout.
  std::optional<Frame> Read(milliseconds timeout) const {
    const auto deadline = Clock::now() + timeout;
    std::vector<uint8_t> header(kFrameHeaderSize);
    if (!ReadExact(header.data(), header.size(), deadline)) {
      return std::nullopt;
    }
    auto decoded = DecodeFrameHeader(header.data());
    if (!decoded) {
      return std::nullopt;
    }
    Frame frame;
    frame.type = decoded->type;
    frame.payload.resize(decoded->length);
    if (!ReadExact(frame.payload.data(), frame.payload.size(), deadline) ||
        !VerifyPayload(*decoded, frame.payload.data(), frame.payload.size())) {
      return std::nullopt;
    }
    return frame;
  }

  /// Next frame that is not a HEARTBEAT.
  std::optional<Frame> ReadSkippingHeartbeats(milliseconds timeout = kWait) const {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
      auto frame = Read(std::chrono::duration_cast<milliseconds>(deadline - Clock::now()));
      if (!frame || frame->type != FrameType::kHeartbeat) {
        return frame;
      }
    }
    return std::nullopt;
  }

  /// Type of the next non-HEARTBEAT frame; type 0 (unassigned) when none arrives.
  FrameType NextType() const {
    auto frame = ReadSkippingHeartbeats();
    return frame.has_value() ? frame->type : static_cast<FrameType>(0);
  }

  /// Discard frames until the source closes the connection; false if it stays open past the timeout.
  bool WaitEof(milliseconds timeout = kWait) const {
    const auto deadline = Clock::now() + timeout;
    std::vector<uint8_t> sink(64 * 1024);
    while (true) {
      const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - Clock::now()).count();
      if (remaining <= 0) {
        return false;
      }
      pollfd pfd{fd_, POLLIN, 0};
      if (::poll(&pfd, 1, static_cast<int>(remaining)) <= 0) {
        continue;
      }
      const ssize_t got = ::recv(fd_, sink.data(), sink.size(), 0);
      if (got <= 0) {
        return true;
      }
    }
  }

 private:
  bool ReadExact(uint8_t* data, size_t size, Clock::time_point deadline) const {
    size_t done = 0;
    while (done < size) {
      const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - Clock::now()).count();
      if (remaining <= 0) {
        return false;
      }
      pollfd pfd{fd_, POLLIN, 0};
      if (::poll(&pfd, 1, static_cast<int>(remaining)) <= 0) {
        continue;
      }
      const ssize_t got = ::recv(fd_, data + done, size - done, 0);
      if (got <= 0) {
        return false;
      }
      done += static_cast<size_t>(got);
    }
    return true;
  }

  int fd_;
};

std::vector<uint8_t> PayloadFor(uint64_t seq) {
  std::vector<uint8_t> payload(kPayloadSize);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>((seq * 31 + i) & 0xFFU);
  }
  return payload;
}

class ReplicationSourceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = fs::temp_directory_path() / ("nvecd_source_test_" + std::to_string(::getpid()) + "_" + info->name());
    fs::remove_all(dir_);
    nvecd::test::CreatePrivateDirectories(dir_ / "wal");
    nvecd::test::CreatePrivateDirectories(dir_ / "snap");

    config_.snapshot.dir = (dir_ / "snap").string();
    config_.snapshot.mode = "fork";
    OpenWal(/*max_file_size=*/64ULL * 1024 * 1024, /*sync_on_write=*/true);

    ctx_.config = &config_;
    ctx_.wal = &wal_;
    ctx_.fork_snapshot_writer = &fork_writer_;
    ctx_.write_serialization_gate = &write_gate_;
    fork_writer_.SetWal(&wal_);

    view_.is_primary = true;
    view_.run_id = RandomId128();
    view_.lineage = {LineageEntry{RandomId128(), 1}};
    view_.events_fingerprint = 42;
  }

  void TearDown() override {
    source_.reset();
    fork_writer_.WaitForChild();
    wal_.Close();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  void OpenWal(uint64_t max_file_size, bool sync_on_write) {
    wal_.Close();
    storage::WriteAheadLog::Config config;
    config.dir = (dir_ / "wal").string();
    config.max_file_size_bytes = max_file_size;
    config.sync_on_write = sync_on_write;
    config.sync_interval_ms = 60000;
    auto opened = wal_.Open(config, 0);
    ASSERT_TRUE(opened) << opened.error().to_string();
  }

  void AppendRecords(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
      const auto payload = PayloadFor(wal_.CurrentSequence() + 1);
      auto appended = wal_.Append(storage::WalOpType::kEventAdd, payload.data(), kPayloadSize);
      ASSERT_TRUE(appended) << appended.error().to_string();
    }
  }

  void StartSource(uint32_t timeout_ms = kTimeoutMs) {
    source_ = std::make_unique<Source>(
        &ctx_,
        [this] {
          std::lock_guard lock(view_mu_);
          return view_;
        },
        timeout_ms,
        [this](int fd) {
          std::lock_guard lock(release_mu_);
          released_.push_back(fd);
          release_cv_.notify_all();
        });
  }

  void SetView(const std::function<void(HandshakeView&)>& mutate) {
    std::lock_guard lock(view_mu_);
    mutate(view_);
  }

  /// Hand one end of a new socketpair to the source; @p fd_out receives the source's end.
  FakeReplica Connect(int* fd_out = nullptr) {
    int fds[2] = {-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    EXPECT_TRUE(source_->Accept(fds[0], "10.0.0.2"));
    if (fd_out != nullptr) {
      *fd_out = fds[0];
    }
    return FakeReplica(fds[1]);
  }

  bool WaitReleased(size_t count) {
    std::unique_lock lock(release_mu_);
    return release_cv_.wait_for(lock, kWait, [&] { return released_.size() >= count; });
  }

  std::vector<int> Released() {
    std::lock_guard lock(release_mu_);
    return released_;
  }

  /// HELLO of a replica that follows this primary's history and has applied @p applied_seq.
  HelloFields FollowingHello(uint64_t applied_seq) const {
    HelloFields hello;
    hello.run_id = RandomId128();
    hello.flags = kHelloFlagHasLocalData;
    hello.wal_ver_min = static_cast<uint16_t>(storage::kWalVersion);
    hello.wal_ver_max = static_cast<uint16_t>(storage::kWalVersion);
    hello.snap_ver_min = static_cast<uint16_t>(storage::snapshot_format::kMinSupportedVersion);
    hello.snap_ver_max = static_cast<uint16_t>(storage::snapshot_format::kMaxSupportedVersion);
    hello.applied_seq = applied_seq;
    hello.lineage = view_.lineage;
    hello.events_fingerprint = view_.events_fingerprint;
    hello.listen_port = 11019;
    hello.node_version = "test";
    return hello;
  }

  /// HELLO of a replica with no history and no data.
  HelloFields EmptyHello() const {
    HelloFields hello = FollowingHello(0);
    hello.flags = 0;
    hello.lineage.clear();
    return hello;
  }

  /// Read RECORDS frames until @p last_seq arrives; returns their bytes, checking contiguity from @p first_seq.
  static std::vector<uint8_t> ReadRecords(const FakeReplica& replica, uint64_t first_seq, uint64_t last_seq) {
    std::vector<uint8_t> raw;
    uint64_t next = first_seq;
    while (next <= last_seq) {
      auto frame = replica.ReadSkippingHeartbeats();
      EXPECT_TRUE(frame.has_value());
      if (!frame) {
        return raw;
      }
      EXPECT_EQ(frame->type, FrameType::kRecords);
      auto records = DecodeRecords(frame->payload.data(), frame->payload.size());
      EXPECT_TRUE(records);
      if (!records) {
        return raw;
      }
      EXPECT_EQ(records->first_seq, next);
      raw.insert(raw.end(), records->raw.begin(), records->raw.end());
      next = records->first_seq + records->count;
    }
    EXPECT_EQ(next, last_seq + 1);
    return raw;
  }

  /// The on-disk bytes of records [first_seq, last_seq].
  std::vector<uint8_t> WalBytes(uint64_t first_seq, uint64_t last_seq) {
    auto reader = storage::WalReader::Open(wal_, first_seq);
    EXPECT_TRUE(reader);
    std::vector<uint8_t> all;
    uint64_t next = first_seq;
    while (reader && next <= last_seq) {
      std::vector<uint8_t> raw;
      uint64_t first = 0;
      auto count = reader->ReadBatch(last_seq, SIZE_MAX, &raw, &first);
      EXPECT_TRUE(count);
      if (!count || *count == 0) {
        break;
      }
      all.insert(all.end(), raw.begin(), raw.end());
      next = first + *count;
    }
    return all;
  }

  /// Write @p bytes as a snapshot file and bind it as a recovery base at @p checkpoint.
  std::string WriteBase(const std::string& name, size_t bytes, uint64_t checkpoint) {
    const std::string path = (dir_ / "snap" / name).string();
    std::vector<char> content(bytes);
    for (size_t i = 0; i < content.size(); ++i) {
      content[i] = static_cast<char>((i * 7 + 3) & 0xFF);
    }
    std::ofstream(path, std::ios::binary).write(content.data(), static_cast<std::streamsize>(content.size()));
    auto bound = storage::BindRecoveryBase(path, checkpoint);
    EXPECT_TRUE(bound) << bound.error().to_string();
    return path;
  }

  /// Newest auto-snapshot in the snapshot directory, or empty.
  std::string NewestAutoSnapshot() const {
    for (const auto& candidate : storage::ListRecoveryCandidates((dir_ / "snap").string(), true)) {
      if (fs::path(candidate).filename().string().rfind("auto_", 0) == 0) {
        return candidate;
      }
    }
    return {};
  }

  fs::path dir_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  ServerStats stats_;
  config::Config config_;
  config::EventsConfig events_cfg_;
  config::VectorsConfig vectors_cfg_;
  events::EventStore event_store_{events_cfg_};
  events::CoOccurrenceIndex co_index_;
  vectors::VectorStore vector_store_{vectors_cfg_};
  std::mutex write_gate_;
  storage::WriteAheadLog wal_;
  storage::ForkSnapshotWriter fork_writer_;
  HandlerContext ctx_{&event_store_, &co_index_, &vector_store_, nullptr,    nullptr, nullptr, nullptr,
                      stats_,        &config_,   loading_,       read_only_, "",      "",      ""};

  std::mutex view_mu_;
  HandshakeView view_;

  std::mutex release_mu_;
  std::condition_variable release_cv_;
  std::vector<int> released_;

  std::unique_ptr<Source> source_;
};

TEST_F(ReplicationSourceTest, RefusesEachRejectedHandshakeAndCloses) {
  AppendRecords(5);
  StartSource();

  struct Case {
    const char* name;
    RefuseCode code;
    std::function<void(HandshakeView&)> view;
    std::function<void(HelloFields&)> hello;
    std::string detail;
  };
  const std::vector<Case> cases = {
      {"auth", RefuseCode::kAuth, [](HandshakeView& v) { v.password = "secret"; },
       [](HelloFields& h) { h.password = "wrong"; }, ""},
      {"self", RefuseCode::kSelf, nullptr, nullptr, ""},
      {"not_primary", RefuseCode::kNotPrimary,
       [](HandshakeView& v) {
         v.is_primary = false;
         v.own_source = "10.0.0.9:11019";
       },
       nullptr, "10.0.0.9:11019"},
      {"busy", RefuseCode::kBusy, [](HandshakeView& v) { v.role_change = true; }, nullptr, ""},
      {"version", RefuseCode::kVersion, nullptr,
       [](HelloFields& h) {
         h.wal_ver_min = static_cast<uint16_t>(storage::kWalVersion + 1);
         h.wal_ver_max = static_cast<uint16_t>(storage::kWalVersion + 1);
       },
       ""},
      {"dimension", RefuseCode::kDimension, [](HandshakeView& v) { v.dimension = 8; },
       [](HelloFields& h) { h.dimension = 16; }, ""},
      {"diverged", RefuseCode::kDiverged, nullptr, [](HelloFields& h) { h.applied_seq = 100; }, ""},
      {"unknown_history", RefuseCode::kUnknownHistory, nullptr,
       [](HelloFields& h) { h.lineage = {LineageEntry{RandomId128(), 1}}; }, ""},
  };

  const HandshakeView base_view = view_;
  size_t sessions = 0;
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    SetView([&](HandshakeView& v) {
      v = base_view;
      if (c.view) {
        c.view(v);
      }
    });
    HelloFields hello = FollowingHello(3);
    if (std::string(c.name) == "self") {
      hello.run_id = base_view.run_id;
    }
    if (c.hello) {
      c.hello(hello);
    }
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(hello)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kRefuse);
    auto refuse = DecodeRefuse(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(refuse);
    EXPECT_EQ(refuse->code, c.code);
    EXPECT_EQ(refuse->detail, c.detail);
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(++sessions));
    EXPECT_TRUE(source_->Replicas().empty());
  }

  // A HELLO whose payload is empty cannot be decoded and is answered as malformed.
  std::vector<uint8_t> empty_hello(kFrameHeaderSize, 0);
  empty_hello[0] = static_cast<uint8_t>(FrameType::kHello);
  const uint8_t none = 0;
  const uint32_t crc = storage::snapshot_v1::CalculateCRC32(&none, 0);
  for (size_t i = 0; i < 4; ++i) {
    empty_hello[5 + i] = static_cast<uint8_t>((crc >> (8 * i)) & 0xFFU);
  }
  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(empty_hello));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kRefuse);
  auto refuse = DecodeRefuse(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(refuse);
  EXPECT_EQ(refuse->code, RefuseCode::kMalformed);
  EXPECT_TRUE(replica.WaitEof());
  EXPECT_TRUE(WaitReleased(sessions + 1));
}

TEST_F(ReplicationSourceTest, RepeatedHandshakeRefusalFromOneAddressIsCountedEachTimeAndLoggedOnce) {
  nvecd::test::DefaultLoggerSwap log;  // declared before the source, so it outlives the session threads
  spdlog::default_logger()->set_level(spdlog::level::warn);  // the refusal is a warning, not an info line
  StartSource();
  SetView([](HandshakeView& v) { v.password = "secret"; });
  HelloFields hello = FollowingHello(0);
  hello.password = "wrong";

  for (size_t attempt = 1; attempt <= 2; ++attempt) {
    SCOPED_TRACE(attempt);
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(hello)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kRefuse);
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(attempt));
  }

  EXPECT_EQ(ctx_.stats.replication_handshakes_refused.load(), 2U);
  const auto lines = log.LinesWith(R"("type":")" + std::string(utils::kLogReplicationHandshakeRefused.text) + "\"");
  ASSERT_EQ(lines.size(), 1U) << log.Logged();
  EXPECT_NE(lines[0].find(R"("event":")" + std::string(utils::kLogServerWarning.text) + "\""), std::string::npos)
      << lines[0];
  EXPECT_NE(lines[0].find("\"" + std::string(utils::kLogFieldRefuseCode.text) + R"(":")" +
                          std::string(RefuseCodeName(RefuseCode::kAuth)) + "\""),
            std::string::npos)
      << lines[0];
  EXPECT_NE(lines[0].find(R"("suppressed_since_last_log":0)"), std::string::npos) << lines[0];
}

TEST_F(ReplicationSourceTest, BadFramesCloseWithoutAnswer) {
  AppendRecords(2);
  StartSource();
  size_t sessions = 0;

  // The first frame must be a HELLO.
  {
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Ack(0));
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(++sessions));
  }

  // After the handshake: a CRC mismatch, then the unassigned type 5.
  for (int variant = 0; variant < 2; ++variant) {
    SCOPED_TRACE(variant);
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(2))));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kContinue);

    AckFrame ack;
    ack.applied_seq = 2;
    std::vector<uint8_t> bad = EncodeFrame(ack);
    if (variant == 0) {
      bad.back() ^= 0xFFU;
    } else {
      bad[0] = 5;
    }
    ASSERT_TRUE(replica.Send(bad));
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(++sessions));
  }
  EXPECT_TRUE(source_->Replicas().empty());
}

TEST_F(ReplicationSourceTest, ProbeGetsTheDecisionOnly) {
  AppendRecords(5);
  StartSource();

  HelloFields hello = FollowingHello(3);
  hello.flags |= kHelloFlagProbe;
  {
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(hello)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kContinue);
    auto cont = DecodeContinue(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(cont);
    EXPECT_EQ(cont->start_seq, 4U);
    EXPECT_EQ(cont->durable_seq, 5U);
    // Nothing follows the decision.
    EXPECT_FALSE(replica.Read(kWait).has_value());
    EXPECT_TRUE(WaitReleased(1));
  }

  HelloFields empty = EmptyHello();
  empty.flags |= kHelloFlagProbe;
  {
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(empty)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kFullSync);
    auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(full);
    EXPECT_EQ(full->checkpoint_seq, 0U);
    EXPECT_EQ(full->snapshot_size, 0U);
    EXPECT_FALSE(replica.Read(kWait).has_value());
    EXPECT_TRUE(WaitReleased(2));
  }
  EXPECT_TRUE(source_->Replicas().empty());
  EXPECT_TRUE(NewestAutoSnapshot().empty());
  EXPECT_FALSE(fork_writer_.IsInProgress());
  // Neither probe pinned the WAL: the source is its only pin holder, and the first id is still unused.
  const auto pin = wal_.Pin(1);
  EXPECT_EQ(pin, 1U);
  wal_.Unpin(pin);
}

TEST_F(ReplicationSourceTest, ProbeFullSyncTakesNoPinSnapshotOrWait) {
  AppendRecords(5);
  (void)WriteBase("old.nvec", 4096, 2);
  StartSource();
  HelloFields probe = EmptyHello();
  probe.flags |= kHelloFlagProbe;

  // A probe answered FULLSYNC reports zeros, not the base, and starts no fork.
  {
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(probe)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kFullSync);
    auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(full);
    EXPECT_EQ(full->checkpoint_seq, 0U);
    EXPECT_EQ(full->snapshot_size, 0U);
    EXPECT_EQ(full->header.start_seq, 1U);
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(1));
  }
  EXPECT_FALSE(fork_writer_.IsInProgress());
  EXPECT_TRUE(NewestAutoSnapshot().empty());

  // With a snapshot session running, a full sync would wait; the probe is answered at once.
  {
    auto load = ctx_.snapshot_coordinator.BeginLoad(&fork_writer_);
    ASSERT_TRUE(load);
    std::optional<SnapshotCoordinator::Load> held(std::move(*load));
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(probe)));
    EXPECT_EQ(replica.NextType(), FrameType::kFullSync);
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(2));
  }

  // The source never pinned: the WAL hands out its first pin id now.
  const auto pin = wal_.Pin(1);
  EXPECT_EQ(pin, 1U);
  wal_.Unpin(pin);
}

TEST_F(ReplicationSourceTest, ContinueStreamsRecordsAndHeartbeats) {
  AppendRecords(5);
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(2))));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kContinue);
  auto cont = DecodeContinue(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(cont);
  EXPECT_EQ(cont->run_id, view_.run_id);
  EXPECT_EQ(cont->start_seq, 3U);
  EXPECT_EQ(cont->durable_seq, 5U);
  ASSERT_EQ(cont->lineage.size(), 1U);
  EXPECT_EQ(cont->lineage[0].history_id, view_.lineage[0].history_id);
  EXPECT_EQ(cont->events_fingerprint, view_.events_fingerprint);

  EXPECT_EQ(ReadRecords(replica, 3, 5), WalBytes(3, 5));
  ASSERT_TRUE(replica.Ack(5));
  AppendRecords(2);
  EXPECT_EQ(ReadRecords(replica, 6, 7), WalBytes(6, 7));
  ASSERT_TRUE(replica.Ack(7));

  // Heartbeats keep coming while idle and report the durable position.
  for (int i = 0; i < 2; ++i) {
    auto beat = replica.Read(kWait);
    ASSERT_TRUE(beat.has_value());
    ASSERT_EQ(beat->type, FrameType::kHeartbeat);
    auto heartbeat = DecodeHeartbeat(beat->payload.data(), beat->payload.size());
    ASSERT_TRUE(heartbeat);
    EXPECT_EQ(heartbeat->durable_seq, 7U);
    ASSERT_TRUE(replica.Ack(7));
  }

  auto replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 1U);
  EXPECT_TRUE(source_->WaitAcked(replicas[0].session_id, 7, Clock::now() + kWait));
  replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 1U);
  EXPECT_EQ(replicas[0].peer_ip, "10.0.0.2");
  EXPECT_EQ(replicas[0].listen_port, 11019);
  EXPECT_TRUE(replicas[0].streaming);
  EXPECT_EQ(replicas[0].acked_seq, 7U);
}

TEST_F(ReplicationSourceTest, LagMsTracksTheLastCaughtUpTime) {
  AppendRecords(5);
  StartSource();
  const milliseconds interval{kTimeoutMs / 4};

  // Acknowledged up to the durable sequence at the handshake: no lag.
  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(5))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);
  ASSERT_EQ(source_->Replicas().size(), 1U);
  EXPECT_EQ(source_->Replicas()[0].lag_ms, 0U);
  const uint64_t id = source_->Replicas()[0].session_id;

  AppendRecords(1);
  const auto appended = Clock::now();
  (void)ReadRecords(replica, 6, 6);
  // Two heartbeats after the record are at least one interval apart.
  for (int i = 0; i < 2; ++i) {
    auto frame = replica.Read(kWait);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kHeartbeat);
    // An ACK at the old position keeps the session alive without catching it up.
    ASSERT_TRUE(replica.Ack(5));
  }
  const auto queried = Clock::now();
  auto replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 1U);
  EXPECT_GE(replicas[0].lag_ms, static_cast<uint64_t>(interval.count()));
  EXPECT_GE(replicas[0].lag_ms,
            static_cast<uint64_t>(std::chrono::duration_cast<milliseconds>(queried - appended).count()));

  // Catching up clears it.
  ASSERT_TRUE(replica.Ack(6));
  ASSERT_TRUE(source_->WaitAcked(id, 6, Clock::now() + kWait));
  EXPECT_EQ(source_->Replicas().at(0).lag_ms, 0U);

  // A replica that has never caught up is measured from when it connected.
  const auto connecting = Clock::now();
  FakeReplica behind = Connect();
  ASSERT_TRUE(behind.Send(EncodeFrame(FollowingHello(1))));
  ASSERT_EQ(behind.NextType(), FrameType::kContinue);
  (void)ReadRecords(behind, 2, 6);
  for (int i = 0; i < 2; ++i) {
    auto frame = behind.Read(kWait);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kHeartbeat);
    // Keeps the first session inside its silence timeout; a repeated ACK changes nothing else.
    ASSERT_TRUE(replica.Ack(6));
  }
  replicas = source_->Replicas();
  const auto since_connect = std::chrono::duration_cast<milliseconds>(Clock::now() - connecting).count();
  ASSERT_EQ(replicas.size(), 2U);
  EXPECT_EQ(replicas[0].lag_ms, 0U);
  EXPECT_GE(replicas[1].lag_ms, static_cast<uint64_t>(interval.count()));
  EXPECT_LE(replicas[1].lag_ms, static_cast<uint64_t>(since_connect));
}

TEST_F(ReplicationSourceTest, ConfigMismatchIsReportedPerReplica) {
  AppendRecords(2);
  StartSource();

  FakeReplica matching = Connect();
  ASSERT_TRUE(matching.Send(EncodeFrame(FollowingHello(2))));
  ASSERT_EQ(matching.NextType(), FrameType::kContinue);

  HelloFields hello = FollowingHello(2);
  hello.events_fingerprint ^= 1U;
  FakeReplica differing = Connect();
  ASSERT_TRUE(differing.Send(EncodeFrame(hello)));
  // A differing fingerprint is reported, not refused.
  ASSERT_EQ(differing.NextType(), FrameType::kContinue);

  const auto replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 2U);
  EXPECT_FALSE(replicas[0].config_mismatch);
  EXPECT_TRUE(replicas[1].config_mismatch);
}

TEST_F(ReplicationSourceTest, NeverSendsPastTheDurableSequence) {
  OpenWal(64ULL * 1024 * 1024, /*sync_on_write=*/false);
  AppendRecords(3);
  ASSERT_TRUE(wal_.SyncNow());
  AppendRecords(2);
  ASSERT_EQ(wal_.DurableSequence(), 3U);
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(0))));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kContinue);
  EXPECT_EQ(ReadRecords(replica, 1, 3), WalBytes(1, 3));
  ASSERT_TRUE(replica.Ack(3));

  // Two heartbeat periods pass with records 4 and 5 still unsynced: only heartbeats arrive.
  for (int i = 0; i < 2; ++i) {
    auto beat = replica.Read(kWait);
    ASSERT_TRUE(beat.has_value());
    ASSERT_EQ(beat->type, FrameType::kHeartbeat);
    ASSERT_TRUE(replica.Ack(3));
  }
  ASSERT_TRUE(wal_.SyncNow());
  EXPECT_EQ(ReadRecords(replica, 4, 5), WalBytes(4, 5));
}

TEST_F(ReplicationSourceTest, AcksAdvanceWaitAckedAndThePin) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  AppendRecords(12);
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(0))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);
  (void)ReadRecords(replica, 1, 12);

  const auto replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 1U);
  const uint64_t id = replicas[0].session_id;
  EXPECT_FALSE(source_->WaitAcked(id + 100, 0, Clock::now() + kWait));

  // The pin still sits at the first record, so truncation keeps every segment.
  ASSERT_TRUE(wal_.Truncate(12));
  EXPECT_TRUE(wal_.IsRetained(1));

  // An ACK beyond anything sent is ignored: had 20 been taken, the later 12 would not lower it.
  ASSERT_TRUE(replica.Ack(20));
  ASSERT_TRUE(replica.Ack(12));
  EXPECT_TRUE(source_->WaitAcked(id, 12, Clock::now() + kWait));
  EXPECT_EQ(source_->Replicas().at(0).acked_seq, 12U);

  // The pin moved past the acknowledged records, so they can go now.
  ASSERT_TRUE(wal_.Truncate(12));
  EXPECT_FALSE(wal_.IsRetained(1));
}

TEST_F(ReplicationSourceTest, SilentReplicaExpires) {
  AppendRecords(1);
  StartSource();

  // No HELLO at all.
  {
    FakeReplica replica = Connect();
    EXPECT_TRUE(replica.WaitEof());
    EXPECT_TRUE(WaitReleased(1));
  }

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(1))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);

  // ACKs every 50 ms keep the session open for three timeouts.
  const auto keep_until = Clock::now() + milliseconds(3 * kTimeoutMs);
  while (Clock::now() < keep_until) {
    ASSERT_TRUE(replica.Ack(1));
    auto frame = replica.Read(milliseconds(50));
    if (frame.has_value()) {
      ASSERT_EQ(frame->type, FrameType::kHeartbeat);
    }
  }
  EXPECT_EQ(Released().size(), 1U);
  EXPECT_EQ(source_->Replicas().size(), 1U);

  // Then silence: the session ends after the timeout.
  const auto silent_from = Clock::now();
  EXPECT_TRUE(replica.WaitEof());
  EXPECT_GE(Clock::now() - silent_from, milliseconds(kTimeoutMs / 2));
  EXPECT_TRUE(WaitReleased(2));
  EXPECT_TRUE(source_->Replicas().empty());
}

TEST_F(ReplicationSourceTest, ReconnectingAHundredTimesReleasesEverySlotOnce) {
  AppendRecords(5);
  StartSource();

  for (size_t i = 0; i < 100; ++i) {
    int source_fd = -1;
    FakeReplica replica = Connect(&source_fd);
    ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(5))));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kContinue);
    replica.Close();
    ASSERT_TRUE(WaitReleased(i + 1)) << "iteration " << i;
    const auto released = Released();
    ASSERT_EQ(released.size(), i + 1);
    EXPECT_EQ(released.back(), source_fd);
  }
  EXPECT_TRUE(source_->Replicas().empty());
  EXPECT_EQ(Released().size(), 100U);
}

TEST_F(ReplicationSourceTest, MaxLagDetachesASlowReplicaAndUnpins) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  StartSource(/*timeout_ms=*/5000);
  source_->SetMaxLagBytes(1024);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(0))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);

  // The replica never acknowledges; the pinned WAL grows past the budget well before the timeout.
  const auto started = Clock::now();
  AppendRecords(16);
  EXPECT_TRUE(replica.WaitEof());
  EXPECT_LT(Clock::now() - started, milliseconds(4000));
  EXPECT_TRUE(WaitReleased(1));

  ASSERT_TRUE(wal_.Truncate(16));
  EXPECT_FALSE(wal_.IsRetained(1));
}

TEST_F(ReplicationSourceTest, SessionDropWithoutAMaxLagBudgetNeverHappens) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  // No SetMaxLagBytes call: the budget is 0, which never detaches a session however far it lags.
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(0))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);

  // The replica never advances its acknowledgement, so its pin keeps all four segments.
  AppendRecords(16);
  (void)ReadRecords(replica, 1, 16);
  // Heartbeats keep coming: the sender has passed its lag check repeatedly with the whole WAL pinned.
  for (int i = 0; i < 3; ++i) {
    auto frame = replica.Read(kWait);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kHeartbeat);
    // A repeated ACK at the old position keeps the link alive without moving the pin.
    ASSERT_TRUE(replica.Ack(0));
  }
  ASSERT_EQ(source_->Replicas().size(), 1U);
  EXPECT_TRUE(Released().empty());
  ASSERT_TRUE(wal_.Truncate(16));
  EXPECT_TRUE(wal_.IsRetained(1));
}

TEST_F(ReplicationSourceTest, ContinueThenReconnectIsContinueAgain) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  wal_.SetRetainBytes(1024ULL * 1024ULL);
  AppendRecords(6);
  StartSource();

  std::vector<LineageEntry> lineage;
  {
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(0))));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kContinue);
    auto cont = DecodeContinue(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(cont);
    lineage = cont->lineage;
    (void)ReadRecords(replica, 1, 6);
    ASSERT_TRUE(replica.Ack(6));
  }
  ASSERT_TRUE(WaitReleased(1));

  // A snapshot checkpointed everything sent; retention keeps the segments.
  ASSERT_TRUE(wal_.Truncate(6));
  AppendRecords(2);

  for (const uint64_t applied : {uint64_t{6}, uint64_t{3}}) {
    SCOPED_TRACE(applied);
    HelloFields hello = FollowingHello(applied);
    hello.lineage = lineage;
    FakeReplica replica = Connect();
    ASSERT_TRUE(replica.Send(EncodeFrame(hello)));
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kContinue);
    auto cont = DecodeContinue(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(cont);
    EXPECT_EQ(cont->start_seq, applied + 1);
    EXPECT_EQ(ReadRecords(replica, applied + 1, 8), WalBytes(applied + 1, 8));
  }
}

TEST_F(ReplicationSourceTest, FullSyncSendsTheBaseSnapshotThenRecords) {
  AppendRecords(6);
  const size_t snapshot_bytes = 2 * kStreamChunkBytes + 12345;
  const std::string base = WriteBase("base.nvec", snapshot_bytes, 3);
  // The replica only reads after its HELLO, so the peer-silence timeout must outlast the whole transfer.
  StartSource(/*timeout_ms=*/10000);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 3U);
  EXPECT_EQ(full->header.start_seq, 4U);
  EXPECT_EQ(full->snapshot_size, snapshot_bytes);
  EXPECT_EQ(full->header.lineage.size(), 1U);

  std::vector<uint8_t> received;
  while (true) {
    auto chunk_frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(chunk_frame.has_value());
    if (chunk_frame->type == FrameType::kSnapshotEnd) {
      auto end = DecodeSnapshotEnd(chunk_frame->payload.data(), chunk_frame->payload.size());
      ASSERT_TRUE(end);
      EXPECT_EQ(end->total, snapshot_bytes);
      break;
    }
    ASSERT_EQ(chunk_frame->type, FrameType::kSnapshotChunk);
    auto chunk = DecodeSnapshotChunk(chunk_frame->payload.data(), chunk_frame->payload.size());
    ASSERT_TRUE(chunk);
    EXPECT_EQ(chunk->offset, received.size());
    EXPECT_LE(chunk->data.size(), kStreamChunkBytes);
    received.insert(received.end(), chunk->data.begin(), chunk->data.end());
  }
  std::ifstream file(base, std::ios::binary);
  const std::vector<uint8_t> expected((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  EXPECT_EQ(received, expected);

  EXPECT_EQ(ReadRecords(replica, 4, 6), WalBytes(4, 6));
  const auto replicas = source_->Replicas();
  ASSERT_EQ(replicas.size(), 1U);
  EXPECT_TRUE(replicas[0].streaming);
  EXPECT_TRUE(NewestAutoSnapshot().empty());
}

TEST_F(ReplicationSourceTest, StaleBaseTakesAFreshSnapshot) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  AppendRecords(24);
  (void)WriteBase("old.nvec", 4096, 1);
  StartSource(/*timeout_ms=*/2000);
  // Half the budget is 2048 bytes; the WAL after checkpoint 1 is six segments.
  source_->SetMaxLagBytes(4096);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 24U);

  const std::string fresh = NewestAutoSnapshot();
  ASSERT_FALSE(fresh.empty());
  EXPECT_EQ(full->snapshot_size, fs::file_size(fresh));
  auto checkpoint = storage::RecoveryCheckpoint(fresh, true);
  ASSERT_TRUE(checkpoint);
  EXPECT_EQ(*checkpoint, 24U);
}

TEST_F(ReplicationSourceTest, StaleBaseHeartbeatsBeforeADelayedFullSync) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  AppendRecords(24);
  (void)WriteBase("old.nvec", 4096, 1);
  auto load = ctx_.snapshot_coordinator.BeginLoad(&fork_writer_);
  ASSERT_TRUE(load);
  std::optional<SnapshotCoordinator::Load> held(std::move(*load));
  StartSource();
  source_->SetMaxLagBytes(4096);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  // The stale base needs a fresh snapshot, which waits for the running session; heartbeats come first.
  for (int i = 0; i < 3; ++i) {
    auto frame = replica.Read(kWait);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kHeartbeat);
  }
  held.reset();

  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 24U);
  EXPECT_FALSE(NewestAutoSnapshot().empty());
}

TEST_F(ReplicationSourceTest, StaleBaseFallsBackToTheWalRetentionBudget) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  AppendRecords(24);
  (void)WriteBase("old.nvec", 4096, 1);
  // With no max-lag budget, the WAL's own retention budget decides; the config value is not consulted.
  config_.replication.wal_retain_mb = 1024;
  wal_.SetRetainBytes(1024);
  StartSource(/*timeout_ms=*/2000);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 24U);
  EXPECT_FALSE(NewestAutoSnapshot().empty());
}

TEST_F(ReplicationSourceTest, FreshSnapshotThatCannotStartEndsTheSession) {
  AppendRecords(3);
  // Without a fork writer the fresh snapshot fails to start for a reason other than a running session.
  ctx_.fork_snapshot_writer = nullptr;
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  // Heartbeats at most, then the connection closes with no decision.
  EXPECT_EQ(replica.NextType(), static_cast<FrameType>(0));
  EXPECT_TRUE(replica.WaitEof());
  EXPECT_TRUE(WaitReleased(1));
  EXPECT_TRUE(source_->Replicas().empty());
  EXPECT_TRUE(NewestAutoSnapshot().empty());
}

TEST_F(ReplicationSourceTest, MissingBaseTakesAFreshSnapshot) {
  AppendRecords(3);
  StartSource(/*timeout_ms=*/2000);

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 3U);
  EXPECT_FALSE(NewestAutoSnapshot().empty());
}

TEST_F(ReplicationSourceTest, FullSyncWaitsForARunningSnapshotSession) {
  AppendRecords(3);
  auto load = ctx_.snapshot_coordinator.BeginLoad(&fork_writer_);
  ASSERT_TRUE(load);
  std::optional<SnapshotCoordinator::Load> held(std::move(*load));
  StartSource();

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(EmptyHello())));
  // While the session blocks a fork, the source keeps the link alive with heartbeats only.
  for (int i = 0; i < 3; ++i) {
    auto frame = replica.Read(kWait);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kHeartbeat);
  }
  held.reset();

  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kFullSync);
  auto full = DecodeFullSync(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(full);
  EXPECT_EQ(full->checkpoint_seq, 3U);
}

TEST_F(ReplicationSourceTest, PromoteOutcomes) {
  AppendRecords(5);
  StartSource(/*timeout_ms=*/5000);
  const auto history = view_.lineage[0].history_id;

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(5))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);
  const uint64_t id = source_->Replicas().at(0).session_id;

  EXPECT_EQ(source_->SendPromote(id + 100, 5, history, 1000).outcome, PromoteReply::kNoReply);

  // PROMOTED.
  {
    auto reply = std::async(std::launch::async, [&] { return source_->SendPromote(id, 5, history, 3000); });
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kPromote);
    auto promote = DecodePromote(frame->payload.data(), frame->payload.size());
    ASSERT_TRUE(promote);
    EXPECT_EQ(promote->final_seq, 5U);
    EXPECT_EQ(promote->history_id, history);
    EXPECT_EQ(promote->window_ms, 3000U);
    PromotedFrame promoted;
    promoted.new_history_id = RandomId128();
    promoted.first_seq = 6;
    ASSERT_TRUE(replica.Send(EncodeFrame(promoted)));
    const PromoteReply result = reply.get();
    EXPECT_EQ(result.outcome, PromoteReply::kPromoted);
    EXPECT_EQ(result.new_history_id, promoted.new_history_id);
    EXPECT_EQ(result.first_seq, 6U);
  }

  // REJECT.
  {
    auto reply = std::async(std::launch::async, [&] { return source_->SendPromote(id, 5, history, 3000); });
    auto frame = replica.ReadSkippingHeartbeats();
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame->type, FrameType::kPromote);
    RejectFrame reject;
    reject.code = RejectCode::kPositionMismatch;
    reject.applied_seq = 4;
    ASSERT_TRUE(replica.Send(EncodeFrame(reject)));
    const PromoteReply result = reply.get();
    EXPECT_EQ(result.outcome, PromoteReply::kRejected);
    EXPECT_EQ(result.reject_code, static_cast<uint8_t>(RejectCode::kPositionMismatch));
  }

  // No answer: the wait is the window plus one second, no more.
  {
    ASSERT_TRUE(replica.Ack(5));
    const auto started = Clock::now();
    const PromoteReply result = source_->SendPromote(id, 5, history, 1);
    const auto elapsed = Clock::now() - started;
    EXPECT_EQ(result.outcome, PromoteReply::kNoReply);
    EXPECT_GE(elapsed, milliseconds(1000));
    EXPECT_LT(elapsed, milliseconds(3000));
  }

  // An answer nobody asked for is a protocol violation.
  ASSERT_TRUE(replica.Ack(5));
  PromotedFrame stray;
  stray.first_seq = 6;
  ASSERT_TRUE(replica.Send(EncodeFrame(stray)));
  EXPECT_TRUE(replica.WaitEof());
  EXPECT_TRUE(WaitReleased(1));
}

TEST_F(ReplicationSourceTest, PromoteToAReplicaThatDisconnectsHasNoReply) {
  AppendRecords(5);
  StartSource(/*timeout_ms=*/5000);
  const auto history = view_.lineage[0].history_id;

  FakeReplica replica = Connect();
  ASSERT_TRUE(replica.Send(EncodeFrame(FollowingHello(5))));
  ASSERT_EQ(replica.NextType(), FrameType::kContinue);
  const uint64_t id = source_->Replicas().at(0).session_id;

  const auto started = Clock::now();
  auto reply = std::async(std::launch::async, [&] { return source_->SendPromote(id, 5, history, 5000); });
  auto frame = replica.ReadSkippingHeartbeats();
  ASSERT_TRUE(frame.has_value());
  ASSERT_EQ(frame->type, FrameType::kPromote);
  replica.Close();
  EXPECT_EQ(reply.get().outcome, PromoteReply::kNoReply);
  EXPECT_LT(Clock::now() - started, milliseconds(5000));
  EXPECT_TRUE(WaitReleased(1));
}

TEST_F(ReplicationSourceTest, CloseAllEndsEverySessionAndUnpins) {
  OpenWal(kSmallSegmentBytes, /*sync_on_write=*/true);
  AppendRecords(8);
  StartSource();

  FakeReplica first = Connect();
  FakeReplica second = Connect();
  for (const FakeReplica* replica : {&first, &second}) {
    ASSERT_TRUE(replica->Send(EncodeFrame(FollowingHello(0))));
    ASSERT_EQ(replica->NextType(), FrameType::kContinue);
    (void)ReadRecords(*replica, 1, 8);
  }
  ASSERT_EQ(source_->Replicas().size(), 2U);
  ASSERT_TRUE(wal_.Truncate(8));
  EXPECT_TRUE(wal_.IsRetained(1));

  source_->CloseAll();
  EXPECT_EQ(Released().size(), 2U);
  EXPECT_TRUE(source_->Replicas().empty());
  EXPECT_TRUE(first.WaitEof());
  EXPECT_TRUE(second.WaitEof());
  ASSERT_TRUE(wal_.Truncate(8));
  EXPECT_FALSE(wal_.IsRetained(1));

  // Still accepting after CloseAll; refusing after Stop, leaving the descriptor with the caller.
  FakeReplica third = Connect();
  source_->Stop();
  EXPECT_TRUE(third.WaitEof());
  EXPECT_EQ(Released().size(), 3U);
  int fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  EXPECT_FALSE(source_->Accept(fds[0], "10.0.0.3"));
  ::close(fds[0]);
  ::close(fds[1]);
  EXPECT_EQ(Released().size(), 3U);
}

}  // namespace
}  // namespace nvecd::server::replication
