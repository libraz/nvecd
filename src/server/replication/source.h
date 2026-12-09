/**
 * @file source.h
 * @brief Primary side of replication: one session per connected replica
 *
 * The replication acceptor hands each connection to Source::Accept. A session
 * reads the replica's HELLO, answers it through DecideResync and then, on
 * CONTINUE or FULLSYNC, streams: the recovery-base snapshot (full sync only),
 * then every WAL record from the start sequence onward, never past the fsynced
 * sequence. A HEARTBEAT goes out every timeout_ms / 4 from accept onward, so
 * it can precede the decision while a full sync waits for a snapshot. A probe
 * HELLO gets the decision without a pin or a snapshot, and is then closed.
 *
 * Each session runs a sender thread (handshake, snapshot, records, heartbeats)
 * and a receiver thread (ACK, PROMOTED, REJECT). Either side going silent for
 * timeout_ms ends the session. A session holds a WAL pin at the first record
 * its replica still needs and is detached once the pinned WAL exceeds the
 * max-lag budget. Ending a session removes its pin and returns its connection
 * slot through release_connection, exactly once, before the descriptor closes.
 *
 * Lock order: Source mutex, then a session's send mutex, then its state mutex.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "server/refusal_log.h"
#include "server/replication/state_file.h"
#include "utils/log_words.h"

namespace nvecd::server {
struct HandlerContext;
}  // namespace nvecd::server

namespace nvecd::server::replication {

/// What the handshake needs to know about this node, rebuilt by the manager for every HELLO.
struct HandshakeView {
  bool is_primary = false;
  bool role_change = false;
  Id128 run_id{};
  std::vector<LineageEntry> lineage;
  uint64_t events_fingerprint = 0;
  uint32_t dimension = 0;
  std::string password;    ///< replication.password; empty = no check
  std::string own_source;  ///< `host:port` this node follows, sent with not_primary
};

/// One connected replica that passed the handshake.
struct ReplicaInfo {
  uint64_t session_id = 0;
  std::string peer_ip;
  uint16_t listen_port = 0;  ///< From the replica's HELLO; 0 = no listener
  uint64_t acked_seq = 0;    ///< Latest applied sequence the replica acknowledged
  /// 0 while acked_seq is at the durable sequence; else ms since the replica was last caught up (or connected)
  uint64_t lag_ms = 0;
  bool config_mismatch = false;  ///< The replica's events fingerprint differs from this node's
  bool streaming = false;        ///< Snapshot transfer (if any) is done and records are flowing
};

/// Answer to a PROMOTE frame.
struct PromoteReply {
  enum Outcome { kPromoted, kRejected, kNoReply } outcome = kNoReply;
  uint8_t reject_code = 0;  ///< kRejected only
  Id128 new_history_id{};
  uint64_t first_seq = 0;
};

/**
 * @brief Replication sender: owns every replica session of this node
 *
 * Thread-safe. Stop() (also run by the destructor) closes every session and
 * joins every thread; after it Accept() refuses.
 */
class Source {
 public:
  /**
   * @param ctx Server state; ctx->wal and ctx->config must be set before the first Accept(). The max-lag
   *            budget starts at 0 (unlimited) until SetMaxLagBytes; with no budget, a base is stale past the
   *            WAL's RetainBytes()
   * @param view Called once per HELLO
   * @param timeout_ms Silence after which a session is dropped; heartbeats go out every timeout_ms / 4
   * @param release_connection Called once per accepted descriptor when its session ends, before it is closed
   */
  Source(HandlerContext* ctx, std::function<HandshakeView()> view, uint32_t timeout_ms,
         std::function<void(int fd)> release_connection);
  ~Source();

  Source(const Source&) = delete;
  Source& operator=(const Source&) = delete;
  Source(Source&&) = delete;
  Source& operator=(Source&&) = delete;

  /**
   * @brief Take over a connection accepted on the replication port
   * @return true when the session owns @p fd; false (after Stop()) leaves it with the caller
   */
  bool Accept(int fd, const std::string& peer_ip);

  /// Sessions past the handshake that are still open.
  std::vector<ReplicaInfo> Replicas() const;

  /**
   * @brief Wait until the replica of @p session_id acknowledges @p seq
   * @return false at the deadline, or once the session is gone
   */
  bool WaitAcked(uint64_t session_id, uint64_t seq, std::chrono::steady_clock::time_point deadline);

  /**
   * @brief Ask the replica of @p session_id to become primary
   *
   * Waits up to window_ms + 1000 ms for PROMOTED or REJECT. A session that is
   * unknown, fails to send or closes before answering yields kNoReply.
   */
  PromoteReply SendPromote(uint64_t session_id, uint64_t final_seq, const Id128& history_id, uint32_t window_ms);

