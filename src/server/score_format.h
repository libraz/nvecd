/**
 * @file score_format.h
 * @brief Shared similarity-score formatting policy for all server surfaces
 *
 * A single formatting policy keeps SIM/SIMV scores identical across the TCP
 * dispatcher and the HTTP server. Without it, the TCP path used the default
 * ostream precision while the HTTP path used nlohmann's shortest-round-trip
 * representation, so the same score could render with a different number of
 * digits depending on the surface.
 */

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "similarity/similarity_result.h"

namespace nvecd::server {

/**
 * @brief Number of decimal places used when rendering similarity scores.
 *
 * Matches the documented protocol output (fixed 4 decimal places, e.g.
 * "0.9245"). Keeping it as a named constant lets both surfaces share the exact
 * same precision policy.
 */
inline constexpr int kScorePrecision = 4;

namespace detail {

// Sign, every integer digit of the largest finite float, point, decimals, NUL.
inline constexpr size_t kScoreBufferSize =
    1 + (std::numeric_limits<float>::max_exponent10 + 1) + 1 + kScorePrecision + 1;

/// Render @p score into a fixed-size buffer; the single source of the score text.
inline std::array<char, kScoreBufferSize> RenderScore(float score) {
  std::array<char, kScoreBufferSize> buffer{};
  std::snprintf(buffer.data(), buffer.size(), "%.*f", kScorePrecision, static_cast<double>(score));
  return buffer;
}

}  // namespace detail

/**
 * @brief Format a similarity score with the shared fixed-precision policy.
 *
 * Renders @p score with exactly ::kScorePrecision decimal places so that
 * identical scores produce byte-identical text on every surface.
 *
 * @param score Similarity score to format
 * @return Fixed-point decimal string (e.g. "0.9245")
 */
inline std::string FormatScore(float score) {
  return std::string(detail::RenderScore(score).data());
}

/**
 * @brief Round a similarity score to the shared fixed precision.
 *
 * Returns the value FormatScore's text denotes, parsed back from the same
 * rendering, so a JSON score always equals the TCP text, midpoints included
 * (0.03125 is 0.0312 on both). A non-finite score is returned unchanged.
 *
 * @param score Similarity score to round
 * @return Score rounded to the shared precision
 */
inline double RoundScore(float score) {
  if (!std::isfinite(score)) {
    return static_cast<double>(score);
  }
  return std::strtod(detail::RenderScore(score).data(), nullptr);
}

/// Visit the numeric explain components in wire order.
template <typename Visitor>
inline void ForEachExplainComponent(const similarity::ScoreBreakdown& breakdown, Visitor visit) {
  if (breakdown.event_score) {
    visit("event_score", *breakdown.event_score);
  }
  if (breakdown.event_score_normalized) {
    visit("event_score_normalized", *breakdown.event_score_normalized);
  }
  if (breakdown.vector_score) {
    visit("vector_score", *breakdown.vector_score);
  }
  if (breakdown.vector_score_normalized) {
    visit("vector_score_normalized", *breakdown.vector_score_normalized);
  }
  visit("event_weight", breakdown.event_weight);
  visit("vector_weight", breakdown.vector_weight);
}

}  // namespace nvecd::server
