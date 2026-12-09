/**
 * @file similarity_result.h
 * @brief Similarity search result type
 *
 * Separated from similarity_engine.h to avoid circular dependencies
 * (cache module needs SimilarityResult but not the full engine).
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nvecd::similarity {

/// Search modes accepted by SIM and REC (mode=) and the HTTP mode field.
inline constexpr std::string_view kSearchModeEvents = "events";
inline constexpr std::string_view kSearchModeVectors = "vectors";
inline constexpr std::string_view kSearchModeFusion = "fusion";

/// Mode TOP reports in DEBUG and the HTTP /top response; a label, not a SIM mode.
inline constexpr std::string_view kSearchModePopularity = "popularity";

/**
 * @brief Similarity search result
 */
struct SimilarityResult {
  std::string item_id;  ///< Item ID
  float score{0.0F};    ///< Similarity score (higher = more similar)

  SimilarityResult() = default;
  SimilarityResult(std::string item_id_, float score_) : item_id(std::move(item_id_)), score(score_) {}

  /**
   * @brief Compare for sorting (descending by score)
   *
   * Ties on score are broken by item_id (ascending) so that ordering is
   * deterministic across runs and nodes regardless of insertion order.
   */
  bool operator<(const SimilarityResult& other) const {
    if (score != other.score) {
      return score > other.score;  // Primary: descending score
    }
    return item_id < other.item_id;  // Secondary: ascending id for stable order
  }
};

/**
 * @brief How one returned score was assembled from its sources
 *
 * A source that produced no candidate for the row leaves its fields unset.
 * event_score is the co-occurrence score after any events_norm normalization.
 * The *_norm values are the ones the score was summed from: min-max values or
 * reciprocal ranks by fusion method, equal to the raw score when only one
 * source contributed. The weights are the effective
 * ones after resolution, so score == event_weight * event_score_normalized +
 * vector_weight * vector_score_normalized over the fields that are set.
 */
struct ScoreBreakdown {
  std::optional<float> event_score;              ///< Raw event (co-occurrence) score
  std::optional<float> event_score_normalized;   ///< Event score as summed into the result
  std::optional<float> vector_score;             ///< Raw vector similarity
  std::optional<float> vector_score_normalized;  ///< Vector score as summed into the result
  float event_weight = 0.0F;                     ///< Effective event weight
  float vector_weight = 0.0F;                    ///< Effective vector weight
  std::vector<std::string> seeds;  ///< Context searches only: contributing seeds, largest contribution first
};

/**
 * @brief Results of a search, with an optional per-row breakdown
 */
struct SearchResults {
  std::vector<SimilarityResult> results;   ///< Sorted by score descending, then id ascending
  std::vector<ScoreBreakdown> breakdown;   ///< Aligned with results when explain was requested, else empty
  std::vector<SimilarityResult> explored;  ///< Exploration rows: similarity to the context, descending, then id
};

}  // namespace nvecd::similarity
