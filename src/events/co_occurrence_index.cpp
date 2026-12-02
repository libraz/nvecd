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
#include <string_view>
#include <unordered_set>

#include "events/id_validation.h"

namespace nvecd::events {

namespace {

/// Smallest temporal weight a pair keeps however far apart its timestamps are.
constexpr double kMinTemporalWeight = 1e-6;

/// Marks an other state that pairs with nothing (the changed item itself or an invalid id).
constexpr uint32_t kNoId = std::numeric_limits<uint32_t>::max();

/// Subtract @p amount from @p value: a positive value stops at zero, a non-positive one keeps falling.
double SaturatingSubtract(double value, double amount) {
  return value > 0.0 ? std::max(0.0, value - amount) : value - amount;
}

utils::Unexpected<utils::Error> IndexError(const std::string& message) {
  return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventCoOccurrenceError, message));
}

}  // namespace

/**
 * @brief One reference per id an operation resolved, released when the operation returns
 *
 * Holding them keeps every resolved id bound to its name for the whole
 * operation, so a row dropped and recreated in between keeps its id. Must be
 * declared after the lock so it is released under it.
 */
class CoOccurrenceIndex::IdPins {
 public:
  explicit IdPins(CoOccurrenceIndex& index) : index_(index) {}
  ~IdPins() {
    for (const uint32_t id : pinned_) {
      index_.ids_.Release(id);
    }
    index_.FreeStorageIfEmptyLocked();
  }
  IdPins(const IdPins&) = delete;
  IdPins& operator=(const IdPins&) = delete;
  IdPins(IdPins&&) = delete;
  IdPins& operator=(IdPins&&) = delete;

  /// Id of @p name, assigned if absent; its row slot exists on return.
  uint32_t Pin(const std::string& name) {
    const uint32_t id = index_.ids_.Acquire(name);
    pinned_.push_back(id);
    if (index_.rows_.size() < index_.ids_.SlotCount()) {
      index_.rows_.resize(index_.ids_.SlotCount());
    }
    return id;
  }

  /// Id of @p name when it is live; never assigns one.
  std::optional<uint32_t> PinExisting(const std::string& name) {
    const auto id = index_.ids_.Find(name);
    if (id.has_value()) {
      index_.ids_.AddRef(*id);
      pinned_.push_back(*id);
    }
    return id;
  }

 private:
  CoOccurrenceIndex& index_;
  std::vector<uint32_t> pinned_;
};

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

double CoOccurrenceIndex::ReadItemScoreLocked(uint32_t id, double factor) const {
  const double* stored = item_scores_.Find(id);
  double effective = 0.0;
  if (stored == nullptr || !EffectiveItemScore(*stored, factor, &effective)) {
    return 0.0;
  }
  return effective;
}

double CoOccurrenceIndex::NormPopularityLocked(uint32_t id) const {
  return std::max(ReadItemScoreLocked(id, ItemScoreFactorLocked()), kPopularityNormFloor);
}

double CoOccurrenceIndex::NormalizedEdgeLocked(double effective, double seed_popularity, uint32_t neighbor) const {
  return effective / std::sqrt(seed_popularity * NormPopularityLocked(neighbor));
}

