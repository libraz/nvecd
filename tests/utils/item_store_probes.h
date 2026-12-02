/**
 * @file item_store_probes.h
 * @brief Shared test probes for event and co-occurrence stores
 */

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/index_ingest.h"

namespace nvecd::test {

inline bool HasItemScore(const events::CoOccurrenceIndex& index, const std::string& id) {
  const auto scores = index.GetAllItemScores();
  return std::any_of(scores.begin(), scores.end(), [&id](const auto& entry) { return entry.first == id; });
}

inline bool BufferHolds(const events::EventStore& store, const std::string& ctx, const std::string& id) {
  const auto states = store.GetStates(ctx);
  return std::any_of(states.begin(), states.end(), [&id](const auto& state) { return state.item_id == id; });
}

/**
 * @brief Feed @p events through a scratch store as one context and apply each transition to @p index
 *
 * The scratch context is large enough to hold every event and has no dedup
 * window, so nothing is dropped. Returns false when the store rejects an event.
 */
inline bool ApplyContextEvents(events::CoOccurrenceIndex& index, const std::vector<events::Event>& events,
                               const events::CoOccurrenceIndex::IngestOptions& options = {}) {
  config::EventsConfig config;
  config.context_buffer_size = static_cast<uint32_t>(std::max<size_t>(events.size(), 1));
  config.dedup_cache_size = 0;
  events::EventStore store(config);
  for (const auto& event : events) {
    const auto result =
        store.ApplyEvent("ctx", event.item_id, event.score, event.type, event.timestamp, index.GetDecayLog());
    if (!result) {
      return false;
    }
    if (result->transition.has_value()) {
      index.ApplyTransition(*result->transition, options);
    }
  }
  return true;
}

/// @brief Events config for tests that drive states directly: room for 64 items, no ADD dedup window.
inline config::EventsConfig FeedEventsConfig() {
  config::EventsConfig config;
  config.context_buffer_size = 64;
  config.dedup_cache_size = 0;
  return config;
}

/**
 * @brief An event store and a co-occurrence index wired the way the server wires them
 *
 * Every event goes through the store and what the store reports into the
 * index, with the state stamped at the index's current decay position.
 */
struct EventFeed {
  explicit EventFeed(const events::CoOccurrenceIndex::Config& index_config = {},
                     const events::CoOccurrenceIndex::IngestOptions& ingest_options = {},
                     const config::EventsConfig& events_config = FeedEventsConfig())
      : store(events_config), index(index_config), options(ingest_options) {}

  /// @brief Apply one event; a rejected event fails the test and returns an empty result.
  events::EventStore::IngestResult Apply(const std::string& ctx, const std::string& item_id, int score,
                                         events::EventType type = events::EventType::SET, uint64_t timestamp = 1000) {
    auto result = store.ApplyEvent(ctx, item_id, score, type, timestamp, index.GetDecayLog());
    if (!result) {
      ADD_FAILURE() << "event rejected: " << result.error().message();
      return {};
    }
    events::EventStore::IngestResult reported = *result;
    events::ApplyIngestResult(index, std::move(*result), options);
    return reported;
  }

  /// @brief Remove a context and retract what it contributes; false when the context does not exist.
  bool RemoveContext(const std::string& ctx) {
    auto states = store.RemoveContext(ctx);
    if (!states.has_value()) {
      return false;
    }
    index.RetractContext(std::move(*states), options);
    return true;
  }

  events::EventStore store;
  events::CoOccurrenceIndex index;
  events::CoOccurrenceIndex::IngestOptions options;
};

using ItemScores = std::vector<std::pair<std::string, double>>;

/// @brief Whether two scores agree to 1e-12 relative.
inline bool ScoresClose(double lhs, double rhs) {
  return std::abs(lhs - rhs) <= 1e-12 * std::max(std::abs(lhs), std::abs(rhs));
}

/// @brief Every popularity score by brute-force sort: score descending, then ascending id.
inline ItemScores SortedItemScores(const events::CoOccurrenceIndex& index) {
  ItemScores all = index.GetAllItemScores();
  std::sort(all.begin(), all.end(), [](const auto& lhs, const auto& rhs) {
    if (lhs.second != rhs.second) {
      return lhs.second > rhs.second;
    }
    return lhs.first < rhs.first;
  });
  return all;
}

/**
 * @brief Expect @p actual to be the best @p count entries of @p sorted
 *
 * Scores must agree at every rank. Ids inside a run of equal scores may come
 * in any order: the index ranks by stored value, and two stored values can
 * round to one effective score.
 */
inline void ExpectTopItems(const ItemScores& actual, const ItemScores& sorted, size_t count) {
  const size_t expected_size = std::min(count, sorted.size());
  ASSERT_EQ(actual.size(), expected_size);
  size_t begin = 0;
  while (begin < expected_size) {
    size_t end = begin + 1;
    while (end < sorted.size() && ScoresClose(sorted[end].second, sorted[end - 1].second)) {
      ++end;
    }
    std::vector<std::string> run_ids;
    for (size_t i = begin; i < end; ++i) {
      run_ids.push_back(sorted[i].first);
    }
    std::sort(run_ids.begin(), run_ids.end());
    const size_t checked_end = std::min(end, expected_size);
    for (size_t i = begin; i < checked_end; ++i) {
      EXPECT_TRUE(ScoresClose(actual[i].second, sorted[i].second))
          << "rank " << i << ": " << actual[i].second << " vs " << sorted[i].second;
      EXPECT_TRUE(std::binary_search(run_ids.begin(), run_ids.end(), actual[i].first))
          << "rank " << i << " holds " << actual[i].first;
    }
    begin = end;
  }
  std::vector<std::string> ids;
  for (const auto& entry : actual) {
    ids.push_back(entry.first);
  }
  std::sort(ids.begin(), ids.end());
  EXPECT_EQ(std::adjacent_find(ids.begin(), ids.end()), ids.end()) << "an item is listed twice";
}

}  // namespace nvecd::test
