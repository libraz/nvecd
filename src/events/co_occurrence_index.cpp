/**
 * @file co_occurrence_index.cpp
 * @brief Co-occurrence index implementation
 */

#include "events/co_occurrence_index.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <iterator>
#include <mutex>

#include "events/id_validation.h"
#include "utils/container_memory.h"

namespace nvecd::events {

namespace {

/// Smallest temporal weight a pair keeps however far apart its timestamps are.
constexpr double kMinTemporalWeight = 1e-6;

/// Subtract @p amount from @p value: a positive value stops at zero, a non-positive one keeps falling.
double SaturatingSubtract(double value, double amount) {
  return value > 0.0 ? std::max(0.0, value - amount) : value - amount;
}

utils::Unexpected<utils::Error> IndexError(const std::string& message) {
  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventCoOccurrenceError, message));
}

}  // namespace

utils::Expected<ValidatedEdge, utils::Error> CoOccurrenceEdgeValidator::Validate(const std::string& item1,
                                                                                 const std::string& item2,
                                                                                 double score) {
  auto item1_valid = ValidateIdentifier("ID", item1);
  if (!item1_valid) {
    return utils::MakeUnexpected(item1_valid.error());
  }
  auto item2_valid = ValidateIdentifier("ID", item2);
  if (!item2_valid) {
    return utils::MakeUnexpected(item2_valid.error());
  }
  if (item1 == item2) {
    return IndexError("Co-occurrence edge cannot join an item to itself: " + item1);
  }
  if (!std::isfinite(score)) {
    return IndexError("Co-occurrence score must be finite");
  }

  return ValidatedEdge(CoOccurrenceEdge{item1, item2, score});
}

CoOccurrenceIndex::CoOccurrenceIndex(const Config& config) : config_(config) {}

double CoOccurrenceIndex::EdgeThreshold() const {
  return config_.min_support > 0.0F ? static_cast<double>(config_.min_support) : kMinEdgeMagnitude;
}

double CoOccurrenceIndex::RowFactorLocked(const Row& row) const {
  return row.decay_log == decay_log_ ? 1.0 : std::exp(row.decay_log - decay_log_);
}

bool CoOccurrenceIndex::EffectiveEdge(double stored, double factor, double* effective) const {
  *effective = stored * factor;
  return !(std::abs(*effective) < EdgeThreshold());
}

double CoOccurrenceIndex::ItemScoreFactorLocked() const {
  return std::exp(popularity_base_log_ - decay_log_);
}

bool CoOccurrenceIndex::EffectiveItemScore(double stored, double factor, double* effective) {
  *effective = stored * factor;
  return *effective > kMinItemScore;
}

double CoOccurrenceIndex::DecayFactorSinceLocked(double position) const {
  if (position <= floor_log_) {
    return 0.0;
  }
  return std::exp(position - decay_log_);
}

double CoOccurrenceIndex::PairContributionLocked(const ItemState& first, const ItemState& second, bool temporal_enabled,
                                                 double inv_half_life) const {
  const auto product = static_cast<double>(static_cast<int64_t>(first.score) * second.score);
  if (product == 0.0) {
    return 0.0;
  }
  // The pair exists since the newer of its two states, so that position sets how much is left.
  double value = product * DecayFactorSinceLocked(std::max(first.decay_log, second.decay_log));
  // Equal timestamps weigh exactly one: exp2(-0 * inf) is NaN for a subnormal half-life.
  if (temporal_enabled && first.timestamp != second.timestamp) {
    const uint64_t newer = std::max(first.timestamp, second.timestamp);
    const uint64_t older = std::min(first.timestamp, second.timestamp);
    const auto age = static_cast<double>(newer - older);
    value *= std::max(std::exp2(-age * inv_half_life), kMinTemporalWeight);
  }
  return value;
}

void CoOccurrenceIndex::RescaleRowLocked(const std::string& item_id) {
  auto row_it = co_scores_.find(item_id);
  if (row_it == co_scores_.end() || row_it->second.decay_log == decay_log_) {
    return;
  }

  Row& row = row_it->second;
  const double factor = RowFactorLocked(row);
  for (auto it = row.neighbors.begin(); it != row.neighbors.end();) {
    double effective = 0.0;
    if (EffectiveEdge(it->second, factor, &effective)) {
      it->second = effective;
      ++it;
      continue;
    }
    // The reverse copy lives in another row; erasing it never invalidates this one.
    EraseDirectedLocked(it->first, item_id);
    it = row.neighbors.erase(it);
  }
  row.decay_log = decay_log_;
  if (row.neighbors.empty()) {
    co_scores_.erase(row_it);
  }
}

bool CoOccurrenceIndex::EraseDirectedLocked(const std::string& from, const std::string& to) {
  auto row = co_scores_.find(from);
  if (row == co_scores_.end()) {
    return false;
  }
  const bool erased = row->second.neighbors.erase(to) != 0;
  if (row->second.neighbors.empty()) {
    co_scores_.erase(row);
  }
  return erased;
}

