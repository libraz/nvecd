/**
 * @file replica_link.h
 * @brief A replica's connection to its primary: handshake, full sync and record apply
 *
 * One link follows one primary. Its receive thread reads frames and answers
 * PROMOTE; a separate apply thread feeds RECORDS through
 * RequestDispatcher::ApplyReplicated, and an ACK of the applied position goes
 * out every timeout_ms / 4 whether or not the apply thread is moving. A lost
 * connection is retried with a backoff doubling from 1 s to 30 s. The link
 * stops for good on a durability failure, on a record admission refuses (the
 * node stopped being a replica) and after it answers PROMOTED.
 *
 * All persistent state goes through LinkCallbacks; the link never opens the
 * state file itself.
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "server/replication/protocol.h"
#include "server/replication/source.h"
#include "server/replication/state_file.h"
#include "server/snapshot_coordinator.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {
struct HandlerContext;
}  // namespace nvecd::server

namespace nvecd::server::replication {

/// What the link needs from the replication manager; tests pass fakes.
struct LinkCallbacks {
  /// Current persistent state.
  std::function<ReplicationState()> state;
  /// Apply a change to the persistent state and persist it before returning.
  std::function<utils::Expected<void, utils::Error>(const std::function<void(ReplicationState&)>&)> update_state;
  /// Handle a PROMOTE frame; @p session_alive tells whether this session is still open and inside the window.
  std::function<PromoteReply(uint64_t final_seq, const Id128& history_id, uint32_t window_ms,
                             const std::function<bool()>& session_alive)>
      on_promote;
  /// HELLO fields the node owns: run id, fingerprint, dimension, listen port, password and version ranges.
  std::function<HelloFields()> hello;
  /// The single load-session slot, owned by the manager.
  std::function<std::optional<SnapshotCoordinator::Load>&()> load_slot;
};

/// LinkStatus::state values.
constexpr const char* kLinkStateNone = "none";
constexpr const char* kLinkStateConnecting = "connecting";
constexpr const char* kLinkStateSyncing = "syncing";
constexpr const char* kLinkStateStreaming = "streaming";
constexpr const char* kLinkStateDisconnected = "disconnected";
constexpr const char* kLinkStateFailedDurability = "failed:durability";
constexpr const char* kLinkStateFailedSnapshotVerify = "failed:snapshot-verify";
constexpr const char* kLinkStateFailedSnapshotLoad = "failed:snapshot-load";
/// Followed by the RefuseCodeName() of the refusal.
constexpr const char* kLinkStateRefusedPrefix = "refused:";

/// Link state as INFO and REPLICATION STATUS report it.
struct LinkStatus {
  std::string state;  ///< none, connecting, syncing, streaming, disconnected, refused:<code>, failed:<reason>
  uint64_t applied_seq = 0;
  uint64_t lag_records = 0;
  uint64_t lag_ms = 0;
  uint64_t full_syncs = 0;       ///< Snapshots this link received and loaded
  bool config_mismatch = false;  ///< The primary's events fingerprint differs from this node's
};

/// Answer to a probe HELLO.
struct ProbeResult {
  enum Kind { kContinue, kFullSync, kRefused, kCannotConnect } kind = kCannotConnect;
  uint8_t refuse_code = 0;  ///< kRefused only
  std::string detail;       ///< kRefused: the refusal detail; kCannotConnect: the reason
};

class ReplicaLink {
 public:
  /**
   * @param ctx Handler context the records are applied to
   * @param callbacks Manager-side state, promotion and load-slot access
   * @param timeout_ms Silence after which the connection is dropped; ACKs go out every timeout_ms / 4
   */
  ReplicaLink(HandlerContext* ctx, LinkCallbacks callbacks, uint32_t timeout_ms);
  ~ReplicaLink();

  ReplicaLink(const ReplicaLink&) = delete;
  ReplicaLink& operator=(const ReplicaLink&) = delete;
  ReplicaLink(ReplicaLink&&) = delete;
  ReplicaLink& operator=(ReplicaLink&&) = delete;

  /// Start following @p host:@p port; DISCARD is read from state().discard_pending at each connect.
  void Start(const std::string& host, uint16_t port);

  /// Close the connection and join every thread. Idempotent; never call it from a callback.
  void Stop();

  LinkStatus Status() const;

  /**
   * @brief Ask a primary how it would answer, without following it
   *
   * Sends @p hello with the probe flag and waits for the decision frame,
   * connect and reply together bounded by @p timeout_ms. HEARTBEATs before
   * the decision are skipped; a FULLSYNC answer is not followed by a snapshot.
   */
  static ProbeResult Probe(const std::string& host, uint16_t port, const HelloFields& hello, uint32_t timeout_ms);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nvecd::server::replication
