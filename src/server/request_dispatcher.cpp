/**
 * @file request_dispatcher.cpp
 * @brief Implementation of RequestDispatcher
 */

#include <atomic>
#include <cassert>
#include <mutex>
#include <optional>
#include <sstream>

// Include concrete types before request_dispatcher.h to resolve forward declarations
#include "cache/similarity_cache.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/error_reply.h"
#include "server/filter_parser.h"
#include "server/handlers/admin_handler.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/debug_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/handlers/variable_handler.h"
#include "server/refusal_log.h"
#include "server/refusals.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/quoted_value.h"
#include "utils/response_words.h"
#include "utils/string_utils.h"
#include "utils/structured_log.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {

namespace {

bool IsSnapshotProtectedWrite(CommandType type) {
  return ChangesStore(CommandClassOf(type, events::EventType::ADD));
}

bool IsSnapshotProtectedCommand(CommandType type) {
  return IsSnapshotProtectedWrite(type) || IsSearchCommand(type) || type == CommandType::kCtxget;
}

/// Types the pairs of a legacy METASET record that carries them as text, with
/// the grammar it was written under: no quoting, empty pairs skipped, last value wins.
utils::Expected<void, utils::Error> ResolveLegacyMetaset(Command& cmd) {
  if (cmd.type != CommandType::kMetaset || cmd.metadata.has_value()) {
    return {};
  }
  auto metadata = ParseMetadataPairs(cmd.filter_expr, utils::QuoteRule::kLiteral);
  if (!metadata) {
    return utils::MakeUnexpected(metadata.error());
  }
  cmd.metadata = std::move(*metadata);
  return {};
}

/// Counts and logs a record skipped as an intended replay gap, so the gap is
/// visible in the log and in the INFO total; the line carries that total under its INFO key @p total_key.
void ReportSkippedRecord(utils::LogEvent event, utils::LogField total_key, std::atomic<uint64_t>& skipped_counter,
                         const storage::WalRecord& record, const Command& cmd, const utils::Error& error) {
  const uint64_t skipped_total = skipped_counter.fetch_add(1) + 1;
  utils::StructuredLog log;
  log.Event(event)
      .Field(utils::kLogFieldSequence, static_cast<int64_t>(record.sequence))
      .Field(utils::kLogFieldCommand, CommandTypeToString(cmd.type));
  if (!cmd.id.empty()) {
    log.Field(utils::kLogFieldItemId, cmd.id);
  }
  if (!cmd.ctx.empty()) {
    log.Field(utils::kLogFieldContextId, cmd.ctx);
  }
  log.Field(total_key, skipped_total).Field(utils::kLogFieldError, error.message()).Warn();
}

/// @p refusal, a NOAUTH or WRONGPASS answer to @p conn_ctx: counted, and logged through @p refusal_log if set.
utils::Error AuthRefusal(ServerStats& stats, RefusalLog* refusal_log, const ConnectionContext& conn_ctx,
                         utils::Error refusal) {
  stats.CountRequestRefused(&ServerStats::requests_refused_auth);
  if (refusal_log != nullptr) {
    refusal_log->RequestRejectedAuth(conn_ctx.client_ip, refusal);
  }
  return refusal;
}

}  // namespace

RequestDispatcher::RequestDispatcher(HandlerContext& handler_ctx) : ctx_(handler_ctx) {}

