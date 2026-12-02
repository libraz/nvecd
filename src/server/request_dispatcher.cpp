/**
 * @file request_dispatcher.cpp
 * @brief Implementation of RequestDispatcher
 *
 * Reference: ../mygram-db/src/server/request_dispatcher.cpp
 * Reusability: 75% (similar dispatch pattern, different handlers)
 */

#include <spdlog/spdlog.h>

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>

// Include concrete types before request_dispatcher.h to resolve forward declarations
#include "cache/cache_key.h"
#include "cache/cache_key_generator.h"
#include "cache/similarity_cache.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/index_ingest.h"
#include "server/argument_validation.h"
#include "server/filter_parser.h"
#include "server/handlers/admin_handler.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/debug_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/handlers/variable_handler.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/string_utils.h"
#include "utils/structured_log.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {

namespace {

bool IsSnapshotProtectedWrite(CommandType type) {
  return type == CommandType::kEvent || type == CommandType::kVecset || type == CommandType::kVecdel ||
         type == CommandType::kMetaset || type == CommandType::kItemdel || type == CommandType::kCtxdel;
}

bool IsSearchCommand(CommandType type) {
  return type == CommandType::kSim || type == CommandType::kSimv || type == CommandType::kRec ||
         type == CommandType::kTop;
}

bool IsSnapshotProtectedCommand(CommandType type) {
  return IsSnapshotProtectedWrite(type) || IsSearchCommand(type) || type == CommandType::kCtxget;
}

/// Latch the fail-stop state after a durability step failed for an admitted
/// write; writes stay refused until restart.
void LatchDurabilityFailure(HandlerContext& ctx) {
  ctx.durability_failed.store(true, std::memory_order_release);
}

/// Hold the write serialization gate, when one is wired.
std::unique_lock<std::mutex> LockWriteGate(HandlerContext& ctx) {
  if (ctx.write_serialization_gate == nullptr) {
    return {};
  }
  return std::unique_lock(*ctx.write_serialization_gate);
}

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
    LatchDurabilityFailure(ctx);
    utils::StructuredLog()
        .Event("wal_append_failed")
        .Field("command", CommandTypeToString(cmd.type))
        .Field("error", appended.error().message())
        .Warn();
    return utils::MakeUnexpected(appended.error());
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
      LatchDurabilityFailure(ctx);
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
      LatchDurabilityFailure(ctx);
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
    LatchDurabilityFailure(ctx);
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
    LatchDurabilityFailure(ctx);
    return utils::MakeUnexpected(result.error());
  }
  if (cmd.metadata.has_value() && ctx.metadata_store != nullptr) {
    ctx.metadata_store->Set(cmd.id, *cmd.metadata);
  }

  // Notify IVF index of the new/updated vector.
  // Copy the vector data under a brief read lock, then notify without holding any lock.
  // This avoids recursive shared_mutex acquisition (undefined behavior in C++17).
  if (ctx.similarity_engine != nullptr) {
    // Resolve the index and copy the vector data atomically under a single
    // snapshot (read lock). Looking the index up separately from the copy
    // would race with a concurrent defragment that re-indexes slots.
    std::optional<size_t> compact_idx;
    std::vector<float> vec_copy;
    {
      auto snap = ctx.vector_store->GetCompactSnapshot();
      if (!snap.Empty()) {
        auto idx_it = snap.id_to_idx->find(cmd.id);
        if (idx_it != snap.id_to_idx->end()) {
          compact_idx = idx_it->second;
          const float* vec_ptr = snap.matrix + idx_it->second * snap.dim;
          vec_copy.assign(vec_ptr, vec_ptr + snap.dim);
        }
      }
    }
    if (compact_idx.has_value()) {
      ctx.similarity_engine->NotifyVectorAdded(compact_idx.value(), vec_copy.data());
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
  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (cache_ptr != nullptr) {
    cache_ptr->InvalidateByItemId(cmd.id);
    if (cmd.metadata.has_value()) {
      cache_ptr->Clear();
    }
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

  if (!ctx.vector_store->GetCompactIndex(cmd.id).has_value()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kVectorNotFound, "Vector not found: " + cmd.id));
  }
  auto wal_result = AppendToWal(ctx, cmd, origin);
  if (!wal_result) {
    return utils::MakeUnexpected(wal_result.error());
  }
  if (!RemoveVector(ctx, cmd.id)) {
    LatchDurabilityFailure(ctx);
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kVectorNotFound, "Vector not found: " + cmd.id));
  }

  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (cache_ptr != nullptr) {
    cache_ptr->InvalidateByItemId(cmd.id);
  }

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
  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (cache_ptr != nullptr) {
    cache_ptr->Clear();
  }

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
  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  if (state_removed && cache_ptr != nullptr) {
    cache_ptr->Clear();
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

}  // namespace

