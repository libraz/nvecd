/**
 * @file request_dispatcher.h
 * @brief Request dispatcher for routing commands to handlers
 *
 * Reference: ../mygram-db/src/server/request_dispatcher.h
 * Reusability: 85% (similar pattern, different command types)
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "events/item_state.h"
#include "server/command_parser.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "server/write_admission.h"
#include "similarity/similarity_result.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

/**
 * @brief Result of a successfully applied write command
 */
struct WriteOutcome {
  CommandType type = CommandType::kUnknown;

  /// VECSET only: dimension of the stored vector.
  size_t dimension = 0;
};

/**
 * @brief Apply a write command to the live stores
 *
 * The single entry point for every mutation, whatever surface it arrived on.
 * Input validation, the WAL append, the store mutation, the ANN notification,
 * the cache-generation bump and cache invalidation happen here and nowhere
 * else, so the side-effect set of a write cannot depend on whether it came in
 * over TCP or HTTP. Callers do parsing and serialisation only.
 *
 * The command-type switch has no default label: adding a write command that is
 * not classified here is reported by the compiler instead of silently
 * returning "unknown command" at run time.
 *
 * WAL ordering: the mutation and its WAL append are serialised against other
 * writers through HandlerContext::write_serialization_gate, which is acquired
 * here before ApplyWriteLocked runs with WriteOrigin::kClient. Admission
 * (EvaluateWriteAdmission, the loading flag and store access through
 * HandlerContext::snapshot_coordinator) stays with the caller, because a
 * rejected write must be reported in that surface's own wire form.
 *
 * @param ctx Handler context owning the stores, WAL and cache
 * @param cmd Parsed command; must be a write command
 * @return Outcome of the write, or the error the client must be told about
 */
utils::Expected<WriteOutcome, utils::Error> ApplyWrite(HandlerContext& ctx, const Command& cmd);

/**
 * @brief Apply a write command with the write serialization gate already held
 *
 * Only WriteOrigin::kClient appends to the WAL. kReplicated and kStartupReplay
 * apply a record that is already in this node's WAL and behave identically; an
 * EVENT from either is applied through ReplayEventRecordLocked, whose time
 * window is seeded rather than judged.
 *
 * @param ctx Handler context owning the stores, WAL and cache
 * @param cmd Parsed command; must be a write command
 * @param origin Where the write comes from
 * @return Outcome of the write, or the error the caller must be told about
 */
utils::Expected<WriteOutcome, utils::Error> ApplyWriteLocked(HandlerContext& ctx, const Command& cmd,
                                                             WriteOrigin origin);

/**
 * @brief Apply a logged EVENT record with the write serialization gate already held
 *
 * The live run already made the dedup decision when it logged the record, so
 * the time window is seeded rather than judged. Never appends to the WAL.
 *
 * @param ctx Handler context owning the event store and index
 * @param cmd Decoded EVENT command
 * @param origin kReplicated or kStartupReplay
 */
utils::Expected<void, utils::Error> ReplayEventRecordLocked(HandlerContext& ctx, const Command& cmd,
                                                            WriteOrigin origin);

/**
 * @brief Apply a co-occurrence maintenance record with the write serialization gate already held
 *
 * Applies the decay, then the prune the record asks for. Only
 * WriteOrigin::kClient appends the record to the WAL first; a client-origin
 * record never asks for a prune, which the live record format cannot carry.
 *
 * @param ctx Handler context owning the index and WAL
 * @param maintenance Decay and prune to apply
 * @param origin Where the maintenance comes from
 */
utils::Expected<void, utils::Error> ApplyMaintenanceLocked(HandlerContext& ctx, const MaintenanceRecord& maintenance,
                                                           WriteOrigin origin);

/**
 * @brief Result of a SIM, SIMV, REC or TOP search, before surface formatting
 */
struct SearchOutcome {
  /// Results that passed min_score, in rank order.
  std::vector<std::pair<std::string, float>> results;

  /// Results before min_score was applied (the candidate count DEBUG reports).
  size_t candidate_count = 0;

