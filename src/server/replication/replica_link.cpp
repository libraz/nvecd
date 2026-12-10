#include "server/replication/replica_link.h"

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "server/handlers/dump_handler.h"
#include "server/replication/control.h"
#include "server/replication/socket_io.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "storage/fd_io.h"
#include "storage/snapshot_format_v1.h"
#include "storage/wal.h"
#include "utils/fd_guard.h"
#include "utils/structured_log.h"

namespace nvecd::server::replication {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kReconnectMin = std::chrono::seconds(1);
constexpr auto kReconnectMax = std::chrono::seconds(30);
/// Wait before a full sync whose snapshot could not be installed starts over.
constexpr auto kFullSyncRetry = std::chrono::seconds(30);
/// How long a failed HELLO waits for a refusal frame that is already on its way.
constexpr auto kBufferedFrameGrace = std::chrono::milliseconds(1);
/// Received RECORDS bytes the apply thread may lag behind before the reader stops reading.
constexpr size_t kMaxQueuedRecordBytes = 64U * 1024U * 1024U;
/// Name of the file a full-sync snapshot is received into, inside the snapshot directory.
constexpr const char* kSyncTempName = ".replica-sync.tmp";

utils::Error ProtocolError(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kReplicationProtocolError, message);
}

bool SameLineage(const std::vector<LineageEntry>& lhs, const std::vector<LineageEntry>& rhs) {
  return std::equal(lhs.begin(), lhs.end(), rhs.begin(), rhs.end(), [](const LineageEntry& a, const LineageEntry& b) {
    return a.history_id == b.history_id && a.first_seq == b.first_seq;
  });
}

/// Connect to @p host:@p port, trying every resolved address, before @p deadline.
utils::Expected<int, utils::Error> ConnectBefore(const std::string& host, uint16_t port, Clock::time_point deadline) {
  const std::string target = host + ":" + std::to_string(port);
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  const int lookup = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &resolved);
  if (lookup != 0) {
    return utils::MakeUnexpected(LinkLost("Cannot resolve " + target + ": " + ::gai_strerror(lookup)));
  }
  std::string last_error = "no address";
  for (const addrinfo* address = resolved; address != nullptr; address = address->ai_next) {
    utils::FDGuard fd(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
    if (fd.Get() < 0) {
      last_error = ErrnoText(errno);
      continue;
    }
    (void)::fcntl(fd.Get(), F_SETFD, FD_CLOEXEC);
    const int flags = ::fcntl(fd.Get(), F_GETFL, 0);
    (void)::fcntl(fd.Get(), F_SETFL, flags | O_NONBLOCK);
    if (::connect(fd.Get(), address->ai_addr, address->ai_addrlen) != 0 && errno != EINPROGRESS) {
      last_error = ErrnoText(errno);
      continue;
    }
    pollfd pfd{fd.Get(), POLLOUT, 0};
    int ready = 0;
    do {
      ready = ::poll(&pfd, 1, PollTimeoutMs(deadline));
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
      last_error = ready == 0 ? std::string("timed out") : ErrnoText(errno);
      continue;
    }
    int connect_error = 0;
    socklen_t length = sizeof(connect_error);
    if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &connect_error, &length) != 0 || connect_error != 0) {
      last_error = ErrnoText(connect_error != 0 ? connect_error : errno);
      continue;
    }
    ::freeaddrinfo(resolved);
    const int connected = fd.Get();
    fd.Release();
    return connected;
  }
  ::freeaddrinfo(resolved);
  return utils::MakeUnexpected(LinkLost("Cannot connect to " + target + ": " + last_error));
}

/// The primary's answer to a HELLO.
struct Decision {
  FrameType type = FrameType::kRefuse;
  ContinueFrame continued;
  FullSyncFrame full_sync;
  RefuseFrame refused;
};