std::string RequestDispatcher::Dispatch(const std::string& request, ConnectionContext& conn_ctx) {
  // Parse command. Pass the configured maximum top_k so the upper bound is
  // enforced at parse time (0 = no check when no config is wired).
  const uint32_t max_top_k = ctx_.config != nullptr ? ctx_.config->similarity.max_top_k : 0;
  auto cmd = ParseCommand(request, max_top_k);
  if (!cmd) {
    // A rejected request is still a command the client sent: account it under
    // the group its verb names so the failure ratio cannot exceed one.
    CommandStatsScope::CountFailure(ctx_.stats, ClassifyRequest(request));
    utils::LogCommandParseError(request, cmd.error().message(), 0);
    return FormatErrorReply(cmd.error());
  }

  // Every exit below is accounted by this guard: total_commands on entry,
  // failed_commands on destruction unless the command succeeded.
  CommandStatsScope stats_scope(ctx_.stats, cmd->type);

  // AUTH is answered before the gate so a client can acquire the credential it
  // is about to be asked for.
  if (cmd->type == CommandType::kAuth) {
    auto auth_result = HandleAuth(*cmd, conn_ctx);
    if (!auth_result) {
      return FormatErrorReply(auth_result.error());
    }
    stats_scope.MarkSucceeded();
    return *auth_result;
  }

  // Check authorization for non-read commands
  if (!ctx_.requirepass.empty()) {
    auto privilege = GetCommandPrivilege(cmd->type);
    if (privilege != CommandPrivilege::kRead && !conn_ctx.authenticated) {
      return FormatErrorReply(AuthRefusal(ctx_.stats, ctx_.refusal_log, conn_ctx, refusal::AuthRequired()));
    }
  }

  if (IsSnapshotProtectedCommand(cmd->type) && ctx_.loading.load(std::memory_order_acquire)) {
    return FormatErrorReply(refusal::Loading());
  }

  // Lock-mode snapshots set read_only before taking their store-lock barrier.
  // Reject a write before it can enter a store mutation path so the snapshot is
  // a true point-in-time image rather than a mix of pre/post-barrier updates.
  const CommandClass command_class = CommandClassOf(*cmd);
  const auto refuse_if_not_admitted = [&]() -> std::optional<std::string> {
    const WriteAdmission admission =
        EvaluateWriteAdmission(command_class, WriteOrigin::kClient, ReadAdmissionState(ctx_));
    if (admission.admitted) {
      return std::nullopt;
    }
    if (admission.close_connection) {
      conn_ctx.close_after_reply = true;
    }
    return FormatErrorReply(admission.error);
  };
  if (auto refused = refuse_if_not_admitted()) {
    return *refused;
  }

  // Hold store access for the full store-mutation and WAL append sequence. A
  // lock-mode snapshot sets read_only first, then drains writers that already
  // passed the initial flag check; searches are drained only by DUMP LOAD.
  // Rechecking after acquisition closes the check-then-mutate race.
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (IsSnapshotProtectedCommand(cmd->type)) {
    snapshot_access = ctx_.snapshot_coordinator.AcquireStoreAccess(
        IsSnapshotProtectedWrite(cmd->type) ? StoreAccess::kWrite : StoreAccess::kSearch);
    if (ctx_.loading.load(std::memory_order_acquire)) {
      return FormatErrorReply(refusal::Loading());
    }
    if (auto refused = refuse_if_not_admitted()) {
      return *refused;
    }
  }

  // Route to appropriate handler. Command counting is owned by stats_scope, so
  // no branch here touches a counter.
  utils::Expected<std::string, utils::Error> result;

  switch (cmd->type) {
    case CommandType::kEvent:
    case CommandType::kVecset:
    case CommandType::kVecdel:
    case CommandType::kMetaset:
    case CommandType::kItemdel:
    case CommandType::kCtxdel:
      result = HandleWrite(*cmd);
      break;

    case CommandType::kSim:
    case CommandType::kSimv:
    case CommandType::kRec:
    case CommandType::kTop:
      result = HandleSearch(*cmd, conn_ctx);
      break;

    case CommandType::kCtxget:
      result = HandleCtxget(*cmd);
      break;

    case CommandType::kInfo:
      result = handlers::HandleInfo(ctx_);
      break;

    case CommandType::kConfigHelp:
      result = handlers::HandleConfigHelp(cmd->path);
      break;

    case CommandType::kConfigShow: {
      // The configuration shown is the running one, with runtime SETs applied.
      const std::optional<config::Config> running_config = handlers::RunningConfig(ctx_);
      result = handlers::HandleConfigShow(running_config.has_value() ? &*running_config : nullptr, cmd->path);
      break;
    }

    case CommandType::kConfigVerify:
      result = handlers::HandleConfigVerify(ctx_, cmd->path);
      break;

    case CommandType::kDumpSave:
      result = handlers::HandleDumpSave(ctx_, cmd->path);
      break;

    case CommandType::kDumpLoad:
      result = handlers::HandleDumpLoad(ctx_, cmd->path);
      break;

    case CommandType::kDumpVerify:
      result = handlers::HandleDumpVerify(ctx_.dump_dir, cmd->path);
      break;

    case CommandType::kDumpInfo:
      result = handlers::HandleDumpInfo(ctx_.dump_dir, cmd->path);
      break;

    case CommandType::kDumpStatus:
      result = handlers::HandleDumpStatus(ctx_);
      break;

    case CommandType::kDebugOn:
      result = handlers::HandleDebugOn(conn_ctx);
      break;

    case CommandType::kDebugOff:
      result = handlers::HandleDebugOff(conn_ctx);
      break;

    case CommandType::kSet:
      result = handlers::HandleSet(ctx_.variable_manager, cmd->variable_name, cmd->variable_value);
      break;

    case CommandType::kGet:
      result = handlers::HandleGet(ctx_.variable_manager, cmd->variable_name);
      break;

    case CommandType::kShowVariables:
      result = handlers::HandleShowVariables(ctx_.variable_manager, cmd->pattern);
      break;

    case CommandType::kCacheStats:
      result = handlers::HandleCacheStats(ctx_);
      break;

    case CommandType::kCacheClear:
      result = handlers::HandleCacheClear(ctx_);
      break;

    case CommandType::kCacheEnable:
      result = handlers::HandleCacheEnable(ctx_);
      break;

    case CommandType::kCacheDisable:
      result = handlers::HandleCacheDisable(ctx_);
      break;

    case CommandType::kReplicationStatus:
      result = handlers::HandleReplicationStatus(ctx_);
      break;

    case CommandType::kReplicationFollow:
      result = handlers::HandleReplicationFollow(ctx_, cmd->replication_host, cmd->replication_port,
                                                 cmd->replication_discard);
      break;

    case CommandType::kReplicationPromote:
      result = handlers::HandleReplicationPromote(ctx_, cmd->replication_force);
      break;

    case CommandType::kReplicationHandover:
      result = handlers::HandleReplicationHandover(ctx_, cmd->replication_host, cmd->replication_port,
                                                   cmd->replication_timeout_ms);
      break;

    case CommandType::kAuth:  // Answered above, before the gate.
    case CommandType::kUnknown:
    case CommandType::kCount:
      result = utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandUnknown, "Unknown command"));
      break;
  }

  if (!result) {
    return FormatErrorReply(result.error());
  }

  stats_scope.MarkSucceeded();
  return *result;
}

