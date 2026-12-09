/**
 * @file event_store.cpp
 * @brief Event store implementation
 */

#include "events/event_store.h"

#include <algorithm>
#include <chrono>
#include <iterator>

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
}

namespace {

/// @brief Log a rejected request and wrap the error for return.
utils::Unexpected<utils::Error> LogAndFail(utils::LogOperation op, const std::string& ctx, const utils::Error& error) {
  utils::LogEventStoreError(op, ctx, error.message());
  return utils::MakeUnexpected(error);
}

/// @brief Resolve a request timestamp, substituting current time for 0.
uint64_t ResolveTimestamp(uint64_t timestamp) {
  if (timestamp != 0) {
    return timestamp;
  }
  auto now = std::chrono::system_clock::now();
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
}

/// @brief Resolve and validate a live request; DEL carries no weight and is applied with score 0.
utils::Expected<ValidatedEvent, utils::Error> ValidateLiveEvent(const std::string& ctx, const std::string& id,
                                                                int score, EventType type, uint64_t timestamp) {
  const int stored_score = (type == EventType::DEL) ? 0 : score;
  return EventValidator::Validate(ctx, Event(id, stored_score, ResolveTimestamp(timestamp), type));
}

/// @brief The state an event leads to and whether that differs from the current one.
struct NextState {
  int score{0};
  uint64_t timestamp{0};
  bool changes{true};
};

/// @brief Apply @p event's verb to @p old (null when the item has no state in the context).
template <typename State>
NextState ComputeNextState(const State* old, const Event& event) {
  // SET and DEL are ordered by timestamp: one older than the state it meets changes nothing.
  if (old != nullptr && event.type != EventType::ADD && event.timestamp < old->timestamp) {
    return {old->score, old->timestamp, /*changes=*/false};
  }
  NextState next;
  switch (event.type) {
    case EventType::ADD:
      next.score = std::min(kMaxStateScore, (old != nullptr ? old->score : 0) + event.score);
      break;
    case EventType::SET:
      next.score = event.score;
      break;
    case EventType::DEL:
      next.score = 0;
      break;
  }
  // A late ADD never moves the state's recency backwards.
  next.timestamp = old != nullptr ? std::max(old->timestamp, event.timestamp) : event.timestamp;
  next.changes = old == nullptr || next.score != old->score || next.timestamp != old->timestamp;
  return next;
}

/// @brief @p event as applied to @p old: an unstamped SET or DEL is never older than the state it meets.
template <typename State>
Event StampAgainstState(Event event, const State* old, bool unstamped) {
  if (unstamped && old != nullptr && event.type != EventType::ADD) {
    event.timestamp = std::max(event.timestamp, old->timestamp);
  }
  return event;
}

/// @brief Whether a new item's state makes @p states drop one (the list is at @p limit).
template <typename States>
bool IsAtLimit(const States& states, size_t limit) {
  return !states.empty() && states.size() >= limit;
}

/// @brief Positions of the @p count states @p states drops, in drop order: its score-0 states oldest first, then
/// its oldest positive states.
template <typename States>
std::vector<size_t> EvictionOrder(const States& states, size_t count) {
  std::vector<size_t> order;
  order.reserve(count);
  for (size_t i = 0; i < states.size() && order.size() < count; ++i) {
    if (states[i].score == 0) {
      order.push_back(i);
    }
  }
  for (size_t i = 0; i < states.size() && order.size() < count; ++i) {
    if (states[i].score != 0) {
      order.push_back(i);
    }
  }
  return order;
}

/// @brief Whether @p next changes the context: false for an unchanged state, for a score-0 state that would
/// create a context while the store is at its context limit, and for a new item's score-0 state that a list at
/// @p limit without a score-0 state would drop on arrival.
template <typename State, typename States>
bool ChangesContext(const State* old, const NextState& next, const States* states, size_t limit,
                    bool at_context_limit) {
  if (!next.changes) {
    return false;
  }
  if (states == nullptr) {
    return next.score != 0 || !at_context_limit;
  }
  if (old != nullptr || next.score != 0 || !IsAtLimit(*states, limit)) {
    return true;
  }
  return (*states)[EvictionOrder(*states, 1).front()].score == 0;
}

/// @brief The state of item id @p item in @p states, or null.
template <typename States>
auto FindState(States& states, uint32_t item) -> decltype(states.data()) {
  const auto found =
      std::find_if(states.begin(), states.end(), [item](const auto& state) { return state.item == item; });
  return found == states.end() ? nullptr : &*found;
}

/// @brief Reference held for one operation, so an entry dropped and recreated in it keeps its id.
class ScopedItemRef {
 public:
  ScopedItemRef(ItemIdTable& table, const std::string& name) : table_(table), id_(table.Acquire(name)) {}
  ~ScopedItemRef() { table_.Release(id_); }
  ScopedItemRef(const ScopedItemRef&) = delete;
  ScopedItemRef& operator=(const ScopedItemRef&) = delete;
  ScopedItemRef(ScopedItemRef&&) = delete;
  ScopedItemRef& operator=(ScopedItemRef&&) = delete;