/// Read frames until the decision, skipping HEARTBEATs; each frame resets the silence timer unless @p fixed_deadline.
utils::Expected<Decision, utils::Error> ReadDecision(int fd, uint32_t timeout_ms,
                                                     std::optional<Clock::time_point> fixed_deadline,
                                                     const std::function<void(const HeartbeatFrame&)>& on_heartbeat) {
  while (true) {
    const auto deadline = fixed_deadline.value_or(Clock::now() + std::chrono::milliseconds(timeout_ms));
    auto frame = ReadFrame(fd, deadline);
    if (!frame) {
      return utils::MakeUnexpected(frame.error());
    }
    Decision decision;
    decision.type = frame->type;
    switch (frame->type) {
      case FrameType::kHeartbeat: {
        auto heartbeat = DecodePayload(DecodeHeartbeat, *frame);
        if (!heartbeat) {
          return utils::MakeUnexpected(heartbeat.error());
        }
        if (on_heartbeat) {
          on_heartbeat(*heartbeat);
        }
        continue;
      }
      case FrameType::kContinue: {
        auto decoded = DecodePayload(DecodeContinue, *frame);
        if (!decoded) {
          return utils::MakeUnexpected(decoded.error());
        }
        decision.continued = std::move(*decoded);
        return decision;
      }
      case FrameType::kFullSync: {
        auto decoded = DecodePayload(DecodeFullSync, *frame);
        if (!decoded) {
          return utils::MakeUnexpected(decoded.error());
        }
        decision.full_sync = std::move(*decoded);
        return decision;
      }
      case FrameType::kRefuse: {
        auto decoded = DecodePayload(DecodeRefuse, *frame);
        if (!decoded) {
          return utils::MakeUnexpected(decoded.error());
        }
        decision.refused = std::move(*decoded);
        return decision;
      }
      default:
        return utils::MakeUnexpected(ProtocolError("Unexpected frame before the handshake decision"));
    }
  }
}

/**
 * @brief The refusal a primary wrote before closing, if it is already in the receive buffer
 *
 * A primary refuses at accept (acl, capacity) by writing one frame and
 * closing, so the HELLO can fail to send while the refusal is buffered. Must
 * run before the socket is shut down for reading.
 */
std::optional<RefuseFrame> BufferedRefusal(int fd) {
  auto decision = ReadDecision(fd, 0, Clock::now() + kBufferedFrameGrace, {});
  if (decision && decision->type == FrameType::kRefuse) {
    return std::move(decision->refused);
  }
  return std::nullopt;
}

/// Whether the peer of @p fd has not closed or reset the connection.
bool PeerStillOpen(int fd) {
  pollfd pfd{fd, POLLIN, 0};
  if (::poll(&pfd, 1, 0) <= 0) {
    return true;
  }
  if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
    return false;
  }
  uint8_t byte = 0;
  return ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) != 0;
}

}  // namespace

struct ReplicaLink::Impl {
  /// How a session ended, and what the reconnect loop does next.
  enum class SessionEnd : uint8_t {
    kRetry,          ///< Reconnect after the backoff
    kRetryFullSync,  ///< Reconnect after kFullSyncRetry
    kStop,           ///< The link is done; no reconnect
  };

  /// State shared by the threads of one connection.
  struct Session {
    int fd = -1;
    std::mutex send_mutex;
    std::atomic<uint64_t> echo_time_us{0};
    std::atomic<bool> closed{false};

    std::mutex queue_mutex;
    std::condition_variable queue_changed;
    std::deque<RecordsFrame> queue;
    size_t queued_bytes = 0;
    bool apply_done = false;  ///< The apply thread stopped; the session ends
    std::optional<SessionEnd> apply_end;

    /// Send under the session's send lock; a failure closes the session.
    bool Send(const std::vector<uint8_t>& bytes) {
      const std::lock_guard<std::mutex> lock(send_mutex);
      if (SendAll(fd, bytes)) {
        return true;
      }
      Close();
      return false;
    }

    /// Wake the reader by shutting the socket down; the descriptor stays owned by the session.
    void Close() {
      closed.store(true, std::memory_order_release);
      (void)::shutdown(fd, SHUT_RDWR);
    }
  };

  Impl(HandlerContext* handler_ctx, LinkCallbacks link_callbacks, uint32_t timeout)
      : ctx(handler_ctx), callbacks(std::move(link_callbacks)), timeout_ms(timeout), dispatcher(*handler_ctx) {}

