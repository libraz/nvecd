/**
 * @file write_admission.h
 * @brief The one admission decision for writes and dumps, on every surface and origin
 *
 * TCP, HTTP and the replication apply path ask EvaluateWriteAdmission whether
 * a write may proceed, so a refusal and its wire form cannot differ by surface.
 * The decision is a pure function of the command class, the origin and a
 * snapshot of the server's admission flags. The loading gate and role-changing
 * commands are decided elsewhere.
 */

#pragma once

#include <string>

#include "server/command_parser.h"
#include "server/command_types.h"
#include "server/server_types.h"

namespace nvecd::server {

/// What a command does to the dataset, as far as admission is concerned.
enum class CommandClass : uint8_t {
  kGrowthWrite,  ///< EVENT ADD/SET, VECSET, METASET
  kDeleteWrite,  ///< EVENT DEL, VECDEL, ITEMDEL, CTXDEL
  kRead,         ///< Everything else; never refused here
  kDumpLoad,
  kDumpSave,
};

/// Where a write comes from.
enum class WriteOrigin : uint8_t {
  kClient,        ///< A client request; the only origin that appends to the WAL
  kReplicated,    ///< A record received from the primary, already in this node's WAL
  kStartupReplay  ///< A record replayed from this node's WAL during recovery
};

/// The admission flags read at one instant.
struct WriteAdmissionState {
  bool durability_failed = false;
  bool lock_snapshot = false;
  bool replica = false;
  bool role_change = false;
  bool memory_limited = false;
};

/// Outcome of an admission decision.
struct WriteAdmission {
  bool admitted = true;
  /// Refusal text sent to a client; empty for a refused replicated record.
  std::string message;
  /// HTTP status of a client refusal.
  int http_status = 0;
  /// HTTP refusal carries `Retry-After: 1`.
  bool retry_after = false;
  /// Connection closes once the refusal is flushed (TCP, and HTTP keep-alive).
  bool close_connection = false;
  /// The replication link must stop instead of applying the record.
  bool stop_link = false;
};

/// True for the command classes that change a store.
bool ChangesStore(CommandClass command);

/// Read the admission flags of @p ctx.
WriteAdmissionState ReadAdmissionState(const HandlerContext& ctx);

/**
 * @brief Decide whether a command may run
 *
 * Rules are evaluated top to bottom and the first match decides:
 * startup replay is always admitted; a replicated record is refused (and the
 * link stopped) when this node is not a replica or durability has failed;
 * client reads are admitted; a client write or DUMP LOAD is refused after a
 * durability failure; a client write or dump is refused during a role change;
 * a client write on a replica is refused and the connection closed; DUMP LOAD
 * on a replica is refused; a client write is refused during a lock-mode
 * snapshot; a growing client write is refused at the memory limit.
 */
WriteAdmission EvaluateWriteAdmission(CommandClass command, WriteOrigin origin, const WriteAdmissionState& state);

/// Class of a command type. EVENT is a growth write unless @p event_type is DEL.
CommandClass CommandClassOf(CommandType type, events::EventType event_type);

/// Class of a parsed command.
CommandClass CommandClassOf(const Command& cmd);

}  // namespace nvecd::server
