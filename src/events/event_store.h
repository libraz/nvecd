/**
 * @file event_store.h
 * @brief Event store with one current state per item in each context
 *
 * Events are verbs applied to a context's item states; only the states are
 * stored. Thread-safe for concurrent reads and writes.
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config/config.h"
#include "events/dedup_cache.h"
#include "events/item_id_table.h"
#include "events/item_state.h"
#include "events/validated.h"
#include "utils/error.h"
#include "utils/expected.h"

// nameser.h (included via resolv.h on Linux) defines ADD/DELETE macros
// that conflict with our enum values. Undefine them here.
#ifdef ADD
#undef ADD
#endif
#ifdef DELETE
#undef DELETE
#endif

namespace nvecd::events {

/**
 * @brief Event type enumeration
 *
 * Each verb is a transition of the item's state within the context:
 * - ADD n: score becomes min(100, old + n); time-window deduplication applies
 * - SET n: score becomes n
 * - DEL: score becomes 0; the state stays, so the item remains "seen"
 */
enum class EventType : std::uint8_t {
  ADD,  ///< Accumulate (default)
  SET,  ///< Overwrite
  DEL   ///< Retract
};

/// The EVENT type word of each EventType, indexed by the enumerator.
inline constexpr std::array<std::string_view, 3> kEventTypeWords = {"ADD", "SET", "DEL"};
static_assert(kEventTypeWords.size() == static_cast<size_t>(EventType::DEL) + 1, "every EventType has a word");
static_assert(kEventTypeWords[static_cast<size_t>(EventType::ADD)] == "ADD" &&
                  kEventTypeWords[static_cast<size_t>(EventType::SET)] == "SET" &&
                  kEventTypeWords[static_cast<size_t>(EventType::DEL)] == "DEL",
              "kEventTypeWords is indexed by EventType");

/// The EVENT type word of @p type.
inline std::string_view EventTypeWord(EventType type) {
  return kEventTypeWords.at(static_cast<size_t>(type));
}

/// "Invalid type value: <given> (must be ADD, SET or DEL)": an EVENT type outside kEventTypeWords.
inline std::string InvalidEventTypeText(std::string_view given) {
  return config::InvalidEnumText("type", given,
                                 std::vector<std::string_view>(kEventTypeWords.begin(), kEventTypeWords.end()));
}

/**
 * @brief Event data structure
 */
struct Event {
  std::string item_id;             ///< Event ID (e.g., item ID)
  int score{0};                    ///< Event score/weight
  uint64_t timestamp{0};           ///< Unix timestamp (seconds)
  EventType type{EventType::ADD};  ///< Event type

  Event() = default;
  Event(std::string item_id_, int score_, uint64_t timestamp_, EventType type_ = EventType::ADD)
      : item_id(std::move(item_id_)), score(score_), timestamp(timestamp_), type(type_) {}
};

class EventValidator;

/**
 * @brief An event together with the context it belongs to
 */
struct ContextEvent {
  std::string ctx;  ///< Context identifier
  Event event;      ///< Event as it will be applied
};

/// @brief A (context, event) pair that satisfies every event store invariant.
using ValidatedEvent = Validated<ContextEvent, EventValidator>;

/**
 * @brief Sole producer of ValidatedEvent
 *
 * Wire ingestion (EventStore::PrepareEvent, EventStore::ApplyEvent) and
 * snapshot/WAL restore (EventStore::RestoreLegacyEvent, EventStore::ReplayEvent)
 * all mint here, so an input the live path rejects is rejected by the restore
 * path as well. Restore keeps the original score value, type and timestamp;
 * what it does not get is an exemption from the invariants those values must
 * satisfy.
 */
class EventValidator {
 public:
  /**
   * @brief Check the store invariants and mint a ValidatedEvent
   *
   * The event must already be in its final form: the timestamp resolved and,
   * for DEL, the score forced to 0. Nothing here rewrites the event.
   *
   * @param ctx Context identifier
   * @param event Event in its final form
   * @return Expected<ValidatedEvent, Error> The validated pair or the reason it
   *         was rejected
   */
  static utils::Expected<ValidatedEvent, utils::Error> Validate(const std::string& ctx, const Event& event);
};

/**
 * @brief Event store statistics
 */
struct EventStoreStatistics {
  size_t active_contexts = 0;                ///< Number of contexts with at least one state
  uint64_t total_events = 0;                 ///< Events that changed a state (a restore counts the restored states)
  uint64_t deduped_events = 0;               ///< Events ignored: in-window ADD repeats and events that change nothing
  size_t stored_states = 0;                  ///< Current number of stored states
  size_t memory_bytes = 0;                   ///< Estimated memory usage in bytes
  size_t deleted_items = 0;                  ///< Number of permanently deleted item ids
  uint64_t deleted_item_events_dropped = 0;  ///< Events dropped because their item was deleted
  uint64_t contexts_evicted = 0;             ///< Contexts dropped by the max_contexts cap
  uint64_t states_evicted = 0;               ///< States dropped by the per-context cap
};