  HandlerContext* ctx;
  LinkCallbacks callbacks;
  uint32_t timeout_ms;
  RequestDispatcher dispatcher;

  mutable std::mutex mutex;
  std::condition_variable wake;
  bool stopping = false;
  std::thread runner;
  Session* session = nullptr;  ///< The live session, for Stop()

  std::string state = kLinkStateNone;
  std::string logged_state = kLinkStateNone;  ///< The state the last replication_link_state_changed line named
  bool streaming = false;
  std::atomic<uint64_t> applied_seq{0};
  std::atomic<uint64_t> known_durable{0};
  std::atomic<uint64_t> full_syncs{0};
  std::atomic<bool> config_mismatch{false};  ///< The primary's events fingerprint differs from ours
  Clock::time_point caught_up_at{};          ///< Last time applied_seq reached known_durable

  /// Publish @p next; a state other than connecting that differs from the last one logged is logged.
  void SetState(const std::string& next, bool is_streaming = false) {
    bool log_change = false;
    {
      const std::lock_guard<std::mutex> lock(mutex);
      state = next;
      streaming = is_streaming;
      if (next != kLinkStateConnecting && next != logged_state) {
        logged_state = next;
        log_change = true;
      }
    }
    if (log_change) {
      utils::StructuredLog()
          .Event(utils::kLogReplicationLinkStateChanged)
          .Field(utils::kLogFieldReplicationLinkState, next)
          .Info();
    }
  }

  /// Record a newer durable position or applied position, and whether the two now meet.
  void NoteProgress() {
    const uint64_t applied = applied_seq.load(std::memory_order_acquire);
    if (applied >= known_durable.load(std::memory_order_acquire)) {
      const std::lock_guard<std::mutex> lock(mutex);
      caught_up_at = Clock::now();
    }
  }

  void NoteHeartbeat(Session& link, const HeartbeatFrame& heartbeat) {
    link.echo_time_us.store(heartbeat.send_time_us, std::memory_order_release);
    uint64_t seen = known_durable.load(std::memory_order_acquire);
    while (heartbeat.durable_seq > seen && !known_durable.compare_exchange_weak(seen, heartbeat.durable_seq)) {
    }
    NoteProgress();
  }

  /// Decode a HEARTBEAT frame and record it.
  utils::Expected<void, utils::Error> TakeHeartbeat(Session& link, const Frame& frame) {
    auto heartbeat = DecodePayload(DecodeHeartbeat, frame);
    if (!heartbeat) {
      return utils::MakeUnexpected(heartbeat.error());
    }
    NoteHeartbeat(link, *heartbeat);
    return {};
  }

  bool StopRequested() const {
    const std::lock_guard<std::mutex> lock(mutex);
    return stopping;
  }

  /// Sleep for @p delay unless Stop() comes first; true when stopping.
  bool WaitOrStop(Clock::duration delay) {
    std::unique_lock<std::mutex> lock(mutex);
    return wake.wait_for(lock, delay, [this] { return stopping; });
  }

  std::string SyncTempPath() const {
    return (std::filesystem::path(ctx->config->snapshot.dir) / kSyncTempName).string();
  }

  void RemoveSyncTemp() const {
    std::error_code ignored;
    std::filesystem::remove(SyncTempPath(), ignored);
  }

  /// Latch the fail-stop state and end the link: a protocol violation named by @p reason.
  SessionEnd FailDurability(utils::LogReason reason) {
    utils::StructuredLog().Event(utils::kLogReplicationLinkFailed).Reason(reason).Error();
    return LatchFailStop();
  }

  /// Latch the fail-stop state and end the link: a local failure carried by @p error.
  SessionEnd FailDurability(const utils::Error& error) {
    utils::StructuredLog()
        .Event(utils::kLogReplicationLinkFailed)
        .Field(utils::kLogFieldError, error.message())
        .Error();
    return LatchFailStop();
  }

  SessionEnd LatchFailStop() {
    ctx->LatchDurabilityFailure();
    SetState(kLinkStateFailedDurability);
    return SessionEnd::kStop;
  }

