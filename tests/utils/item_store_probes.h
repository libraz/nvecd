/**
 * @file item_store_probes.h
 * @brief Shared test probes for event and co-occurrence stores
 */

#pragma once

#include <algorithm>
#include <string>

#include "events/co_occurrence_index.h"
#include "events/event_store.h"

namespace nvecd::test {

inline bool HasItemScore(const events::CoOccurrenceIndex& index, const std::string& id) {
  const auto scores = index.GetAllItemScores();
  return std::any_of(scores.begin(), scores.end(), [&id](const auto& entry) { return entry.first == id; });
}

inline bool BufferHolds(const events::EventStore& store, const std::string& ctx, const std::string& id) {
  const auto events = store.GetEvents(ctx);
  return std::any_of(events.begin(), events.end(), [&id](const auto& event) { return event.item_id == id; });
}

}  // namespace nvecd::test