std::string RequestDispatcher::RefuseRateLimited(const std::string& request) {
  CommandStatsScope::CountRefusal(ctx_.stats, &ServerStats::requests_refused_rate_limit, ClassifyRequest(request));
  return FormatErrorReply(refusal::RateLimited());
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleWrite(const Command& cmd) const {
  auto outcome = ApplyWrite(ctx_, cmd);
  if (!outcome) {
    return utils::MakeUnexpected(outcome.error());
  }
  // The status word is written out literally rather than derived, so the
  // documented TCP vocabulary stays greppable in the source that emits it.
  // Exhaustiveness over CommandType is enforced inside ApplyWrite; anything
  // that reaches the fallback here is a write with no wire form, which is an
  // internal error rather than a silently formatted response.
  switch (outcome->type) {
    case CommandType::kEvent:
      return utils::OkLine(utils::kReplyEvent);
    case CommandType::kVecset:
      return utils::OkLine(utils::kReplyVecset);
    case CommandType::kVecdel:
      return utils::OkLine(utils::kReplyVecdel);
    case CommandType::kMetaset:
      return utils::OkLine(utils::kReplyMetaset);
    case CommandType::kItemdel:
      return utils::OkLine(utils::kReplyItemdel);
    case CommandType::kCtxdel:
      return utils::OkLine(utils::kReplyCtxdel);
    default:
      break;
  }
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kInternalError, "Write produced an unformattable outcome"));
}

