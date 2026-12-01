/**
 * @file index_ingest.h
 * @brief Applies what the event store reports for one event to the co-occurrence index
 *
 * The store decides what an event changed and which states it dropped; the
 * server and the test feed hand that report to the index through
 * ApplyIngestResult, so the order of the updates is defined once. The snapshot
 * loader shares MakeIngestOptions.
 */

#pragma once

#include <utility>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"

namespace nvecd::events {

/// Temporal and negative-signal options an index update takes from the events configuration.
inline CoOccurrenceIndex::IngestOptions MakeIngestOptions(const config::EventsConfig& events) {
  CoOccurrenceIndex::IngestOptions options;
  options.temporal_enabled = events.temporal_cooccurrence;
  options.half_life_sec = events.temporal_half_life_sec;
  options.negative_signals = events.negative_signals;
  options.negative_weight = events.negative_weight;
  return options;
}

/// Apply what the store reported for one event: the evicted context first, then the transition.
inline void ApplyIngestResult(CoOccurrenceIndex& index, EventStore::IngestResult&& result,
                              const CoOccurrenceIndex::IngestOptions& options) {
  if (!result.evicted_context.empty()) {
    index.RetractContext(std::move(result.evicted_context), options);
  }
  if (result.transition.has_value()) {
    index.ApplyTransition(*result.transition, options);
  }
}

}  // namespace nvecd::events
