/**
 * @file request_dispatcher.h
 * @brief Request dispatcher for routing commands to handlers
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "events/item_state.h"
#include "server/command_parser.h"
#include "server/query_execution.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "server/write_admission.h"
#include "server/write_execution.h"
#include "similarity/similarity_result.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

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
   * @param error Refusal sent as the error line
   * @return ERROR response
   */
  std::string Refuse(const std::string& request, const utils::Error& error);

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
   * The exceptions are the records IsIntendedReplayGap() classifies: one that
   * validation added after it was logged now rejects. Skipping only those keeps
   * such a server startable. Every skip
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

  // Auth handler
  utils::Expected<std::string, utils::Error> HandleAuth(const Command& cmd, ConnectionContext& conn_ctx) const;

  // Format response helpers
  static std::string FormatSimResults(const std::vector<std::pair<std::string, float>>& results);

  HandlerContext& ctx_;
};

}  // namespace nvecd::server
