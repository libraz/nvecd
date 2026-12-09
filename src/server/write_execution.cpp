/**
 * @file write_execution.cpp
 * @brief Single mutation path: WAL append, store mutation, index notification and cache invalidation
 */

#include "server/write_execution.h"

#include <string>
#include <utility>
#include <vector>

#include "cache/similarity_cache.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/index_ingest.h"
#include "server/argument_validation.h"
#include "server/refusals.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/structured_log.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {

namespace {

/**
 * @brief Append a write command to the WAL
 *
 * A failed append is propagated so no caller acknowledges a durable write the
 * log could not accept.
 *
 * @param ctx Handler context (a null ctx.wal skips the append)
 * @param cmd Effective write command to persist (timestamps already resolved)
 * @param origin Only kClient appends; any other origin applies a record already logged
 */
utils::Expected<void, utils::Error> AppendToWal(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.wal == nullptr || origin != WriteOrigin::kClient) {
    return {};
  }

  // Operators can opt out of retaining vector payloads in the WAL when
  // snapshots are their chosen vector durability boundary. Only the payload is
  // omitted: metadata supplied with the vector is logged as the METASET it is
  // equivalent to, so event and metadata recovery semantics are intact.
  if (cmd.type == CommandType::kVecset && ctx.config != nullptr && !ctx.config->wal.include_vectors) {
    if (!cmd.metadata.has_value()) {
      return {};
    }
    Command metaset;
    metaset.type = CommandType::kMetaset;
    metaset.id = cmd.id;
    metaset.metadata = cmd.metadata;
    return AppendToWal(ctx, metaset, origin);
  }

  std::vector<uint8_t> payload = EncodeCommand(cmd);
  auto appended = ctx.wal->Append(WalOpForCommand(cmd), payload.data(), payload.size());
  if (!appended) {
    ctx.LatchDurabilityFailure();
    utils::StructuredLog()
        .Event(utils::kLogWalAppendFailed)
        .Field(utils::kLogFieldCommand, CommandTypeToString(cmd.type))
        .Field(utils::kLogFieldError, appended.error().message())
        .Warn();
    return utils::MakeUnexpected(refusal::PersistenceFailed());
  }
  return {};
}

/// Temporal and negative-signal options every index update of this server uses.
events::CoOccurrenceIndex::IngestOptions IngestOptionsFor(const HandlerContext& ctx) {
  return ctx.config != nullptr ? events::MakeIngestOptions(ctx.config->events)
                               : events::CoOccurrenceIndex::IngestOptions{};
}

/// Decay position a state whose score changes is stamped with; the write gate keeps it still.
double CurrentDecayLog(const HandlerContext& ctx) {
  return ctx.co_index != nullptr ? ctx.co_index->GetDecayLog() : 0.0;
}

/// Selective cache invalidation for the items a write changed.
void InvalidateItems(HandlerContext& ctx, const std::vector<std::string>& ids) {
  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (cache_ptr == nullptr) {
    return;
  }
  for (const auto& id : ids) {
    cache_ptr->InvalidateByItemId(id);
  }
}

/// Drops every cached result.
void ClearCache(HandlerContext& ctx) {
  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (cache_ptr != nullptr) {
    cache_ptr->Clear();
  }
}

/// Index update and cache invalidation for an event the store accepted,
/// shared by live ingestion and WAL replay.
void IndexStoredEvent(HandlerContext& ctx, const Command& cmd, events::EventStore::IngestResult&& stored) {
  // Collected first: applying the result consumes the evicted states.
  std::vector<std::string> ids{cmd.id};
  if (stored.transition.has_value() && stored.transition->evicted.has_value()) {
    ids.push_back(stored.transition->evicted->item_id);
  }
  for (const auto& state : stored.evicted_context) {
    ids.push_back(state.item_id);
  }
  if (ctx.co_index != nullptr) {
    events::ApplyIngestResult(*ctx.co_index, std::move(stored), IngestOptionsFor(ctx));
  }
  InvalidateItems(ctx, ids);
}