utils::Expected<WriteOutcome, utils::Error> ApplyWrite(HandlerContext& ctx, const Command& cmd) {
  // Keep the command-level critical section around the mutation and its WAL
  // append. The WAL is replayed in sequence order, so allowing another writer
  // to append a dependent METASET before this VECSET is durable corrupts
  // recovery.
  const auto write_serialization_guard = LockWriteGate(ctx);
  return ApplyWriteLocked(ctx, cmd, WriteOrigin::kClient);
}

utils::Expected<void, utils::Error> ReplayEventRecordLocked(HandlerContext& ctx, const Command& cmd,
                                                            WriteOrigin origin) {
  assert(origin != WriteOrigin::kClient);
  (void)origin;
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

utils::Expected<void, utils::Error> ApplyMaintenanceLocked(HandlerContext& ctx, const MaintenanceRecord& maintenance,
                                                           WriteOrigin origin) {
  if (origin == WriteOrigin::kClient && ctx.wal != nullptr) {
    assert(!maintenance.prune);
    const auto payload = EncodeMaintenance(maintenance.alpha, maintenance.decay_time_sec);
    auto appended = ctx.wal->Append(storage::WalOpType::kCoOccurrenceMaintenance, payload.data(), payload.size());
    if (!appended) {
      LatchDurabilityFailure(ctx);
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
      if (auto replayed = ReplayEventRecordLocked(ctx, cmd, origin); !replayed) {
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

namespace {

/// Store generations a cached search result depends on. Dataset replacement is
/// always included because a staged LOAD can replace the underlying counters.
struct SearchGenerations {
  uint64_t cooccurrence = 0;
  uint64_t vector = 0;
  uint64_t metadata = 0;
  uint64_t dataset = 0;

  bool operator==(const SearchGenerations& other) const {
    return cooccurrence == other.cooccurrence && vector == other.vector && metadata == other.metadata &&
           dataset == other.dataset;
  }
};

/// Capture only the stores used by the selected search mode. Metadata affects
/// results only when the query carries a metadata filter or a diversify cap.
SearchGenerations CaptureGenerations(const HandlerContext& ctx, bool by_vector, const std::string& mode,
                                     bool has_metadata_dependency) {
  SearchGenerations generations;
  if (by_vector || mode != kSearchModeEvents) {
    generations.vector = ctx.vector_generation.load(std::memory_order_acquire);
  }
  if (!by_vector && mode != kSearchModeVectors && ctx.co_index != nullptr) {
    generations.cooccurrence = ctx.co_index->GetGeneration();
  }
  if (has_metadata_dependency) {
    generations.metadata = ctx.metadata_generation.load(std::memory_order_acquire);
  }
  generations.dataset = ctx.dataset_generation.load(std::memory_order_acquire);
  return generations;
}

/// Whether the result depends on metadata: a filter or a diversify cap reads it.
bool DependsOnMetadata(const Command& cmd) {
  return !cmd.filter_expr.empty() || cmd.diversify.has_value();
}

/// Copy engine or cached rows into the outcome, dropping rows below min_score together
/// with their breakdowns so the two stay aligned.
void FillOutcome(SearchOutcome& outcome, const similarity::SearchResults& searched, float min_score) {
  const bool explained = searched.breakdown.size() == searched.results.size();
  outcome.results.reserve(searched.results.size());
  for (size_t i = 0; i < searched.results.size(); ++i) {
    const auto& row = searched.results[i];
    if (row.score < min_score) {
      continue;
    }
    outcome.results.emplace_back(row.item_id, row.score);
    if (explained) {
      outcome.explain.push_back(searched.breakdown[i]);
    }
  }
  outcome.candidate_count = searched.results.size();
}

similarity::SearchOptions MakeSearchOptions(const Command& cmd) {
  similarity::SearchOptions options;
  options.filter = cmd.filter;
  options.excluded_ids.insert(cmd.exclude_ids.begin(), cmd.exclude_ids.end());
  options.diversify = cmd.diversify;
  options.explain = cmd.explain;
  return options;
}

similarity::RecMode ToRecMode(const std::string& mode) {
  if (mode == kSearchModeEvents) {
    return similarity::RecMode::kEvents;
  }
  if (mode == kSearchModeVectors) {
    return similarity::RecMode::kVectors;
  }
  return similarity::RecMode::kFusion;
}

}  // namespace

utils::Expected<SearchOutcome, utils::Error> ExecuteSearch(HandlerContext& ctx, const Command& cmd) {
  if (!IsSearchCommand(cmd.type)) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kCommandUnknown, "Not a search command: " + std::string(CommandTypeToString(cmd.type))));
  }
  if (ctx.similarity_engine == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "SimilarityEngine not initialized"));
  }

  // REC and TOP bypass the result cache.
  if (cmd.type == CommandType::kRec || cmd.type == CommandType::kTop) {
    const similarity::SearchOptions search_options = MakeSearchOptions(cmd);
    const auto start = std::chrono::steady_clock::now();
    utils::Expected<similarity::SearchResults, utils::Error> searched;
    if (cmd.type == CommandType::kRec) {
      similarity::ContextQuery query;
      query.mode = ToRecMode(cmd.mode);
      query.adaptive = cmd.adaptive;
      query.max_seeds = cmd.seeds;
      query.exclude_seen = cmd.exclude_seen;
      // The engine treats 0.0 as "no temporal decay", so the configured value must be passed.
      query.half_life_sec = ctx.config != nullptr ? ctx.config->events.temporal_half_life_sec : 0.0;
      query.seed_recency_floor =
          ctx.config != nullptr ? ctx.config->events.seed_recency_floor : config::defaults::kSeedRecencyFloor;
      searched = ctx.similarity_engine->SearchByContext(cmd.ctx, cmd.top_k, query, search_options);
    } else {
      searched = ctx.similarity_engine->SearchByPopularity(cmd.top_k, search_options);
    }
    if (!searched) {
      return utils::MakeUnexpected(searched.error());
    }
    SearchOutcome outcome;
    FillOutcome(outcome, *searched, cmd.min_score);
    outcome.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return outcome;
  }
  const bool by_vector = cmd.type == CommandType::kSimv;

  auto* cache_ptr = ctx.cache.load(std::memory_order_acquire);
  // A query that excludes ids or asks for an explanation is never cached.
  const bool cache_enabled = cache_ptr != nullptr && cache_ptr->IsEnabled() && cmd.exclude_ids.empty() && !cmd.explain;
  const bool depends_on_metadata = DependsOnMetadata(cmd);
  auto search_type = by_vector ? cache::SearchType::kVectorSearch : cache::SearchType::kItemSearch;
  if (depends_on_metadata) {
    search_type = cache::SearchType::kFilteredSearch;
  }
  cache::CacheKey cache_key;
  SearchGenerations captured;

  if (cache_enabled) {
    captured = CaptureGenerations(ctx, by_vector, cmd.mode, depends_on_metadata);
    cache_key = by_vector ? cache::GenerateSimvCacheKey({cmd.vector, cmd.top_k, captured.vector, cmd.filter_expr,
                                                         captured.metadata, captured.dataset, cmd.diversify})
                          : cache::GenerateSimCacheKey({cmd.id, cmd.top_k, cmd.mode, cmd.adaptive,
                                                        captured.cooccurrence, captured.vector, cmd.filter_expr,
                                                        captured.metadata, captured.dataset, cmd.diversify});
    auto cached = cache_ptr->Lookup(cache_key, search_type);
    if (cached.has_value()) {
      similarity::SearchResults hit;
      hit.results = std::move(*cached);
      SearchOutcome outcome;
      FillOutcome(outcome, hit, cmd.min_score);
      return outcome;
    }
  }

  const similarity::SearchOptions search_options = MakeSearchOptions(cmd);
  auto start = std::chrono::steady_clock::now();

  utils::Expected<similarity::SearchResults, utils::Error> searched;
  if (by_vector) {
    searched = ctx.similarity_engine->SearchByVector(cmd.vector, cmd.top_k, search_options);
  } else if (cmd.mode == kSearchModeEvents) {
    searched = ctx.similarity_engine->SearchByIdEvents(cmd.id, cmd.top_k, search_options);
  } else if (cmd.mode == kSearchModeVectors) {
    searched = ctx.similarity_engine->SearchByIdVectors(cmd.id, cmd.top_k, search_options);
  } else {  // fusion (default)
    searched = ctx.similarity_engine->SearchByIdFusion(cmd.id, cmd.top_k, cmd.adaptive, search_options);
  }
  if (!searched) {
    return utils::MakeUnexpected(searched.error());
  }
  const auto& rows = searched->results;
  // Measured before the gate below, so lock waits never count as query cost.
  const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

  // A result the cache would refuse anyway takes no write-path lock.
  if (cache_enabled && cache_ptr->WouldAdmit(elapsed_ms, search_type)) {
    std::unique_lock<std::mutex> generation_guard;
    if (ctx.write_serialization_gate != nullptr) {
      generation_guard = std::unique_lock(*ctx.write_serialization_gate);
    }
    if (cache_ptr == ctx.cache.load(std::memory_order_acquire) && cache_ptr->IsEnabled() &&
        captured == CaptureGenerations(ctx, by_vector, cmd.mode, depends_on_metadata)) {
      std::vector<std::string> item_ids;
      item_ids.reserve(rows.size() + 1);
      if (!by_vector) {
        item_ids.push_back(cmd.id);  // Query ID itself
      }
      for (const auto& item : rows) {
        item_ids.push_back(item.item_id);
      }
      cache_ptr->InsertAndRegister(cache_key, rows, item_ids, elapsed_ms, search_type);
    }
  }

  SearchOutcome outcome;
  FillOutcome(outcome, *searched, cmd.min_score);
  outcome.elapsed_ms = elapsed_ms;
  return outcome;
}