  void Run(const std::string& host, uint16_t port) {
    auto backoff = std::chrono::duration_cast<Clock::duration>(kReconnectMin);
    while (!StopRequested()) {
      SetState(kLinkStateConnecting);
      bool reached_streaming = false;
      const SessionEnd end = RunSession(host, port, &reached_streaming);
      if (end == SessionEnd::kStop) {
        return;
      }
      if (reached_streaming) {
        backoff = std::chrono::duration_cast<Clock::duration>(kReconnectMin);
      }
      const Clock::duration delay =
          end == SessionEnd::kRetryFullSync ? std::chrono::duration_cast<Clock::duration>(kFullSyncRetry) : backoff;
      backoff = std::min<Clock::duration>(backoff * 2, kReconnectMax);
      if (WaitOrStop(delay)) {
        return;
      }
    }
  }

  SessionEnd RunSession(const std::string& host, uint16_t port, bool* reached_streaming) {
    RemoveSyncTemp();
    auto connected = ConnectBefore(host, port, Clock::now() + std::chrono::milliseconds(timeout_ms));
    if (!connected) {
      SetState(kLinkStateDisconnected);
      return SessionEnd::kRetry;
    }
    utils::FDGuard fd(*connected);
    ConfigureSocket(fd.Get(), timeout_ms);

    Session link;
    link.fd = fd.Get();
    {
      const std::lock_guard<std::mutex> lock(mutex);
      if (stopping) {
        return SessionEnd::kStop;
      }
      session = &link;
    }
    const SessionEnd end = Converse(link, reached_streaming);
    {
      const std::lock_guard<std::mutex> lock(mutex);
      session = nullptr;
    }
    return end;
  }

  HelloFields BuildHello(const ReplicationState& persisted) const {
    HelloFields hello = callbacks.hello();
    hello.flags = 0;
    if (persisted.discard_pending) {
      hello.flags |= kHelloFlagDiscard;
    }
    // A node whose last full sync did not finish holds nothing it can vouch for.
    if (persisted.sync_pending) {
      hello.lineage.clear();
      hello.applied_seq = 0;
      return hello;
    }
    hello.lineage = persisted.lineage;
    hello.applied_seq = ctx->wal->CurrentSequence();
    if (!handlers::IsLocalDatasetEmpty(*ctx)) {
      hello.flags |= kHelloFlagHasLocalData;
    }
    return hello;
  }

  /// Handshake, optional full sync, then streaming, on one connected session.
  SessionEnd Converse(Session& link, bool* reached_streaming) {
    const ReplicationState persisted = callbacks.state();
    const HelloFields hello = BuildHello(persisted);
    // Sent without Session::Send, which shuts the socket down on failure: a
    // refusal the primary wrote before closing must still be readable. No other
    // thread sends on the session yet.
    if (!SendAll(link.fd, EncodeFrame(hello))) {
      auto refused = BufferedRefusal(link.fd);
      link.Close();
      if (refused) {
        return Refused(*refused);
      }
      SetState(kLinkStateDisconnected);
      return SessionEnd::kRetry;
    }
    auto decision = ReadDecision(link.fd, timeout_ms, std::nullopt,
                                 [&](const HeartbeatFrame& heartbeat) { NoteHeartbeat(link, heartbeat); });
    if (!decision) {
      SetState(kLinkStateDisconnected);
      return SessionEnd::kRetry;
    }
    if (decision->type == FrameType::kRefuse) {
      return Refused(decision->refused);
    }

    const uint64_t primary_fingerprint = decision->type == FrameType::kContinue
                                             ? decision->continued.events_fingerprint
                                             : decision->full_sync.header.events_fingerprint;
    const bool mismatch = primary_fingerprint != hello.events_fingerprint;
    config_mismatch.store(mismatch, std::memory_order_release);
    if (mismatch) {
      utils::StructuredLog()
          .Event(utils::kLogReplicationConfigMismatch)
          .Field(utils::kLogFieldRole, kRoleReplica)
          .Warn();
    }

    // ACKs go out from here on, independent of whether records are being applied.
    std::thread acker([&] { AckLoop(link); });
    const SessionEnd end = Follow(link, persisted, *decision, reached_streaming);
    link.Close();
    acker.join();
    return end;
  }

