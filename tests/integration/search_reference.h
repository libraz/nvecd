/**
 * @file search_reference.h
 * @brief Shared reference helpers for search integration tests
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

namespace nvecd::test {

// Above 1024, this tolerance is below one float step, so scores must match exactly.
inline constexpr double kWireScoreTolerance = 0.00011;

// SimilarityEngine::NormalizeScores treats a float range below this as all-equal.
inline constexpr float kMinimumScoreRange = 1.0e-4F;

template <typename Score>
struct ScoredRow {
  std::string id;
  Score score{};
};

template <typename Score>
bool ScoreOrder(const ScoredRow<Score>& left, const ScoredRow<Score>& right) {
  if (left.score != right.score) {
    return left.score > right.score;
  }
  return left.id < right.id;
}

template <typename Score>
std::vector<ScoredRow<Score>> NormalizeScores(const std::vector<ScoredRow<Score>>& rows) {
  if (rows.empty()) {
    return {};
  }

  float minimum = static_cast<float>(rows.front().score);
  float maximum = minimum;
  for (const auto& row : rows) {
    const float score = static_cast<float>(row.score);
    minimum = std::min(minimum, score);
    maximum = std::max(maximum, score);
  }

  const float range = maximum - minimum;
  std::vector<ScoredRow<Score>> normalized;
  normalized.reserve(rows.size());
  if (rows.size() <= 1 || range < kMinimumScoreRange) {
    for (const auto& row : rows) {
      normalized.push_back({row.id, static_cast<Score>(std::clamp(static_cast<float>(row.score), 0.0F, 1.0F))});
    }
    return normalized;
  }

  for (const auto& row : rows) {
    const float score = (static_cast<float>(row.score) - minimum) / range;
    normalized.push_back({row.id, static_cast<Score>(score)});
  }
  return normalized;
}

template <typename Score, typename GroupForId>
std::vector<ScoredRow<Score>> ApplyGroupCap(std::vector<ScoredRow<Score>> rows, std::size_t result_limit,
                                            std::size_t group_limit, GroupForId group_for_id) {
  using GroupResult = std::invoke_result_t<GroupForId, const std::string&>;
  using Group = typename GroupResult::value_type;
  std::map<Group, std::size_t> group_counts;
  std::vector<ScoredRow<Score>> selected;
  selected.reserve(result_limit);

  for (const auto& row : rows) {
    if (group_limit > 0) {
      const auto group = group_for_id(row.id);
      if (group && group_counts[*group] >= group_limit) {
        continue;
      }
      if (group) {
        ++group_counts[*group];
      }
    }

    selected.push_back(row);
    if (selected.size() == result_limit) {
      break;
    }
  }
  return selected;
}

}  // namespace nvecd::test
