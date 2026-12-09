/**
 * @file query_execution.cpp
 * @brief Surface-neutral read path: cached and uncached searches and context state reads
 */

#include "server/query_execution.h"

#include <chrono>
#include <optional>

#include "cache/cache_key.h"
#include "cache/cache_key_generator.h"
#include "cache/similarity_cache.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "similarity/similarity_engine.h"
#include "similarity/similarity_result.h"
#include "utils/error.h"

namespace nvecd::server {

namespace {

/// Store generations a cached search result depends on. Dataset replacement is
/// always included because a staged LOAD can replace the underlying counters.
struct SearchGenerations {
  uint64_t cooccurrence = 0;
  uint64_t vector = 0;
  uint64_t metadata = 0;
  uint64_t dataset = 0;
  uint64_t popularity = 0;

  bool operator==(const SearchGenerations& other) const {
    return cooccurrence == other.cooccurrence && vector == other.vector && metadata == other.metadata &&
           dataset == other.dataset && popularity == other.popularity;
  }
};

/// Capture only the stores used by the selected search mode. Metadata affects
/// results only when the query carries a metadata filter or a diversify cap;
/// popularity only when event scores are normalized by it.
SearchGenerations CaptureGenerations(const HandlerContext& ctx, bool by_vector, const std::string& mode,
                                     bool has_metadata_dependency, const std::string& events_norm) {
  SearchGenerations generations;
  if (by_vector || mode != similarity::kSearchModeEvents) {
    generations.vector = ctx.vector_generation.load(std::memory_order_acquire);
  }
  if (!by_vector && mode != similarity::kSearchModeVectors && ctx.co_index != nullptr) {
    generations.cooccurrence = ctx.co_index->GetGeneration();
    if (events_norm != kEventsNormNone) {
      generations.popularity = ctx.co_index->GetPopularityGeneration();
    }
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

/// Copy engine or cached rows into the outcome, dropping rows below a set min_score together
/// with their breakdowns so the two stay aligned.
void FillOutcome(SearchOutcome& outcome, const similarity::SearchResults& searched, std::optional<float> min_score) {
  const bool explained = searched.breakdown.size() == searched.results.size();
  outcome.results.reserve(searched.results.size());
  for (size_t i = 0; i < searched.results.size(); ++i) {
    const auto& row = searched.results[i];
    if (min_score.has_value() && row.score < *min_score) {
      continue;
    }
    outcome.results.emplace_back(row.item_id, row.score);
    if (explained) {
      outcome.explain.push_back(searched.breakdown[i]);
    }
  }
  outcome.candidate_count = searched.results.size();
  // Explored rows are on another scale, so min_score never applies to them.
  outcome.explored.reserve(searched.explored.size());
  for (const auto& row : searched.explored) {
    outcome.explored.emplace_back(row.item_id, row.score);
  }
}

similarity::RecMode ToRecMode(const std::string& mode) {
  if (mode == similarity::kSearchModeEvents) {
    return similarity::RecMode::kEvents;
  }
  if (mode == similarity::kSearchModeVectors) {
    return similarity::RecMode::kVectors;
  }
  return similarity::RecMode::kFusion;
}

events::EdgeNorm ToEdgeNorm(const std::string& events_norm) {
  return events_norm == kEventsNormPopularity ? events::EdgeNorm::kPopularity : events::EdgeNorm::kNone;
}

similarity::FusionMethod ToFusionMethod(const std::string& fusion) {
  return fusion == kFusionRrf ? similarity::FusionMethod::kRrf : similarity::FusionMethod::kLinear;
}

similarity::SearchOptions MakeSearchOptions(const Command& cmd) {
  similarity::SearchOptions options;
  options.filter = cmd.filter;
  options.excluded_ids.insert(cmd.exclude_ids.begin(), cmd.exclude_ids.end());
  options.diversify = cmd.diversify;
  options.explain = cmd.explain;
  options.events_norm = ToEdgeNorm(cmd.events_norm);
  options.fusion = ToFusionMethod(cmd.fusion_method);
  return options;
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
      query.max_seeds = cmd.max_seeds;
      query.exclude_seen = cmd.exclude_seen;
      if (cmd.explore.has_value()) {
        query.explore = similarity::ExploreSpec{cmd.explore->ratio, cmd.explore->max_popularity};
      }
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
    captured = CaptureGenerations(ctx, by_vector, cmd.mode, depends_on_metadata, cmd.events_norm);
    cache_key =
        by_vector
            ? cache::GenerateSimvCacheKey({cmd.vector, cmd.top_k, captured.vector, cmd.filter_expr, captured.metadata,
                                           captured.dataset, cmd.diversify})
            : cache::GenerateSimCacheKey({cmd.id, cmd.top_k, cmd.mode, cmd.adaptive, captured.cooccurrence,
                                          captured.vector, cmd.filter_expr, captured.metadata, captured.dataset,
                                          cmd.diversify, cmd.events_norm, cmd.fusion_method, captured.popularity});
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
  } else if (cmd.mode == similarity::kSearchModeEvents) {
    searched = ctx.similarity_engine->SearchByIdEvents(cmd.id, cmd.top_k, search_options);
  } else if (cmd.mode == similarity::kSearchModeVectors) {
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
    const auto generation_guard = ctx.LockWriteGate();
    if (cache_ptr == ctx.cache.load(std::memory_order_acquire) && cache_ptr->IsEnabled() &&
        captured == CaptureGenerations(ctx, by_vector, cmd.mode, depends_on_metadata, cmd.events_norm)) {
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

std::string_view ReportedSearchMode(const Command& cmd) {
  if (cmd.type == CommandType::kSimv) {
    return similarity::kSearchModeVectors;
  }
  if (cmd.type == CommandType::kTop) {
    return similarity::kSearchModePopularity;
  }
  return cmd.mode;
}

}  // namespace nvecd::server
