#include "server/replication/source.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include "server/handlers/dump_handler.h"
#include "server/replication/protocol.h"
#include "server/replication/resync_decision.h"
#include "server/replication/socket_io.h"
#include "server/server_types.h"
#include "server/snapshot_scheduler.h"
#include "storage/snapshot_fork.h"
#include "storage/snapshot_format.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "storage/wal_reader.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/fd_guard.h"
#include "utils/structured_log.h"

namespace nvecd::server::replication {

namespace {

using Clock = std::chrono::steady_clock;

/// Longest a sender waits before re-checking for close, lag and due heartbeats.
constexpr std::chrono::milliseconds kWaitSlice{50};
/// Extra time a PROMOTE gets on top of its window.
constexpr std::chrono::milliseconds kPromoteGrace{1000};

utils::Error LinkLost(const std::string& message) {
  return utils::MakeError(utils::ErrorCode::kReplicationLinkLost, message);
}

std::string ErrnoText(int error) {
  return std::string(std::strerror(error));
}

/// Wait until @p fd has input (or hangup/error) or @p until passes; true when a read would not block.
bool WaitReadable(int fd, Clock::time_point until) {
  while (true) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
    pollfd pfd{fd, POLLIN, 0};
    const int ready =
        ::poll(&pfd, 1, static_cast<int>(std::clamp<int64_t>(remaining, 0, std::numeric_limits<int>::max())));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    return ready != 0;
  }
}

/// Blocking descriptor with a send deadline; no SIGPIPE where the platform needs a socket option for that.
void ConfigureSocket(int fd, uint32_t timeout_ms) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
#ifdef SO_NOSIGPIPE
  const int enabled = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  timeval send_timeout{};
  send_timeout.tv_sec = static_cast<time_t>(timeout_ms / 1000);
  send_timeout.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
}

uint64_t NowMicros() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

/// First record a replica at @p applied still needs; saturates instead of wrapping.
uint64_t NextAfter(uint64_t applied) {
  return applied == std::numeric_limits<uint64_t>::max() ? applied : applied + 1;
}

/// The recovery base a full sync sends, held open so retention cannot take it away.
struct BaseSnapshot {
  utils::FDGuard fd;
  std::string path;
  uint64_t checkpoint = 0;
  uint64_t size = 0;
};

/// Newest snapshot in @p dir whose sidecar validates against the file now open.
std::optional<BaseSnapshot> OpenNewestBase(const std::string& dir) {
  for (const auto& candidate : storage::ListRecoveryCandidates(dir, /*require_checkpoint=*/true)) {
    const int fd = ::open(candidate.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    utils::FDGuard guard(fd);
    struct stat opened {};
    if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)) {
      continue;
    }
    auto checkpoint = storage::RecoveryCheckpoint(candidate, /*require_checkpoint=*/true);
    if (!checkpoint) {
      continue;
    }
    // The sidecar was validated against whatever the path named; it must still be the file held open.
    struct stat current {};
    if (::stat(candidate.c_str(), &current) != 0 || current.st_ino != opened.st_ino ||
        current.st_dev != opened.st_dev) {
      continue;
    }
    BaseSnapshot base;
    base.fd = std::move(guard);
    base.path = candidate;
    base.checkpoint = *checkpoint;
    base.size = static_cast<uint64_t>(opened.st_size);
    return base;
  }
  return std::nullopt;
}

/// Name of a fresh base, following the auto-snapshot naming so retention manages it.
std::string FreshSnapshotPath(const std::string& dir) {
  return (std::filesystem::path(dir) / SnapshotScheduler::AutoSnapshotFileName(std::chrono::system_clock::now()))
      .string();
}

ContinueFrame MakeContinue(const HandshakeView& view, uint64_t start_seq, uint64_t durable_seq) {
  ContinueFrame frame;
  frame.run_id = view.run_id;
  frame.start_seq = start_seq;
  frame.durable_seq = durable_seq;
  frame.lineage = view.lineage;
  frame.events_fingerprint = view.events_fingerprint;
  return frame;
}