namespace {

/// Render the "# EXPLAIN" block: one line per result row, same order, with only the components the row has.
std::string FormatExplainBlock(const std::vector<std::pair<std::string, float>>& results,
                               const std::vector<similarity::ScoreBreakdown>& explain) {
  assert(results.size() == explain.size());
  std::ostringstream oss;
  oss << "# EXPLAIN " << results.size() << "\r\n";
  for (size_t i = 0; i < results.size(); ++i) {
    const auto& row = explain[i];
    oss << results[i].first;
    ForEachExplainComponent(row,
                            [&oss](const char* name, float value) { oss << ' ' << name << '=' << FormatScore(value); });
    if (!row.seeds.empty()) {
      oss << " seeds=";
      for (size_t seed = 0; seed < row.seeds.size(); ++seed) {
        const auto& id = row.seeds[seed];
        oss << (seed == 0 ? "" : "|");
        if (utils::NeedsQuoting(id)) {
          oss << utils::QuoteValue(id);
        } else {
          oss << id;
        }
      }
    }
    oss << "\r\n";
  }
  return oss.str();
}

/// Render the "# EXPLORE" block: the explored rows in the result-row format.
std::string FormatExploreBlock(const std::vector<std::pair<std::string, float>>& explored) {
  std::ostringstream oss;
  oss << "# EXPLORE " << explored.size() << "\r\n";
  for (const auto& [id, score] : explored) {
    oss << id << ' ' << FormatScore(score) << "\r\n";
  }
  return oss.str();
}

}  // namespace

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleSearch(const Command& cmd,
                                                                           ConnectionContext& conn_ctx) const {
  auto outcome = ExecuteSearch(ctx_, cmd);
  if (!outcome) {
    return utils::MakeUnexpected(outcome.error());
  }
  std::string response = FormatSimResults(outcome->results);
  if (cmd.explain) {
    response += FormatExplainBlock(outcome->results, outcome->explain);
  }
  // Present whenever the request asked for exploration, even with no explored row.
  if (cmd.explore.has_value()) {
    response += FormatExploreBlock(outcome->explored);
  }
  if (conn_ctx.debug_mode) {
    response += handlers::FormatSimDebugBlock(std::string(ReportedSearchMode(cmd)), outcome->elapsed_ms,
                                              static_cast<int>(outcome->candidate_count),
                                              static_cast<int>(outcome->results.size()));
  }
  response += utils::kEndLineCrlf;
  return response;
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleCtxget(const Command& cmd) const {
  auto states = ReadContextStates(ctx_, cmd.ctx);
  if (!states) {
    return utils::MakeUnexpected(states.error());
  }
  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyCtxget << ' ' << states->size() << "\r\n";
  for (const auto& state : *states) {
    oss << state.item_id << ' ' << state.score << ' ' << state.timestamp << "\r\n";
  }
  oss << utils::kEndLineCrlf;
  return oss.str();
}

//
// Format helpers
//

std::string RequestDispatcher::FormatSimResults(const std::vector<std::pair<std::string, float>>& results) {
  std::ostringstream oss;
  oss << utils::kOkPrefix << utils::kReplyResults << ' ' << results.size() << "\r\n";
  for (const auto& [id, score] : results) {
    // Use the shared fixed-precision policy so scores render identically on the
    // TCP and HTTP surfaces.
    oss << id << " " << FormatScore(score) << "\r\n";
  }
  return oss.str();
}

//
// Auth handler
//

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleAuth(const Command& cmd,
                                                                         ConnectionContext& conn_ctx) const {
  if (ctx_.requirepass.empty()) {
    // No password configured - auth not needed
    return utils::OkLine(utils::kReplyAuth, "no_password_required");
  }

  if (utils::ConstantTimeEquals(cmd.variable_value, ctx_.requirepass)) {
    conn_ctx.authenticated = true;
    return utils::OkLine(utils::kReplyAuth);
  }

  return utils::MakeUnexpected(AuthRefusal(ctx_.stats, ctx_.refusal_log, conn_ctx, refusal::WrongPassword()));
}

//
// Write-Ahead Log integration
//

utils::Expected<void, utils::Error> RequestDispatcher::ReplayRecord(const storage::WalRecord& record) {
  if (record.op == storage::WalOpType::kCoOccurrenceMaintenance) {
    auto maintenance = DecodeMaintenance(record.payload, record.timestamp_us);
    if (!maintenance) {
      return utils::MakeUnexpected(maintenance.error());
    }
    const auto write_serialization_guard = ctx_.LockWriteGate();
    return ApplyMaintenanceLocked(ctx_, *maintenance, WriteOrigin::kStartupReplay);
  }

  auto decoded = DecodeWalRecord(record);
  if (!decoded) {
    utils::StructuredLog()
        .Event(utils::kLogWalReplayDecodeFailed)
        .Field(utils::kLogFieldSequence, static_cast<int64_t>(record.sequence))
        .Field(utils::kLogFieldError, decoded.error().message())
        .Warn();
    return utils::MakeUnexpected(decoded.error());
  }

  // A legacy METASET record carries its pairs as text; type them with the same
  // parser TCP uses before applying.
  utils::Expected<WriteOutcome, utils::Error> applied = WriteOutcome{};
  if (auto resolved = ResolveLegacyMetaset(*decoded); !resolved) {
    applied = utils::MakeUnexpected(resolved.error());
  }

  // Re-apply through the same write choke point live traffic uses, so recovery
  // reconstructs exactly the state the original command produced. The startup
  // replay origin never appends the record a second time, and EVENT records
  // skip the dedup decision the live run already made.
  if (applied) {
    const auto write_serialization_guard = ctx_.LockWriteGate();
    applied = ApplyWriteLocked(ctx_, *decoded, WriteOrigin::kStartupReplay);
  }

  if (!applied) {
    if (IsIntendedReplayGap(record.op, applied.error().code())) {
      // Validation added since this record was logged rejects it. Skipping keeps recovery moving; aborting
      // would make the server permanently unstartable. Every skip is reported
      // so the gap is visible rather than silent, and the running total is
      // reported by INFO so the size of the gap survives log rotation.
      ReportSkippedRecord(utils::kLogWalReplayRecordSkipped, utils::kLogFieldWalReplayRecordsSkipped,
                          ctx_.stats.wal_replay_records_skipped, record, *decoded, applied.error());
      return {};
    }
    utils::StructuredLog()
        .Event(utils::kLogWalReplayApplyFailed)
        .Field(utils::kLogFieldSequence, static_cast<int64_t>(record.sequence))
        .Field(utils::kLogFieldError, applied.error().message())
        .Warn();
    return utils::MakeUnexpected(applied.error());
  }
  return {};
}

utils::Expected<void, ReplicatedApplyError> RequestDispatcher::ApplyReplicated(const storage::WalRecord& record) {
  using Stage = ReplicatedApplyError::Stage;
  const auto fail_before_append = [&](utils::Error error) {
    ctx_.LatchDurabilityFailure();
    utils::StructuredLog()
        .Event(utils::kLogReplicationApplyRejected)
        .Field(utils::kLogFieldSequence, static_cast<int64_t>(record.sequence))
        .Field(utils::kLogFieldError, error.message())
        .Error();
    return utils::MakeUnexpected(ReplicatedApplyError{Stage::kBeforeAppend, std::move(error)});
  };

  const auto store_access = ctx_.snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
  const auto write_serialization_guard = ctx_.LockWriteGate();

  // Checked under the gate so a promotion that drains the gate sees no record applied after it.
  const WriteAdmissionState admission_state = ReadAdmissionState(ctx_);
  const auto admission = EvaluateWriteAdmission(CommandClass::kGrowthWrite, WriteOrigin::kReplicated, admission_state);
  if (!admission.admitted) {
    // A promotion is a quiet stop the manager handles; a durability latch on a replica fails the link.
    utils::Error refusal =
        admission_state.replica
            ? utils::MakeError(utils::ErrorCode::kStorageWriteError,
                               "Replicated record refused: writes are stopped by a durability failure")
            : utils::MakeError(utils::ErrorCode::kReplicationRoleConflict,
                               "Replicated record refused: this node is not a replica");
    return utils::MakeUnexpected(ReplicatedApplyError{Stage::kBeforeAppend, std::move(refusal)});
  }

  std::optional<MaintenanceRecord> maintenance;
  utils::Expected<Command, utils::Error> decoded = Command{};
  if (record.op == storage::WalOpType::kCoOccurrenceMaintenance) {
    auto decoded_maintenance = DecodeMaintenance(record.payload, record.timestamp_us);
    if (!decoded_maintenance) {
      return fail_before_append(decoded_maintenance.error());
    }
    maintenance = std::move(*decoded_maintenance);
  } else {
    decoded = DecodeWalRecord(record);
    if (!decoded) {
      return fail_before_append(decoded.error());
    }
  }

  if (ctx_.wal == nullptr) {
    return fail_before_append(utils::MakeError(utils::ErrorCode::kInternalError, "WAL not initialized"));
  }
  auto appended = ctx_.wal->AppendReplicated(record.sequence, record.timestamp_us, record.op, record.payload.data(),
                                             record.payload.size());
  if (!appended) {
    return fail_before_append(appended.error());
  }

  utils::Expected<void, utils::Error> applied;
  if (maintenance) {
    applied = ApplyMaintenanceLocked(ctx_, *maintenance, WriteOrigin::kReplicated);
  } else {
    if (auto resolved = ResolveLegacyMetaset(*decoded); !resolved) {
      applied = utils::MakeUnexpected(resolved.error());
    }
    if (applied) {
      auto outcome = ApplyWriteLocked(ctx_, *decoded, WriteOrigin::kReplicated);
      if (!outcome) {
        applied = utils::MakeUnexpected(outcome.error());
      }
    }
  }
  if (applied) {
    return {};
  }

  if (IsIntendedReplayGap(record.op, applied.error().code())) {
    ReportSkippedRecord(utils::kLogReplicationRecordSkipped, utils::kLogFieldReplicationRecordsSkipped,
                        ctx_.stats.replication_records_skipped, record, *decoded, applied.error());
    return {};
  }
  ctx_.LatchDurabilityFailure();
  utils::StructuredLog()
      .Event(utils::kLogReplicationApplyFailed)
      .Field(utils::kLogFieldSequence, static_cast<int64_t>(record.sequence))
      .Field(utils::kLogFieldError, applied.error().message())
      .Error();
  return utils::MakeUnexpected(ReplicatedApplyError{Stage::kAfterAppend, applied.error()});
}

}  // namespace nvecd::server