/**
 * @brief Event store holding one current state per item in each context
 *
 * A context is a list of item states ordered by last change (oldest first),
 * allocated lazily and capped at context_buffer_size items. An event is a verb
 * applied to the item's state: ADD accumulates and saturates at 100, SET
 * overwrites, DEL sets the score to 0. An event that leaves both the score
 * and the timestamp as they were changes nothing and is reported as deduped.
 *
 * Thread-safety:
 * - Multiple concurrent readers (GetStates, GetContextCount, etc.)
 * - Exclusive writer (ApplyEvent, RemoveContext, DeleteItem)
 *
 * Example:
 * @code
 * EventStore store(config);
 * auto result = store.ApplyEvent("user123", "item456", 95, EventType::SET, 0, index.GetDecayLog());
 * if (result && result->transition) {
 *   index.ApplyTransition(*result->transition, options);
 * }
 * @endcode
 */
class EventStore {
 public:
  /**
   * @brief Construct event store with configuration
   * @param config Event store configuration
   */
  explicit EventStore(const config::EventsConfig& config);

  /**
   * @brief Result of offering one event to the store
   */
  struct IngestResult {
    bool deduped{false};                        ///< In-window ADD repeat, or the event changed nothing
    bool deleted_item{false};                   ///< True if the item is deleted; nothing was stored
    std::optional<StateTransition> transition;  ///< Set when the store changed
    std::vector<ItemState> evicted_context;     ///< States of the context evicted to make room; empty unless retracted
  };

  struct PreparedEvent {
    bool deduped = false;       ///< Applying the event would store nothing
    bool deleted_item = false;  ///< The item is deleted; accepting would store nothing
    Event event;                ///< Event as it would be applied and logged, its timestamp resolved
  };

  /**
   * @brief Outcome of DeleteItem()
   */
  struct ItemDeletion {
    bool newly_deleted = false;   ///< False when the item was already deleted
    size_t states_removed = 0;    ///< States purged from contexts
    size_t contexts_removed = 0;  ///< Contexts dropped because they became empty
  };

  /** Validate and preview an event without mutating store or dedup state. */
  utils::Expected<PreparedEvent, utils::Error> PrepareEvent(const std::string& ctx, const std::string& item_id,
                                                            int score, EventType type = EventType::ADD,
                                                            uint64_t timestamp = 0) const;

  /**
   * @brief Apply a live event as a transition of the item's state
   *
   * An event that would change nothing is deduped, including a SET or DEL
   * older than the item's state, a score-0 state for a new item that a full
   * list without a score-0 state would drop on arrival, and a score-0 state
   * that would create a context while the store holds max_contexts contexts;
   * an ADD that would change the state is then judged against the time
   * window. An unstamped SET or DEL takes the later of the clock and the
   * state's timestamp, so it is never older than the state it meets. A change replaces the item's state with
   * one at the end of the context's list; when the list is full and the item is new, the oldest
   * score-0 state, or the oldest state when there is none, is dropped first.
   * With retract_on_evict the dropped state, or the states of a context evicted
   * to make room for a new one, are reported so the index can retract them.
   * The new state takes @p decay_log when its score changed and keeps the
   * previous position when only the timestamp moved. Callers
   * serialize this with the index update that consumes the transition.
   *
   * @param ctx Context identifier (e.g., user ID, session ID)
   * @param item_id Item ID
   * @param score Event score/weight (ignored for DEL)
   * @param type Event type (ADD/SET/DEL)
   * @param timestamp Unix timestamp in seconds (0 = stamp it: the clock, or for SET and DEL the state's timestamp
   *                  when that is later)
   * @param decay_log Current CoOccurrenceIndex::GetDecayLog()
   * @return Expected<IngestResult, Error> Ingestion outcome or error
   */
  utils::Expected<IngestResult, utils::Error> ApplyEvent(const std::string& ctx, const std::string& item_id, int score,
                                                         EventType type, uint64_t timestamp, double decay_log);

  /**
   * @brief Apply a WAL EVENT record during replay
   *
   * Same as ApplyEvent() except that the time-window deduplication is not
   * judged: the record was accepted live, so the window is seeded instead.
   *
   * @param ctx Context identifier
   * @param event Event exactly as logged (resolved timestamp, DEL score 0)
   * @param decay_log Current CoOccurrenceIndex::GetDecayLog()
   * @return Expected<IngestResult, Error> Ingestion outcome or error
   */
  utils::Expected<IngestResult, utils::Error> ReplayEvent(const std::string& ctx, const Event& event, double decay_log);