  uint32_t id() const { return id_; }

 private:
  ItemIdTable& table_;
  uint32_t id_;
};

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
          utils::MakeError(utils::ErrorCode::kInvalidArgument,
                           "Invalid event type: " + std::to_string(static_cast<unsigned int>(event.type))));
  }

  // Score range. DEL carries no weight, so it is exactly 0; ADD and SET are
  // bounded so the co-occurrence product (score1 * score2) cannot be driven
  // out of its expected [0, 10000] range.
  if (event.type == EventType::DEL) {
    if (event.score != 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventInvalidScore,
                                                    "DEL score must be 0, got " + std::to_string(event.score)));
    }
  } else if (event.score < kMinStateScore || event.score > kMaxStateScore) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kEventInvalidScore, "Score must be in range [0, 100], got " + std::to_string(event.score)));
  }

  return ValidatedEvent(ContextEvent{ctx, event});
}

utils::Expected<EventStore::PreparedEvent, utils::Error> EventStore::PrepareEvent(const std::string& ctx,
                                                                                  const std::string& id, int score,
                                                                                  EventType type,
                                                                                  uint64_t timestamp) const {
  auto validated = ValidateLiveEvent(ctx, id, score, type, timestamp);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  const Event& event = validated->Get().event;

  std::shared_lock lock(mutex_);
  PreparedEvent prepared;
  prepared.event = event;
  // A deleted item is decided before the dedup window or the state is consulted.
  if (deleted_items_.count(id) != 0) {
    prepared.deleted_item = true;
    return prepared;
  }
  const auto states = ctx_states_.find(ctx);
  const auto item = item_ids_.Find(id);
  const StoredState* old = states != ctx_states_.end() && item.has_value() ? FindState(states->second, *item) : nullptr;
  const auto* list = states != ctx_states_.end() ? &states->second : nullptr;
  prepared.event = StampAgainstState(event, old, timestamp == 0);
  if (!ChangesContext(old, ComputeNextState(old, prepared.event), list, config_.context_buffer_size,
                      AtContextLimitLocked())) {
    prepared.deduped = true;
  } else if (type == EventType::ADD) {
    prepared.deduped =
        dedup_cache_ != nullptr && dedup_cache_->WouldDeduplicate(EventKey(ctx, id, event.score), event.timestamp);
  }
  return prepared;
}

utils::Expected<EventStore::IngestResult, utils::Error> EventStore::ApplyEvent(const std::string& ctx,
                                                                               const std::string& id, int score,
                                                                               EventType type, uint64_t timestamp,
                                                                               double decay_log) {
  auto validated = ValidateLiveEvent(ctx, id, score, type, timestamp);
  if (!validated) {
    return LogAndFail(utils::kLogOpApplyEvent, ctx, validated.error());
  }

  std::unique_lock lock(mutex_);
  return ApplyValidatedLocked(*validated, decay_log, DedupMode::kJudge, timestamp == 0);
}