/// The FULLSYNC answer to a probe: no snapshot is chosen, so checkpoint and size are zero and start is 1.
FullSyncFrame ProbeFullSync(const HandshakeView& view, uint64_t durable_seq) {
  FullSyncFrame frame;
  frame.header = MakeContinue(view, 1, durable_seq);
  frame.checkpoint_seq = 0;
  frame.snapshot_size = 0;
  return frame;
}

}  // namespace

struct Source::Session {
  uint64_t id = 0;
  int fd = -1;
  std::string peer_ip;

  /// Serializes writes to fd; teardown takes it before closing fd. Taken before mu.
  std::mutex send_mu;

  std::mutex mu;
  std::condition_variable cv;
  // Guarded by mu (fd_open also changes only while send_mu is held).
  bool fd_open = true;
  bool closed = false;      ///< Ending; fd is shut down
  bool finished = false;    ///< Sender thread is done; ready to join
  bool registered = false;  ///< Past the handshake; listed by Replicas()
  bool streaming = false;
  uint16_t listen_port = 0;
  uint16_t wal_ver_min = 0, wal_ver_max = 0, snap_ver_min = 0, snap_ver_max = 0;
  uint64_t stream_start = 0;   ///< First record sequence this session sends
  uint64_t last_sent_seq = 0;  ///< Highest record sequence sent; ACKs beyond it are ignored
  uint64_t acked_seq = 0;
  Clock::time_point caught_up_at = Clock::now();  ///< Last time acked_seq was seen at the durable sequence
  bool config_mismatch = false;
  bool pinned = false;
  storage::WriteAheadLog::PinId pin = 0;
  uint64_t pinned_from = 0;
  bool promote_pending = false;
  std::optional<PromoteReply> promote_reply;

  // Sender thread only.
  Clock::time_point next_heartbeat{};

  std::thread sender;
  std::thread receiver;  ///< Started and joined by the sender thread
};

Source::Source(HandlerContext* ctx, std::function<HandshakeView()> view, uint32_t timeout_ms,
               std::function<void(int fd)> release_connection)
    : ctx_(ctx), view_(std::move(view)), timeout_ms_(timeout_ms), release_connection_(std::move(release_connection)) {}

Source::~Source() {
  Stop();
}

bool Source::Accept(int fd, const std::string& peer_ip) {
  ReapFinished();
  std::lock_guard lock(mutex_);
  if (stopped_) {
    return false;
  }
  ConfigureSocket(fd, timeout_ms_);
  auto session = std::make_shared<Session>();
  session->id = next_session_id_;
  session->fd = fd;
  session->peer_ip = peer_ip;
  try {
    session->sender = std::thread(&Source::RunSession, this, session);
  } catch (const std::system_error& e) {
    utils::StructuredLog()
        .Event("replication_session_refused")
        .Field("peer", peer_ip)
        .Field("error", std::string(e.what()))
        .Warn();
    return false;
  }
  ++next_session_id_;
  sessions_.emplace(session->id, std::move(session));
  return true;
}

std::vector<ReplicaInfo> Source::Replicas() const {
  std::vector<ReplicaInfo> replicas;
  const uint64_t durable = ctx_ != nullptr && ctx_->wal != nullptr ? ctx_->wal->DurableSequence() : 0;
  const auto now = Clock::now();
  std::lock_guard lock(mutex_);
  for (const auto& [id, session] : sessions_) {
    std::lock_guard state(session->mu);
    if (!session->registered || session->closed) {
      continue;
    }
    ReplicaInfo info;
    info.session_id = id;
    info.peer_ip = session->peer_ip;
    info.listen_port = session->listen_port;
    info.acked_seq = session->acked_seq;
    if (session->acked_seq < durable) {
      info.lag_ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - session->caught_up_at).count());
    }
    info.config_mismatch = session->config_mismatch;
    info.streaming = session->streaming;
    info.wal_ver_min = session->wal_ver_min;
    info.wal_ver_max = session->wal_ver_max;
    info.snap_ver_min = session->snap_ver_min;
    info.snap_ver_max = session->snap_ver_max;
    replicas.push_back(std::move(info));
  }
  return replicas;
}

bool Source::WaitAcked(uint64_t session_id, uint64_t seq, Clock::time_point deadline) {
  std::shared_ptr<Session> session;
  {
    std::lock_guard lock(mutex_);
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      return false;
    }
    session = it->second;
  }
  std::unique_lock state(session->mu);
  session->cv.wait_until(state, deadline, [&] { return session->closed || session->acked_seq >= seq; });
  return session->acked_seq >= seq;
}