  /**
   * @brief Append a state read from a snapshot to the end of a context
   *
   * The state passes ValidateItemState and must not repeat an item the context
   * already holds. The context moves to most recently written, so restoring
   * contexts oldest first reproduces the eviction order. Neither cap is
   * enforced here: a load calls EnforceLimits() once everything is restored.
   * The dedup window is not seeded: a state does not carry the score of the
   * event that set it.
   *
   * @param ctx Context identifier
   * @param state State to append verbatim
   * @return Expected<void, Error> Success or the rule the input breaks
   */
  utils::Expected<void, utils::Error> RestoreState(const std::string& ctx, const ItemState& state);

  /**
   * @brief Drop what exceeds max_contexts and context_buffer_size after a restore
   *
   * Drops the least recently written contexts beyond max_contexts (0 keeps
   * all), then, from every context beyond context_buffer_size, its oldest
   * score-0 states and, while it is still over, its oldest states, and counts
   * both as evictions.
   *
   * @return With retract_on_evict, one entry per context that lost states, for
   *         CoOccurrenceIndex::RetractLeadingStates(); empty otherwise
   */
  std::vector<EvictedStates> EnforceLimits();

  /// @brief Configuration the store was built with
  const config::EventsConfig& GetConfig() const { return config_; }

  /**
   * @brief Fold an event read from an event-list snapshot into the context's states
   *
   * Applies the verb as a transition with decay position 0.0, without
   * deduplication. Events must be restored oldest first.
   *
   * @param ctx Context identifier
   * @param event Event as serialized
   * @return Expected<void, Error> Success or the rule the input breaks
   */
  utils::Expected<void, utils::Error> RestoreLegacyEvent(const std::string& ctx, const Event& event);

  /**
   * @brief Permanently delete an item
   *
   * Records the id as deleted and purges its state from every context; a
   * context left empty is dropped together with its recency entry. Later live
   * events for the id are dropped and counted instead of stored. The dedup
   * cache is left alone: its entries for the id are never consulted again.
   * Idempotent.
   *
   * @param item_id Item to delete (validated by the caller)
   * @return What changed
   */
  ItemDeletion DeleteItem(const std::string& item_id);

  /// @brief Whether @p item_id has been deleted
  bool IsItemDeleted(const std::string& item_id) const;

  /// @brief Every deleted item id in ascending order (snapshot serialization)
  std::vector<std::string> GetDeletedItems() const;

  /**
   * @brief Record a deleted item id read from a snapshot
   *
   * Only the id rules are checked; the contexts are not purged because the
   * snapshot writer never stores a state of a deleted item.
   *
   * @param item_id Deleted item id
   * @return Expected<void, Error> Success, or the id rule the value breaks
   */
  utils::Expected<void, utils::Error> RestoreDeletedItem(const std::string& item_id);

  /**
   * @brief Get every state of a context
   *
   * @param ctx Context identifier
   * @return States ordered by last change, oldest first (empty if context not found)
   */
  std::vector<ItemState> GetStates(const std::string& ctx) const;

  /**
   * @brief Remove a context and return the states it held
   *
   * The dedup cache keeps the context's entries until their window passes.
   *
   * @param ctx Context identifier
   * @return The removed states, oldest first; nullopt when the context does not exist
   */
  std::optional<std::vector<ItemState>> RemoveContext(const std::string& ctx);

  /// @brief Whether @p ctx holds at least one state
  bool HasContext(const std::string& ctx) const;

  /**
   * @brief Get number of tracked contexts
   * @return Number of contexts with at least one state
   */
  size_t GetContextCount() const;

  /**
   * @brief Get the number of events that changed a state
   *
   * Cumulative; events that changed nothing and deduplicated events are not
   * counted.
   *
   * @return Total number of state-changing events
   */
  uint64_t GetTotalEventCount() const { return total_events_.load(); }

  /**
   * @brief Get all context identifiers ordered by write recency
   *
   * Ordered from least to most recently written, so restoring contexts in this
   * order reproduces the eviction order.
   *
   * @return Context IDs, oldest first
   */
  std::vector<std::string> GetContextsByWriteRecency() const;

  /**
   * @brief Clear all states from all contexts
   */
  void Clear();

  /**
   * @brief Atomically exchange snapshot-managed state with another store
   * @param other Staged store populated by snapshot deserialization
   * @note Configuration is not exchanged; both stores must use compatible configuration.
   */
  void SwapState(EventStore& other);

  /**
   * @brief Get event store statistics
   * @return Statistics snapshot
   */
  EventStoreStatistics GetStatistics() const;

  /**
   * @brief Get estimated memory usage in bytes
   * @return Estimated memory usage
   */
  size_t MemoryUsage() const;

  /**
   * @brief Acquire read lock for snapshot consistency
   * @return Shared lock guard
   */
  std::shared_lock<std::shared_mutex> AcquireReadLock() const;