bool CoOccurrenceIndex::AdjustDirectedLocked(const std::string& from, const std::string& to, double sub, double add) {
  auto row = co_scores_.find(from);
  if (row == co_scores_.end()) {
    if (add == 0.0) {
      return false;
    }
    row = co_scores_.try_emplace(from).first;
    row->second.decay_log = decay_log_;
    row->second.neighbors.emplace(to, add);
    return true;
  }

  auto edge = row->second.neighbors.find(to);
  if (edge == row->second.neighbors.end()) {
    if (add == 0.0) {
      return false;
    }
    row->second.neighbors.emplace(to, add);
    return true;
  }

  const double updated = SaturatingSubtract(edge->second, sub) + add;
  if (updated == edge->second) {
    return false;
  }
  edge->second = updated;
  return true;
}

bool CoOccurrenceIndex::OffsetDirectedLocked(const std::string& from, const std::string& to, double delta) {
  auto [row, row_inserted] = co_scores_.try_emplace(from);
  if (row_inserted) {
    row->second.decay_log = decay_log_;
  }
  auto [edge, edge_inserted] = row->second.neighbors.try_emplace(to, 0.0);
  const double updated = edge->second + delta;
  if (updated == edge->second && !edge_inserted) {
    return false;
  }
  edge->second = updated;
  return true;
}