PromoteReply Source::SendPromote(uint64_t session_id, uint64_t final_seq, const std::array<uint8_t, 16>& history_id,
                                 uint32_t window_ms) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(window_ms) + kPromoteGrace;
  PromoteReply no_reply;
  std::shared_ptr<Session> session;
  {
    std::lock_guard lock(mutex_);
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      return no_reply;
    }
    session = it->second;
  }
  {
    std::lock_guard state(session->mu);
    if (session->closed || session->promote_pending) {
      return no_reply;
    }
    session->promote_pending = true;
    session->promote_reply.reset();
  }

  PromoteFrame frame;
  frame.final_seq = final_seq;
  frame.history_id = history_id;
  frame.window_ms = window_ms;
  const bool sent = SendFrame(session, EncodeFrame(frame));

  std::unique_lock state(session->mu);
  if (sent) {
    session->cv.wait_until(state, deadline, [&] { return session->closed || session->promote_reply.has_value(); });
  }
  session->promote_pending = false;
  if (!session->promote_reply.has_value()) {
    return no_reply;
  }
  PromoteReply reply = *session->promote_reply;
  session->promote_reply.reset();
  return reply;
}

void Source::CloseAll() {
  std::map<uint64_t, std::shared_ptr<Session>> sessions;
  {
    std::lock_guard lock(mutex_);
    sessions.swap(sessions_);
  }
  for (auto& [id, session] : sessions) {
    Close(*session);
  }
  for (auto& [id, session] : sessions) {
    if (session->sender.joinable()) {
      session->sender.join();
    }
  }
}

void Source::SetMaxLagBytes(uint64_t bytes) {
  max_lag_bytes_.store(bytes, std::memory_order_relaxed);
}

void Source::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
  }
  CloseAll();
}