utils::Expected<EventStore::IngestResult, utils::Error> EventStore::ReplayEvent(const std::string& ctx,
                                                                                const Event& event, double decay_log) {
  auto validated = EventValidator::Validate(ctx, event);
  if (!validated) {
    return LogAndFail(utils::kLogOpReplayEvent, ctx, validated.error());
  }

  std::unique_lock lock(mutex_);
  return ApplyValidatedLocked(*validated, decay_log, DedupMode::kSeed, false);
}

utils::Expected<void, utils::Error> EventStore::RestoreState(const std::string& ctx, const ItemState& state) {
  auto ctx_valid = ValidateIdentifier("Context", ctx);
  if (!ctx_valid) {
    return LogAndFail(utils::kLogOpRestoreState, ctx, ctx_valid.error());
  }
  auto state_valid = ValidateItemState(state);
  if (!state_valid) {
    return LogAndFail(utils::kLogOpRestoreState, ctx, state_valid.error());
  }

  std::unique_lock lock(mutex_);
  const ScopedItemRef item(item_ids_, state.item_id);
  const auto existing = ctx_states_.find(ctx);
  if (existing != ctx_states_.end() && FindState(existing->second, item.id()) != nullptr) {
    auto error = utils::MakeError(utils::ErrorCode::kEventStoreError,
                                  "Context already holds a state for item: " + state.item_id);
    return LogAndFail(utils::kLogOpRestoreState, ctx, error);
  }

  // Both caps wait for EnforceLimits(), which sees the whole restored table.
  auto& states = ctx_states_.try_emplace(ctx).first->second;
  TouchContextLocked(ctx);
  item_ids_.AddRef(item.id());
  states.push_back(StoredState{item.id(), state.score, state.timestamp, state.decay_log});
  total_events_.fetch_add(1, std::memory_order_relaxed);
  return {};
}

std::vector<EvictedStates> EventStore::EnforceLimits() {
  std::unique_lock lock(mutex_);
  std::vector<EvictedStates> evicted;

  while (config_.max_contexts != 0 && ctx_states_.size() > config_.max_contexts && !ctx_lru_.empty()) {
    const std::string victim = ctx_lru_.front();
    if (const auto it = ctx_states_.find(victim); it != ctx_states_.end()) {
      if (config_.retract_on_evict) {
        const size_t dropped = it->second.size();
        evicted.push_back(EvictedStates{ToItemStates(it->second), dropped});
      }
      ReleaseStatesLocked(it->second);
      ctx_states_.erase(it);
      contexts_evicted_.fetch_add(1, std::memory_order_relaxed);
    }
    DropLruEntryLocked(victim);
  }

  // Walked in write order, so the retraction order does not depend on the hash order.
  for (const std::string& ctx : ctx_lru_) {
    const auto it = ctx_states_.find(ctx);
    if (it == ctx_states_.end() || it->second.size() <= config_.context_buffer_size) {
      continue;
    }
    auto& states = it->second;
    const size_t dropped = states.size() - config_.context_buffer_size;
    const std::vector<size_t> order = EvictionOrder(states, dropped);
    std::vector<bool> drop(states.size(), false);
    for (const size_t position : order) {
      drop[position] = true;
    }
    if (config_.retract_on_evict) {
      EvictedStates report{{}, dropped};
      report.states.reserve(states.size());
      for (const size_t position : order) {
        report.states.push_back(ToItemState(states[position]));
      }
      for (size_t i = 0; i < states.size(); ++i) {
        if (!drop[i]) {
          report.states.push_back(ToItemState(states[i]));
        }
      }
      evicted.push_back(std::move(report));
    }
    size_t kept = 0;
    for (size_t i = 0; i < states.size(); ++i) {
      if (drop[i]) {
        item_ids_.Release(states[i].item);
      } else {
        states[kept++] = states[i];
      }
    }
    states.erase(states.begin() + static_cast<std::ptrdiff_t>(kept), states.end());
    states_evicted_.fetch_add(dropped, std::memory_order_relaxed);
  }
  return evicted;
}