  /// Close every open session, removing its pin and releasing its connection, before returning.
  void CloseAll();

  /// WAL bytes a session may pin before it is detached; 0 = unlimited.
  void SetMaxLagBytes(uint64_t bytes);

  /// Snapshots sent through to SNAPSHOT_END since construction.
  uint64_t FullSyncsServed() const { return full_syncs_served_.load(std::memory_order_relaxed); }

  /// Close every session and refuse later connections.
  void Stop();

 private:
  struct Session;

  /// Why a session closed, for `replication_session_closed`; empty when there is no fault worth logging.
  struct CloseCause {
    std::optional<utils::LogReason> reason;
    std::string error;
    std::optional<int64_t> frame_type;
    std::string filepath;
    bool Empty() const { return !reason.has_value() && error.empty(); }
    /// A close named by @p why, with the error text behind it if any.
    static CloseCause Because(utils::LogReason why, std::string text = {}) {
      CloseCause cause;
      cause.reason = why;
      cause.error = std::move(text);
      return cause;
    }
    /// A close carried by error text alone.
    static CloseCause Failed(std::string text) {
      CloseCause cause;
      cause.error = std::move(text);
      return cause;
    }
  };

  /// Sender thread body: Serve(), then teardown (unpin, release, close).
  void RunSession(const std::shared_ptr<Session>& session);
  /// Handshake, then the full sync if any, then records until the session closes.
  CloseCause Serve(const std::shared_ptr<Session>& session);
  /// Choose and send the base snapshot; sets @p start_seq to the first record to stream.
  CloseCause SendFullSync(const std::shared_ptr<Session>& session, const HandshakeView& view, uint64_t* start_seq);
  /// Records and heartbeats from @p start_seq until the session closes.
  CloseCause StreamRecords(const std::shared_ptr<Session>& session, uint64_t start_seq);
  /// List the session in Replicas(), send the CONTINUE / FULLSYNC @p decision and start the receiver thread.
  bool BeginStreaming(const std::shared_ptr<Session>& session, uint64_t start_seq,
                      const std::vector<uint8_t>& decision);
  /// Receiver thread body: ACK / PROMOTED / REJECT until the session closes.
  void RunReceiver(const std::shared_ptr<Session>& session);
  void OnAck(Session& session, uint64_t applied_seq);
  /// Wait, heartbeating, until no snapshot session or fork child is running.
  bool WaitSnapshotIdle(const std::shared_ptr<Session>& session);
  /// Whether the WAL after the pinned base checkpoint is too large to send instead of a fresh snapshot.
  bool BaseIsStale(Session& session);
  bool LagExceeded(Session& session);
  void PinFrom(Session& session, uint64_t from_seq);
  /// Send a HEARTBEAT if one is due.
  bool MaybeHeartbeat(const std::shared_ptr<Session>& session);
  /// False once the session is closed or a due HEARTBEAT failed to send.
  bool KeepAlive(const std::shared_ptr<Session>& session);
  std::chrono::milliseconds HeartbeatInterval() const;
  /// Write one encoded frame; a failure closes the session.
  bool SendFrame(const std::shared_ptr<Session>& session, const std::vector<uint8_t>& bytes);
  /// Join and drop sessions whose sender thread has finished.
  void ReapFinished();
  /// Session @p session_id, or nullptr once it has been dropped.
  std::shared_ptr<Session> FindSession(uint64_t session_id) const;

  static void Close(Session& session);
  static bool IsClosed(Session& session);
  /// Block until @p duration passes or the session closes.
  static void WaitFor(Session& session, std::chrono::milliseconds duration);
  /// Time to wait before the next heartbeat is due, within [1 ms, the wait slice].
  static std::chrono::milliseconds UntilNextHeartbeat(const Session& session);
  static void LogEnd(const Session& session, const CloseCause& cause);

  HandlerContext* ctx_;
  std::function<HandshakeView()> view_;
  uint32_t timeout_ms_;
  std::function<void(int fd)> release_connection_;
  std::atomic<uint64_t> max_lag_bytes_{0};
  std::atomic<uint64_t> full_syncs_served_{0};
  RefusalLog refusal_log_;

  mutable std::mutex mutex_;
  std::map<uint64_t, std::shared_ptr<Session>> sessions_;  ///< Guarded by mutex_
  uint64_t next_session_id_ = 1;                           ///< Guarded by mutex_
  bool stopped_ = false;                                   ///< Guarded by mutex_
};

}  // namespace nvecd::server::replication