void Source::ReapFinished() {
  std::vector<std::shared_ptr<Session>> finished;
  {
    std::lock_guard lock(mutex_);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      bool done = false;
      {
        std::lock_guard state(it->second->mu);
        done = it->second->finished;
      }
      if (done) {
        finished.push_back(std::move(it->second));
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& session : finished) {
    if (session->sender.joinable()) {
      session->sender.join();
    }
  }
}

void Source::Close(Session& session) {
  std::lock_guard state(session.mu);
  if (!session.closed) {
    session.closed = true;
    if (session.fd_open) {
      ::shutdown(session.fd, SHUT_RDWR);
    }
  }
  session.cv.notify_all();
}

bool Source::IsClosed(Session& session) {
  std::lock_guard state(session.mu);
  return session.closed;
}

void Source::WaitFor(Session& session, std::chrono::milliseconds duration) {
  std::unique_lock state(session.mu);
  session.cv.wait_for(state, duration, [&] { return session.closed; });
}

bool Source::SendFrame(const std::shared_ptr<Session>& session, const std::vector<uint8_t>& bytes) {
  std::lock_guard send(session->send_mu);
  {
    std::lock_guard state(session->mu);
    if (!session->fd_open) {
      return false;
    }
  }
  auto sent = SendAll(session->fd, bytes);
  if (!sent) {
    if (!IsClosed(*session)) {
      LogEnd(*session, sent.error().message());
    }
    Close(*session);
    return false;
  }
  return true;
}

void Source::LogEnd(const Session& session, const std::string& reason) {
  utils::StructuredLog()
      .Event("replication_session_closed")
      .Field("session", session.id)
      .Field("peer", session.peer_ip)
      .Field("reason", reason)
      .Warn();
}

void Source::PinFrom(Session& session, uint64_t from_seq) {
  std::lock_guard state(session.mu);
  if (!session.pinned) {
    session.pin = ctx_->wal->Pin(from_seq);
    session.pinned = true;
  } else {
    ctx_->wal->AdvancePin(session.pin, from_seq);
  }
  session.pinned_from = from_seq;
}

bool Source::MaybeHeartbeat(const std::shared_ptr<Session>& session) {
  const auto now = Clock::now();
  if (now < session->next_heartbeat) {
    return true;
  }
  session->next_heartbeat = now + HeartbeatInterval();
  HeartbeatFrame frame;
  frame.durable_seq = ctx_->wal->DurableSequence();
  frame.send_time_us = NowMicros();
  return SendFrame(session, EncodeFrame(frame));
}

std::chrono::milliseconds Source::HeartbeatInterval() const {
  return std::chrono::milliseconds(std::max<uint32_t>(1, timeout_ms_ / 4));
}

std::chrono::milliseconds Source::UntilNextHeartbeat(const Session& session) {
  const auto until = std::chrono::duration_cast<std::chrono::milliseconds>(session.next_heartbeat - Clock::now()) +
                     std::chrono::milliseconds(1);
  return std::clamp(until, std::chrono::milliseconds(1), kWaitSlice);
}

bool Source::LagExceeded(Session& session) {
  const uint64_t limit = max_lag_bytes_.load(std::memory_order_relaxed);
  if (limit == 0) {
    return false;
  }
  storage::WriteAheadLog::PinId pin = 0;
  {
    std::lock_guard state(session.mu);
    if (!session.pinned) {
      return false;
    }
    pin = session.pin;
  }
  return ctx_->wal->PinnedBytes(pin) > limit;
}

void Source::RunSession(const std::shared_ptr<Session>& session) {
  std::string reason = Serve(session);
  Close(*session);
  if (session->receiver.joinable()) {
    session->receiver.join();
  }
  {
    std::lock_guard state(session->mu);
    if (session->pinned) {
      ctx_->wal->Unpin(session->pin);
      session->pinned = false;
    }
  }
  if (!reason.empty()) {
    LogEnd(*session, reason);
  }
  if (release_connection_) {
    release_connection_(session->fd);
  }
  {
    std::lock_guard send(session->send_mu);
    std::lock_guard state(session->mu);
    session->fd_open = false;
    ::close(session->fd);
    session->finished = true;
  }
  session->cv.notify_all();
}

std::string Source::Serve(const std::shared_ptr<Session>& session) {
  if (ctx_ == nullptr || ctx_->wal == nullptr || ctx_->config == nullptr) {
    return "replication source has no WAL";
  }
  storage::WriteAheadLog& wal = *ctx_->wal;

  // Heartbeats run from accept onward, including while the HELLO and the decision are outstanding.
  const auto hello_deadline = Clock::now() + std::chrono::milliseconds(timeout_ms_);
  session->next_heartbeat = Clock::now() + HeartbeatInterval();
  while (!WaitReadable(session->fd, std::min(session->next_heartbeat, hello_deadline))) {
    if (Clock::now() >= hello_deadline) {
      return "No HELLO from the replica within the replication timeout";
    }
    if (!MaybeHeartbeat(session)) {
      return {};
    }
  }
  auto frame = ReadFrame(session->fd, hello_deadline);
  if (!frame) {
    return frame.error().message();
  }
  if (frame->type != FrameType::kHello) {
    return "first frame is not HELLO";
  }
  const auto hello = DecodeHello(frame->payload.data(), frame->payload.size());
  const bool probe = hello && (hello->flags & kHelloFlagProbe) != 0;
  if (hello && !probe) {
    // Held from before the decision, so a CONTINUE judged on IsRetained cannot lose its records to Truncate.
    PinFrom(*session, NextAfter(hello->applied_seq));
  }

  const HandshakeView view = view_();
  ResyncLocal local;
  local.run_id = view.run_id;
  local.is_primary = view.is_primary;
  local.role_change = view.role_change;
  local.own_source = view.own_source;
  local.password = view.password;
  local.lineage = view.lineage;
  local.durable_seq = wal.DurableSequence();
  local.current_seq = wal.CurrentSequence();
  local.wal_version = static_cast<uint16_t>(storage::kWalVersion);
  local.snapshot_version = static_cast<uint16_t>(storage::snapshot_format::kCurrentVersion);
  local.dimension = view.dimension;
  local.is_retained = [&wal](uint64_t seq) { return wal.IsRetained(seq); };
  const ResyncDecision decision = DecideResync(hello, local);

  if (decision.kind == ResyncDecision::Kind::kRefuse) {
    RefuseFrame refuse;
    refuse.code = decision.refuse;
    refuse.detail = decision.detail;
    (void)SendFrame(session, EncodeFrame(refuse));
    utils::StructuredLog()
        .Event("replication_handshake_refused")
        .Field("session", session->id)
        .Field("peer", session->peer_ip)
        .Field("code", std::string(RefuseCodeName(decision.refuse)))
        .Info();
    return {};
  }

  const bool config_mismatch = hello->events_fingerprint != view.events_fingerprint;
  if (config_mismatch) {
    utils::StructuredLog()
        .Event("replication_config_mismatch")
        .Field("session", session->id)
        .Field("peer", session->peer_ip)
        .Warn();
  }

  if (probe) {
    // A probe only learns the decision: no pin, no snapshot, no wait.
    const uint64_t durable = wal.DurableSequence();
    if (decision.kind == ResyncDecision::Kind::kContinue) {
      (void)SendFrame(session, EncodeFrame(MakeContinue(view, decision.start_seq, durable)));
    } else {
      (void)SendFrame(session, EncodeFrame(ProbeFullSync(view, durable)));
    }
    return {};
  }

  {
    std::lock_guard state(session->mu);
    session->listen_port = hello->listen_port;
    session->wal_ver_min = hello->wal_ver_min;
    session->wal_ver_max = hello->wal_ver_max;
    session->snap_ver_min = hello->snap_ver_min;
    session->snap_ver_max = hello->snap_ver_max;
    session->config_mismatch = config_mismatch;
  }

  uint64_t start_seq = 0;
  if (decision.kind == ResyncDecision::Kind::kContinue) {
    start_seq = decision.start_seq;
    {
      std::lock_guard state(session->mu);
      session->acked_seq = start_seq - 1;
    }
    if (!BeginStreaming(session, start_seq, EncodeFrame(MakeContinue(view, start_seq, wal.DurableSequence())))) {
      return {};
    }
  } else {
    std::string failure = SendFullSync(session, view, &start_seq);
    if (!failure.empty() || start_seq == 0) {
      return failure;
    }
  }
  return StreamRecords(session, start_seq);
}

bool Source::BeginStreaming(const std::shared_ptr<Session>& session, uint64_t start_seq,
                            const std::vector<uint8_t>& decision) {
  // Listed before the decision leaves, so a caller that saw it can already find the session.
  {
    std::lock_guard state(session->mu);
    session->stream_start = start_seq;
    session->last_sent_seq = start_seq - 1;
    session->registered = true;
  }
  if (!SendFrame(session, decision)) {
    return false;
  }
  try {
    session->receiver = std::thread(&Source::RunReceiver, this, session);
  } catch (const std::system_error& e) {
    LogEnd(*session, std::string("failed to start the receiver thread: ") + e.what());
    return false;
  }
  return true;
}

std::string Source::SendFullSync(const std::shared_ptr<Session>& session, const HandshakeView& view,
                                 uint64_t* start_seq) {
  storage::WriteAheadLog& wal = *ctx_->wal;
  const std::string& dir = ctx_->config->snapshot.dir;
  std::optional<BaseSnapshot> base;
  bool fresh_taken = false;

  while (true) {
    if (IsClosed(*session)) {
      return {};
    }
    if (!MaybeHeartbeat(session)) {
      return {};
    }
    base = OpenNewestBase(dir);
    if (base) {
      PinFrom(*session, NextAfter(base->checkpoint));
      // A newer base may have truncated the WAL past this one between listing and pinning.
      const bool retained = static_cast<bool>(storage::WalReader::Open(wal, NextAfter(base->checkpoint)));
      if (retained && (fresh_taken || !BaseIsStale(*session))) {
        break;
      }
    }
    if (fresh_taken) {
      return "no usable recovery base after taking a fresh snapshot";
    }
    auto started = handlers::StartForkSnapshot(*ctx_, FreshSnapshotPath(dir));
    if (!started) {
      if (started.error().code() != utils::ErrorCode::kSnapshotAlreadyInProgress) {
        // The session ends as a lost link; the replica's backoff retries.
        return LinkLost("Fresh snapshot could not be started: " + started.error().message()).message();
      }
      // Another snapshot session holds admission; its result may be base enough.
      if (!WaitSnapshotIdle(session)) {
        return {};
      }
      continue;
    }
    fresh_taken = true;
    if (!WaitSnapshotIdle(session)) {
      return {};
    }
  }

  const uint64_t checkpoint = base->checkpoint;
  const auto durable_deadline = Clock::now() + std::chrono::milliseconds(timeout_ms_);
  while (wal.DurableSequence() < checkpoint) {
    if (IsClosed(*session) || !MaybeHeartbeat(session)) {
      return {};
    }
    const auto now = Clock::now();
    if (now >= durable_deadline || !wal.IsOpen()) {
      return "WAL did not become durable up to the snapshot checkpoint";
    }
    (void)wal.WaitDurable(checkpoint, std::min(durable_deadline, now + UntilNextHeartbeat(*session)));
  }

  FullSyncFrame full;
  full.header = MakeContinue(view, NextAfter(checkpoint), wal.DurableSequence());
  full.checkpoint_seq = checkpoint;
  full.snapshot_size = base->size;
  if (!BeginStreaming(session, NextAfter(checkpoint), EncodeFrame(full))) {
    return {};
  }

  std::vector<uint8_t> buffer(kStreamChunkBytes);
  uint64_t offset = 0;
  while (offset < base->size) {
    if (IsClosed(*session) || !MaybeHeartbeat(session)) {
      return {};
    }
    if (LagExceeded(*session)) {
      return "replica exceeded the max-lag budget";
    }
    const size_t want = static_cast<size_t>(std::min<uint64_t>(kStreamChunkBytes, base->size - offset));
    const ssize_t got = ::pread(base->fd.Get(), buffer.data(), want, static_cast<off_t>(offset));
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got <= 0) {
      return "failed to read snapshot " + base->path + ": " + (got == 0 ? std::string("short file") : ErrnoText(errno));
    }
    SnapshotChunkFrame chunk;
    chunk.offset = offset;
    chunk.data.assign(buffer.begin(), buffer.begin() + got);
    if (!SendFrame(session, EncodeFrame(chunk))) {
      return {};
    }
    offset += static_cast<uint64_t>(got);
  }
  SnapshotEndFrame end;
  end.total = base->size;
  if (!SendFrame(session, EncodeFrame(end))) {
    return {};
  }
  utils::StructuredLog()
      .Event("replication_snapshot_sent")
      .Field("session", session->id)
      .Field("path", base->path)
      .Field("checkpoint", checkpoint)
      .Field("bytes", base->size)
      .Info();
  *start_seq = NextAfter(checkpoint);
  return {};
}