  /// Report a refusal in the link state; the reconnect loop tries again after the backoff.
  SessionEnd Refused(const RefuseFrame& refused) {
    utils::StructuredLog()
        .Event(utils::kLogReplicationLinkRefused)
        .Field(utils::kLogFieldRefuseCode, RefuseCodeName(refused.code))
        .Field(utils::kLogFieldDetail, refused.detail)
        .Warn();
    SetState(std::string(kLinkStateRefusedPrefix) + RefuseCodeName(refused.code));
    return SessionEnd::kRetry;
  }

  void AckLoop(Session& link) {
    const auto interval = std::chrono::milliseconds(std::max<uint32_t>(1, timeout_ms / 4));
    while (!link.closed.load(std::memory_order_acquire)) {
      AckFrame ack;
      ack.applied_seq = applied_seq.load(std::memory_order_acquire);
      ack.echo_time_us = link.echo_time_us.load(std::memory_order_acquire);
      if (!link.Send(EncodeFrame(ack))) {
        return;
      }
      std::unique_lock<std::mutex> lock(link.queue_mutex);
      link.queue_changed.wait_for(lock, interval, [&] { return link.closed.load(std::memory_order_acquire); });
    }
  }

  SessionEnd Follow(Session& link, const ReplicationState& persisted, const Decision& decision,
                    bool* reached_streaming) {
    if (decision.type == FrameType::kContinue) {
      // The primary's lineage is adopted, and a pending DISCARD consumed, before the first record is applied.
      if (!SameLineage(decision.continued.lineage, persisted.lineage) || persisted.discard_pending) {
        auto adopted = callbacks.update_state([&decision](ReplicationState& state) {
          state.lineage = decision.continued.lineage;
          state.discard_pending = false;
        });
        if (!adopted) {
          return FailDurability(adopted.error());
        }
      }
      applied_seq.store(decision.continued.start_seq - 1, std::memory_order_release);
      NoteHeartbeat(link, HeartbeatFrame{decision.continued.durable_seq, link.echo_time_us.load()});
    } else {
      SetState(kLinkStateSyncing);
      if (auto end = FullSync(link, persisted, decision.full_sync)) {
        return *end;
      }
    }
    SetState(kLinkStateStreaming, /*is_streaming=*/true);
    *reached_streaming = true;
    return Stream(link);
  }

  /// Receive and install the snapshot of a FULLSYNC; nullopt once it is installed.
  std::optional<SessionEnd> FullSync(Session& link, const ReplicationState& persisted, const FullSyncFrame& frame) {
    std::optional<SnapshotCoordinator::Load>& load = callbacks.load_slot();
    if (!load.has_value() &&
        (handlers::IsLocalDatasetEmpty(*ctx) || persisted.discard_pending || persisted.sync_pending)) {
      auto taken = handlers::BeginLoadWhenFree(*ctx);
      if (!taken) {
        SetState(kLinkStateDisconnected);
        return SessionEnd::kRetry;
      }
      load.emplace(std::move(*taken));
    }

    if (auto received = ReceiveSnapshot(link, frame.snapshot_size); !received) {
      RemoveSyncTemp();
      SetState(kLinkStateDisconnected);
      return SessionEnd::kRetry;
    }
    storage::snapshot_format::IntegrityError integrity;
    if (auto verified = storage::snapshot_v1::VerifySnapshotIntegrity(SyncTempPath(), integrity); !verified) {
      utils::StructuredLog()
          .Event(utils::kLogReplicationSnapshotRejected)
          .Field(utils::kLogFieldError, verified.error().message())
          .Field(utils::kLogFieldDetail, integrity.message)
          .Warn();
      RemoveSyncTemp();
      SetState(kLinkStateFailedSnapshotVerify);
      return SessionEnd::kRetryFullSync;
    }

    auto installed = handlers::LoadReplicatedSnapshot(*ctx, SyncTempPath(), frame.checkpoint_seq, frame.header.lineage,
                                                      callbacks, load);
    if (!installed) {
      if (ctx->durability_failed.load(std::memory_order_acquire)) {
        return FailDurability(installed.error());
      }
      RemoveSyncTemp();
      SetState(kLinkStateFailedSnapshotLoad);
      return SessionEnd::kRetryFullSync;
    }
    applied_seq.store(frame.checkpoint_seq, std::memory_order_release);
    full_syncs.fetch_add(1, std::memory_order_relaxed);
    NoteHeartbeat(link, HeartbeatFrame{frame.header.durable_seq, link.echo_time_us.load()});
    return std::nullopt;
  }