  /// Engine search plus post-filter time; 0 when served from the cache.
  double elapsed_ms = 0.0;

  /// Per-row score breakdown aligned 1:1 with results; empty unless explain was requested.
  std::vector<similarity::ScoreBreakdown> explain;
};

/**
 * @brief Run a SIM, SIMV, REC or TOP command through the cache and the engine
 *
 * The single search path for both surfaces, so the cache key, the cache
 * admission check and the stored query cost cannot differ by surface. REC and
 * TOP never use the cache; SIM and SIMV skip it when the query excludes ids or
 * asks for an explanation. The caller has already parsed the filter into
 * Command::filter and keeps the snapshot admission, exactly as for ApplyWrite.
 *
 * @param ctx Handler context owning the engine and cache
 * @param cmd Parsed SIM, SIMV, REC or TOP command
 * @return The search outcome, or the error the client must be told about
 */
utils::Expected<SearchOutcome, utils::Error> ExecuteSearch(HandlerContext& ctx, const Command& cmd);

/**
 * @brief Item states a context holds, oldest change first (CTXGET on both surfaces)
 *
 * A copy taken under the store's shared lock: context recency is not touched,
 * the cache is not consulted and nothing reaches the WAL. Score-0 states are
 * included; an unknown context yields an empty list. The caller has already
 * validated the context id and holds the snapshot admission, as for
 * ExecuteSearch.
 *
 * @param ctx Handler context owning the event store
 * @param context_id Context to read
 * @return The states, or the error the client must be told about
 */
utils::Expected<std::vector<events::ItemState>, utils::Error> ReadContextStates(HandlerContext& ctx,
                                                                                const std::string& context_id);

/**
 * @brief Why a replicated record was not applied, and whether the WAL already holds it
 *
 * kBeforeAppend: nothing was written and the WAL did not advance. kAfterAppend:
 * the record is in the WAL but its apply failed, so the WAL and the stores now
 * disagree and the node must resynchronize from a snapshot.
 */
struct ReplicatedApplyError {
  enum class Stage : uint8_t { kBeforeAppend, kAfterAppend } stage;
  utils::Error error;
};

/**
 * @brief Request dispatcher
 *
 * This class parses commands and routes them to appropriate handlers.
 * It contains pure application logic with no network dependencies.
 *
 * Key responsibilities:
 * - Parse incoming request strings using CommandParser
 * - Validate commands (check server state, etc.)
 * - Route to appropriate handler logic
 * - Format responses
 * - Handle errors gracefully
 *
 * Design principles:
 * - Pure logic, no threading or I/O
 * - Easy to unit test
 * - Clear separation from network layer
 * - Uses Expected<T, Error> for type-safe error handling
 */
class RequestDispatcher {
 public:
  /**
   * @brief Construct a RequestDispatcher
   * @param handler_ctx Handler context (contains core components)
   */
  explicit RequestDispatcher(HandlerContext& handler_ctx);

  // Disable copy and move
  RequestDispatcher(const RequestDispatcher&) = delete;
  RequestDispatcher& operator=(const RequestDispatcher&) = delete;
  RequestDispatcher(RequestDispatcher&&) = delete;
  RequestDispatcher& operator=(RequestDispatcher&&) = delete;

  ~RequestDispatcher() = default;

  /**
   * @brief Dispatch a request to appropriate handler
   * @param request Single-line request string
   * @param conn_ctx Connection context
   * @return Response string
   */
  std::string Dispatch(const std::string& request, ConnectionContext& conn_ctx);

  /**
   * @brief Answer a request the server refuses before dispatch (rate limit)
   *
   * The request is accounted as one failed command under the group its verb
   * names, exactly as a dispatched failure would be.
   *
   * @param request Request line as received
   * @param message Error text sent in the ERROR reply
   * @return ERROR response
   */
  std::string Refuse(const std::string& request, const std::string& message);