bool Source::BaseIsStale(Session& session) {
  const uint64_t max_lag = max_lag_bytes_.load(std::memory_order_relaxed);
  const uint64_t retain = ctx_->wal->RetainBytes();
  if (max_lag == 0 && retain == 0) {
    return false;
  }
  const uint64_t threshold = max_lag != 0 ? max_lag / 2 : retain;
  storage::WriteAheadLog::PinId pin = 0;
  {
    std::lock_guard state(session.mu);
    pin = session.pin;
  }
  return ctx_->wal->PinnedBytes(pin) > threshold;
}

bool Source::WaitSnapshotIdle(const std::shared_ptr<Session>& session) {
  auto busy = [this] {
    if (ctx_->loading.load(std::memory_order_acquire) || ctx_->read_only.load(std::memory_order_acquire)) {
      return true;
    }
    if (ctx_->fork_snapshot_writer == nullptr) {
      return false;
    }
    ctx_->fork_snapshot_writer->CheckChild();
    return ctx_->fork_snapshot_writer->IsInProgress();
  };
  while (busy()) {
    if (IsClosed(*session) || !MaybeHeartbeat(session)) {
      return false;
    }
    WaitFor(*session, UntilNextHeartbeat(*session));
  }
  return !IsClosed(*session);
}

std::string Source::StreamRecords(const std::shared_ptr<Session>& session, uint64_t start_seq) {
  storage::WriteAheadLog& wal = *ctx_->wal;
  auto reader = storage::WalReader::Open(wal, start_seq);
  if (!reader) {
    return reader.error().message();
  }
  {
    std::lock_guard state(session->mu);
    session->streaming = true;
  }
  session->cv.notify_all();

  std::vector<uint8_t> raw;
  uint64_t next_seq = start_seq;
  while (!IsClosed(*session)) {
    if (!MaybeHeartbeat(session)) {
      return {};
    }
    if (LagExceeded(*session)) {
      return "replica exceeded the max-lag budget";
    }
    // Time first: the replica was caught up at least until the durable sequence was read.
    const auto now = Clock::now();
    const uint64_t durable = wal.DurableSequence();
    {
      std::lock_guard state(session->mu);
      if (session->acked_seq >= durable) {
        session->caught_up_at = now;
      }
    }
    if (next_seq <= durable) {
      uint64_t first_seq = 0;
      auto count = reader->ReadBatch(durable, kStreamChunkBytes, &raw, &first_seq);
      if (!count) {
        return count.error().message();
      }
      if (*count > 0) {
        RecordsFrame records;
        records.first_seq = first_seq;
        records.count = *count;
        records.raw = std::move(raw);
        if (!SendFrame(session, EncodeFrame(records))) {
          return {};
        }
        raw = std::move(records.raw);
        next_seq = first_seq + *count;
        {
          std::lock_guard state(session->mu);
          session->last_sent_seq = next_seq - 1;
        }
        continue;
      }
    }
    if (next_seq > durable && wal.IsOpen()) {
      (void)wal.WaitDurable(next_seq, Clock::now() + UntilNextHeartbeat(*session));
    } else {
      WaitFor(*session, UntilNextHeartbeat(*session));
    }
  }
  return {};
}

