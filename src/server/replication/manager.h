/**
 * @file manager.h
 * @brief Replication manager: the node's role, its state file, its source and its link
 *
 * The manager is the only writer of the replication state file and the only
 * holder of the load-session slot a replica keeps while it has no usable data.
 * Every role change (FOLLOW, PROMOTE, HANDOVER and a PROMOTE frame from the
 * primary) runs under one role mutex; a second one arriving meanwhile is
 * refused rather than queued. All refusal texts are worded here and passed
 * through unchanged by the command handlers.
 *
 * Start-up runs in two steps around crash recovery: Open() reads the state
 * file before the stores are loaded, so the server can skip recovery when a
 * full sync was interrupted, and Start() runs once the WAL is published.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "server/replication/control.h"
#include "server/replication/protocol.h"
#include "server/replication/replica_link.h"
#include "server/replication/source.h"
#include "server/replication/state_file.h"
#include "server/snapshot_coordinator.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {
struct HandlerContext;
}  // namespace nvecd::server

namespace nvecd::server::replication {

/// What the manager needs from the server besides the handler context.
struct ManagerOptions {
  bool standby = false;  ///< `--standby`: overwrite the state as a replica with no source
  /// Port this node's replication listener is bound to, sent in HELLO (0 = no listener).
  std::function<uint16_t()> listen_port;
  /// Turns decay ticks off on a replica and during a role change, and back on for a primary.
  std::function<void(bool)> set_decay_enabled;
  /// Returns an accepted replication descriptor's connection slot when its session ends.
  std::function<void(int fd)> release_connection;
  std::string node_version;  ///< Sent in HELLO
};

class Manager : public Control {
 public:
  /**
   * @brief Read (or, with standby, overwrite) the state file before recovery
   *
   * Without a state file the role comes from replication.initial_role; a
   * primary starts the root history at sequence 1. Requires ctx->config.
   */
  static utils::Expected<std::unique_ptr<Manager>, utils::Error> Open(HandlerContext* ctx, ManagerOptions options);

  ~Manager() override;

  Manager(const Manager&) = delete;
  Manager& operator=(const Manager&) = delete;
  Manager(Manager&&) = delete;
  Manager& operator=(Manager&&) = delete;

  /// True when a full sync was interrupted: recovery must be skipped and the data discarded.
  bool SyncPending() const;

  /**
   * @brief Take the node into its persisted role; ctx->wal must be published
   *
   * With sync_pending, removes every checkpoint sidecar and resets the WAL to
   * 0. A replica takes the load session while it has no history or a pending
   * sync, and starts following its source when it has one.
   */
  utils::Expected<void, utils::Error> Start();

  /// Stop the link and every source session and release the load session. Idempotent.
  void Stop();

  /// Hand an accepted replication connection to the source; false leaves @p fd with the caller.
  bool AcceptReplica(int fd, const std::string& peer_ip);

  /// Runtime value of replication.max_lag_mb, in bytes.
  void SetMaxLagBytes(uint64_t bytes);

  ReplicationStatus GetStatus() const override;
  ControlResult Follow(const std::string& host, uint16_t port, bool discard) override;
  ControlResult Promote(bool force) override;
  ControlResult Handover(const std::string& host, uint16_t port, uint32_t timeout_ms) override;
  utils::Expected<void, utils::Error> OnDatasetReplaced() override;

 private:
  Manager(HandlerContext* ctx, ManagerOptions options, StateStore store);

  /// Refusal of a role change in the node's current state, or nullopt when it may run.
  std::optional<std::string> RoleChangeBlocker() const;
  /// Clear role_change and, on a primary, turn decay back on.
  void EndRoleChange();
  /// Take role_mutex_ into @p role without waiting; the refusal when it is busy or the manager has stopped.
  std::optional<ControlResult> LockRole(std::unique_lock<std::timed_mutex>& role);
  /// Set role_change; when RoleChangeBlocker() refuses, end the change again and return the refusal.
  std::optional<std::string> BeginRoleChange();
  void SetDecay(bool enabled);
  /// SyncNow(); a failure latches durability_failed.
  utils::Expected<uint64_t, utils::Error> SyncWalOrLatch();

  /// Persist @p mutate; a failure latches durability_failed.
  utils::Expected<void, utils::Error> Persist(const std::function<void(ReplicationState&)>& mutate);

  HelloFields BaseHello() const;
  HandshakeView View() const;
  LinkCallbacks MakeLinkCallbacks();
  PromoteReply OnPromote(uint64_t final_seq, const Id128& history_id, uint32_t window_ms,
                         const std::function<bool()>& session_alive);

  /// Start following @p host:@p port; any previous link is stopped first. Caller holds role_mutex_.
  void StartLink(const std::string& host, uint16_t port);
  /// Stop and drop the link. Caller holds role_mutex_ and is not on the link's thread.
  void StopLink();

  void BecomePrimaryLocked();

  HandlerContext* ctx_;
  ManagerOptions options_;
  StateStore store_;
  Id128 run_id_;
  uint64_t events_fingerprint_;

  /// Serializes role changes; held for the whole of FOLLOW, PROMOTE, HANDOVER and a PROMOTE frame.
  std::timed_mutex role_mutex_;

  std::unique_ptr<Source> source_;  ///< Set once by Start(), before source_ready_
  /// Publishes source_ to the acceptor and variable-listener threads.
  std::atomic<bool> source_ready_{false};
  /// Load session a replica keeps while its data is unusable; reached by the link through load_slot.
  std::optional<SnapshotCoordinator::Load> load_slot_;

  mutable std::mutex link_mutex_;         ///< Guards link_ against Status() readers
  std::unique_ptr<ReplicaLink> link_;     ///< Written under role_mutex_ and link_mutex_
  uint64_t retired_link_full_syncs_ = 0;  ///< Full syncs of links already stopped; guarded by link_mutex_
  std::atomic<bool> handover_running_{false};
  mutable std::mutex result_mutex_;
  std::string last_handover_result_;  ///< Guarded by result_mutex_
  bool stopped_ = false;              ///< Guarded by role_mutex_
};

}  // namespace nvecd::server::replication