  /// Write SNAPSHOT_CHUNKs into the sync temp file until SNAPSHOT_END, then fsync it.
  utils::Expected<void, utils::Error> ReceiveSnapshot(Session& link, uint64_t expected_size) {
    utils::FDGuard file(::open(SyncTempPath().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
    if (file.Get() < 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kStorageWriteError, "Cannot create " + SyncTempPath()));
    }
    uint64_t received = 0;
    while (true) {
      auto frame = ReadFrame(link.fd, Clock::now() + std::chrono::milliseconds(timeout_ms));
      if (!frame) {
        return utils::MakeUnexpected(frame.error());
      }
      if (frame->type == FrameType::kHeartbeat) {
        if (auto noted = TakeHeartbeat(link, *frame); !noted) {
          return utils::MakeUnexpected(noted.error());
        }
        continue;
      }
      if (frame->type == FrameType::kSnapshotChunk) {
        auto chunk = DecodePayload(DecodeSnapshotChunk, *frame);
        if (!chunk) {
          return utils::MakeUnexpected(chunk.error());
        }
        if (chunk->offset != received || chunk->data.size() > expected_size - received) {
          return utils::MakeUnexpected(ProtocolError("Snapshot chunk out of order or past the announced size"));
        }
        if (!storage::fd_io::WriteAll(file.Get(), chunk->data.data(), chunk->data.size())) {
          return utils::MakeUnexpected(
              utils::MakeError(utils::ErrorCode::kStorageWriteError, "Cannot write " + SyncTempPath()));
        }
        received += chunk->data.size();
        continue;
      }
      if (frame->type == FrameType::kSnapshotEnd) {
        auto end = DecodePayload(DecodeSnapshotEnd, *frame);
        if (!end) {
          return utils::MakeUnexpected(end.error());
        }
        if (end->total != received || received != expected_size) {
          return utils::MakeUnexpected(ProtocolError("Snapshot ended short of the announced size"));
        }
        if (::fsync(file.Get()) != 0) {
          return utils::MakeUnexpected(
              utils::MakeError(utils::ErrorCode::kStorageWriteError, "Cannot fsync " + SyncTempPath()));
        }
        return {};
      }
      return utils::MakeUnexpected(ProtocolError("Unexpected frame during snapshot transfer"));
    }
  }

  /// Read frames, hand RECORDS to the apply thread and answer PROMOTE, until the session ends.
  SessionEnd Stream(Session& link) {
    std::thread applier([&] { ApplyLoop(link); });
    SessionEnd end = SessionEnd::kRetry;
    while (true) {
      auto frame = ReadFrame(link.fd, Clock::now() + std::chrono::milliseconds(timeout_ms));
      if (!frame) {
        break;
      }
      if (frame->type == FrameType::kHeartbeat) {
        if (!TakeHeartbeat(link, *frame)) {
          break;
        }
      } else if (frame->type == FrameType::kRecords) {
        auto records = DecodePayload(DecodeRecords, *frame);
        if (!records) {
          break;
        }
        if (!Enqueue(link, std::move(*records))) {
          break;
        }
      } else if (frame->type == FrameType::kPromote) {
        auto promote = DecodePayload(DecodePromote, *frame);
        if (!promote) {
          break;
        }
        if (AnswerPromote(link, *promote)) {
          end = SessionEnd::kStop;
          SetState(kLinkStateNone);
          break;
        }
      } else {
        break;
      }
    }
    link.Close();
    {
      const std::lock_guard<std::mutex> lock(link.queue_mutex);
      link.apply_done = true;
    }
    link.queue_changed.notify_all();
    applier.join();
    if (link.apply_end.has_value()) {
      return *link.apply_end;
    }
    if (end != SessionEnd::kStop) {
      SetState(kLinkStateDisconnected);
    }
    return end;
  }

