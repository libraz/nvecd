/**
 * @file event_store.cpp
 * @brief Event store implementation
 */

#include "events/event_store.h"

#include <algorithm>
#include <chrono>

#include "events/id_validation.h"
#include "utils/container_memory.h"
#include "utils/error.h"
#include "utils/structured_log.h"

namespace nvecd::events {

EventStore::EventStore(const config::EventsConfig& config) : config_(config) {
  // Initialize deduplication cache for ADD type (time-window based)
  if (config_.dedup_window_sec > 0 && config_.dedup_cache_size > 0) {
    dedup_cache_ = std::make_unique<DedupCache>(config_.dedup_cache_size, config_.dedup_window_sec);
  }

  // Initialize state cache for SET/DEL type (last-value based)
  if (config_.dedup_cache_size > 0) {
    state_cache_ = std::make_unique<StateCache>(config_.dedup_cache_size);
  }
}

namespace {

/// @brief Minimum valid event score (inclusive).
constexpr int kMinEventScore = 0;
/// @brief Maximum valid event score (inclusive).
constexpr int kMaxEventScore = 100;

/// @brief Resolve a request timestamp, substituting current time for 0.
uint64_t ResolveTimestamp(uint64_t timestamp) {
  if (timestamp != 0) {
    return timestamp;
  }
  auto now = std::chrono::system_clock::now();
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
}

/// @brief Resolve and validate a live request; DEL carries no weight and is stored with score 0.
utils::Expected<ValidatedEvent, utils::Error> ValidateLiveEvent(const std::string& ctx, const std::string& id,
                                                                int score, EventType type, uint64_t timestamp) {
  const int stored_score = (type == EventType::DEL) ? 0 : score;
  return EventValidator::Validate(ctx, Event(id, stored_score, ResolveTimestamp(timestamp), type));
}

}  // namespace

utils::Expected<ValidatedEvent, utils::Error> EventValidator::Validate(const std::string& ctx, const Event& event) {
  auto ctx_valid = ValidateIdentifier("Context", ctx);
  if (!ctx_valid) {
    return utils::MakeUnexpected(ctx_valid.error());
  }
  auto id_valid = ValidateIdentifier("ID", event.item_id);
  if (!id_valid) {
    return utils::MakeUnexpected(id_valid.error());
  }

  switch (event.type) {
    case EventType::ADD:
    case EventType::SET:
    case EventType::DEL:
      break;
    default:
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kEventStoreError,
                           "Invalid event type: " + std::to_string(static_cast<unsigned int>(event.type))));
  }

  // Score range. DEL carries no weight, so it is stored as exactly 0; ADD and
  // SET are bounded so the co-occurrence product (score1 * score2) cannot be
  // driven out of its expected [0, 10000] range.
  if (event.type == EventType::DEL) {
    if (event.score != 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventInvalidScore,
                                                    "DEL score must be 0, got " + std::to_string(event.score)));
    }
  } else if (event.score < kMinEventScore || event.score > kMaxEventScore) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kEventInvalidScore, "Score must be in range [0, 100], got " + std::to_string(event.score)));
  }

  return ValidatedEvent(ContextEvent{ctx, event});
}

utils::Expected<void, utils::Error> EventStore::AddEvent(const std::string& ctx, const std::string& id, int score,
                                                         EventType type, uint64_t timestamp) {
  auto validated = ValidateLiveEvent(ctx, id, score, type, timestamp);
  if (!validated) {
    utils::LogEventStoreError("add_event", ctx, validated.error().message());
    return utils::MakeUnexpected(validated.error());
  }

  std::unique_lock lock(mutex_);
  IngestValidatedLocked(*validated, nullptr);
  return {};
}

utils::Expected<EventStore::PreparedEvent, utils::Error> EventStore::PrepareEvent(const std::string& ctx,
                                                                                  const std::string& id, int score,
                                                                                  EventType type,
                                                                                  uint64_t timestamp) const {
  auto validated = ValidateLiveEvent(ctx, id, score, type, timestamp);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  const uint64_t resolved_timestamp = validated->Get().event.timestamp;

  std::shared_lock lock(mutex_);
  PreparedEvent prepared;
  prepared.event = validated->Get().event;
  // A deleted item is decided before either cache is consulted.
  if (deleted_items_.count(id) != 0) {
    prepared.deleted_item = true;
    return prepared;
  }
  switch (type) {
    case EventType::ADD:
      prepared.deduped =
          dedup_cache_ != nullptr && dedup_cache_->WouldDeduplicate(EventKey(ctx, id, score), resolved_timestamp);
      break;
    case EventType::SET:
      prepared.deduped = state_cache_ != nullptr && state_cache_->WouldDeduplicateSet(StateKey(ctx, id), score);
      break;
    case EventType::DEL:
      prepared.deduped = state_cache_ != nullptr && state_cache_->WouldDeduplicateDel(StateKey(ctx, id));
      break;
  }
  return prepared;
}