void CoOccurrenceIndex::ApplyTransition(const StateTransition& transition, const IngestOptions& options) {
  std::unique_lock lock(mutex_);
  if (transition.evicted.has_value()) {
    ItemState cleared = *transition.evicted;
    cleared.score = 0;
    // Retracted before the new state is added, so no reader sees one without the other.
    ApplyStateChangeLocked(&*transition.evicted, cleared, transition.others.data(), transition.others.size(), options,
                           false, false);
  }
  ApplyStateChangeLocked(transition.before.has_value() ? &*transition.before : nullptr, transition.after,
                         transition.others.data(), transition.others.size(), options, transition.negative_signal, true);
  if (transition.evicted.has_value() && PruneAffectedLocked({transition.evicted->item_id})) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

void CoOccurrenceIndex::RetractContext(std::vector<ItemState> states, const IngestOptions& options) {
  const size_t count = states.size();
  RetractLeadingStates(std::move(states), count, options);
}

void CoOccurrenceIndex::RetractLeadingStates(std::vector<ItemState> states, size_t count,
                                             const IngestOptions& options) {
  assert(count <= states.size());
  for (size_t i = 0; i < count; ++i) {
    ItemState cleared = states[i];
    cleared.score = 0;
    // One lock per state: readers get in between, and each pair is subtracted by its earlier state.
    std::unique_lock lock(mutex_);
    ApplyStateChangeLocked(&states[i], cleared, states.data() + i + 1, states.size() - i - 1, options, false, false);
  }

  std::vector<std::string> affected_ids;
  affected_ids.reserve(states.size());
  for (auto& state : states) {
    affected_ids.push_back(std::move(state.item_id));
  }
  std::unique_lock lock(mutex_);
  if (PruneAffectedLocked(std::move(affected_ids))) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

void CoOccurrenceIndex::ApplyStateChangeLocked(const ItemState* before, const ItemState& after, const ItemState* others,
                                               size_t other_count, const IngestOptions& options, bool negative_signal,
                                               bool prune_rows) {
  const std::string& item_id = after.item_id;
  // Same identifier rules as the direct writers, so a caller assembling a transition itself cannot
  // introduce a pair the restore path would reject.
  if (!ValidateIdentifier("ID", item_id)) {
    return;
  }

  const double popularity_sub =
      before != nullptr ? static_cast<double>(before->score) * DecayFactorSinceLocked(before->decay_log) : 0.0;
  const double popularity_add = static_cast<double>(after.score) * DecayFactorSinceLocked(after.decay_log);
  AdjustItemScoreLocked(item_id, popularity_sub, popularity_add);

  const bool temporal_enabled = options.temporal_enabled && options.half_life_sec > 0.0;
  const double inv_half_life = temporal_enabled ? 1.0 / options.half_life_sec : 0.0;
  bool state_changed = false;
  std::vector<const std::string*> touched;

  RescaleRowLocked(item_id);
  for (size_t i = 0; i < other_count; ++i) {
    const ItemState& other = others[i];
    if (other.item_id == item_id || !ValidateIdentifier("ID", other.item_id)) {
      continue;
    }
    RescaleRowLocked(other.item_id);

    const double sub =
        before != nullptr ? PairContributionLocked(*before, other, temporal_enabled, inv_half_life) : 0.0;
    const double add = PairContributionLocked(after, other, temporal_enabled, inv_half_life);
    // Covers a pair of zero scores and a timestamp-only change without temporal weighting.
    if (sub == add) {
      continue;
    }
    state_changed = AdjustDirectedLocked(item_id, other.item_id, sub, add) || state_changed;
    state_changed = AdjustDirectedLocked(other.item_id, item_id, sub, add) || state_changed;
    touched.push_back(&other.item_id);
  }

  if (negative_signal && options.negative_signals && config_.negative_max_propagation != 0) {
    for (size_t i = 0; i < other_count; ++i) {
      const ItemState& other = others[i];
      if (other.score <= 0 || other.item_id == item_id || !ValidateIdentifier("ID", other.item_id)) {
        continue;
      }
      // Untracked: no later transition takes this reduction back, and it may push the edge below zero.
      const double reduction = static_cast<double>(other.score) * options.negative_weight;
      if (reduction == 0.0) {
        continue;
      }
      state_changed = OffsetDirectedLocked(item_id, other.item_id, -reduction) || state_changed;
      state_changed = OffsetDirectedLocked(other.item_id, item_id, -reduction) || state_changed;
      touched.push_back(&other.item_id);
    }
  }

  // The changed item's row decides which touched edges are gone, for both directions.
  for (const std::string* other_id : touched) {
    double value = 0.0;
    if (const auto row = co_scores_.find(item_id); row != co_scores_.end()) {
      if (const auto edge = row->second.neighbors.find(*other_id); edge != row->second.neighbors.end()) {
        value = edge->second;
      }
    }
    double effective = 0.0;
    if (!EffectiveEdge(value, 1.0, &effective)) {
      EraseDirectedLocked(item_id, *other_id);
      EraseDirectedLocked(*other_id, item_id);
    }
  }

  if (prune_rows) {
    std::vector<std::string> affected_ids;
    affected_ids.reserve(touched.size() + 1);
    affected_ids.push_back(item_id);
    for (const std::string* other_id : touched) {
      affected_ids.push_back(*other_id);
    }
    state_changed = PruneAffectedLocked(std::move(affected_ids)) || state_changed;
  }
  if (state_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

void CoOccurrenceIndex::AdjustItemScoreLocked(const std::string& item_id, double sub, double add) {
  if (sub == add) {
    return;
  }

  const double to_effective = ItemScoreFactorLocked();
  const double to_stored = std::exp(decay_log_ - popularity_base_log_);
  auto score_it = item_scores_.find(item_id);
  // An entry at or below the threshold is one the sweeper may already have removed, so it counts as absent.
  double effective = 0.0;
  const bool present = score_it != item_scores_.end() && EffectiveItemScore(score_it->second, to_effective, &effective);
  const double updated = (present ? std::max(0.0, score_it->second - sub * to_stored) : 0.0) + add * to_stored;

  if (EffectiveItemScore(updated, to_effective, &effective)) {
    StoreItemScoreLocked(item_id, updated);
  } else if (score_it != item_scores_.end()) {
    EraseItemScoreLocked(score_it);
  }
  MaybeRebuildTopItemsLocked();
}

void CoOccurrenceIndex::StoreItemScoreLocked(const std::string& item_id, double stored) {
  auto [score_it, inserted] = item_scores_.try_emplace(item_id, stored);
  if (inserted) {
    InsertTopItemLocked({stored, &score_it->first});
    return;
  }

  const double previous_value = score_it->second;
  if (previous_value == stored) {
    return;
  }
  const TopItemEntry previous{previous_value, &score_it->first};
  const TopItemEntry updated{stored, &score_it->first};
  if (!InTopItemsLocked(previous)) {
    score_it->second = stored;
    if (stored > previous_value) {
      InsertTopItemLocked(updated);
    }
    return;
  }

  // A raised entry stays; a lowered one stays only while it still ranks no worse than the worst other
  // entry, because how it compares with the items outside the set is unknown.
  bool keep = stored > previous_value || top_items_.size() == item_scores_.size();
  if (!keep) {
    auto worst_other = std::prev(top_items_.end());
    if (worst_other->second == previous.second) {
      keep = false;
    } else {
      keep = !Better{}(*worst_other, updated);
    }
  }

  auto node = top_items_.extract(previous);
  score_it->second = stored;
  if (keep) {
    // Reposition without reallocating the node.
    node.value() = updated;
    top_items_.insert(std::move(node));
  }
}

void CoOccurrenceIndex::EraseItemScoreLocked(std::unordered_map<std::string, double>::iterator score_it) {
  const TopItemEntry entry{score_it->second, &score_it->first};
  if (InTopItemsLocked(entry)) {
    top_items_.erase(entry);
  }
  item_scores_.erase(score_it);
}

bool CoOccurrenceIndex::PruneAffectedLocked(std::vector<std::string> affected_ids) {
  if (config_.max_neighbors_per_item == 0 && !(config_.min_support > 0.0F)) {
    return false;
  }
  std::sort(affected_ids.begin(), affected_ids.end());
  affected_ids.erase(std::unique(affected_ids.begin(), affected_ids.end()), affected_ids.end());
  bool changed = false;
  for (const auto& item_id : affected_ids) {
    changed = PruneItemLocked(item_id) || changed;
  }
  return changed;
}

size_t CoOccurrenceIndex::GetNeighborCount(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  auto it = co_scores_.find(item_id);
  if (it == co_scores_.end()) {
    return 0;
  }
  const double factor = RowFactorLocked(it->second);
  return static_cast<size_t>(
      std::count_if(it->second.neighbors.begin(), it->second.neighbors.end(), [&](const auto& entry) {
        double effective = 0.0;
        return EffectiveEdge(entry.second, factor, &effective);
      }));
}

size_t CoOccurrenceIndex::GetPositiveNeighborCount(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  auto it = co_scores_.find(item_id);
  if (it == co_scores_.end()) {
    return 0;
  }
  const double factor = RowFactorLocked(it->second);
  return static_cast<size_t>(
      std::count_if(it->second.neighbors.begin(), it->second.neighbors.end(), [&](const auto& entry) {
        double effective = 0.0;
        return EffectiveEdge(entry.second, factor, &effective) && effective > 0.0;
      }));
}

std::vector<std::pair<std::string, float>> CoOccurrenceIndex::GetSimilar(const std::string& item_id, int top_k) const {
  if (top_k <= 0) {
    return {};
  }

  std::shared_lock lock(mutex_);

  auto iter = co_scores_.find(item_id);
  if (iter == co_scores_.end()) {
    return {};
  }

  // Rank by pointer so only the kept neighbours are copied. One factor covers the row, so the
  // effective values order exactly as the stored ones do.
  const double factor = RowFactorLocked(iter->second);
  std::vector<std::pair<double, const std::string*>> ranked;
  ranked.reserve(iter->second.neighbors.size());

  for (const auto& [other_id, stored] : iter->second.neighbors) {
    double effective = 0.0;
    if (EffectiveEdge(stored, factor, &effective) && effective > 0.0) {  // Only include positive scores
      ranked.emplace_back(effective, &other_id);
    }
  }

  // Score descending, ties by ascending id: the selected set at the top-k
  // boundary must not depend on hash iteration order.
  const size_t keep = std::min(ranked.size(), static_cast<size_t>(top_k));
  std::partial_sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(keep), ranked.end(),
                    [](const auto& lhs, const auto& rhs) {
                      if (lhs.first != rhs.first) {
                        return lhs.first > rhs.first;
                      }
                      return *lhs.second < *rhs.second;
                    });

  std::vector<std::pair<std::string, float>> results;
  results.reserve(keep);
  for (size_t i = 0; i < keep; ++i) {
    results.emplace_back(*ranked[i].second, static_cast<float>(ranked[i].first));
  }
  return results;
}

float CoOccurrenceIndex::GetScore(const std::string& item_id_1, const std::string& item_id_2) const {
  std::shared_lock lock(mutex_);

  auto iter1 = co_scores_.find(item_id_1);
  if (iter1 == co_scores_.end()) {
    return 0.0F;
  }

  auto iter2 = iter1->second.neighbors.find(item_id_2);
  if (iter2 == iter1->second.neighbors.end()) {
    return 0.0F;
  }

  double effective = 0.0;
  if (!EffectiveEdge(iter2->second, RowFactorLocked(iter1->second), &effective)) {
    return 0.0F;
  }
  return static_cast<float>(effective);
}

void CoOccurrenceIndex::ApplyDecay(double alpha, uint64_t decay_time_sec) {
  if (!IsValidDecayAlpha(alpha)) {
    return;  // Invalid alpha, skip decay
  }

  std::unique_lock lock(mutex_);
  const auto started = std::chrono::steady_clock::now();
  last_decay_time_ = std::max(last_decay_time_, decay_time_sec);
  if (alpha == 1.0) {
    return;
  }

  if (alpha == 0.0) {
    const bool had_edges = !co_scores_.empty();
    top_items_.clear();
    item_scores_.clear();
    co_scores_.clear();
    // Every state stamped so far now sits at or below the floor and retracts nothing.
    floor_log_ = decay_log_;
    decay_log_ += 1.0;
    popularity_base_log_ = decay_log_;
    if (had_edges) {
      generation_.fetch_add(1, std::memory_order_release);
    }
  } else {
    decay_log_ -= std::log(alpha);
    if (!co_scores_.empty()) {
      generation_.fetch_add(1, std::memory_order_release);
    }
    // Stored popularity grows with the gap; move the base before exp() of the gap can overflow.
    if (decay_log_ - popularity_base_log_ > kPopularityRebaseLog) {
      const double factor = ItemScoreFactorLocked();
      for (auto& [item_id, stored] : item_scores_) {
        stored *= factor;
      }
      popularity_base_log_ = decay_log_;
      // Rounding can tie scores that differed, so the order is rebuilt rather than rescaled.
      RebuildTopItemsLocked();
    }
  }

  ++decay_runs_;
  last_decay_duration_us_ = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
}

double CoOccurrenceIndex::GetDecayLog() const {
  std::shared_lock lock(mutex_);
  return decay_log_;
}

uint64_t CoOccurrenceIndex::GetLastDecayTime() const {
  std::shared_lock lock(mutex_);
  return last_decay_time_;
}

void CoOccurrenceIndex::SweepSlice(std::chrono::microseconds budget) {
  std::unique_lock lock(mutex_);
  const auto deadline = std::chrono::steady_clock::now() + budget;
  std::vector<std::string> keys;
  bool items_removed = false;

  // At least one bucket per call, so a pass always makes progress.
  do {
    keys.clear();
    if (!sweep_in_items_) {
      // A rehash moved the rows, so positions already visited mean nothing.
      if (co_scores_.bucket_count() != sweep_row_buckets_) {
        sweep_row_buckets_ = co_scores_.bucket_count();
        sweep_row_cursor_ = 0;
      }
      if (sweep_row_cursor_ >= sweep_row_buckets_) {
        sweep_in_items_ = true;
        sweep_item_buckets_ = item_scores_.bucket_count();
        sweep_item_cursor_ = 0;
        continue;
      }
      // Keys are copied: removing a reverse edge can erase another row of this bucket.
      for (auto it = co_scores_.begin(sweep_row_cursor_); it != co_scores_.end(sweep_row_cursor_); ++it) {
        keys.push_back(it->first);
      }
      for (const auto& item_id : keys) {
        sweep_removed_ += SweepRowLocked(item_id);
      }
      ++sweep_row_cursor_;
      continue;
    }

    if (item_scores_.bucket_count() != sweep_item_buckets_) {
      sweep_item_buckets_ = item_scores_.bucket_count();
      sweep_item_cursor_ = 0;
    }
    if (sweep_item_cursor_ >= sweep_item_buckets_) {
      sweep_in_items_ = false;
      sweep_row_cursor_ = 0;
      ++sweep_passes_;
      break;
    }
    for (auto it = item_scores_.begin(sweep_item_cursor_); it != item_scores_.end(sweep_item_cursor_); ++it) {
      keys.push_back(it->first);
    }
    const double factor = ItemScoreFactorLocked();
    for (const auto& item_id : keys) {
      const auto score_it = item_scores_.find(item_id);
      double effective = 0.0;
      if (!EffectiveItemScore(score_it->second, factor, &effective)) {
        EraseItemScoreLocked(score_it);
        items_removed = true;
      }
    }
    ++sweep_item_cursor_;
  } while (std::chrono::steady_clock::now() < deadline);

  if (items_removed) {
    MaybeRebuildTopItemsLocked();
  }
}

size_t CoOccurrenceIndex::SweepRowLocked(const std::string& item_id) {
  auto row = co_scores_.find(item_id);
  if (row == co_scores_.end()) {
    return 0;
  }

  size_t removed = 0;
  auto& neighbors = row->second.neighbors;
  const double factor = RowFactorLocked(row->second);
  for (auto it = neighbors.begin(); it != neighbors.end();) {
    double effective = 0.0;
    if (EffectiveEdge(it->second, factor, &effective)) {
      ++it;
      continue;
    }
    removed += EraseDirectedLocked(it->first, item_id) ? 2 : 1;
    it = neighbors.erase(it);
  }
  if (neighbors.empty()) {
    co_scores_.erase(row);
  }
  return removed;
}

size_t CoOccurrenceIndex::GetItemCount() const {
  std::shared_lock lock(mutex_);
  return co_scores_.size();
}

bool CoOccurrenceIndex::RemoveItem(const std::string& item_id) {
  std::unique_lock lock(mutex_);
  bool edges_changed = false;
  auto row = co_scores_.find(item_id);
  if (row != co_scores_.end()) {
    for (const auto& [neighbor_id, stored] : row->second.neighbors) {
      EraseDirectedLocked(neighbor_id, item_id);
    }
    // Erasing other rows never invalidates this iterator.
    co_scores_.erase(row);
    edges_changed = true;
  }
  bool score_removed = false;
  if (auto score_it = item_scores_.find(item_id); score_it != item_scores_.end()) {
    EraseItemScoreLocked(score_it);
    score_removed = true;
    MaybeRebuildTopItemsLocked();
  }
  if (edges_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
  return edges_changed || score_removed;
}

WeightedNeighborSums CoOccurrenceIndex::GetWeightedNeighborSums(const std::vector<SeedWeight>& seeds,
                                                                bool with_contributions) const {
  WeightedNeighborSums result;
  std::shared_lock lock(mutex_);
  for (const auto& seed : seeds) {
    auto row = co_scores_.find(seed.item_id);
    if (row == co_scores_.end()) {
      continue;
    }
    // Rows sit at different positions, so each seed's row brings its own factor.
    const double factor = RowFactorLocked(row->second);
    for (const auto& [neighbor_id, stored] : row->second.neighbors) {
      double effective = 0.0;
      if (!EffectiveEdge(stored, factor, &effective) || !(effective > 0.0)) {
        continue;
      }
      const double value = seed.weight * effective;
      result.sums[neighbor_id] += value;
      if (with_contributions) {
        result.contributions[neighbor_id].push_back(SeedContribution{seed.item_id, value});
      }
    }
  }
  return result;
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetTopItems(size_t max_items) const {
  if (max_items == 0) {
    return {};
  }

  std::shared_lock lock(mutex_);
  const double factor = ItemScoreFactorLocked();
  std::vector<std::pair<std::string, double>> results;
  // Entries are ordered, so the first one at or below the threshold ends the list.
  if (max_items <= top_items_.size() || top_items_.size() == item_scores_.size()) {
    const size_t count = std::min(max_items, top_items_.size());
    results.reserve(count);
    for (auto entry = top_items_.begin(); results.size() < count; ++entry) {
      double effective = 0.0;
      if (!EffectiveItemScore(entry->first, factor, &effective)) {
        break;
      }
      results.emplace_back(*entry->second, effective);
    }
    return results;
  }

  const auto best = SelectTopItemsLocked(max_items);
  results.reserve(best.size());
  for (const auto& [stored, item_id] : best) {
    double effective = 0.0;
    if (!EffectiveItemScore(stored, factor, &effective)) {
      break;
    }
    results.emplace_back(*item_id, effective);
  }
  return results;
}

std::vector<CoOccurrenceIndex::TopItemEntry> CoOccurrenceIndex::SelectTopItemsLocked(size_t max_items) const {
  // The heap keeps the worst kept entry on top.
  const Better better{};
  std::vector<TopItemEntry> heap;
  heap.reserve(std::min(max_items, item_scores_.size()));
  for (const auto& [item_id, score] : item_scores_) {
    const TopItemEntry entry{score, &item_id};
    if (heap.size() < max_items) {
      heap.push_back(entry);
      std::push_heap(heap.begin(), heap.end(), better);
    } else if (better(entry, heap.front())) {
      std::pop_heap(heap.begin(), heap.end(), better);
      heap.back() = entry;
      std::push_heap(heap.begin(), heap.end(), better);
    }
  }
  std::sort(heap.begin(), heap.end(), better);
  return heap;
}

bool CoOccurrenceIndex::InTopItemsLocked(const TopItemEntry& entry) const {
  if (top_items_.empty()) {
    return false;
  }
  // The order is total and every outside entry ranks below the worst, so anything not worse than it is inside.
  return top_items_.size() == item_scores_.size() || !Better{}(*top_items_.rbegin(), entry);
}

void CoOccurrenceIndex::InsertTopItemLocked(const TopItemEntry& entry) {
  // The entry is already in item_scores_, so a set one short of it holds every other item.
  const bool holds_every_other = top_items_.size() + 1 == item_scores_.size();
  if (!holds_every_other && (top_items_.empty() || !Better{}(entry, *top_items_.rbegin()))) {
    return;
  }
  top_items_.insert(entry);
  if (top_items_.size() > kTopItemsCacheCapacity) {
    top_items_.erase(std::prev(top_items_.end()));
  }
}

void CoOccurrenceIndex::MaybeRebuildTopItemsLocked() {
  if (top_items_.size() < item_scores_.size() && top_items_.size() + kTopItemsRebuildSlack < kTopItemsCacheCapacity) {
    RebuildTopItemsLocked();
  }
}

void CoOccurrenceIndex::RebuildTopItemsLocked() {
  top_items_.clear();
  const auto best = SelectTopItemsLocked(kTopItemsCacheCapacity);
  top_items_.insert(best.begin(), best.end());
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetAllItemScores() const {
  std::shared_lock lock(mutex_);
  const double factor = ItemScoreFactorLocked();
  std::vector<std::pair<std::string, double>> scores;
  scores.reserve(item_scores_.size());
  for (const auto& [item_id, stored] : item_scores_) {
    double effective = 0.0;
    if (EffectiveItemScore(stored, factor, &effective)) {
      scores.emplace_back(item_id, effective);
    }
  }
  std::sort(scores.begin(), scores.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  return scores;
}

void CoOccurrenceIndex::RestoreItemScore(const std::string& item_id, double score) {
  std::unique_lock lock(mutex_);
  StoreItemScoreLocked(item_id, score * std::exp(decay_log_ - popularity_base_log_));
  MaybeRebuildTopItemsLocked();
}

size_t CoOccurrenceIndex::GetItemScoreCount() const {
  std::shared_lock lock(mutex_);
  return item_scores_.size();
}

std::vector<std::pair<std::string, float>> CoOccurrenceIndex::GetAllNeighbors(const std::string& item_id) const {
  std::shared_lock lock(mutex_);

  auto iter = co_scores_.find(item_id);
  if (iter == co_scores_.end()) {
    return {};
  }

  const double factor = RowFactorLocked(iter->second);
  std::vector<std::pair<std::string, float>> results;
  results.reserve(iter->second.neighbors.size());
  for (const auto& [other_id, stored] : iter->second.neighbors) {
    double effective = 0.0;
    if (EffectiveEdge(stored, factor, &effective)) {
      results.emplace_back(other_id, static_cast<float>(effective));
    }
  }
  return results;
}

utils::Expected<void, utils::Error> CoOccurrenceIndex::SetScore(const std::string& item1, const std::string& item2,
                                                                double score) {
  auto validated = CoOccurrenceEdgeValidator::Validate(item1, item2, score);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  SetValidatedScore(*validated);
  return {};
}

void CoOccurrenceIndex::SetValidatedScore(const ValidatedEdge& edge) {
  std::unique_lock lock(mutex_);
  RescaleRowLocked(edge->item1);
  RescaleRowLocked(edge->item2);

  const auto stored_equals = [this, &edge](const std::string& from, const std::string& to) {
    const auto row = co_scores_.find(from);
    if (row == co_scores_.end()) {
      return false;
    }
    const auto found = row->second.neighbors.find(to);
    return found != row->second.neighbors.end() && found->second == edge->score;
  };
  if (stored_equals(edge->item1, edge->item2) && stored_equals(edge->item2, edge->item1)) {
    return;
  }

  const auto store = [this, &edge](const std::string& from, const std::string& to) {
    auto [row, inserted] = co_scores_.try_emplace(from);
    if (inserted) {
      row->second.decay_log = decay_log_;
    }
    row->second.neighbors[to] = edge->score;
  };
  store(edge->item1, edge->item2);
  store(edge->item2, edge->item1);
  generation_.fetch_add(1, std::memory_order_release);
}

void CoOccurrenceIndex::Prune() {
  std::unique_lock lock(mutex_);

  // Collect item IDs first (iteration will modify the map)
  std::vector<std::string> items;
  items.reserve(co_scores_.size());
  for (const auto& [id, _] : co_scores_) {
    items.push_back(id);
  }

  bool state_changed = false;
  for (const auto& id : items) {
    state_changed = PruneItemLocked(id) || state_changed;
  }

  if (state_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

bool CoOccurrenceIndex::PruneItemLocked(const std::string& item_id) {
  auto it = co_scores_.find(item_id);
  if (it == co_scores_.end()) {
    return false;
  }

  auto& neighbors = it->second.neighbors;
  const double factor = RowFactorLocked(it->second);

  // Readers already treat these as absent, so dropping them is not a visible change.
  for (auto nit = neighbors.begin(); nit != neighbors.end();) {
    double effective = 0.0;
    if (EffectiveEdge(nit->second, factor, &effective)) {
      ++nit;
      continue;
    }
    EraseDirectedLocked(nit->first, item_id);
    nit = neighbors.erase(nit);
  }

  // Trim to max_neighbors if needed
  bool state_changed = false;
  if (config_.max_neighbors_per_item > 0 && neighbors.size() > config_.max_neighbors_per_item) {
    // Deterministic top-K by |score| descending, ties by ascending ID; the tail stays unordered.
    // One factor covers the row, so stored magnitudes order as effective ones do.
    std::vector<std::pair<std::string, double>> sorted_neighbors(neighbors.begin(), neighbors.end());
    const auto ranks_before = [](const auto& a, const auto& b) {
      const double score_a = std::abs(a.second);
      const double score_b = std::abs(b.second);
      if (score_a != score_b) {
        return score_a > score_b;
      }
      return a.first < b.first;
    };
    const auto keep_end = sorted_neighbors.begin() + config_.max_neighbors_per_item;
    std::partial_sort(sorted_neighbors.begin(), keep_end, sorted_neighbors.end(), ranks_before);

    // Remove entries beyond max_neighbors
    for (size_t i = config_.max_neighbors_per_item; i < sorted_neighbors.size(); ++i) {
      const auto& removed_id = sorted_neighbors[i].first;
      neighbors.erase(removed_id);
      EraseDirectedLocked(removed_id, item_id);
      state_changed = true;
    }
  }

  if (neighbors.empty()) {
    co_scores_.erase(it);
  }
  return state_changed;
}

void CoOccurrenceIndex::Clear() {
  std::unique_lock lock(mutex_);
  top_items_.clear();
  item_scores_.clear();
  decay_log_ = 0.0;
  floor_log_ = std::numeric_limits<double>::lowest();
  popularity_base_log_ = 0.0;
  last_decay_time_ = 0;
  sweep_row_cursor_ = 0;
  sweep_row_buckets_ = 0;
  sweep_item_cursor_ = 0;
  sweep_item_buckets_ = 0;
  sweep_in_items_ = false;
  if (co_scores_.empty()) {
    return;
  }
  co_scores_.clear();
  generation_.fetch_add(1, std::memory_order_release);
}

void CoOccurrenceIndex::SwapState(CoOccurrenceIndex& other) {
  if (this == &other) {
    return;
  }
  std::scoped_lock lock(mutex_, other.mutex_);
  co_scores_.swap(other.co_scores_);
  item_scores_.swap(other.item_scores_);
  // Map swaps move no nodes, so the cached ids stay valid.
  top_items_.swap(other.top_items_);
  std::swap(decay_log_, other.decay_log_);
  std::swap(floor_log_, other.floor_log_);
  std::swap(popularity_base_log_, other.popularity_base_log_);
  std::swap(last_decay_time_, other.last_decay_time_);
  for (CoOccurrenceIndex* index : {this, &other}) {
    index->sweep_row_cursor_ = 0;
    index->sweep_row_buckets_ = 0;
    index->sweep_item_cursor_ = 0;
    index->sweep_item_buckets_ = 0;
    index->sweep_in_items_ = false;
  }
  const uint64_t this_generation = generation_.load(std::memory_order_relaxed);
  generation_.store(other.generation_.load(std::memory_order_relaxed), std::memory_order_release);
  other.generation_.store(this_generation, std::memory_order_release);
}

CoOccurrenceIndex::DecayState CoOccurrenceIndex::GetDecayState() const {
  std::shared_lock lock(mutex_);
  DecayState state;
  state.decay_log = decay_log_;
  state.floor_log = floor_log_;
  state.last_decay_time = last_decay_time_;
  state.popularity_base_log = popularity_base_log_;
  return state;
}

utils::Expected<void, utils::Error> CoOccurrenceIndex::RestoreDecayState(const DecayState& state) {
  if (!std::isfinite(state.decay_log) || !std::isfinite(state.floor_log) || !std::isfinite(state.popularity_base_log)) {
    return IndexError("Decay state must be finite");
  }
  if (state.floor_log > state.decay_log) {
    return IndexError("Decay floor is ahead of the decay position");
  }
  if (state.popularity_base_log > state.decay_log) {
    return IndexError("Popularity base is ahead of the decay position");
  }

  std::unique_lock lock(mutex_);
  decay_log_ = state.decay_log;
  floor_log_ = state.floor_log;
  last_decay_time_ = state.last_decay_time;
  popularity_base_log_ = state.popularity_base_log;
  return {};
}

std::vector<std::string> CoOccurrenceIndex::GetRowItems() const {
  std::shared_lock lock(mutex_);

  std::vector<std::string> items;
  items.reserve(co_scores_.size());

  for (const auto& [item_id, _] : co_scores_) {
    items.push_back(item_id);
  }

  return items;
}

std::optional<CoOccurrenceIndex::RawRow> CoOccurrenceIndex::GetRawRow(const std::string& item) const {
  std::shared_lock lock(mutex_);

  auto iter = co_scores_.find(item);
  if (iter == co_scores_.end()) {
    return std::nullopt;
  }

  RawRow row;
  row.decay_log = iter->second.decay_log;
  row.neighbors.assign(iter->second.neighbors.begin(), iter->second.neighbors.end());
  std::sort(row.neighbors.begin(), row.neighbors.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  return row;
}

utils::Expected<void, utils::Error> CoOccurrenceIndex::RestoreRawRow(const std::string& item, const RawRow& row) {
  auto item_valid = ValidateIdentifier("ID", item);
  if (!item_valid) {
    return utils::MakeUnexpected(item_valid.error());
  }
  if (!std::isfinite(row.decay_log)) {
    return IndexError("Row decay position must be finite");
  }

  std::unordered_map<std::string, double> neighbors;
  neighbors.reserve(row.neighbors.size());
  for (const auto& [neighbor_id, stored] : row.neighbors) {
    auto neighbor_valid = ValidateIdentifier("ID", neighbor_id);
    if (!neighbor_valid) {
      return utils::MakeUnexpected(neighbor_valid.error());
    }
    if (neighbor_id == item) {
      return IndexError("Co-occurrence edge cannot join an item to itself: " + item);
    }
    if (!std::isfinite(stored)) {
      return IndexError("Co-occurrence score must be finite");
    }
    if (!neighbors.emplace(neighbor_id, stored).second) {
      return IndexError("Row lists a neighbour twice: " + neighbor_id);
    }
  }

  std::unique_lock lock(mutex_);
  // A row ahead of the index would make its decay factor exceed one.
  if (row.decay_log > decay_log_) {
    return IndexError("Row decay position is ahead of the decay position");
  }
  if (neighbors.empty()) {
    if (co_scores_.erase(item) != 0) {
      generation_.fetch_add(1, std::memory_order_release);
    }
    return {};
  }
  Row& target = co_scores_[item];
  target.decay_log = row.decay_log;
  target.neighbors = std::move(neighbors);
  generation_.fetch_add(1, std::memory_order_release);
  return {};
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetStoredItemScores() const {
  std::shared_lock lock(mutex_);
  std::vector<std::pair<std::string, double>> scores(item_scores_.begin(), item_scores_.end());
  std::sort(scores.begin(), scores.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  return scores;
}

utils::Expected<void, utils::Error> CoOccurrenceIndex::RestoreStoredItemScore(const std::string& id, double stored) {
  auto id_valid = ValidateIdentifier("ID", id);
  if (!id_valid) {
    return utils::MakeUnexpected(id_valid.error());
  }
  if (!std::isfinite(stored) || stored < 0.0) {
    return IndexError("Popularity score must be finite and non-negative");
  }

  std::unique_lock lock(mutex_);
  StoreItemScoreLocked(id, stored);
  MaybeRebuildTopItemsLocked();
  return {};
}

CoOccurrenceIndexStatistics CoOccurrenceIndex::GetStatistics() const {
  std::shared_lock lock(mutex_);

  CoOccurrenceIndexStatistics stats;
  stats.tracked_ids = co_scores_.size();

  // Count stored edges
  size_t pairs = 0;
  for (const auto& [item_id_1, row] : co_scores_) {
    pairs += row.neighbors.size();
  }
  stats.directed_pairs = pairs;
  stats.co_pairs = pairs / 2;  // Symmetric matrix, so divide by 2
  stats.decay_runs = decay_runs_;
  stats.last_decay_duration_us = last_decay_duration_us_;
  stats.sweep_passes = sweep_passes_;
  stats.sweep_removed = sweep_removed_;

  // Reuse the lock we already hold; MemoryUsage() would re-lock the
  // non-recursive shared_mutex (undefined behavior / potential deadlock).
  stats.memory_bytes = MemoryUsageLocked();

  return stats;
}

size_t CoOccurrenceIndex::MemoryUsage() const {
  std::shared_lock lock(mutex_);
  return MemoryUsageLocked();
}

size_t CoOccurrenceIndex::MemoryUsageLocked() const {
  size_t total = 0;

  // Base container overhead
  total += sizeof(*this);

  // Co-occurrence matrix
  total += utils::UnorderedBookkeeping(co_scores_);
  for (const auto& [item_id_1, row] : co_scores_) {
    // Outer map key (item_id_1)
    total += sizeof(std::string) + item_id_1.capacity();

    // Row: its decay position and the inner map
    total += sizeof(Row) + utils::UnorderedBookkeeping(row.neighbors);
    for (const auto& [item_id_2, stored] : row.neighbors) {
      total += sizeof(std::string) + item_id_2.capacity();
      total += sizeof(double);
    }
  }

  total += utils::UnorderedBookkeeping(item_scores_);
  for (const auto& [item_id, score] : item_scores_) {
    total += sizeof(std::string) + item_id.capacity() + sizeof(double);
  }

  // Red-black tree node: three links and the colour word beside the entry.
  constexpr size_t kTreeNodeOverhead = 4 * sizeof(void*);
  total += top_items_.size() * (sizeof(TopItemEntry) + kTreeNodeOverhead);

  return total;
}

std::shared_lock<std::shared_mutex> CoOccurrenceIndex::AcquireReadLock() const {
  return std::shared_lock<std::shared_mutex>(mutex_);
}

std::unique_lock<std::shared_mutex> CoOccurrenceIndex::AcquireWriteLock() {
  return std::unique_lock<std::shared_mutex>(mutex_);
}

}  // namespace nvecd::events