  /// Queue @p records for the apply thread, waiting while the queue is full; false once the session ends.
  bool Enqueue(Session& link, RecordsFrame records) {
    std::unique_lock<std::mutex> lock(link.queue_mutex);
    link.queue_changed.wait(lock, [&] { return link.apply_done || link.queued_bytes < kMaxQueuedRecordBytes; });
    if (link.apply_done) {
      return false;
    }
    link.queued_bytes += records.raw.size();
    link.queue.push_back(std::move(records));
    lock.unlock();
    link.queue_changed.notify_all();
    return true;
  }

  /// Run on_promote and send its answer; true when this node is now the primary.
  bool AnswerPromote(Session& link, const PromoteFrame& promote) {
    const auto received_at = Clock::now();
    const auto window = std::chrono::milliseconds(promote.window_ms);
    const std::function<bool()> session_alive = [&] {
      return !link.closed.load(std::memory_order_acquire) && PeerStillOpen(link.fd) &&
             Clock::now() - received_at <= window;
    };
    const PromoteReply reply = callbacks.on_promote(promote.final_seq, promote.history_id, session_alive);
    switch (reply.outcome) {
      case PromoteReply::kPromoted: {
        PromotedFrame promoted;
        promoted.new_history_id = reply.new_history_id;
        promoted.first_seq = reply.first_seq;
        (void)link.Send(EncodeFrame(promoted));
        return true;
      }
      case PromoteReply::kRejected: {
        RejectFrame reject;
        reject.code = static_cast<RejectCode>(reply.reject_code);
        reject.applied_seq = applied_seq.load(std::memory_order_acquire);
        (void)link.Send(EncodeFrame(reject));
        return false;
      }
      case PromoteReply::kNoReply:
        return false;
    }
    return false;
  }

  /// Apply queued RECORDS in order until the queue is closed or a record must stop the link.
  void ApplyLoop(Session& link) {
    while (true) {
      RecordsFrame records;
      {
        std::unique_lock<std::mutex> lock(link.queue_mutex);
        link.queue_changed.wait(lock, [&] { return link.apply_done || !link.queue.empty(); });
        if (link.queue.empty()) {
          return;
        }
        records = std::move(link.queue.front());
        link.queue.pop_front();
        link.queued_bytes -= records.raw.size();
      }
      link.queue_changed.notify_all();
      if (auto end = ApplyRecords(records)) {
        {
          const std::lock_guard<std::mutex> lock(link.queue_mutex);
          link.apply_end = *end;
          link.apply_done = true;
        }
        link.Close();
        link.queue_changed.notify_all();
        return;
      }
    }
  }

  /// Apply one RECORDS frame; nullopt while the link keeps going.
  std::optional<SessionEnd> ApplyRecords(const RecordsFrame& records) {
    size_t offset = 0;
    for (uint32_t index = 0; index < records.count; ++index) {
      storage::wal_detail::SegmentRecord decoded;
      auto consumed =
          storage::wal_detail::DecodeRecordAt(records.raw.data() + offset, records.raw.size() - offset, decoded);
      if (!consumed) {
        return FailDurability(consumed.error());
      }
      offset += *consumed;
      if (index == 0 && decoded.sequence != records.first_seq) {
        return FailDurability(utils::kLogReasonRecordsSequenceMismatch);
      }
      storage::WalRecord record;
      record.sequence = decoded.sequence;
      record.timestamp_us = decoded.timestamp_us;
      record.op = decoded.op;
      record.payload.assign(decoded.body.begin() + storage::kWalRecordHeaderSize, decoded.body.end());

      auto applied = dispatcher.ApplyReplicated(record);
      if (!applied) {
        return Stopped(applied.error());
      }
      applied_seq.store(record.sequence, std::memory_order_release);
      NoteProgress();
    }
    if (offset != records.raw.size()) {
      return FailDurability(utils::kLogReasonRecordsTrailingBytes);
    }
    return std::nullopt;
  }