utils::Expected<EventStore::IngestResult, utils::Error> EventStore::AddEventAndGetPrior(const std::string& ctx,
                                                                                        const std::string& id,
                                                                                        int score, EventType type,
                                                                                        uint64_t timestamp) {
  auto validated = ValidateLiveEvent(ctx, id, score, type, timestamp);
  if (!validated) {
    utils::LogEventStoreError("add_event", ctx, validated.error().message());
    return utils::MakeUnexpected(validated.error());
  }

  std::unique_lock lock(mutex_);
  IngestResult result;
  IngestValidatedLocked(*validated, &result);
  return result;
}

utils::Expected<void, utils::Error> EventStore::RestoreEvent(const std::string& ctx, const Event& event) {
  // Same validator as the live path: the score value, type and timestamp are
  // preserved verbatim, but an untrusted snapshot or WAL record cannot use that
  // to plant something the live path would have refused.
  auto validated = EventValidator::Validate(ctx, event);
  if (!validated) {
    utils::LogEventStoreError("restore_event", ctx, validated.error().message());
    return utils::MakeUnexpected(validated.error());
  }

  std::unique_lock lock(mutex_);
  total_events_.fetch_add(1, std::memory_order_relaxed);
  AppendValidatedLocked(*validated, nullptr);
  SeedCachesLocked(*validated);
  return {};
}

utils::Expected<EventStore::IngestResult, utils::Error> EventStore::ReplayEvent(const std::string& ctx,
                                                                                const Event& event) {
  auto validated = EventValidator::Validate(ctx, event);
  if (!validated) {
    utils::LogEventStoreError("replay_event", ctx, validated.error().message());
    return utils::MakeUnexpected(validated.error());
  }

  std::unique_lock lock(mutex_);
  total_events_.fetch_add(1, std::memory_order_relaxed);
  IngestResult result;
  result.stored_event = event;
  AppendValidatedLocked(*validated, &result.prior_events);
  SeedCachesLocked(*validated);
  return result;
}

EventStore::ItemDeletion EventStore::DeleteItem(const std::string& item_id) {
  std::unique_lock lock(mutex_);
  ItemDeletion deletion;
  deletion.newly_deleted = deleted_items_.insert(item_id).second;
  for (auto it = ctx_events_.begin(); it != ctx_events_.end();) {
    deletion.events_removed += it->second.RemoveIf([&item_id](const Event& event) { return event.item_id == item_id; });
    if (it->second.Size() != 0) {
      ++it;
      continue;
    }
    DropLruEntryLocked(it->first);
    it = ctx_events_.erase(it);
    ++deletion.contexts_removed;
  }
  return deletion;
}

bool EventStore::IsItemDeleted(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  return deleted_items_.count(item_id) != 0;
}

std::vector<std::string> EventStore::GetDeletedItems() const {
  std::shared_lock lock(mutex_);
  std::vector<std::string> items(deleted_items_.begin(), deleted_items_.end());
  std::sort(items.begin(), items.end());
  return items;
}

utils::Expected<void, utils::Error> EventStore::RestoreDeletedItem(const std::string& item_id) {
  auto id_valid = ValidateIdentifier("ID", item_id);
  if (!id_valid) {
    return utils::MakeUnexpected(id_valid.error());
  }
  std::unique_lock lock(mutex_);
  deleted_items_.insert(item_id);
  return {};
}

std::vector<Event> EventStore::GetEvents(const std::string& ctx) const {
  std::shared_lock lock(mutex_);

  auto it = ctx_events_.find(ctx);
  if (it == ctx_events_.end()) {
    return {};
  }

  return it->second.GetAll();
}

size_t EventStore::GetContextCount() const {
  std::shared_lock lock(mutex_);
  return ctx_events_.size();
}

std::vector<std::string> EventStore::GetAllContexts() const {
  std::shared_lock lock(mutex_);

  return std::vector<std::string>(ctx_lru_.begin(), ctx_lru_.end());
}

void EventStore::Clear() {
  std::unique_lock lock(mutex_);
  ctx_events_.clear();
  ctx_lru_.clear();
  ctx_lru_pos_.clear();
  total_events_.store(0, std::memory_order_relaxed);
  deduped_events_.store(0, std::memory_order_relaxed);
  deleted_items_.clear();
  deleted_item_events_dropped_.store(0, std::memory_order_relaxed);
  if (dedup_cache_) {
    dedup_cache_->Clear();
  }
  if (state_cache_) {
    state_cache_->Clear();
  }
}