utils::Expected<WriteOutcome, utils::Error> ApplyEvent(HandlerContext& ctx, const Command& cmd) {
  if (ctx.event_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "EventStore not initialized"));
  }

  auto prepared = ctx.event_store->PrepareEvent(cmd.ctx, cmd.id, cmd.score, cmd.event_type, cmd.timestamp.value_or(0));
  if (!prepared) {
    return utils::MakeUnexpected(prepared.error());
  }
  const double decay_log = CurrentDecayLog(ctx);

  if (prepared->deleted_item) {
    // A late event for a deleted item is dropped without a WAL record; the
    // store call only advances its dropped-event counter.
    auto dropped =
        ctx.event_store->ApplyEvent(cmd.ctx, cmd.id, cmd.score, cmd.event_type, prepared->event.timestamp, decay_log);
    if (!dropped || !dropped->deleted_item) {
      ctx.LatchDurabilityFailure();
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kInternalError, "Event deleted-item state changed during acceptance"));
    }
    return WriteOutcome{CommandType::kEvent, /*dimension=*/0};
  }

  if (prepared->deduped) {
    // An event that changes nothing, or an in-window ADD repeat, goes through
    // the store so its counters stay accurate, but writes no WAL record.
    auto duplicate =
        ctx.event_store->ApplyEvent(cmd.ctx, cmd.id, cmd.score, cmd.event_type, prepared->event.timestamp, decay_log);
    if (!duplicate || !duplicate->deduped) {
      ctx.LatchDurabilityFailure();
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kInternalError, "Event dedup state changed during acceptance"));
    }
    return WriteOutcome{CommandType::kEvent, /*dimension=*/0};
  }

  Command wal_cmd = cmd;
  wal_cmd.score = prepared->event.score;
  wal_cmd.event_type = prepared->event.type;
  wal_cmd.timestamp = prepared->event.timestamp;
  auto wal_result = AppendToWal(ctx, wal_cmd, WriteOrigin::kClient);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }

  // Apply only after the WAL record has been accepted. The write gate keeps the
  // preview and commit free from competing mutations.
  auto result = ctx.event_store->ApplyEvent(cmd.ctx, cmd.id, prepared->event.score, prepared->event.type,
                                            prepared->event.timestamp, decay_log);
  if (!result || !result->transition.has_value()) {
    ctx.LatchDurabilityFailure();
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Event apply diverged after WAL acceptance"));
  }

  IndexStoredEvent(ctx, cmd, std::move(*result));
  return WriteOutcome{CommandType::kEvent, /*dimension=*/0};
}

utils::Expected<void, utils::Error> RefuseDeletedItem(const HandlerContext& ctx, const std::string& id) {
  if (ctx.event_store != nullptr && ctx.event_store->IsItemDeleted(id)) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventItemDeleted, "Item is deleted: " + id));
  }
  return {};
}

utils::Expected<WriteOutcome, utils::Error> ApplyVecset(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.vector_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "VectorStore not initialized"));
  }

  auto validation = ctx.vector_store->ValidateVector(cmd.id, cmd.vector);
  if (!validation) {
    return utils::MakeUnexpected(validation.error());
  }
  if (auto deleted = RefuseDeletedItem(ctx, cmd.id); !deleted) {
    return utils::MakeUnexpected(deleted.error());
  }

  // WAL-before-apply: a failed durability acceptance must leave every live
  // store, ANN generation, and cache unchanged.
  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }

  auto result = ctx.vector_store->SetVector(cmd.id, cmd.vector);
  if (!result) {
    ctx.LatchDurabilityFailure();
    return utils::MakeUnexpected(result.error());
  }
  if (cmd.metadata.has_value() && ctx.metadata_store != nullptr) {
    ctx.metadata_store->Set(cmd.id, *cmd.metadata);
  }

  // Notify IVF index of the new/updated vector.
  // Look the index up under a brief read lock, then notify without holding any lock.
  // This avoids recursive shared_mutex acquisition (undefined behavior in C++17).
  if (ctx.similarity_engine != nullptr) {
    // Resolve the index under a snapshot (read lock); a separate lookup
    // would race with a concurrent defragment that re-indexes slots.
    std::optional<size_t> compact_idx;
    {
      auto snap = ctx.vector_store->GetCompactSnapshot();
      if (!snap.Empty()) {
        auto idx_it = snap.id_to_idx->find(cmd.id);
        if (idx_it != snap.id_to_idx->end()) {
          compact_idx = idx_it->second;
        }
      }
    }
    if (compact_idx.has_value()) {
      ctx.similarity_engine->NotifyVectorAdded(compact_idx.value());
    }
  }

  // Bump the vector-store generation so SIM/SIMV cache keys derived from the
  // vector store change. The per-item reverse index only evicts entries that
  // already reference an existing ID, so a brand-new item would otherwise be a
  // no-op and stale cached results could omit it. The generation participates
  // in both SIM and SIMV keys, invalidating that space on any vector mutation.
  ctx.vector_generation.fetch_add(1, std::memory_order_acq_rel);
  if (cmd.metadata.has_value()) {
    ctx.metadata_generation.fetch_add(1, std::memory_order_acq_rel);
  }

  // Selective cache invalidation for mutated item
  InvalidateItems(ctx, {cmd.id});
  if (cmd.metadata.has_value()) {
    ClearCache(ctx);
  }

  return WriteOutcome{CommandType::kVecset, cmd.vector.size()};
}