  /// What a refused or failed replicated record does to the link.
  SessionEnd Stopped(const ReplicatedApplyError& error) {
    if (error.stage == ReplicatedApplyError::Stage::kBeforeAppend &&
        error.error.code() == utils::ErrorCode::kReplicationRoleConflict) {
      // The node stopped being a replica; the manager decides what follows.
      SetState(kLinkStateDisconnected);
      return SessionEnd::kStop;
    }
    if (error.stage == ReplicatedApplyError::Stage::kAfterAppend) {
      // The WAL holds a record the stores do not: only a full sync can reconcile them.
      (void)callbacks.update_state([](ReplicationState& state) { state.sync_pending = true; });
    }
    return FailDurability(error.error);
  }

  LinkStatus Status() const {
    LinkStatus status;
    const uint64_t applied = applied_seq.load(std::memory_order_acquire);
    const uint64_t durable = known_durable.load(std::memory_order_acquire);
    status.applied_seq = applied;
    status.lag_records = durable > applied ? durable - applied : 0;
    status.full_syncs = full_syncs.load(std::memory_order_relaxed);
    status.config_mismatch = config_mismatch.load(std::memory_order_acquire);
    const std::lock_guard<std::mutex> lock(mutex);
    status.state = state;
    if (!(streaming && status.lag_records == 0)) {
      status.lag_ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - caught_up_at).count());
    }
    return status;
  }
};

ReplicaLink::ReplicaLink(HandlerContext* ctx, LinkCallbacks callbacks, uint32_t timeout_ms)
    : impl_(std::make_unique<Impl>(ctx, std::move(callbacks), timeout_ms)) {}

ReplicaLink::~ReplicaLink() {
  Stop();
}

void ReplicaLink::Start(const std::string& host, uint16_t port) {
  Stop();
  {
    const std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stopping = false;
    impl_->caught_up_at = Clock::now();
    impl_->logged_state = kLinkStateNone;
  }
  // Before the thread, so no line of the link's own can precede it.
  utils::StructuredLog().Event(utils::kLogComponentStarted).Component(utils::kLogComponentReplicationLink).Info();
  impl_->runner = std::thread([this, host, port] {
    impl_->Run(host, port);
    utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentReplicationLink).Info();
  });
}

void ReplicaLink::Stop() {
  {
    const std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stopping = true;
    if (impl_->session != nullptr) {
      impl_->session->Close();
    }
  }
  impl_->wake.notify_all();
  if (impl_->runner.joinable()) {
    impl_->runner.join();
  }
}

LinkStatus ReplicaLink::Status() const {
  return impl_->Status();
}

ProbeResult ReplicaLink::Probe(const std::string& host, uint16_t port, const HelloFields& hello, uint32_t timeout_ms) {
  ProbeResult result;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  auto connected = ConnectBefore(host, port, deadline);
  if (!connected) {
    result.detail = connected.error().message();
    return result;
  }
  utils::FDGuard fd(*connected);
  ConfigureSocket(fd.Get(), timeout_ms);
  HelloFields probe = hello;
  probe.flags |= kHelloFlagProbe;
  if (auto sent = SendAll(fd.Get(), EncodeFrame(probe)); !sent) {
    if (auto refused = BufferedRefusal(fd.Get())) {
      result.kind = ProbeResult::kRefused;
      result.refuse_code = static_cast<uint8_t>(refused->code);
      result.detail = refused->detail;
      return result;
    }
    result.detail = sent.error().message();
    return result;
  }
  auto decision = ReadDecision(fd.Get(), timeout_ms, deadline, {});
  if (!decision) {
    result.detail = decision.error().message();
    return result;
  }
  switch (decision->type) {
    case FrameType::kContinue:
      result.kind = ProbeResult::kContinue;
      break;
    case FrameType::kFullSync:
      result.kind = ProbeResult::kFullSync;
      break;
    default:
      result.kind = ProbeResult::kRefused;
      result.refuse_code = static_cast<uint8_t>(decision->refused.code);
      result.detail = decision->refused.detail;
      break;
  }
  return result;
}

}  // namespace nvecd::server::replication