  /**
   * @brief Re-apply a single WAL record during crash recovery
   *
   * Decodes @p record into a Command and applies it through ApplyWriteLocked,
   * under the write serialization gate, so the in-memory state is
   * reconstructed by the same code path live traffic uses. The
   * WriteOrigin::kStartupReplay origin never re-appends to the WAL. An EVENT
   * record is applied through EventStore::ReplayEvent instead, because the
   * live run already made its dedup decision. A co-occurrence maintenance
   * record goes through ApplyMaintenanceLocked.
   *
   * Recovery is fail-closed. A decode failure, a CRC mismatch, a torn record
   * or any apply error other than the cases below is corruption: it is
   * returned as an error and aborts replay rather than being skipped, because
   * continuing past it would substitute silent state divergence for a visible
   * startup failure.
   *
   * The exceptions are the records IsIntendedReplayGap() classifies: one whose
   * subject this configuration cannot restore (a kVectorNotFound on a replayed
   * VECDEL or METASET, which a log written under `wal.include_vectors: false`
   * necessarily produces), and one that validation added after it was logged
   * now rejects. Skipping only those keeps such a server startable. Every skip
   * is logged with a running total, which INFO also reports.
   *
   * @param record WAL record produced by WriteAheadLog::Replay
   * @return Empty on success or on an intended gap; an error on corruption
   */
  utils::Expected<void, utils::Error> ReplayRecord(const storage::WalRecord& record);

  /**
   * @brief Apply one record received from the primary
   *
   * Takes store write access (waiting out a lock-mode snapshot or a load),
   * then the write serialization gate, decodes the record, appends it to this
   * node's WAL under the primary's sequence, and applies it with
   * WriteOrigin::kReplicated.
   *
   * A record admission refuses (the node is no longer a replica, or writes
   * are already fail-stopped) returns kBeforeAppend and changes nothing. A
   * decode failure, a sequence gap or a failed append latches
   * durability_failed and returns kBeforeAppend. An apply failure after the
   * append that IsIntendedReplayGap() classifies is skipped, counted in
   * replication_records_skipped and returned as success; any other latches
   * durability_failed and returns kAfterAppend.
   *
   * @param record A WAL record as the primary wrote it
   */
  utils::Expected<void, ReplicatedApplyError> ApplyReplicated(const storage::WalRecord& record);

 private:
  /**
   * @brief Run a write command through ApplyWrite and render its TCP response
   *
   * Keeps the dispatcher free of write semantics: everything that mutates
   * state lives behind ApplyWrite.
   */
  utils::Expected<std::string, utils::Error> HandleWrite(const Command& cmd) const;

  /**
   * @brief Run a search command through ExecuteSearch and render its TCP response
   */
  utils::Expected<std::string, utils::Error> HandleSearch(const Command& cmd, ConnectionContext& conn_ctx) const;

  /**
   * @brief Run CTXGET through ReadContextStates and render its END-terminated TCP response
   */
  utils::Expected<std::string, utils::Error> HandleCtxget(const Command& cmd) const;

  // Handler methods
  utils::Expected<std::string, utils::Error> HandleInfo(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleConfigHelp(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleConfigShow(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleConfigVerify(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleDumpSave(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleDumpLoad(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleDumpVerify(const Command& cmd) const;
  utils::Expected<std::string, utils::Error> HandleDumpInfo(const Command& cmd) const;
  utils::Expected<std::string, utils::Error> HandleDumpStatus();
  static utils::Expected<std::string, utils::Error> HandleDebugOn(ConnectionContext& conn_ctx);
  static utils::Expected<std::string, utils::Error> HandleDebugOff(ConnectionContext& conn_ctx);

  // Auth handler
  utils::Expected<std::string, utils::Error> HandleAuth(const Command& cmd, ConnectionContext& conn_ctx) const;

  // Variable command handlers
  utils::Expected<std::string, utils::Error> HandleSet(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleGet(const Command& cmd);
  utils::Expected<std::string, utils::Error> HandleShowVariables(const Command& cmd);

  // Format response helpers
  static std::string FormatOK(const std::string& msg = "");
  static std::string FormatError(const std::string& msg);
  static std::string FormatSimResults(const std::vector<std::pair<std::string, float>>& results, int count);

  HandlerContext& ctx_;
};

}  // namespace nvecd::server