/**
 * @brief Removes a vector and its ANN entry and advances the vector generation
 *
 * Metadata belongs to the item and stays.
 *
 * @return false when @p id holds no vector
 */
bool RemoveVector(HandlerContext& ctx, const std::string& id) {
  // Capture the compact index before deletion; the engine decides from the
  // store generation whether it can retire that one label or must rebuild.
  const auto compact_index = ctx.vector_store->GetCompactIndex(id);
  if (!compact_index.has_value() || !ctx.vector_store->DeleteVector(id)) {
    return false;
  }
  if (ctx.similarity_engine != nullptr) {
    // A delete that left a tombstone in place moved no other row. When the
    // store compacted, its generation advanced past the single step the engine
    // expects and NotifyVectorRemoved rebuilds the index from the store.
    ctx.similarity_engine->NotifyVectorRemoved(*compact_index);
  }
  ctx.vector_generation.fetch_add(1, std::memory_order_acq_rel);
  return true;
}

utils::Expected<WriteOutcome, utils::Error> ApplyVecdel(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.vector_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "VectorStore not initialized"));
  }

  // Deleting an absent vector changes nothing, so it is logged, replicated and invalidated nowhere.
  if (!ctx.vector_store->GetCompactIndex(cmd.id).has_value()) {
    return WriteOutcome{CommandType::kVecdel, /*dimension=*/0};
  }
  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }
  if (!RemoveVector(ctx, cmd.id)) {
    ctx.LatchDurabilityFailure();
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Vector delete diverged after WAL acceptance"));
  }

  InvalidateItems(ctx, {cmd.id});

  return WriteOutcome{CommandType::kVecdel, /*dimension=*/0};
}

utils::Expected<WriteOutcome, utils::Error> ApplyMetaset(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.metadata_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "MetadataStore not initialized"));
  }

  // Every surface types the pairs before the command reaches here.
  if (!cmd.metadata.has_value()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "METASET carries no metadata"));
  }
  if (auto deleted = RefuseDeletedItem(ctx, cmd.id); !deleted) {
    return utils::MakeUnexpected(deleted.error());
  }
  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }
  ctx.metadata_store->Set(cmd.id, *cmd.metadata);
  ctx.metadata_generation.fetch_add(1, std::memory_order_acq_rel);

  // Metadata changes affect filtered results broadly, so the whole cache goes.
  ClearCache(ctx);

  return WriteOutcome{CommandType::kMetaset, /*dimension=*/0};
}

/**
 * @brief Permanently deletes an item from every store and records its tombstone
 *
 * Unknown ids succeed and only add the tombstone; an already deleted id is a
 * no-op that writes no WAL record. The cache is cleared only when some store
 * actually lost state.
 */
utils::Expected<WriteOutcome, utils::Error> ApplyItemdel(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.event_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "EventStore not initialized"));
  }
  if (auto id_check = ValidateItemId(cmd.id); !id_check) {
    return utils::MakeUnexpected(id_check.error());
  }
  if (ctx.event_store->IsItemDeleted(cmd.id)) {
    return WriteOutcome{CommandType::kItemdel, /*dimension=*/0};
  }

  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }

  // The tombstone goes in first so no later write can bring the item back.
  const auto deletion = ctx.event_store->DeleteItem(cmd.id);
  bool state_removed = deletion.states_removed > 0 || deletion.contexts_removed > 0;
  if (ctx.co_index != nullptr && ctx.co_index->RemoveItem(cmd.id)) {
    state_removed = true;
  }
  if (ctx.vector_store != nullptr && RemoveVector(ctx, cmd.id)) {
    state_removed = true;
  }
  if (ctx.metadata_store != nullptr && ctx.metadata_store->Get(cmd.id).has_value()) {
    ctx.metadata_store->Delete(cmd.id);
    ctx.metadata_generation.fetch_add(1, std::memory_order_acq_rel);
    state_removed = true;
  }

  // The per-item reverse index records only the head of each cached result,
  // so a removal clears the whole cache.
  if (state_removed) {
    ClearCache(ctx);
  }

  return WriteOutcome{CommandType::kItemdel, /*dimension=*/0};
}

/**
 * @brief Removes a context and retracts what its states still contribute
 *
 * An unknown context succeeds and writes no WAL record. Contributions of
 * states the context no longer held are left to decay.
 */