void Source::RunReceiver(const std::shared_ptr<Session>& session) {
  std::string reason;
  while (!IsClosed(*session)) {
    auto frame = ReadFrame(session->fd, Clock::now() + std::chrono::milliseconds(timeout_ms_));
    if (!frame) {
      reason = frame.error().message();
      break;
    }
    if (frame->type == FrameType::kAck) {
      auto ack = DecodeAck(frame->payload.data(), frame->payload.size());
      if (!ack) {
        reason = ack.error().message();
        break;
      }
      OnAck(*session, ack->applied_seq);
      continue;
    }
    if (frame->type == FrameType::kPromoted || frame->type == FrameType::kReject) {
      PromoteReply reply;
      if (frame->type == FrameType::kPromoted) {
        auto promoted = DecodePromoted(frame->payload.data(), frame->payload.size());
        if (!promoted) {
          reason = promoted.error().message();
          break;
        }
        reply.outcome = PromoteReply::kPromoted;
        reply.new_history_id = promoted->new_history_id;
        reply.first_seq = promoted->first_seq;
      } else {
        auto reject = DecodeReject(frame->payload.data(), frame->payload.size());
        if (!reject) {
          reason = reject.error().message();
          break;
        }
        reply.outcome = PromoteReply::kRejected;
        reply.reject_code = static_cast<uint8_t>(reject->code);
      }
      std::lock_guard state(session->mu);
      if (!session->promote_pending || session->promote_reply.has_value()) {
        reason = "promotion answer without a PROMOTE";
        break;
      }
      session->promote_reply = reply;
      session->cv.notify_all();
      continue;
    }
    reason = "unexpected frame type " + std::to_string(static_cast<int>(frame->type));
    break;
  }
  if (!IsClosed(*session)) {
    LogEnd(*session, reason);
  }
  Close(*session);
}

void Source::OnAck(Session& session, uint64_t applied_seq) {
  std::lock_guard state(session.mu);
  // A replica still loading a full sync reports its old position, which may lie beyond anything sent.
  if (applied_seq > session.last_sent_seq || applied_seq <= session.acked_seq) {
    return;
  }
  session.acked_seq = applied_seq;
  const auto now = Clock::now();
  if (applied_seq >= ctx_->wal->DurableSequence()) {
    session.caught_up_at = now;
  }
  const uint64_t pin_from = std::max(session.stream_start, NextAfter(applied_seq));
  if (session.pinned && pin_from > session.pinned_from) {
    ctx_->wal->AdvancePin(session.pin, pin_from);
    session.pinned_from = pin_from;
  }
  session.cv.notify_all();
}

}  // namespace nvecd::server::replication