utils::Expected<void, utils::Error> EventStore::RestoreLegacyEvent(const std::string& ctx, const Event& event) {
  // Same validator as the live path: an untrusted snapshot cannot plant
  // something the live path would have refused.
  auto validated = EventValidator::Validate(ctx, event);
  if (!validated) {
    return LogAndFail(utils::kLogOpRestoreEvent, ctx, validated.error());
  }

  std::unique_lock lock(mutex_);
  // Position 0.0 marks the state as carried over: its contribution is not tracked.
  ApplyValidatedLocked(*validated, 0.0, DedupMode::kSkip, false);
  return {};
}

EventStore::ItemDeletion EventStore::DeleteItem(const std::string& item_id) {
  std::unique_lock lock(mutex_);
  ItemDeletion deletion;
  deletion.newly_deleted = deleted_items_.insert(item_id).second;
  // An item no state references has no id; the walk then only matches nothing.
  std::optional<ScopedItemRef> item;
  if (item_ids_.Find(item_id).has_value()) {
    item.emplace(item_ids_, item_id);
  }
  for (auto it = ctx_states_.begin(); it != ctx_states_.end();) {
    auto& states = it->second;
    const auto kept = item.has_value()
                          ? std::remove_if(states.begin(), states.end(),
                                           [id = item->id()](const StoredState& state) { return state.item == id; })
                          : states.end();
    const auto removed = static_cast<size_t>(std::distance(kept, states.end()));
    for (size_t i = 0; i < removed; ++i) {
      item_ids_.Release(item->id());
    }
    deletion.states_removed += removed;
    states.erase(kept, states.end());
    if (!states.empty()) {
      ++it;
      continue;
    }
    DropLruEntryLocked(it->first);
    it = ctx_states_.erase(it);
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

std::vector<ItemState> EventStore::GetStates(const std::string& ctx) const {
  std::shared_lock lock(mutex_);

  auto it = ctx_states_.find(ctx);
  if (it == ctx_states_.end()) {
    return {};
  }

  return ToItemStates(it->second);
}

std::optional<std::vector<ItemState>> EventStore::RemoveContext(const std::string& ctx) {
  std::unique_lock lock(mutex_);

  auto it = ctx_states_.find(ctx);
  if (it == ctx_states_.end()) {
    return std::nullopt;
  }

  std::vector<ItemState> states = ToItemStates(it->second);
  ReleaseStatesLocked(it->second);
  ctx_states_.erase(it);
  DropLruEntryLocked(ctx);
  return states;
}

bool EventStore::HasContext(const std::string& ctx) const {
  std::shared_lock lock(mutex_);
  return ctx_states_.count(ctx) != 0;
}

size_t EventStore::GetContextCount() const {
  std::shared_lock lock(mutex_);
  return ctx_states_.size();
}

std::vector<std::string> EventStore::GetContextsByWriteRecency() const {
  std::shared_lock lock(mutex_);

  return std::vector<std::string>(ctx_lru_.begin(), ctx_lru_.end());
}

void EventStore::Clear() {
  std::unique_lock lock(mutex_);
  ctx_states_.clear();
  item_ids_ = ItemIdTable();
  ctx_lru_.clear();
  ctx_lru_pos_.clear();
  total_events_.store(0, std::memory_order_relaxed);
  deduped_events_.store(0, std::memory_order_relaxed);
  deleted_items_.clear();
  deleted_item_events_dropped_.store(0, std::memory_order_relaxed);
  if (dedup_cache_) {
    dedup_cache_->Clear();
  }
}

void EventStore::SwapState(EventStore& other) {
  if (this == &other) {
    return;
  }
  std::scoped_lock lock(mutex_, other.mutex_);
  ctx_states_.swap(other.ctx_states_);
  std::swap(item_ids_, other.item_ids_);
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
  // Eviction counters are cumulative for the process: evictions made while staging count here.
  contexts_evicted_.fetch_add(other.contexts_evicted_.exchange(0, std::memory_order_relaxed),
                              std::memory_order_relaxed);
  states_evicted_.fetch_add(other.states_evicted_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
}

EventStoreStatistics EventStore::GetStatistics() const {
  std::shared_lock lock(mutex_);

  EventStoreStatistics stats;
  stats.active_contexts = ctx_states_.size();
  stats.total_events = total_events_.load(std::memory_order_relaxed);
  stats.deduped_events = deduped_events_.load(std::memory_order_relaxed);
  stats.deleted_items = deleted_items_.size();
  stats.deleted_item_events_dropped = deleted_item_events_dropped_.load(std::memory_order_relaxed);
  stats.contexts_evicted = contexts_evicted_.load(std::memory_order_relaxed);
  stats.states_evicted = states_evicted_.load(std::memory_order_relaxed);

  // Count currently stored states
  size_t stored = 0;
  for (const auto& [ctx, states] : ctx_states_) {
    stored += states.size();
  }
  stats.stored_states = stored;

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

  total += utils::UnorderedBookkeeping(ctx_states_) + utils::UnorderedBookkeeping(ctx_lru_pos_);

  // State lists and context strings
  for (const auto& [ctx, states] : ctx_states_) {
    // Context string
    total += sizeof(std::string) + ctx.capacity();

    // Recency tracking: the list node and the position map entry each own a
    // copy of the context name.
    total += sizeof(std::string) + ctx.capacity() + utils::kListNodeOverhead;
    total += sizeof(std::string) + ctx.capacity() + sizeof(std::list<std::string>::iterator);

    // The list is allocated lazily, so what counts is what it actually reserved.
    total += sizeof(std::vector<StoredState>);
    total += states.capacity() * sizeof(StoredState);
  }

  // Item names, one per distinct item, and the table's arrays.
  total += item_ids_.MemoryUsage();

  total += utils::UnorderedBookkeeping(deleted_items_);
  for (const auto& item_id : deleted_items_) {
    total += sizeof(std::string) + item_id.capacity();
  }

  if (dedup_cache_) {
    total += dedup_cache_->MemoryUsage();
  }

  return total;
}

EventStore::IngestResult EventStore::ApplyValidatedLocked(const ValidatedEvent& validated, double decay_log,
                                                          DedupMode dedup, bool unstamped) {
  const ContextEvent& pair = *validated;
  IngestResult result;

  // Checked before any counter or cache moves: a deleted item's event is neither processed nor deduplicated.
  if (dedup != DedupMode::kSkip && deleted_items_.count(pair.event.item_id) != 0) {
    deleted_item_events_dropped_.fetch_add(1, std::memory_order_relaxed);
    result.deleted_item = true;
    return result;
  }

  const ScopedItemRef item(item_ids_, pair.event.item_id);
  const auto existing = ctx_states_.find(pair.ctx);
  const StoredState* old = existing != ctx_states_.end() ? FindState(existing->second, item.id()) : nullptr;
  const Event event = StampAgainstState(pair.event, old, unstamped);
  const NextState next = ComputeNextState(old, event);

  // The window records accepted events only, so an event that changes nothing never enters it.
  const auto* list = existing != ctx_states_.end() ? &existing->second : nullptr;
  bool deduped = !ChangesContext(old, next, list, config_.context_buffer_size, AtContextLimitLocked());
  if (!deduped && event.type == EventType::ADD && dedup_cache_ != nullptr) {
    const EventKey key(pair.ctx, event.item_id, event.score);
    if (dedup == DedupMode::kJudge) {
      deduped = dedup_cache_->CheckAndInsert(key, event.timestamp);
    } else if (dedup == DedupMode::kSeed) {
      dedup_cache_->Seed(key, event.timestamp);
    }
  }
  if (deduped) {
    deduped_events_.fetch_add(1, std::memory_order_relaxed);
    result.deduped = true;
    return result;
  }

  total_events_.fetch_add(1, std::memory_order_relaxed);

  StateTransition transition;
  if (old != nullptr) {
    transition.before = ToItemState(*old);
  }
  // A timestamp-only change keeps the position, so it never rewinds the decay.
  const bool score_changed = old == nullptr || old->score != next.score;
  transition.after = ItemState{event.item_id, next.score, next.timestamp, score_changed ? decay_log : old->decay_log};
  transition.negative_signal = event.type == EventType::DEL && (old == nullptr || old->score > 0);

  if (existing == ctx_states_.end()) {
    result.evicted_context = EvictLeastRecentlyWrittenContextLocked();
  }
  auto& states = ctx_states_.try_emplace(pair.ctx).first->second;
  TouchContextLocked(pair.ctx);
  if (old != nullptr) {
    item_ids_.Release(old->item);
    states.erase(states.begin() + (old - states.data()));
  } else if (IsAtLimit(states, config_.context_buffer_size)) {
    const auto victim = states.begin() + static_cast<std::ptrdiff_t>(EvictionOrder(states, 1).front());
    // Reported only when retracted; otherwise the contribution stays in the index and fades with decay.
    if (config_.retract_on_evict) {
      transition.evicted = ToItemState(*victim);
    }
    item_ids_.Release(victim->item);
    states.erase(victim);
    states_evicted_.fetch_add(1, std::memory_order_relaxed);
  }
  transition.others = ToItemStates(states);
  item_ids_.AddRef(item.id());
  states.push_back(
      StoredState{item.id(), transition.after.score, transition.after.timestamp, transition.after.decay_log});

  result.transition = std::move(transition);
  return result;
}

bool EventStore::AtContextLimitLocked() const {
  return config_.max_contexts != 0 && ctx_states_.size() >= config_.max_contexts;
}

std::vector<ItemState> EventStore::EvictLeastRecentlyWrittenContextLocked() {
  if (!AtContextLimitLocked()) {
    return {};
  }
  if (ctx_lru_.empty()) {
    return {};
  }

  const std::string victim = ctx_lru_.front();
  std::vector<ItemState> states;
  if (const auto it = ctx_states_.find(victim); it != ctx_states_.end()) {
    if (config_.retract_on_evict) {
      states = ToItemStates(it->second);
    }
    ReleaseStatesLocked(it->second);
    ctx_states_.erase(it);
  }
  DropLruEntryLocked(victim);
  contexts_evicted_.fetch_add(1, std::memory_order_relaxed);
  return states;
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

ItemState EventStore::ToItemState(const StoredState& state) const {
  return ItemState{item_ids_.Name(state.item), state.score, state.timestamp, state.decay_log};
}

std::vector<ItemState> EventStore::ToItemStates(const std::vector<StoredState>& states) const {
  std::vector<ItemState> converted;
  converted.reserve(states.size());
  for (const auto& state : states) {
    converted.push_back(ToItemState(state));
  }
  return converted;
}

void EventStore::ReleaseStatesLocked(const std::vector<StoredState>& states) {
  for (const auto& state : states) {
    item_ids_.Release(state.item);
  }
}

size_t EventStore::LiveItemIdCountForTest() const {
  std::shared_lock lock(mutex_);
  return item_ids_.LiveCount();
}

std::shared_lock<std::shared_mutex> EventStore::AcquireReadLock() const {
  return std::shared_lock<std::shared_mutex>(mutex_);
}

std::unique_lock<std::shared_mutex> EventStore::AcquireWriteLock() {
  return std::unique_lock<std::shared_mutex>(mutex_);
}

}  // namespace nvecd::events
