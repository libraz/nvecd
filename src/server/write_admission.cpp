/**
 * @file write_admission.cpp
 * @brief Admission decision shared by TCP, HTTP and the replication apply path
 */

#include "server/write_admission.h"

namespace nvecd::server {

namespace {

constexpr int kHttpConflict = 409;
constexpr int kHttpServiceUnavailable = 503;
constexpr int kHttpInsufficientStorage = 507;

bool IsWrite(CommandClass command) {
  return command == CommandClass::kGrowthWrite || command == CommandClass::kDeleteWrite;
}

/// Mark @p admission refused with an HTTP status; the caller sets the message.
std::string* Refused(WriteAdmission& admission, int http_status) {
  admission.admitted = false;
  admission.http_status = http_status;
  return &admission.message;
}

}  // namespace

WriteAdmissionState ReadAdmissionState(const HandlerContext& ctx) {
  WriteAdmissionState state;
  state.durability_failed = ctx.durability_failed.load(std::memory_order_acquire);
  state.lock_snapshot = ctx.read_only.load(std::memory_order_acquire);
  state.replica = ctx.replica_role.load(std::memory_order_acquire);
  state.role_change = ctx.role_change.load(std::memory_order_acquire);
  state.memory_limited = ctx.memory_limited.load(std::memory_order_acquire);
  return state;
}

WriteAdmission EvaluateWriteAdmission(CommandClass command, WriteOrigin origin, const WriteAdmissionState& state) {
  WriteAdmission admission;
  switch (origin) {
    case WriteOrigin::kStartupReplay:
      return admission;
    case WriteOrigin::kReplicated:
      // A frame that arrives after promotion, or after a durability failure, must not be applied.
      if (!state.replica || state.durability_failed) {
        admission.admitted = false;
        admission.stop_link = true;
      }
      return admission;
    case WriteOrigin::kClient:
      break;
  }

  if (command == CommandClass::kRead) {
    return admission;
  }
  const bool write = IsWrite(command);
  if (state.durability_failed && (write || command == CommandClass::kDumpLoad)) {
    std::string* message = Refused(admission, kHttpServiceUnavailable);
    *message = "READONLY Persistence failure; writes are refused until restart";
    return admission;
  }
  if (state.role_change) {
    std::string* message = Refused(admission, kHttpServiceUnavailable);
    admission.retry_after = true;
    *message = "READONLY Role change in progress";
    return admission;
  }
  if (state.replica && write) {
    std::string* message = Refused(admission, kHttpServiceUnavailable);
    admission.retry_after = true;
    admission.close_connection = true;
    *message = "READONLY Replica; writes go to the primary";
    return admission;
  }
  if (state.replica && command == CommandClass::kDumpLoad) {
    std::string* message = Refused(admission, kHttpConflict);
    *message = "DUMP LOAD is not allowed on a replica";
    return admission;
  }
  if (state.lock_snapshot && write) {
    std::string* message = Refused(admission, kHttpServiceUnavailable);
    *message = "READONLY Snapshot in progress";
    return admission;
  }
  if (state.memory_limited && command == CommandClass::kGrowthWrite) {
    std::string* message = Refused(admission, kHttpInsufficientStorage);
    *message = "NOMEMORY Memory limit reached; delete data or raise memory.limit_mb";
    return admission;
  }
  return admission;
}

CommandClass CommandClassOf(CommandType type, events::EventType event_type) {
  switch (type) {
    case CommandType::kEvent:
      return event_type == events::EventType::DEL ? CommandClass::kDeleteWrite : CommandClass::kGrowthWrite;
    case CommandType::kVecset:
    case CommandType::kMetaset:
      return CommandClass::kGrowthWrite;
    case CommandType::kVecdel:
    case CommandType::kItemdel:
    case CommandType::kCtxdel:
      return CommandClass::kDeleteWrite;
    case CommandType::kDumpLoad:
      return CommandClass::kDumpLoad;
    case CommandType::kDumpSave:
      return CommandClass::kDumpSave;

    // No store mutation. Role-changing REPLICATION commands are judged by the replication manager.
    case CommandType::kCtxget:
    case CommandType::kSim:
    case CommandType::kSimv:
    case CommandType::kRec:
    case CommandType::kTop:
    case CommandType::kInfo:
    case CommandType::kConfigHelp:
    case CommandType::kConfigShow:
    case CommandType::kConfigVerify:
    case CommandType::kDumpVerify:
    case CommandType::kDumpInfo:
    case CommandType::kDumpStatus:
    case CommandType::kDebugOn:
    case CommandType::kDebugOff:
    case CommandType::kCacheStats:
    case CommandType::kCacheClear:
    case CommandType::kCacheEnable:
    case CommandType::kCacheDisable:
    case CommandType::kReplicationStatus:
    case CommandType::kReplicationFollow:
    case CommandType::kReplicationPromote:
    case CommandType::kReplicationHandover:
    case CommandType::kSet:
    case CommandType::kGet:
    case CommandType::kShowVariables:
    case CommandType::kAuth:
    case CommandType::kUnknown:
    case CommandType::kCount:
      return CommandClass::kRead;
  }
  return CommandClass::kRead;
}

CommandClass CommandClassOf(const Command& cmd) {
  return CommandClassOf(cmd.type, cmd.event_type);
}

}  // namespace nvecd::server