double CoOccurrenceIndex::DecayFactorSinceLocked(double position) const {
  if (position <= floor_log_) {
    return 0.0;
  }
  return position == decay_log_ ? 1.0 : std::exp(position - decay_log_);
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

const CoOccurrenceIndex::Row* CoOccurrenceIndex::FindRowLocked(const std::string& name) const {
  const auto id = ids_.Find(name);
  if (!id.has_value()) {
    return nullptr;
  }
  assert(*id < rows_.size());
  const Row& row = rows_[*id];
  return row.neighbors.Empty() ? nullptr : &row;
}

void CoOccurrenceIndex::NoteCreatedLocked(uint32_t id) {
  sweep_cursor_ = std::min<size_t>(sweep_cursor_, id);
}

void CoOccurrenceIndex::FreeStorageIfEmptyLocked() {
  if (ids_.LiveCount() != 0) {
    return;
  }
  // The id table restarted at 0, so every row and popularity entry is already empty.
  std::vector<Row>().swap(rows_);
  item_scores_.Clear();
  sweep_cursor_ = 0;
}

void CoOccurrenceIndex::RescaleRowLocked(uint32_t id) {
  Row& row = rows_[id];
  if (row.neighbors.Empty() || row.decay_log == decay_log_) {
    return;
  }

  const double factor = RowFactorLocked(row);
  std::vector<uint32_t> dropped;
  row.neighbors.ForEach([&](uint32_t neighbor, double& stored) {
    double effective = 0.0;
    if (EffectiveEdge(stored, factor, &effective)) {
      stored = effective;
    } else {
      dropped.push_back(neighbor);
    }
  });
  row.decay_log = decay_log_;
  EraseEdgePairsLocked(id, dropped);
}

std::vector<uint32_t> CoOccurrenceIndex::CollectSubThresholdLocked(const Row& row) const {
  const double factor = RowFactorLocked(row);
  std::vector<uint32_t> dropped;
  row.neighbors.ForEach([&](uint32_t neighbor, double stored) {
    double effective = 0.0;
    if (!EffectiveEdge(stored, factor, &effective)) {
      dropped.push_back(neighbor);
    }
  });
  return dropped;
}

size_t CoOccurrenceIndex::EraseEdgePairsLocked(uint32_t id, const std::vector<uint32_t>& neighbors) {
  size_t removed = 0;
  for (const uint32_t neighbor : neighbors) {
    removed += EraseDirectedLocked(neighbor, id) ? 2 : 1;
    EraseDirectedLocked(id, neighbor);
  }
  return removed;
}

void CoOccurrenceIndex::InsertDirectedLocked(uint32_t from, uint32_t to, double value) {
  Row& row = rows_[from];
  if (row.neighbors.Empty()) {
    row.decay_log = decay_log_;
    ++row_count_;
    ids_.AddRef(from);
    NoteCreatedLocked(from);
  }
  *row.neighbors.TryEmplace(to).first = value;
  ids_.AddRef(to);
}

bool CoOccurrenceIndex::EraseDirectedLocked(uint32_t from, uint32_t to) {
  Row& row = rows_[from];
  if (!row.neighbors.Erase(to)) {
    return false;
  }
  ids_.Release(to);
  if (row.neighbors.Empty()) {
    ReleaseRowLocked(from);
  }
  return true;
}

void CoOccurrenceIndex::ReleaseRowLocked(uint32_t id) {
  Row& row = rows_[id];
  row.neighbors.ForEach([this](uint32_t neighbor, double /*stored*/) { ids_.Release(neighbor); });
  row.neighbors.Clear();
  --row_count_;
  ids_.Release(id);
}

bool CoOccurrenceIndex::AdjustDirectedLocked(uint32_t from, uint32_t to, double sub, double add) {
  double* edge = rows_[from].neighbors.Find(to);
  if (edge == nullptr) {
    if (add == 0.0) {
      return false;
    }
    InsertDirectedLocked(from, to, add);
    return true;
  }

  const double updated = SaturatingSubtract(*edge, sub) + add;
  if (updated == *edge) {
    return false;
  }
  *edge = updated;
  return true;
}

bool CoOccurrenceIndex::OffsetDirectedLocked(uint32_t from, uint32_t to, double delta) {
  double* edge = rows_[from].neighbors.Find(to);
  if (edge == nullptr) {
    InsertDirectedLocked(from, to, delta);
    return true;
  }
  const double updated = *edge + delta;
  if (updated == *edge) {
    return false;
  }
  *edge = updated;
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
  if (transition.evicted.has_value()) {
    IdPins pins(*this);
    if (const auto evicted = pins.PinExisting(transition.evicted->item_id);
        evicted.has_value() && PruneAffectedLocked({*evicted})) {
      generation_.fetch_add(1, std::memory_order_release);
    }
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

  std::unique_lock lock(mutex_);
  IdPins pins(*this);
  std::vector<uint32_t> affected_ids;
  affected_ids.reserve(states.size());
  for (const auto& state : states) {
    if (const auto id = pins.PinExisting(state.item_id); id.has_value()) {
      affected_ids.push_back(*id);
    }
  }
  if (PruneAffectedLocked(std::move(affected_ids))) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

void CoOccurrenceIndex::ApplyStateChangeLocked(const ItemState* before, const ItemState& after, const ItemState* others,
                                               size_t other_count, const IngestOptions& options, bool negative_signal,
                                               bool prune_rows) {
  const std::string& item_name = after.item_id;
  // Same identifier rules as the direct writers, so a caller assembling a transition itself cannot
  // introduce a pair the restore path would reject.
  if (!ValidateIdentifier("ID", item_name)) {
    return;
  }

  IdPins pins(*this);
  const uint32_t item = pins.Pin(item_name);
  std::vector<uint32_t> other_ids(other_count, kNoId);
  for (size_t i = 0; i < other_count; ++i) {
    if (others[i].item_id != item_name && ValidateIdentifier("ID", others[i].item_id)) {
      other_ids[i] = pins.Pin(others[i].item_id);
    }
  }

  const double popularity_sub =
      before != nullptr ? static_cast<double>(before->score) * DecayFactorSinceLocked(before->decay_log) : 0.0;
  const double popularity_add = static_cast<double>(after.score) * DecayFactorSinceLocked(after.decay_log);
  AdjustItemScoreLocked(item, popularity_sub, popularity_add);

  const bool temporal_enabled = options.temporal_enabled && options.half_life_sec > 0.0;
  const double inv_half_life = temporal_enabled ? 1.0 / options.half_life_sec : 0.0;
  bool state_changed = false;
  std::vector<uint32_t> touched;

  RescaleRowLocked(item);
  for (size_t i = 0; i < other_count; ++i) {
    const uint32_t other_id = other_ids[i];
    if (other_id == kNoId) {
      continue;
    }
    const ItemState& other = others[i];
    RescaleRowLocked(other_id);

    const double sub =
        before != nullptr ? PairContributionLocked(*before, other, temporal_enabled, inv_half_life) : 0.0;
    const double add = PairContributionLocked(after, other, temporal_enabled, inv_half_life);
    // Covers a pair of zero scores and a timestamp-only change without temporal weighting.
    if (sub == add) {
      continue;
    }
    state_changed = AdjustDirectedLocked(item, other_id, sub, add) || state_changed;
    state_changed = AdjustDirectedLocked(other_id, item, sub, add) || state_changed;
    touched.push_back(other_id);
  }

  if (negative_signal && options.negative_signals && config_.negative_max_propagation != 0) {
    for (size_t i = 0; i < other_count; ++i) {
      const uint32_t other_id = other_ids[i];
      if (others[i].score <= 0 || other_id == kNoId) {
        continue;
      }
      // Untracked: no later transition takes this reduction back, and it may push the edge below zero.
      const double reduction = static_cast<double>(others[i].score) * options.negative_weight;
      if (reduction == 0.0) {
        continue;
      }
      state_changed = OffsetDirectedLocked(item, other_id, -reduction) || state_changed;
      state_changed = OffsetDirectedLocked(other_id, item, -reduction) || state_changed;
      touched.push_back(other_id);
    }
  }

  // The changed item's row decides which touched edges are gone, for both directions.
  for (const uint32_t other_id : touched) {
    double value = 0.0;
    if (const double* edge = rows_[item].neighbors.Find(other_id); edge != nullptr) {
      value = *edge;
    }
    double effective = 0.0;
    if (!EffectiveEdge(value, 1.0, &effective)) {
      EraseDirectedLocked(item, other_id);
      EraseDirectedLocked(other_id, item);
    }
  }

  if (prune_rows) {
    std::vector<uint32_t> affected_ids;
    affected_ids.reserve(touched.size() + 1);
    affected_ids.push_back(item);
    affected_ids.insert(affected_ids.end(), touched.begin(), touched.end());
    state_changed = PruneAffectedLocked(std::move(affected_ids)) || state_changed;
  }
  if (state_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

void CoOccurrenceIndex::AdjustItemScoreLocked(uint32_t id, double sub, double add) {
  if (sub == add) {
    return;
  }

  const double to_effective = ItemScoreFactorLocked();
  const double to_stored = std::exp(decay_log_ - popularity_base_log_);
  const double* stored = item_scores_.Find(id);
  // An entry at or below the threshold is one the sweeper may already have removed, so it counts as absent.
  double effective = 0.0;
  const bool present = stored != nullptr && EffectiveItemScore(*stored, to_effective, &effective);
  const double visible_before = present ? effective : 0.0;
  const double updated = (present ? std::max(0.0, *stored - sub * to_stored) : 0.0) + add * to_stored;

  if (EffectiveItemScore(updated, to_effective, &effective)) {
    StoreItemScoreLocked(id, updated);
    if (effective != visible_before) {
      popularity_generation_.fetch_add(1, std::memory_order_release);
    }
  } else if (stored != nullptr) {
    EraseItemScoreLocked(id);
    if (visible_before != 0.0) {
      popularity_generation_.fetch_add(1, std::memory_order_release);
    }
  }
  MaybeRebuildTopItemsLocked();
}

void CoOccurrenceIndex::StoreItemScoreLocked(uint32_t id, double stored) {
  auto [value, inserted] = item_scores_.TryEmplace(id);
  if (inserted) {
    *value = stored;
    ids_.AddRef(id);
    NoteCreatedLocked(id);
    InsertTopItemLocked({stored, id});
    return;
  }

  const double previous_value = *value;
  if (previous_value == stored) {
    return;
  }
  const TopItemEntry previous{previous_value, id};
  const TopItemEntry updated{stored, id};
  if (!InTopItemsLocked(previous)) {
    *value = stored;
    if (stored > previous_value) {
      InsertTopItemLocked(updated);
    }
    return;
  }

  // A raised entry stays; a lowered one stays only while it still ranks no worse than the worst other
  // entry, because how it compares with the items outside the set is unknown.
  bool keep = stored > previous_value || top_items_.size() == item_scores_.Size();
  if (!keep) {
    auto worst_other = std::prev(top_items_.end());
    if (worst_other->second == id) {
      keep = false;
    } else {
      keep = !top_items_.key_comp()(*worst_other, updated);
    }
  }

  auto node = top_items_.extract(previous);
  *value = stored;
  if (keep) {
    // Reposition without reallocating the node.
    node.value() = updated;
    top_items_.insert(std::move(node));
  } else {
    ids_.Release(id);
  }
}

void CoOccurrenceIndex::EraseItemScoreLocked(uint32_t id) {
  const TopItemEntry entry{*item_scores_.Find(id), id};
  if (InTopItemsLocked(entry) && top_items_.erase(entry) != 0) {
    ids_.Release(id);
  }
  item_scores_.Erase(id);
  ids_.Release(id);
}

void CoOccurrenceIndex::ClearContentsLocked() {
  // Every reference is held by these containers, so a fresh table matches releasing them all.
  top_items_.clear();
  row_count_ = 0;
  ids_ = ItemIdTable();
  FreeStorageIfEmptyLocked();
}

bool CoOccurrenceIndex::PruneAffectedLocked(std::vector<uint32_t> affected_ids) {
  if (config_.max_neighbors_per_item == 0 && !(config_.min_support > 0.0F)) {
    return false;
  }
  std::sort(affected_ids.begin(), affected_ids.end(),
            [this](uint32_t lhs, uint32_t rhs) { return NameLess(lhs, rhs); });
  affected_ids.erase(std::unique(affected_ids.begin(), affected_ids.end()), affected_ids.end());
  bool changed = false;
  for (const uint32_t id : affected_ids) {
    changed = PruneItemLocked(id) || changed;
  }
  return changed;
}

size_t CoOccurrenceIndex::GetNeighborCount(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  const Row* row = FindRowLocked(item_id);
  if (row == nullptr) {
    return 0;
  }
  size_t count = 0;
  ForEachEffectiveEdgeLocked(*row, [&count](uint32_t /*neighbor*/, double /*effective*/) { ++count; });
  return count;
}

size_t CoOccurrenceIndex::GetPositiveNeighborCount(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  const Row* row = FindRowLocked(item_id);
  if (row == nullptr) {
    return 0;
  }
  size_t count = 0;
  ForEachEffectiveEdgeLocked(*row,
                             [&count](uint32_t /*neighbor*/, double effective) { count += effective > 0.0 ? 1 : 0; });
  return count;
}

std::vector<std::pair<std::string, float>> CoOccurrenceIndex::GetSimilar(const std::string& item_id, int top_k,
                                                                         EdgeNorm norm) const {
  if (top_k <= 0) {
    return {};
  }

  std::shared_lock lock(mutex_);

  const Row* row = FindRowLocked(item_id);
  if (row == nullptr) {
    return {};
  }

  // Score descending, ties by ascending name: the selected set at the top-k
  // boundary must not depend on slot or id order.
  const auto select_top = [this, top_k](auto& ranked) {
    const size_t keep = std::min(ranked.size(), static_cast<size_t>(top_k));
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(keep), ranked.end(),
                      [this](const auto& lhs, const auto& rhs) {
                        if (lhs.first != rhs.first) {
                          return lhs.first > rhs.first;
                        }
                        return NameLess(lhs.second, rhs.second);
                      });

    std::vector<std::pair<std::string, float>> results;
    results.reserve(keep);
    for (size_t i = 0; i < keep; ++i) {
      results.emplace_back(ids_.Name(ranked[i].second), static_cast<float>(ranked[i].first));
    }
    return results;
  };

  if (norm == EdgeNorm::kPopularity) {
    // Ranked on the returned float: ratios equal in exact arithmetic can differ by an ulp as doubles.
    const double seed_popularity = NormPopularityLocked(*ids_.Find(item_id));
    std::vector<std::pair<float, uint32_t>> ranked;
    ranked.reserve(row->neighbors.Size());
    ForEachEffectiveEdgeLocked(*row, [&](uint32_t other_id, double effective) {
      if (effective > 0.0) {
        ranked.emplace_back(static_cast<float>(NormalizedEdgeLocked(effective, seed_popularity, other_id)), other_id);
      }
    });
    return select_top(ranked);
  }

  // Rank by id so only the kept neighbours are copied. One factor covers the row, so the
  // effective values order exactly as the stored ones do.
  std::vector<std::pair<double, uint32_t>> ranked;
  ranked.reserve(row->neighbors.Size());

  ForEachEffectiveEdgeLocked(*row, [&ranked](uint32_t other_id, double effective) {
    if (effective > 0.0) {  // Only include positive scores
      ranked.emplace_back(effective, other_id);
    }
  });

  return select_top(ranked);
}

float CoOccurrenceIndex::GetScore(const std::string& item_id_1, const std::string& item_id_2) const {
  std::shared_lock lock(mutex_);

  const Row* row = FindRowLocked(item_id_1);
  if (row == nullptr) {
    return 0.0F;
  }
  const auto other_id = ids_.Find(item_id_2);
  if (!other_id.has_value()) {
    return 0.0F;
  }
  const double* stored = row->neighbors.Find(*other_id);
  if (stored == nullptr) {
    return 0.0F;
  }

  double effective = 0.0;
  if (!EffectiveEdge(*stored, RowFactorLocked(*row), &effective)) {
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
    const bool had_edges = row_count_ != 0;
    ClearContentsLocked();
    // Every state stamped so far now sits at or below the floor and retracts nothing.
    floor_log_ = decay_log_;
    decay_log_ += 1.0;
    popularity_base_log_ = decay_log_;
    if (had_edges) {
      generation_.fetch_add(1, std::memory_order_release);
    }
  } else {
    decay_log_ -= std::log(alpha);
    if (row_count_ != 0) {
      generation_.fetch_add(1, std::memory_order_release);
    }
    // Stored popularity grows with the gap; move the base before exp() of the gap can overflow.
    if (decay_log_ - popularity_base_log_ > kPopularityRebaseLog) {
      const double factor = ItemScoreFactorLocked();
      item_scores_.ForEach([factor](uint32_t /*id*/, double& stored) { stored *= factor; });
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
  const double item_factor = ItemScoreFactorLocked();
  bool items_removed = false;

  // At least one id per call, so a pass always makes progress. Entries created behind the cursor
  // rewind it, so a pass visits everything that existed before it ended.
  do {
    if (sweep_cursor_ >= rows_.size()) {
      sweep_cursor_ = 0;
      ++sweep_passes_;
      break;
    }
    const auto id = static_cast<uint32_t>(sweep_cursor_++);
    sweep_removed_ += SweepRowLocked(id);
    double effective = 0.0;
    if (const double* stored = item_scores_.Find(id);
        stored != nullptr && !EffectiveItemScore(*stored, item_factor, &effective)) {
      EraseItemScoreLocked(id);
      items_removed = true;
    }
  } while (std::chrono::steady_clock::now() < deadline);

  if (items_removed) {
    MaybeRebuildTopItemsLocked();
  }
  FreeStorageIfEmptyLocked();
}

size_t CoOccurrenceIndex::SweepRowLocked(uint32_t id) {
  Row& row = rows_[id];
  if (row.neighbors.Empty()) {
    return 0;
  }

  return EraseEdgePairsLocked(id, CollectSubThresholdLocked(row));
}

size_t CoOccurrenceIndex::GetItemCount() const {
  std::shared_lock lock(mutex_);
  return row_count_;
}

bool CoOccurrenceIndex::RemoveItem(const std::string& item_id) {
  std::unique_lock lock(mutex_);
  IdPins pins(*this);
  const auto id = pins.PinExisting(item_id);
  if (!id.has_value()) {
    return false;
  }

  bool edges_changed = false;
  if (!rows_[*id].neighbors.Empty()) {
    // Only other rows change while this one is walked.
    rows_[*id].neighbors.ForEach(
        [this, &id](uint32_t neighbor, double /*stored*/) { EraseDirectedLocked(neighbor, *id); });
    ReleaseRowLocked(*id);
    edges_changed = true;
  }
  bool score_removed = false;
  if (item_scores_.Contains(*id)) {
    // An entry at or below the threshold already reads as absent, so erasing it changes nothing visible.
    const bool visible = ReadItemScoreLocked(*id, ItemScoreFactorLocked()) != 0.0;
    EraseItemScoreLocked(*id);
    if (visible) {
      popularity_generation_.fetch_add(1, std::memory_order_release);
    }
    score_removed = true;
    MaybeRebuildTopItemsLocked();
  }
  if (edges_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
  return edges_changed || score_removed;
}

WeightedNeighborSums CoOccurrenceIndex::GetWeightedNeighborSums(const std::vector<SeedWeight>& seeds,
                                                                bool with_contributions, EdgeNorm norm) const {
  WeightedNeighborSums result;
  std::shared_lock lock(mutex_);
  for (const auto& seed : seeds) {
    const Row* row = FindRowLocked(seed.item_id);
    if (row == nullptr) {
      continue;
    }
    const bool normalized = norm == EdgeNorm::kPopularity;
    const double seed_popularity = normalized ? NormPopularityLocked(*ids_.Find(seed.item_id)) : 0.0;
    // Rows sit at different positions, so each seed's row brings its own factor.
    ForEachEffectiveEdgeLocked(*row, [&](uint32_t neighbor, double effective) {
      if (!(effective > 0.0)) {
        return;
      }
      // Must stay a double sum the caller narrows once; a float sum breaks single-seed equality with GetSimilar.
      const double value =
          seed.weight * (normalized ? NormalizedEdgeLocked(effective, seed_popularity, neighbor) : effective);
      const std::string& neighbor_id = ids_.Name(neighbor);
      result.sums[neighbor_id] += value;
      if (with_contributions) {
        result.contributions[neighbor_id].push_back(SeedContribution{seed.item_id, value});
      }
    });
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
  if (max_items <= top_items_.size() || top_items_.size() == item_scores_.Size()) {
    const size_t count = std::min(max_items, top_items_.size());
    results.reserve(count);
    for (auto entry = top_items_.begin(); results.size() < count; ++entry) {
      double effective = 0.0;
      if (!EffectiveItemScore(entry->first, factor, &effective)) {
        break;
      }
      results.emplace_back(ids_.Name(entry->second), effective);
    }
    return results;
  }

  const auto best = SelectTopItemsLocked(max_items);
  results.reserve(best.size());
  for (const auto& [stored, id] : best) {
    double effective = 0.0;
    if (!EffectiveItemScore(stored, factor, &effective)) {
      break;
    }
    results.emplace_back(ids_.Name(id), effective);
  }
  return results;
}

std::vector<CoOccurrenceIndex::TopItemEntry> CoOccurrenceIndex::SelectTopItemsLocked(size_t max_items) const {
  // The heap keeps the worst kept entry on top.
  const Better better = top_items_.key_comp();
  std::vector<TopItemEntry> heap;
  heap.reserve(std::min(max_items, item_scores_.Size()));
  item_scores_.ForEach([&](uint32_t id, double score) {
    const TopItemEntry entry{score, id};
    if (heap.size() < max_items) {
      heap.push_back(entry);
      std::push_heap(heap.begin(), heap.end(), better);
    } else if (better(entry, heap.front())) {
      std::pop_heap(heap.begin(), heap.end(), better);
      heap.back() = entry;
      std::push_heap(heap.begin(), heap.end(), better);
    }
  });
  std::sort(heap.begin(), heap.end(), better);
  return heap;
}

bool CoOccurrenceIndex::InTopItemsLocked(const TopItemEntry& entry) const {
  if (top_items_.empty()) {
    return false;
  }
  // The order is total and every outside entry ranks below the worst, so anything not worse than it is inside.
  return top_items_.size() == item_scores_.Size() || !top_items_.key_comp()(*top_items_.rbegin(), entry);
}

void CoOccurrenceIndex::InsertTopItemLocked(const TopItemEntry& entry) {
  // The entry is already in item_scores_, so a set one short of it holds every other item.
  const bool holds_every_other = top_items_.size() + 1 == item_scores_.Size();
  if (!holds_every_other && (top_items_.empty() || !top_items_.key_comp()(entry, *top_items_.rbegin()))) {
    return;
  }
  if (top_items_.insert(entry).second) {
    ids_.AddRef(entry.second);
  }
  if (top_items_.size() > kTopItemsCacheCapacity) {
    const auto worst = std::prev(top_items_.end());
    const uint32_t worst_id = worst->second;
    top_items_.erase(worst);
    ids_.Release(worst_id);
  }
}

void CoOccurrenceIndex::MaybeRebuildTopItemsLocked() {
  if (top_items_.size() < item_scores_.Size() && top_items_.size() + kTopItemsRebuildSlack < kTopItemsCacheCapacity) {
    RebuildTopItemsLocked();
  }
}

void CoOccurrenceIndex::RebuildTopItemsLocked() {
  ClearTopItemsLocked();
  const auto best = SelectTopItemsLocked(kTopItemsCacheCapacity);
  for (const TopItemEntry& entry : best) {
    top_items_.insert(top_items_.end(), entry);
    ids_.AddRef(entry.second);
  }
}

void CoOccurrenceIndex::ClearTopItemsLocked() {
  // Every entry also has a popularity entry, so no id is freed here.
  for (const TopItemEntry& entry : top_items_) {
    ids_.Release(entry.second);
  }
  top_items_.clear();
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetAllItemScores() const {
  std::shared_lock lock(mutex_);
  const double factor = ItemScoreFactorLocked();
  std::vector<std::pair<std::string, double>> scores;
  scores.reserve(item_scores_.Size());
  item_scores_.ForEach([&](uint32_t id, double stored) {
    double effective = 0.0;
    if (EffectiveItemScore(stored, factor, &effective)) {
      scores.emplace_back(ids_.Name(id), effective);
    }
  });
  std::sort(scores.begin(), scores.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  return scores;
}

std::vector<double> CoOccurrenceIndex::GetItemScores(const std::vector<std::string>& item_ids) const {
  std::shared_lock lock(mutex_);
  const double factor = ItemScoreFactorLocked();
  std::vector<double> scores;
  scores.reserve(item_ids.size());
  for (const auto& item_id : item_ids) {
    const auto id = ids_.Find(item_id);
    scores.push_back(id.has_value() ? ReadItemScoreLocked(*id, factor) : 0.0);
  }
  return scores;
}

void CoOccurrenceIndex::RestoreItemScore(const std::string& item_id, double score) {
  std::unique_lock lock(mutex_);
  IdPins pins(*this);
  StoreItemScoreLocked(pins.Pin(item_id), score * std::exp(decay_log_ - popularity_base_log_));
  MaybeRebuildTopItemsLocked();
}

size_t CoOccurrenceIndex::GetItemScoreCount() const {
  std::shared_lock lock(mutex_);
  return item_scores_.Size();
}

std::vector<std::pair<std::string, float>> CoOccurrenceIndex::GetAllNeighbors(const std::string& item_id) const {
  std::shared_lock lock(mutex_);

  const Row* row = FindRowLocked(item_id);
  if (row == nullptr) {
    return {};
  }

  std::vector<std::pair<std::string, float>> results;
  results.reserve(row->neighbors.Size());
  ForEachEffectiveEdgeLocked(*row, [&](uint32_t other_id, double effective) {
    results.emplace_back(ids_.Name(other_id), static_cast<float>(effective));
  });
  return results;
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetEffectiveEdges(const std::string& item_id) const {
  std::shared_lock lock(mutex_);
  const Row* row = FindRowLocked(item_id);
  if (row == nullptr) {
    return {};
  }
  std::vector<std::pair<std::string, double>> results;
  results.reserve(row->neighbors.Size());
  ForEachEffectiveEdgeLocked(
      *row, [&](uint32_t other_id, double effective) { results.emplace_back(ids_.Name(other_id), effective); });
  std::sort(results.begin(), results.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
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
  IdPins pins(*this);
  const uint32_t item1 = pins.Pin(edge->item1);
  const uint32_t item2 = pins.Pin(edge->item2);
  RescaleRowLocked(item1);
  RescaleRowLocked(item2);

  const auto stored_equals = [this, &edge](uint32_t from, uint32_t to) {
    const double* found = rows_[from].neighbors.Find(to);
    return found != nullptr && *found == edge->score;
  };
  if (stored_equals(item1, item2) && stored_equals(item2, item1)) {
    return;
  }

  const auto store = [this, &edge](uint32_t from, uint32_t to) {
    if (double* found = rows_[from].neighbors.Find(to); found != nullptr) {
      *found = edge->score;
    } else {
      InsertDirectedLocked(from, to, edge->score);
    }
  };
  store(item1, item2);
  store(item2, item1);
  generation_.fetch_add(1, std::memory_order_release);
}

void CoOccurrenceIndex::Prune() {
  std::unique_lock lock(mutex_);

  // Rows in name order; pruning one may drop another, which then prunes as empty.
  std::vector<uint32_t> items;
  items.reserve(row_count_);
  for (uint32_t id = 0; id < rows_.size(); ++id) {
    if (!rows_[id].neighbors.Empty()) {
      items.push_back(id);
    }
  }
  std::sort(items.begin(), items.end(), [this](uint32_t lhs, uint32_t rhs) { return NameLess(lhs, rhs); });

  bool state_changed = false;
  for (const uint32_t id : items) {
    state_changed = PruneItemLocked(id) || state_changed;
  }
  FreeStorageIfEmptyLocked();

  if (state_changed) {
    generation_.fetch_add(1, std::memory_order_release);
  }
}

bool CoOccurrenceIndex::PruneItemLocked(uint32_t id) {
  Row& row = rows_[id];
  if (row.neighbors.Empty()) {
    return false;
  }

  // Readers already treat these as absent, so dropping them is not a visible change.
  EraseEdgePairsLocked(id, CollectSubThresholdLocked(row));

  // Trim to max_neighbors if needed
  bool state_changed = false;
  const size_t max_neighbors = config_.max_neighbors_per_item;
  if (max_neighbors > 0 && row.neighbors.Size() > max_neighbors) {
    // Deterministic top-K by |score| descending, ties by ascending name; the tail stays unordered.
    // One factor covers the row, so stored magnitudes order as effective ones do.
    std::vector<std::pair<uint32_t, double>> sorted_neighbors;
    sorted_neighbors.reserve(row.neighbors.Size());
    row.neighbors.ForEach(
        [&sorted_neighbors](uint32_t neighbor, double stored) { sorted_neighbors.emplace_back(neighbor, stored); });
    const auto ranks_before = [this](const auto& lhs, const auto& rhs) {
      const double score_lhs = std::abs(lhs.second);
      const double score_rhs = std::abs(rhs.second);
      if (score_lhs != score_rhs) {
        return score_lhs > score_rhs;
      }
      return NameLess(lhs.first, rhs.first);
    };
    const auto keep_end = sorted_neighbors.begin() + static_cast<ptrdiff_t>(max_neighbors);
    std::partial_sort(sorted_neighbors.begin(), keep_end, sorted_neighbors.end(), ranks_before);

    // Remove entries beyond max_neighbors
    for (size_t i = max_neighbors; i < sorted_neighbors.size(); ++i) {
      const uint32_t removed_id = sorted_neighbors[i].first;
      EraseDirectedLocked(id, removed_id);
      EraseDirectedLocked(removed_id, id);
      state_changed = true;
    }
  }
  return state_changed;
}

void CoOccurrenceIndex::Clear() {
  std::unique_lock lock(mutex_);
  const bool had_edges = row_count_ != 0;
  ClearContentsLocked();
  decay_log_ = 0.0;
  floor_log_ = std::numeric_limits<double>::lowest();
  popularity_base_log_ = 0.0;
  last_decay_time_ = 0;
  sweep_cursor_ = 0;
  if (!had_edges) {
    return;
  }
  generation_.fetch_add(1, std::memory_order_release);
}

void CoOccurrenceIndex::SwapState(CoOccurrenceIndex& other) {
  if (this == &other) {
    return;
  }
  std::scoped_lock lock(mutex_, other.mutex_);
  std::swap(ids_, other.ids_);
  rows_.swap(other.rows_);
  std::swap(row_count_, other.row_count_);
  std::swap(item_scores_, other.item_scores_);
  // Each set orders by its own index's id table, so the entries change sets rather than the sets swapping.
  const std::vector<TopItemEntry> mine(top_items_.begin(), top_items_.end());
  top_items_.clear();
  top_items_.insert(other.top_items_.begin(), other.top_items_.end());
  other.top_items_.clear();
  other.top_items_.insert(mine.begin(), mine.end());
  std::swap(decay_log_, other.decay_log_);
  std::swap(floor_log_, other.floor_log_);
  std::swap(popularity_base_log_, other.popularity_base_log_);
  std::swap(last_decay_time_, other.last_decay_time_);
  sweep_cursor_ = 0;
  other.sweep_cursor_ = 0;
  const uint64_t this_generation = generation_.load(std::memory_order_relaxed);
  generation_.store(other.generation_.load(std::memory_order_relaxed), std::memory_order_release);
  other.generation_.store(this_generation, std::memory_order_release);
  const uint64_t this_popularity_generation = popularity_generation_.load(std::memory_order_relaxed);
  popularity_generation_.store(other.popularity_generation_.load(std::memory_order_relaxed), std::memory_order_release);
  other.popularity_generation_.store(this_popularity_generation, std::memory_order_release);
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
  items.reserve(row_count_);

  for (uint32_t id = 0; id < rows_.size(); ++id) {
    if (!rows_[id].neighbors.Empty()) {
      items.push_back(ids_.Name(id));
    }
  }
  // Id order depends on assignment history; name order keeps the snapshot identical across nodes.
  std::sort(items.begin(), items.end());

  return items;
}

std::optional<CoOccurrenceIndex::RawRow> CoOccurrenceIndex::GetRawRow(const std::string& item) const {
  std::shared_lock lock(mutex_);

  const Row* stored_row = FindRowLocked(item);
  if (stored_row == nullptr) {
    return std::nullopt;
  }

  RawRow row;
  row.decay_log = stored_row->decay_log;
  row.neighbors.reserve(stored_row->neighbors.Size());
  stored_row->neighbors.ForEach(
      [&](uint32_t neighbor, double stored) { row.neighbors.emplace_back(ids_.Name(neighbor), stored); });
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

  std::unordered_set<std::string_view> seen;
  seen.reserve(row.neighbors.size());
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
    if (!seen.insert(neighbor_id).second) {
      return IndexError("Row lists a neighbour twice: " + neighbor_id);
    }
  }

  std::unique_lock lock(mutex_);
  // A row ahead of the index would make its decay factor exceed one.
  if (row.decay_log > decay_log_) {
    return IndexError("Row decay position is ahead of the decay position");
  }
  IdPins pins(*this);
  if (row.neighbors.empty()) {
    if (const auto id = pins.PinExisting(item); id.has_value() && !rows_[*id].neighbors.Empty()) {
      ReleaseRowLocked(*id);
      generation_.fetch_add(1, std::memory_order_release);
    }
    return {};
  }

  const uint32_t id = pins.Pin(item);
  utils::FlatU32Map<double> neighbors;
  neighbors.Reserve(row.neighbors.size());
  for (const auto& [neighbor_id, stored] : row.neighbors) {
    const uint32_t neighbor = pins.Pin(neighbor_id);
    *neighbors.TryEmplace(neighbor).first = stored;
    ids_.AddRef(neighbor);
  }

  Row& target = rows_[id];
  if (!target.neighbors.Empty()) {
    ReleaseRowLocked(id);
  }
  target.decay_log = row.decay_log;
  target.neighbors = std::move(neighbors);
  ++row_count_;
  ids_.AddRef(id);
  NoteCreatedLocked(id);
  generation_.fetch_add(1, std::memory_order_release);
  return {};
}

std::vector<std::pair<std::string, double>> CoOccurrenceIndex::GetStoredItemScores() const {
  std::shared_lock lock(mutex_);
  std::vector<std::pair<std::string, double>> scores;
  scores.reserve(item_scores_.Size());
  item_scores_.ForEach([&](uint32_t id, double stored) { scores.emplace_back(ids_.Name(id), stored); });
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
  IdPins pins(*this);
  StoreItemScoreLocked(pins.Pin(id), stored);
  MaybeRebuildTopItemsLocked();
  return {};
}

CoOccurrenceIndexStatistics CoOccurrenceIndex::GetStatistics() const {
  std::shared_lock lock(mutex_);

  CoOccurrenceIndexStatistics stats;
  stats.tracked_ids = row_count_;

  // Count stored edges
  size_t pairs = 0;
  for (const Row& row : rows_) {
    pairs += row.neighbors.Size();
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
  size_t total = sizeof(*this) + ids_.MemoryUsage();

  // Row array, then each row's table at its allocated capacity
  total += rows_.capacity() * sizeof(Row);
  for (const Row& row : rows_) {
    total += row.neighbors.MemoryUsage();
  }

  total += item_scores_.MemoryUsage();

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