  /// @brief Item ids currently referenced by stored states; test-only diagnostic
  size_t LiveItemIdCountForTest() const;

  /**
   * @brief Acquire write lock for snapshot consistency
   * @return Unique lock guard
   */
  std::unique_lock<std::shared_mutex> AcquireWriteLock();

 private:
  /// How ApplyValidatedLocked treats the ADD dedup window.
  enum class DedupMode : std::uint8_t {
    kJudge,  ///< Live: an in-window repeat is deduplicated, an accepted ADD is recorded
    kSeed,   ///< Replay: never judged, an accepted ADD is recorded
    kSkip    ///< Snapshot restore: the window is neither consulted nor seeded
  };

  /**
   * @brief Estimate memory usage assuming the caller already holds mutex_
   *
   * Split out from MemoryUsage() so callers that already hold the lock (e.g.
   * GetStatistics()) do not re-acquire the non-recursive shared_mutex, which
   * would be undefined behavior and can deadlock a writer-preferring lock.
   *
   * @return Estimated memory usage in bytes
   */
  size_t MemoryUsageLocked() const;

  /**
   * @brief Apply a validated event as a state transition while mutex_ is held exclusively
   *
   * The deleted-item check, the dedup decision, the counters and the state
   * change form one EventStore transaction.
   *
   * @param validated Event to apply
   * @param decay_log Position a state whose score changes is stamped with
   * @param dedup How the ADD dedup window is treated
   * @param unstamped The caller sent no timestamp, so a SET or DEL is raised to the state's timestamp
   * @return Outcome, with the transition set when a state changed
   * @pre mutex_ is held exclusively
   */
  IngestResult ApplyValidatedLocked(const ValidatedEvent& validated, double decay_log, DedupMode dedup, bool unstamped);

  /// Whether a new context would make the store drop one (max_contexts is set and reached); mutex_ held.
  bool AtContextLimitLocked() const;

  /**
   * @brief Make room for a new context according to the configured cap.
   * @return States of the evicted context when retract_on_evict is set; empty otherwise
   * @pre mutex_ is held exclusively and the new context is not already present.
   */
  std::vector<ItemState> EvictLeastRecentlyWrittenContextLocked();

  /// Drop @p ctx's recency entry, if any, while holding mutex_ exclusively.
  void DropLruEntryLocked(const std::string& ctx);

  /// Record a write to @p ctx while holding mutex_ exclusively.
  void TouchContextLocked(const std::string& ctx);

  /// One stored state; the item is an id of item_ids_ holding one reference.
  struct StoredState {
    uint32_t item{0};
    int score{0};
    uint64_t timestamp{0};
    double decay_log{0.0};
  };

  /// @pre mutex_ is held
  ItemState ToItemState(const StoredState& state) const;
  /// @pre mutex_ is held
  std::vector<ItemState> ToItemStates(const std::vector<StoredState>& states) const;
  /// Drop the reference of every state in @p states. @pre mutex_ is held exclusively
  void ReleaseStatesLocked(const std::vector<StoredState>& states);

  config::EventsConfig config_;  ///< Configuration

  // Context -> item states, ordered by last change (oldest first).
  // Uses shared_mutex for reader-writer lock pattern
  mutable std::shared_mutex mutex_;
  std::unordered_map<std::string, std::vector<StoredState>> ctx_states_;

  // Item names of the stored states, one reference per state. Private to this
  // store: ids differ between stores and nodes, so nothing is ordered by them.
  ItemIdTable item_ids_;

  // Write recency as an intrusive LRU list: least recently written context at
  // the front, one iterator per context. Eviction pops the front instead of
  // scanning, so the exclusive lock is held for a time independent of
  // max_contexts.
  std::list<std::string> ctx_lru_;
  std::unordered_map<std::string, std::list<std::string>::iterator> ctx_lru_pos_;

  std::atomic<uint64_t> total_events_{0};    ///< Events that changed a state
  std::atomic<uint64_t> deduped_events_{0};  ///< Events ignored as repeats or no-ops

  std::unordered_set<std::string> deleted_items_;         ///< Permanently deleted item ids
  std::atomic<uint64_t> deleted_item_events_dropped_{0};  ///< Live events dropped for a deleted item
  std::atomic<uint64_t> contexts_evicted_{0};             ///< Contexts dropped by the max_contexts cap
  std::atomic<uint64_t> states_evicted_{0};               ///< States dropped by the per-context cap

  // All access from EventStore takes mutex_ before the cache's internal mutex.
  // Clear follows the same order; SwapState swaps cache ownership while both
  // EventStore mutexes are held.
  std::unique_ptr<DedupCache> dedup_cache_;  ///< For ADD type (time-window)
};

}  // namespace nvecd::events