utils::Expected<std::vector<events::ItemState>, utils::Error> ReadContextStates(HandlerContext& ctx,
                                                                                const std::string& context_id) {
  if (ctx.event_store == nullptr) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, "EventStore not initialized"));
  }
  return ctx.event_store->GetStates(context_id);
}

RequestDispatcher::RequestDispatcher(HandlerContext& handler_ctx) : ctx_(handler_ctx) {}

std::string RequestDispatcher::Dispatch(const std::string& request, ConnectionContext& conn_ctx) {
  // Parse command. Pass the configured maximum top_k so the upper bound is
  // enforced at parse time (0 = no check when no config is wired).
  const uint32_t max_top_k = ctx_.config != nullptr ? ctx_.config->similarity.max_top_k : 0;
  auto cmd = ParseCommand(request, max_top_k);
  if (!cmd) {
    // A rejected request is still a command the client sent: account it under
    // the group its verb names so the failure ratio cannot exceed one.
    CommandStatsScope parse_failure_scope(ctx_.stats, ClassifyRequest(request));
    utils::LogCommandParseError(request, cmd.error().message(), 0);
    return FormatError(cmd.error().message());
  }

  // Every exit below is accounted by this guard: total_commands on entry,
  // failed_commands on destruction unless the command succeeded.
  CommandStatsScope stats_scope(ctx_.stats, cmd->type);

  // AUTH is answered before the gate so a client can acquire the credential it
  // is about to be asked for.
  if (cmd->type == CommandType::kAuth) {
    auto auth_result = HandleAuth(*cmd, conn_ctx);
    if (!auth_result) {
      return FormatError(auth_result.error().message());
    }
    stats_scope.MarkSucceeded();
    return *auth_result;
  }

  // Check authorization for non-read commands
  if (!ctx_.requirepass.empty()) {
    auto privilege = GetCommandPrivilege(cmd->type);
    if (privilege != CommandPrivilege::kRead && !conn_ctx.authenticated) {
      return FormatError("NOAUTH Authentication required");
    }
  }

  if (IsSnapshotProtectedCommand(cmd->type) && ctx_.loading.load(std::memory_order_acquire)) {
    return FormatError("LOADING Snapshot load in progress");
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
    return FormatError(admission.message);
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
      return FormatError("LOADING Snapshot load in progress");
    }
    if (auto refused = refuse_if_not_admitted()) {
      return *refused;
    }
  }

  // Route to appropriate handler. Command counting is owned by stats_scope, so
  // no branch here touches a counter.
  utils::Expected<std::string, utils::Error> result =
      utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandUnknown, "Unknown command type"));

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
      result = HandleInfo(*cmd);
      break;

    case CommandType::kConfigHelp:
      result = HandleConfigHelp(*cmd);
      break;

    case CommandType::kConfigShow:
      result = HandleConfigShow(*cmd);
      break;

    case CommandType::kConfigVerify:
      result = HandleConfigVerify(*cmd);
      break;

    case CommandType::kDumpSave:
      result = HandleDumpSave(*cmd);
      break;

    case CommandType::kDumpLoad:
      result = HandleDumpLoad(*cmd);
      break;

    case CommandType::kDumpVerify:
      result = HandleDumpVerify(*cmd);
      break;

    case CommandType::kDumpInfo:
      result = HandleDumpInfo(*cmd);
      break;

    case CommandType::kDumpStatus:
      result = HandleDumpStatus();
      break;

    case CommandType::kDebugOn:
      result = HandleDebugOn(conn_ctx);
      break;

    case CommandType::kDebugOff:
      result = HandleDebugOff(conn_ctx);
      break;

    case CommandType::kSet:
      result = HandleSet(*cmd);
      break;

    case CommandType::kGet:
      result = HandleGet(*cmd);
      break;

    case CommandType::kShowVariables:
      result = HandleShowVariables(*cmd);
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

    case CommandType::kAuth:
      // Handled above before the gate; unreachable here.
      break;

    case CommandType::kUnknown:
    case CommandType::kCount:
      result = utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kCommandUnknown, "Unknown command"));
      break;
  }

  if (!result) {
    return FormatError(result.error().message());
  }

  stats_scope.MarkSucceeded();
  return *result;
}