void EventStore::SwapState(EventStore& other) {
  if (this == &other) {
    return;
  }
  std::scoped_lock lock(mutex_, other.mutex_);
  ctx_events_.swap(other.ctx_events_);
  // std::list::swap keeps iterators valid, so the position map stays paired
  // with its list as long as both are swapped together.
  ctx_lru_.swap(other.ctx_lru_);
  ctx_lru_pos_.swap(other.ctx_lru_pos_);

  const uint64_t this_total = total_events_.load(std::memory_order_relaxed);
  total_events_.store(other.total_events_.load(std::memory_order_relaxed), std::memory_order_relaxed);
  other.total_events_.store(this_total, std::memory_order_relaxed);
  const uint64_t this_deduped = deduped_events_.load(std::memory_order_relaxed);
  deduped_events_.store(other.deduped_events_.load(std::memory_order_relaxed), std::memory_order_relaxed);
  other.deduped_events_.store(this_deduped, std::memory_order_relaxed);
  deleted_items_.swap(other.deleted_items_);
  const uint64_t this_dropped = deleted_item_events_dropped_.load(std::memory_order_relaxed);
  deleted_item_events_dropped_.store(other.deleted_item_events_dropped_.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
  other.deleted_item_events_dropped_.store(this_dropped, std::memory_order_relaxed);
  dedup_cache_.swap(other.dedup_cache_);
  state_cache_.swap(other.state_cache_);
}

EventStoreStatistics EventStore::GetStatistics() const {
  std::shared_lock lock(mutex_);

  EventStoreStatistics stats;
  stats.active_contexts = ctx_events_.size();
  stats.total_events = total_events_.load(std::memory_order_relaxed);
  stats.deduped_events = deduped_events_.load(std::memory_order_relaxed);
  stats.deleted_items = deleted_items_.size();
  stats.deleted_item_events_dropped = deleted_item_events_dropped_.load(std::memory_order_relaxed);

  // Count currently stored events
  size_t stored = 0;
  for (const auto& [ctx, ring_buffer] : ctx_events_) {
    stored += ring_buffer.Size();
  }
  stats.stored_events = stored;

  // Estimate memory usage
  stats.memory_bytes = MemoryUsageLocked();

  return stats;
}

size_t EventStore::MemoryUsage() const {
  std::shared_lock lock(mutex_);
  return MemoryUsageLocked();
}

size_t EventStore::MemoryUsageLocked() const {
  size_t total = 0;

  // Base container overhead
  total += sizeof(*this);

  total += utils::UnorderedBookkeeping(ctx_events_) + utils::UnorderedBookkeeping(ctx_lru_pos_);

  // Ring buffers and context strings
  for (const auto& [ctx, ring_buffer] : ctx_events_) {
    // Context string
    total += sizeof(std::string) + ctx.capacity();

    // Recency tracking: the list node and the position map entry each own a
    // copy of the context name.
    total += sizeof(std::string) + ctx.capacity() + utils::kListNodeOverhead;
    total += sizeof(std::string) + ctx.capacity() + sizeof(std::list<std::string>::iterator);

    // Heap storage behind each event's item_id. Traversed in place: materializing
    // events with GetAll() would deep-copy each one on every statistics read.
    ring_buffer.ForEach([&total](const Event& event) { total += event.item_id.capacity(); });

    // Ring buffer overhead; the event slots themselves are counted once, here.
    total += sizeof(RingBuffer<Event>);
    total += config_.ctx_buffer_size * sizeof(Event);
  }

  total += utils::UnorderedBookkeeping(deleted_items_);
  for (const auto& item_id : deleted_items_) {
    total += sizeof(std::string) + item_id.capacity();
  }

  if (dedup_cache_) {
    total += dedup_cache_->MemoryUsage();
  }
  if (state_cache_) {
    total += state_cache_->MemoryUsage();
  }

  return total;
}

void EventStore::IngestValidatedLocked(const ValidatedEvent& validated, IngestResult* result) {
  const ContextEvent& pair = *validated;
  const Event& event = pair.event;

  // Checked before any counter or cache moves: a deleted item's event is neither processed nor deduplicated.
  if (deleted_items_.count(event.item_id) != 0) {
    deleted_item_events_dropped_.fetch_add(1, std::memory_order_relaxed);
    if (result != nullptr) {
      result->deleted_item = true;
    }
    return;
  }

  total_events_.fetch_add(1, std::memory_order_relaxed);

  bool deduped = false;
  switch (event.type) {
    case EventType::ADD:
      deduped = dedup_cache_ != nullptr &&
                dedup_cache_->CheckAndInsert(EventKey(pair.ctx, event.item_id, event.score), event.timestamp);
      break;
    case EventType::SET:
      deduped =
          state_cache_ != nullptr && state_cache_->CheckAndUpdateSet(StateKey(pair.ctx, event.item_id), event.score);
      break;
    case EventType::DEL:
      deduped = state_cache_ != nullptr && state_cache_->CheckAndMarkDeleted(StateKey(pair.ctx, event.item_id));
      break;
  }

  if (deduped) {
    deduped_events_.fetch_add(1, std::memory_order_relaxed);
    if (result != nullptr) {
      result->deduped = true;
    }
    return;
  }

  // An accepted ADD makes the item present again, so the next DEL is a new removal.
  if (event.type == EventType::ADD && state_cache_ != nullptr) {
    state_cache_->ClearDeleted(StateKey(pair.ctx, event.item_id));
  }

  if (result != nullptr) {
    result->stored_event = event;
  }
  AppendValidatedLocked(validated, result != nullptr ? &result->prior_events : nullptr);
}

void EventStore::SeedCachesLocked(const ValidatedEvent& validated) {
  const ContextEvent& pair = *validated;
  const Event& event = pair.event;

  // Recovery bypasses the dedup decision, so without this a replayed event
  // would look new and a client retry after restart would be accepted twice.
  switch (event.type) {
    case EventType::ADD:
      if (dedup_cache_ != nullptr) {
        dedup_cache_->Seed(EventKey(pair.ctx, event.item_id, event.score), event.timestamp);
      }
      if (state_cache_ != nullptr) {
        state_cache_->ClearDeleted(StateKey(pair.ctx, event.item_id));
      }
      break;
    case EventType::SET:
      if (state_cache_ != nullptr) {
        state_cache_->UpdateScore(StateKey(pair.ctx, event.item_id), event.score);
      }
      break;
    case EventType::DEL:
      if (state_cache_ != nullptr) {
        state_cache_->MarkDeleted(StateKey(pair.ctx, event.item_id));
      }
      break;
  }
}

void EventStore::AppendValidatedLocked(const ValidatedEvent& validated, std::vector<Event>* prior_events) {
  const ContextEvent& pair = *validated;

  // Create ring buffer for context if it doesn't exist.
  auto it = ctx_events_.find(pair.ctx);
  if (it == ctx_events_.end()) {
    EvictLeastRecentlyUsedContextLocked();
    auto [new_it, inserted] = ctx_events_.emplace(pair.ctx, RingBuffer<Event>(config_.ctx_buffer_size));
    it = new_it;
  }
  TouchContextLocked(pair.ctx);

  if (prior_events != nullptr) {
    // Capture immediately before append while the caller holds mutex_.
    *prior_events = it->second.GetAll();
  }

  it->second.Push(pair.event);
}

void EventStore::EvictLeastRecentlyUsedContextLocked() {
  if (config_.max_contexts == 0 || ctx_events_.size() < config_.max_contexts) {
    return;
  }
  if (ctx_lru_.empty()) {
    return;
  }

  const std::string victim = ctx_lru_.front();
  ctx_events_.erase(victim);
  DropLruEntryLocked(victim);
}

void EventStore::DropLruEntryLocked(const std::string& ctx) {
  auto pos = ctx_lru_pos_.find(ctx);
  if (pos != ctx_lru_pos_.end()) {
    ctx_lru_.erase(pos->second);
    ctx_lru_pos_.erase(pos);
  }
}

void EventStore::TouchContextLocked(const std::string& ctx) {
  auto pos = ctx_lru_pos_.find(ctx);
  if (pos == ctx_lru_pos_.end()) {
    ctx_lru_pos_.emplace(ctx, ctx_lru_.insert(ctx_lru_.end(), ctx));
    return;
  }
  // Splice keeps the iterator (and therefore ctx_lru_pos_) valid.
  ctx_lru_.splice(ctx_lru_.end(), ctx_lru_, pos->second);
}

std::shared_lock<std::shared_mutex> EventStore::AcquireReadLock() const {
  return std::shared_lock<std::shared_mutex>(mutex_);
}

std::unique_lock<std::shared_mutex> EventStore::AcquireWriteLock() {
  return std::unique_lock<std::shared_mutex>(mutex_);
}

}  // namespace nvecd::events