utils::Expected<WriteOutcome, utils::Error> ApplyCtxdel(HandlerContext& ctx, const Command& cmd, WriteOrigin origin) {
  if (ctx.event_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "EventStore not initialized"));
  }
  if (auto ctx_check = ValidateContextId(cmd.ctx); !ctx_check) {
    return utils::MakeUnexpected(ctx_check.error());
  }
  if (!ctx.event_store->HasContext(cmd.ctx)) {
    return WriteOutcome{CommandType::kCtxdel, /*dimension=*/0};
  }

  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }

  // The write gate keeps the context in place between the check above and here.
  std::vector<events::ItemState> states =
      ctx.event_store->RemoveContext(cmd.ctx).value_or(std::vector<events::ItemState>{});
  std::vector<std::string> ids;
  ids.reserve(states.size());
  for (const auto& state : states) {
    ids.push_back(state.item_id);
  }
  if (ctx.co_index != nullptr) {
    ctx.co_index->RetractContext(std::move(states), IngestOptionsFor(ctx));
  }
  InvalidateItems(ctx, ids);

  return WriteOutcome{CommandType::kCtxdel, /*dimension=*/0};
}

/// Applies an EVENT record already logged (WAL replay or replication) with the
/// time-dependent state it was stamped with.
utils::Expected<void, utils::Error> ReplayEventRecordLocked(HandlerContext& ctx, const Command& cmd) {
  if (ctx.event_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "EventStore not initialized"));
  }
  auto result = ctx.event_store->ReplayEvent(
      cmd.ctx, events::Event(cmd.id, cmd.score, cmd.timestamp.value_or(0), cmd.event_type), CurrentDecayLog(ctx));
  if (!result) {
    return utils::MakeUnexpected(result.error());
  }
  IndexStoredEvent(ctx, cmd, std::move(*result));
  return {};
}

}  // namespace

utils::Expected<WriteOutcome, utils::Error> ApplyWrite(HandlerContext& ctx, const Command& cmd) {
  // Keep the command-level critical section around the mutation and its WAL
  // append. The WAL is replayed in sequence order, so allowing another writer
  // to append a dependent METASET before this VECSET is durable corrupts
  // recovery.
  const auto write_serialization_guard = ctx.LockWriteGate();
  return ApplyWriteLocked(ctx, cmd, WriteOrigin::kClient);
}

utils::Expected<void, utils::Error> ApplyMaintenanceLocked(HandlerContext& ctx, const MaintenanceRecord& maintenance,
                                                           WriteOrigin origin) {
  if (origin == WriteOrigin::kClient && ctx.wal != nullptr) {
    assert(!maintenance.prune);
    const auto payload = EncodeMaintenance(maintenance.alpha, maintenance.decay_time_sec);
    auto appended = ctx.wal->Append(storage::WalOpType::kCoOccurrenceMaintenance, payload.data(), payload.size());
    if (!appended) {
      ctx.LatchDurabilityFailure();
      return utils::MakeUnexpected(appended.error());
    }
  }
  ctx.co_index->ApplyDecay(maintenance.alpha, maintenance.decay_time_sec);
  if (maintenance.prune) {
    ctx.co_index->Prune();
  }
  return {};
}

utils::Expected<WriteOutcome, utils::Error> ApplyWriteLocked(HandlerContext& ctx, const Command& cmd,
                                                             WriteOrigin origin) {
  switch (cmd.type) {
    case CommandType::kEvent:
      if (origin == WriteOrigin::kClient) {
        return ApplyEvent(ctx, cmd);
      }
      if (auto replayed = ReplayEventRecordLocked(ctx, cmd); !replayed) {
        return utils::MakeUnexpected(replayed.error());
      }
      return WriteOutcome{CommandType::kEvent, /*dimension=*/0};
    case CommandType::kVecset:
      return ApplyVecset(ctx, cmd, origin);
    case CommandType::kVecdel:
      return ApplyVecdel(ctx, cmd, origin);
    case CommandType::kMetaset:
      return ApplyMetaset(ctx, cmd, origin);
    case CommandType::kItemdel:
      return ApplyItemdel(ctx, cmd, origin);
    case CommandType::kCtxdel:
      return ApplyCtxdel(ctx, cmd, origin);

    // Not writes: these never mutate a store and must not reach this function.
    case CommandType::kCtxget:
    case CommandType::kSim:
    case CommandType::kSimv:
    case CommandType::kRec:
    case CommandType::kTop:
    case CommandType::kInfo:
    case CommandType::kConfigHelp:
    case CommandType::kConfigShow:
    case CommandType::kConfigVerify:
    case CommandType::kDumpSave:
    case CommandType::kDumpLoad:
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
      break;
  }
  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandUnknown,
                                                "Not a write command: " + std::string(CommandTypeToString(cmd.type))));
}

}  // namespace nvecd::server