std::string RequestDispatcher::Refuse(const std::string& request, const std::string& message) {
  CommandStatsScope refused_scope(ctx_.stats, ClassifyRequest(request));
  return FormatError(message);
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
      return FormatOK("EVENT");
    case CommandType::kVecset:
      return FormatOK("VECSET");
    case CommandType::kVecdel:
      return FormatOK("VECDEL");
    case CommandType::kMetaset:
      return FormatOK("METASET");
    case CommandType::kItemdel:
      return FormatOK("ITEMDEL");
    case CommandType::kCtxdel:
      return FormatOK("CTXDEL");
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
        oss << (seed == 0 ? "" : "|") << row.seeds[seed];
      }
    }
    oss << "\r\n";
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
  std::string response = FormatSimResults(outcome->results, static_cast<int>(outcome->results.size()));
  if (cmd.explain) {
    response += FormatExplainBlock(outcome->results, outcome->explain);
  }
  if (conn_ctx.debug_mode) {
    std::string mode = cmd.mode;
    if (cmd.type == CommandType::kSimv) {
      mode = std::string(kSearchModeVector);
    } else if (cmd.type == CommandType::kTop) {
      mode = std::string(kSearchModePopularity);
    }
    response += handlers::FormatSimDebugBlock(mode, outcome->elapsed_ms, static_cast<int>(outcome->candidate_count),
                                              static_cast<int>(outcome->results.size()));
  }
  return response;
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleCtxget(const Command& cmd) const {
  auto states = ReadContextStates(ctx_, cmd.ctx);
  if (!states) {
    return utils::MakeUnexpected(states.error());
  }
  std::ostringstream oss;
  oss << "OK CTXGET " << states->size() << "\r\n";
  for (const auto& state : *states) {
    oss << state.item_id << ' ' << state.score << ' ' << state.timestamp << "\r\n";
  }
  oss << "END\r\n";
  return oss.str();
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleInfo(const Command& /* cmd */) {
  return handlers::HandleInfo(ctx_);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleConfigHelp(const Command& cmd) {
  return handlers::HandleConfigHelp(cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleConfigShow(const Command& cmd) {
  // Build ServerContext from HandlerContext members. The configuration shown
  // is the running one, with runtime SETs applied.
  std::optional<config::Config> effective_config;
  if (ctx_.variable_manager != nullptr) {
    effective_config = ctx_.variable_manager->EffectiveConfig();
  }
  ServerContext server_ctx;
  server_ctx.config = effective_config.has_value() ? &*effective_config : ctx_.config;
  server_ctx.uptime_seconds = ctx_.stats.GetUptimeSeconds();
  server_ctx.connections_total = ctx_.stats.total_connections.load();
  server_ctx.connections_current = ctx_.stats.active_connections.load();
  server_ctx.vectors_total = ctx_.vector_store != nullptr ? ctx_.vector_store->GetVectorCount() : 0;
  server_ctx.vector_dimension =
      ctx_.vector_store != nullptr ? static_cast<uint32_t>(ctx_.vector_store->GetDimension()) : 0;
  server_ctx.contexts_total = ctx_.event_store != nullptr ? ctx_.event_store->GetContextCount() : 0;
  server_ctx.events_total = ctx_.event_store != nullptr ? ctx_.event_store->GetTotalEventCount() : 0;
  const auto* cache_ptr = handlers::ReportedCache(ctx_);
  server_ctx.cache_enabled = cache_ptr != nullptr && cache_ptr->IsEnabled();
  if (cache_ptr != nullptr) {
    auto cache_stats = cache_ptr->GetStatistics();
    server_ctx.cache_hits = cache_stats.cache_hits;
    server_ctx.cache_misses = cache_stats.cache_misses;
  }
  server_ctx.queries_total = ctx_.stats.total_commands.load();
  server_ctx.queries_per_second = ctx_.stats.GetQueriesPerSecond();

  return handlers::HandleConfigShow(server_ctx, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleConfigVerify(const Command& cmd) {
  return handlers::HandleConfigVerify(ctx_, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDumpSave(const Command& cmd) {
  return handlers::HandleDumpSave(ctx_, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDumpLoad(const Command& cmd) {
  return handlers::HandleDumpLoad(ctx_, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDumpVerify(const Command& cmd) const {
  return handlers::HandleDumpVerify(ctx_.dump_dir, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDumpInfo(const Command& cmd) const {
  return handlers::HandleDumpInfo(ctx_.dump_dir, cmd.path);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDumpStatus() {
  return handlers::HandleDumpStatus(ctx_);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDebugOn(ConnectionContext& conn_ctx) {
  return handlers::HandleDebugOn(conn_ctx);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleDebugOff(ConnectionContext& conn_ctx) {
  return handlers::HandleDebugOff(conn_ctx);
}

//
// Format helpers
//

std::string RequestDispatcher::FormatOK(const std::string& msg) {
  if (msg.empty()) {
    return "OK\r\n";
  }
  return "OK " + msg + "\r\n";
}

std::string RequestDispatcher::FormatError(const std::string& msg) {
  return "ERROR " + msg + "\r\n";
}

std::string RequestDispatcher::FormatSimResults(const std::vector<std::pair<std::string, float>>& results, int count) {
  std::ostringstream oss;
  oss << "OK RESULTS " << count << "\r\n";
  for (const auto& [id, score] : results) {
    // Use the shared fixed-precision policy so scores render identically on the
    // TCP and HTTP surfaces.
    oss << id << " " << FormatScore(score) << "\r\n";
  }
  return oss.str();
}

//
// Variable command handlers
//

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleSet(const Command& cmd) {
  return handlers::HandleSet(ctx_.variable_manager, cmd.variable_name, cmd.variable_value);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleGet(const Command& cmd) {
  return handlers::HandleGet(ctx_.variable_manager, cmd.variable_name);
}

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleShowVariables(const Command& cmd) {
  return handlers::HandleShowVariables(ctx_.variable_manager, cmd.pattern);
}

//
// Auth handler
//

utils::Expected<std::string, utils::Error> RequestDispatcher::HandleAuth(const Command& cmd,
                                                                         ConnectionContext& conn_ctx) const {
  if (ctx_.requirepass.empty()) {
    // No password configured - auth not needed
    return std::string("+OK (no password required)\r\n");
  }

  if (utils::ConstantTimeEquals(cmd.variable_value, ctx_.requirepass)) {
    conn_ctx.authenticated = true;
    return std::string("+OK\r\n");
  }

  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kPermissionDenied, "ERR invalid password"));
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
    const auto write_serialization_guard = LockWriteGate(ctx_);
    return ApplyMaintenanceLocked(ctx_, *maintenance, WriteOrigin::kStartupReplay);
  }

  auto decoded = DecodeWalRecord(record);
  if (!decoded) {
    utils::StructuredLog()
        .Event("wal_replay_decode_failed")
        .Field("sequence", static_cast<int64_t>(record.sequence))
        .Field("error", decoded.error().message())
        .Warn();
    return utils::MakeUnexpected(decoded.error());
  }

  // A legacy METASET record carries its pairs as text; type them with the same
  // parser TCP uses before applying.
  utils::Expected<WriteOutcome, utils::Error> applied = WriteOutcome{};
  if (decoded->type == CommandType::kMetaset && !decoded->metadata.has_value()) {
    auto metadata = ParseMetadataPairs(decoded->filter_expr);
    if (metadata) {
      decoded->metadata = std::move(*metadata);
    } else {
      applied = utils::MakeUnexpected(metadata.error());
    }
  }

  // Re-apply through the same write choke point live traffic uses, so recovery
  // reconstructs exactly the state the original command produced. The startup
  // replay origin never appends the record a second time, and EVENT records
  // skip the dedup decision the live run already made.
  if (applied) {
    const auto write_serialization_guard = LockWriteGate(ctx_);
    applied = ApplyWriteLocked(ctx_, *decoded, WriteOrigin::kStartupReplay);
  }

  if (!applied) {
    if (IsIntendedReplayGap(record.op, applied.error().code())) {
      // This record's subject cannot be restored, or validation added since
      // it was logged rejects it. Skipping keeps recovery moving; aborting
      // would make the server permanently unstartable. Every skip is reported
      // so the gap is visible rather than silent, and the running total is
      // reported by INFO so the size of the gap survives log rotation.
      const uint64_t skipped_total = ctx_.stats.wal_replay_records_skipped.fetch_add(1) + 1;
      utils::StructuredLog()
          .Event("wal_replay_record_skipped")
          .Field("sequence", static_cast<int64_t>(record.sequence))
          .Field("op", static_cast<int64_t>(static_cast<uint8_t>(record.op)))
          .Field("item_id", decoded->id)
          .Field("skipped_total", static_cast<int64_t>(skipped_total))
          .Field("reason", applied.error().message())
          .Warn();
      return {};
    }
    utils::StructuredLog()
        .Event("wal_replay_apply_failed")
        .Field("sequence", static_cast<int64_t>(record.sequence))
        .Field("error", applied.error().message())
        .Warn();
    return utils::MakeUnexpected(applied.error());
  }
  return {};
}

utils::Expected<void, ReplicatedApplyError> RequestDispatcher::ApplyReplicated(const storage::WalRecord& record) {
  using Stage = ReplicatedApplyError::Stage;
  const auto fail_before_append = [&](utils::Error error) {
    LatchDurabilityFailure(ctx_);
    utils::StructuredLog()
        .Event("replication_apply_rejected")
        .Field("sequence", static_cast<int64_t>(record.sequence))
        .Field("error", error.message())
        .Error();
    return utils::MakeUnexpected(ReplicatedApplyError{Stage::kBeforeAppend, std::move(error)});
  };

  const auto store_access = ctx_.snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
  const auto write_serialization_guard = LockWriteGate(ctx_);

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
    // A legacy METASET record carries its pairs as text, as in ReplayRecord.
    if (decoded->type == CommandType::kMetaset && !decoded->metadata.has_value()) {
      auto metadata = ParseMetadataPairs(decoded->filter_expr);
      if (metadata) {
        decoded->metadata = std::move(*metadata);
      } else {
        applied = utils::MakeUnexpected(metadata.error());
      }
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
    const uint64_t skipped_total = ctx_.stats.replication_records_skipped.fetch_add(1) + 1;
    utils::StructuredLog()
        .Event("replication_record_skipped")
        .Field("sequence", static_cast<int64_t>(record.sequence))
        .Field("op", static_cast<int64_t>(static_cast<uint8_t>(record.op)))
        .Field("skipped_total", static_cast<int64_t>(skipped_total))
        .Field("reason", applied.error().message())
        .Warn();
    return {};
  }
  LatchDurabilityFailure(ctx_);
  utils::StructuredLog()
      .Event("replication_apply_failed")
      .Field("sequence", static_cast<int64_t>(record.sequence))
      .Field("error", applied.error().message())
      .Error();
  return utils::MakeUnexpected(ReplicatedApplyError{Stage::kAfterAppend, applied.error()});
}

}  // namespace nvecd::server
