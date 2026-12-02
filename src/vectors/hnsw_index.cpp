/**
 * @file hnsw_index.cpp
 * @brief HNSW index implementation
 */

#include "vectors/hnsw_index.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <queue>

#include "utils/structured_log.h"
#include "vectors/distance.h"

namespace nvecd::vectors {

namespace {

/// Upper bound on the layer a single node may occupy.
///
/// The geometric level distribution is unbounded in theory: an unlucky draw of
/// a near-zero random value produces an arbitrarily large level. Capping the
/// level keeps the per-node neighbor structure (and the graph height) bounded,
/// which prevents pathological memory growth from a single insertion. A bound
/// of 64 comfortably exceeds the height any realistic index reaches, since the
/// number of nodes required to populate level L grows as M^L.
constexpr uint32_t kMaxNodeLevel = 64;

std::atomic<uint64_t> g_visited_allocations{0};

/// Epoch-stamped visited marks, reused across searches on the same thread. A
/// node is visited when its stamp equals the current epoch, so starting a new
/// search is one increment instead of clearing or reallocating a set.
class VisitedMarks {
 public:
  /// Start a search over @p node_count nodes.
  void Begin(size_t node_count) {
    if (stamps_.size() < node_count) {
      if (stamps_.capacity() < node_count) {
        g_visited_allocations.fetch_add(1, std::memory_order_relaxed);
      }
      stamps_.resize(node_count, 0);
    }
    if (++epoch_ == 0) {  // Wrapped: stale stamps could alias the new epoch
      std::fill(stamps_.begin(), stamps_.end(), 0U);
      epoch_ = 1;
    }
  }

  /// Mark @p id visited. Returns true if it was not already.
  bool Mark(uint32_t id) {
    if (stamps_[id] == epoch_) {
      return false;
    }
    stamps_[id] = epoch_;
    return true;
  }

 private:
  std::vector<uint32_t> stamps_;
  uint32_t epoch_ = 0;
};

}  // namespace

uint64_t HnswIndex::VisitedBufferAllocations() {
  return g_visited_allocations.load(std::memory_order_relaxed);
}

// ============================================================================
// Construction / Move
// ============================================================================

HnswIndex::HnswIndex(uint32_t dimension, DistanceFunc distance_func, const Config& config)
    : config_(config),
      dimension_(dimension),
      distance_func_(distance_func),
      use_cosine_prenorm_(distance_func == CosineDistanceRaw),
      rng_(std::random_device{}()) {
  level_mult_ = 1.0 / std::log(static_cast<double>(std::max(config_.m, 2U)));

  if (config_.max_elements > 0) {
    nodes_.reserve(config_.max_elements);
    vector_norms_.reserve(config_.max_elements);
    compact_to_internal_.reserve(config_.max_elements);
  }
}

HnswIndex::HnswIndex(HnswIndex&& other) noexcept
    : config_(other.config_),
      dimension_(other.dimension_),
      distance_func_(other.distance_func_),
      nodes_(std::move(other.nodes_)),
      stash_(std::move(other.stash_)),
      vector_norms_(std::move(other.vector_norms_)),
      use_cosine_prenorm_(other.use_cosine_prenorm_),
      compact_to_internal_(std::move(other.compact_to_internal_)),
      entry_point_(other.entry_point_),
      max_level_(other.max_level_),
      active_count_(other.active_count_),
      level_mult_(other.level_mult_),
      rng_(std::move(other.rng_)) {
  other.entry_point_ = UINT32_MAX;
  other.max_level_ = 0;
  other.active_count_ = 0;
}

HnswIndex& HnswIndex::operator=(HnswIndex&& other) noexcept {
  if (this != &other) {
    config_ = other.config_;
    dimension_ = other.dimension_;
    distance_func_ = other.distance_func_;
    nodes_ = std::move(other.nodes_);
    stash_ = std::move(other.stash_);
    vector_norms_ = std::move(other.vector_norms_);
    compact_to_internal_ = std::move(other.compact_to_internal_);
    entry_point_ = other.entry_point_;
    max_level_ = other.max_level_;
    active_count_ = other.active_count_;
    level_mult_ = other.level_mult_;
    use_cosine_prenorm_ = other.use_cosine_prenorm_;
    rng_ = std::move(other.rng_);
    other.entry_point_ = UINT32_MAX;
    other.max_level_ = 0;
    other.active_count_ = 0;
  }
  return *this;
}

// ============================================================================
// Core HNSW Operations
// ============================================================================

uint32_t HnswIndex::RandomLevel() {
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  double r = dist(rng_);
  // uniform_real_distribution may return exactly 0.0. Taking -log(0.0) yields
  // +inf, and converting +inf to uint32_t is undefined behavior that can lead
  // to an absurd level and a bad_alloc when resizing the neighbor structure.
  // Clamp r to the smallest positive double so -log(r) stays finite.
  if (r <= 0.0) {
    r = std::numeric_limits<double>::min();
  }
  const double level_f = -std::log(r) * level_mult_;
  // The geometric draw is unbounded; clamp to a safe ceiling so a single
  // unlucky insertion cannot blow up the graph height.
  if (!(level_f < static_cast<double>(kMaxNodeLevel))) {
    return kMaxNodeLevel;
  }
  return static_cast<uint32_t>(level_f);
}

uint32_t HnswIndex::MaxNeighbors(uint32_t level) const {
  // Layer 0 gets 2*M connections, upper layers get M
  return (level == 0) ? config_.m * 2 : config_.m;
}

const float* HnswIndex::GetNodeVector(const RowView& rows, uint32_t internal_id) const {
  const Node& node = nodes_[internal_id];
  if (node.stash_slot != kNotStashed) {
    return stash_.data() + static_cast<size_t>(node.stash_slot) * dimension_;
  }
  return rows.base + static_cast<size_t>(node.compact_index) * dimension_;
}

float HnswIndex::ComputeDistance(const RowView& rows, const float* query, float query_norm,
                                 uint32_t internal_id) const {
  if (use_cosine_prenorm_) {
    return CosineSimilarityPreNorm(query, GetNodeVector(rows, internal_id), dimension_, query_norm,
                                   vector_norms_[internal_id]);
  }
  return distance_func_(query, GetNodeVector(rows, internal_id), dimension_);
}

std::vector<std::pair<float, uint32_t>> HnswIndex::SearchLayer(const RowView& rows, const float* query,
                                                               float query_norm, uint32_t entry_node, uint32_t layer,
                                                               uint32_t ef) const {
  // Max-heap for candidates (worst candidate on top for easy eviction)
  // Min-heap for visited-but-not-yet-expanded (best candidate on top)
  float entry_dist = ComputeDistance(rows, query, query_norm, entry_node);

  // candidates: max-heap (worst first) — the result set W
  auto cmp_max = [](const std::pair<float, uint32_t>& a, const std::pair<float, uint32_t>& b) {
    return a.first > b.first;
  };
  std::priority_queue<std::pair<float, uint32_t>, std::vector<std::pair<float, uint32_t>>, decltype(cmp_max)>
      candidates(cmp_max);

  // to_visit: min-heap (best first) — the candidate set C
  auto cmp_min = [](const std::pair<float, uint32_t>& a, const std::pair<float, uint32_t>& b) {
    return a.first < b.first;
  };
  std::priority_queue<std::pair<float, uint32_t>, std::vector<std::pair<float, uint32_t>>, decltype(cmp_min)> to_visit(
      cmp_min);

  // One buffer per thread: concurrent searches share the index but not the marks.
  thread_local VisitedMarks visited;
  visited.Begin(nodes_.size());
  visited.Mark(entry_node);

  candidates.push({entry_dist, entry_node});
  to_visit.push({entry_dist, entry_node});

  while (!to_visit.empty()) {
    auto [c_dist, c_id] = to_visit.top();

    // If the closest unvisited candidate is worse than the worst in result set
    // and we have enough results, stop
    float worst_dist = candidates.top().first;
    if (c_dist < worst_dist && candidates.size() >= ef) {
      break;
    }
    to_visit.pop();

    // Expand neighbors of c_id at this layer
    const auto& neighbors = nodes_[c_id].neighbors;
    if (layer >= neighbors.size()) {
      continue;
    }

    for (uint32_t neighbor_id : neighbors[layer]) {
      if (!visited.Mark(neighbor_id)) {
        continue;
      }

      float dist = ComputeDistance(rows, query, query_norm, neighbor_id);

      if (candidates.size() < ef || dist > candidates.top().first) {
        candidates.push({dist, neighbor_id});
        to_visit.push({dist, neighbor_id});

        if (candidates.size() > ef) {
          candidates.pop();
        }
      }
    }
  }

  // Extract results from candidates heap
  std::vector<std::pair<float, uint32_t>> result;
  result.reserve(candidates.size());
  while (!candidates.empty()) {
    result.push_back(candidates.top());
    candidates.pop();
  }
  // Sort by distance descending (highest similarity first)
  std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  return result;
}

float HnswIndex::NodeToNodeSimilarity(const RowView& rows, uint32_t lhs, uint32_t rhs) const {
  const float* lhs_vec = GetNodeVector(rows, lhs);
  const float* rhs_vec = GetNodeVector(rows, rhs);
  if (use_cosine_prenorm_) {
    return CosineSimilarityPreNorm(lhs_vec, rhs_vec, dimension_, vector_norms_[lhs], vector_norms_[rhs]);
  }
  return distance_func_(lhs_vec, rhs_vec, dimension_);
}

uint32_t HnswIndex::GreedyDescend(const RowView& rows, const float* query, float query_norm, uint32_t entry_node,
                                  int top_level, int stop_level) const {
  uint32_t cur_node = entry_node;
  for (int l = top_level; l > stop_level; --l) {
    float cur_dist = ComputeDistance(rows, query, query_norm, cur_node);
    bool changed = true;
    while (changed) {
      changed = false;
      if (static_cast<uint32_t>(l) < nodes_[cur_node].neighbors.size()) {
        for (uint32_t neighbor : nodes_[cur_node].neighbors[l]) {
          float d = ComputeDistance(rows, query, query_norm, neighbor);
          if (d > cur_dist) {
            cur_node = neighbor;
            cur_dist = d;
            changed = true;
          }
        }
      }
    }
  }
  return cur_node;
}

std::vector<uint32_t> HnswIndex::SelectNeighbors(const RowView& rows,
                                                 const std::vector<std::pair<float, uint32_t>>& candidates,
                                                 uint32_t max_count) const {
  // Neighbour selection heuristic from Malkov & Yashunin, Algorithm 4.
  //
  // Taking the M nearest candidates outright looks correct and is not: in a
  // dense region every link then points back into the same cluster, the graph
  // loses the long edges that let a search cross between regions, and queries
  // settle into local minima. The symptom is recall that only climbs once
  // ef_search grows large enough to brute-force past the graph.
  //
  // A candidate is kept only when it sits closer to the inserted point than to
  // anything already selected, which keeps the retained edges pointing in
  // different directions.
  std::vector<uint32_t> selected;
  if (candidates.empty() || max_count == 0) {
    return selected;
  }
  selected.reserve(std::min(max_count, static_cast<uint32_t>(candidates.size())));

  // Candidates arrive sorted by similarity to the inserted point, best first.
  for (const auto& [sim_to_query, cand_id] : candidates) {
    if (selected.size() >= max_count) {
      break;
    }
    bool keep = true;
    for (uint32_t sel_id : selected) {
      if (NodeToNodeSimilarity(rows, cand_id, sel_id) > sim_to_query) {
        keep = false;
        break;
      }
    }
    if (keep) {
      selected.push_back(cand_id);
    }
  }

  // The heuristic can return fewer than max_count. Top the list up with the
  // best rejected candidates so a node still spends its whole connection
  // budget rather than ending up sparsely linked.
  if (selected.size() < max_count) {
    for (const auto& [sim_to_query, cand_id] : candidates) {
      if (selected.size() >= max_count) {
        break;
      }
      if (std::find(selected.begin(), selected.end(), cand_id) == selected.end()) {
        selected.push_back(cand_id);
      }
    }
  }
  return selected;
}

// ============================================================================
// AnnIndex Interface
// ============================================================================

void HnswIndex::Add(uint32_t compact_index, const RowView& rows) {
  std::unique_lock lock(mutex_);
  AddLocked(compact_index, rows);
}

bool HnswIndex::NeedsCompaction() const {
  std::shared_lock lock(mutex_);
  if (nodes_.size() < config_.rebuild_min_nodes || nodes_.empty()) {
    return false;
  }
  const size_t tombstones = nodes_.size() - active_count_;
  return static_cast<double>(tombstones) / static_cast<double>(nodes_.size()) >=
         static_cast<double>(config_.rebuild_tombstone_ratio);
}

void HnswIndex::AddLocked(uint32_t compact_index, const RowView& rows) {
  uint32_t internal_id = static_cast<uint32_t>(nodes_.size());
  const float* vector = rows.base + static_cast<size_t>(compact_index) * dimension_;
  const float vector_norm = use_cosine_prenorm_ ? simd::GetOptimalImpl().l2_norm(vector, dimension_) : 0.0F;

  // Grow compact_to_internal_ if needed
  if (compact_index >= compact_to_internal_.size()) {
    compact_to_internal_.resize(compact_index + 1, UINT32_MAX);
  }

  // Overwrite (re-VECSET of the same id / reused tombstone slot): retire the
  // previous node for this compact_index instead of orphaning it. Leaving it
  // live would double-count active_count_, return the item twice from Search,
  // and keep ranking it by the stale embedding. A fresh node is inserted below
  // so the new embedding participates in the graph.
  uint32_t previous_internal = compact_to_internal_[compact_index];
  if (previous_internal != UINT32_MAX && previous_internal < nodes_.size() && !nodes_[previous_internal].deleted) {
    nodes_[previous_internal].deleted = true;
    if (active_count_ > 0) {
      --active_count_;
    }
  }

  compact_to_internal_[compact_index] = internal_id;
  vector_norms_.push_back(vector_norm);

  // Create node with random level
  uint32_t level = RandomLevel();

  Node node;
  node.compact_index = compact_index;
  node.level = level;
  node.deleted = false;
  node.neighbors.resize(level + 1);
  nodes_.push_back(std::move(node));
  active_count_++;

  // First node: set as entry point
  if (entry_point_ == UINT32_MAX) {
    entry_point_ = internal_id;
    max_level_ = level;
    return;
  }

  // Navigate from top to the node's level, finding the closest entry at each layer
  uint32_t cur_node =
      GreedyDescend(rows, vector, vector_norm, entry_point_, static_cast<int>(max_level_), static_cast<int>(level));

  // Insert into layers from level down to 0
  for (int l = static_cast<int>(std::min(level, max_level_)); l >= 0; --l) {
    uint32_t layer = static_cast<uint32_t>(l);
    uint32_t ef = config_.ef_construction;

    auto candidates = SearchLayer(rows, vector, vector_norm, cur_node, layer, ef);

    // Select neighbors for this layer
    uint32_t max_conn = MaxNeighbors(layer);
    auto selected = SelectNeighbors(rows, candidates, max_conn);

    // Set forward links (new node -> selected neighbors)
    nodes_[internal_id].neighbors[layer] = selected;

    // Set reverse links (selected neighbors -> new node)
    for (uint32_t neighbor_id : selected) {
      auto& neighbor_links = nodes_[neighbor_id].neighbors;
      if (layer >= neighbor_links.size()) {
        continue;
      }
      neighbor_links[layer].push_back(internal_id);

      // Prune if too many connections
      if (neighbor_links[layer].size() > max_conn) {
        // Build candidate list with distances from the neighbor's perspective
        std::vector<std::pair<float, uint32_t>> neighbor_candidates;
        neighbor_candidates.reserve(neighbor_links[layer].size());
        for (uint32_t nid : neighbor_links[layer]) {
          neighbor_candidates.push_back({NodeToNodeSimilarity(rows, neighbor_id, nid), nid});
        }
        std::sort(neighbor_candidates.begin(), neighbor_candidates.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        auto pruned = SelectNeighbors(rows, neighbor_candidates, max_conn);
        neighbor_links[layer] = std::move(pruned);
      }
    }

    // Use best candidate as entry for next layer down
    if (!candidates.empty()) {
      cur_node = candidates[0].second;
    }
  }

  // Update entry point if new node has higher level
  if (level > max_level_) {
    entry_point_ = internal_id;
    max_level_ = level;
  }
}

void HnswIndex::MarkDeleted(uint32_t compact_index) {
  std::unique_lock lock(mutex_);

  if (compact_index >= compact_to_internal_.size()) {
    return;
  }
  uint32_t internal_id = compact_to_internal_[compact_index];
  // A mapping entry past the node array cannot be retired, and dereferencing it
  // would read outside nodes_.
  if (internal_id == UINT32_MAX || internal_id >= nodes_.size()) {
    return;
  }
  if (!nodes_[internal_id].deleted) {
    nodes_[internal_id].deleted = true;
    // active_count_ is unsigned: decrementing it at zero wraps to UINT32_MAX and
    // turns the tombstone ratio in NeedsCompaction into a size_t underflow.
    if (active_count_ > 0) {
      --active_count_;
    }
  }
}

void HnswIndex::OnRowReplace(size_t compact_index, const float* old_row) {
  std::unique_lock lock(mutex_);

  if (compact_index >= compact_to_internal_.size()) {
    return;
  }
  // Only the latest node for a compact index reads the row; earlier ones were
  // stashed when the row was last replaced.
  const uint32_t internal_id = compact_to_internal_[compact_index];
  if (internal_id == UINT32_MAX || internal_id >= nodes_.size()) {
    return;
  }
  Node& node = nodes_[internal_id];
  if (node.stash_slot != kNotStashed) {
    return;
  }
  const size_t offset = stash_.size();
  stash_.insert(stash_.end(), old_row, old_row + dimension_);
  node.stash_slot = static_cast<uint32_t>(offset / dimension_);
  if (!node.deleted) {
    node.deleted = true;
    if (active_count_ > 0) {
      --active_count_;
    }
  }
}

std::vector<std::pair<uint32_t, float>> HnswIndex::Search(const float* query, uint32_t top_k,
                                                          const RowView& rows) const {
  std::shared_lock lock(mutex_);

  if (top_k == 0 || query == nullptr || entry_point_ == UINT32_MAX || active_count_ == 0) {
    return {};
  }
  // Nodes stride the rows at the bound dimension; rows of another width are not
  // the rows this graph was built over.
  if (rows.base == nullptr || rows.dim != dimension_) {
    return {};
  }

  // Use ef_search as the search width (at least top_k)
  uint32_t ef = std::max(config_.ef_search, top_k);
  const float query_norm = use_cosine_prenorm_ ? simd::GetOptimalImpl().l2_norm(query, dimension_) : 0.0F;

  // Navigate from top layers to layer 1, finding closest entry
  const uint32_t cur_node = GreedyDescend(rows, query, query_norm, entry_point_, static_cast<int>(max_level_), 0);

  std::vector<std::pair<uint32_t, float>> results;
  while (true) {
    auto candidates = SearchLayer(rows, query, query_norm, cur_node, 0, ef);
    results.clear();
    results.reserve(std::min(static_cast<uint32_t>(candidates.size()), top_k));
    for (const auto& [score, internal_id] : candidates) {
      if (nodes_[internal_id].deleted) {
        continue;
      }
      results.push_back({nodes_[internal_id].compact_index, score});
      if (static_cast<uint32_t>(results.size()) >= top_k) {
        break;
      }
    }
    if (results.size() >= top_k || ef >= nodes_.size()) {
      break;
    }
    // Deleted candidates consume the first search budget. Expand until the
    // requested live count is found or every node has been considered.
    ef = static_cast<uint32_t>(std::min<size_t>(nodes_.size(), std::max<size_t>(ef + 1, ef * 2ULL)));
  }

  return results;
}

void HnswIndex::Rebuild(const RowView& rows, const std::vector<bool>* deleted) {
  std::unique_lock lock(mutex_);

  // Clear existing state
  nodes_.clear();
  std::vector<float>().swap(stash_);
  vector_norms_.clear();
  compact_to_internal_.clear();
  entry_point_ = UINT32_MAX;
  max_level_ = 0;
  active_count_ = 0;
  dimension_ = static_cast<uint32_t>(rows.dim);

  if (rows.count == 0 || rows.base == nullptr) {
    return;
  }
  const auto count = static_cast<uint32_t>(rows.count);

  // Reserve space. compact_to_internal_ must be seeded with the empty sentinel
  // (UINT32_MAX), not zero-filled: Add() reads compact_to_internal_[compact_index]
  // to detect an overwrite, and a stray 0 would be misread as "live node 0" and
  // wrongly retire it.
  nodes_.reserve(count);
  vector_norms_.reserve(count);
  compact_to_internal_.assign(count, UINT32_MAX);

  // Re-insert all vectors while retaining the exclusive lock. Readers either
  // observe the old graph before Rebuild starts or the complete replacement;
  // they never search an empty/partially rebuilt graph.
  for (uint32_t i = 0; i < count; ++i) {
    if (deleted != nullptr && i < deleted->size() && (*deleted)[i]) {
      continue;
    }
    AddLocked(i, rows);
  }
}

uint32_t HnswIndex::Dimension() const {
  std::shared_lock lock(mutex_);
  return dimension_;
}

uint32_t HnswIndex::Size() const {
  std::shared_lock lock(mutex_);
  return active_count_;
}

// ============================================================================
// HNSW-specific methods
// ============================================================================

void HnswIndex::SetEfSearch(uint32_t ef_search) {
  std::unique_lock lock(mutex_);
  config_.ef_search = ef_search;
}

uint32_t HnswIndex::GetEfSearch() const {
  std::shared_lock lock(mutex_);
  return config_.ef_search;
}

uint32_t HnswIndex::GetMaxLevel() const {
  std::shared_lock lock(mutex_);
  return max_level_;
}

uint32_t HnswIndex::GetNodeCount() const {
  std::shared_lock lock(mutex_);
  return static_cast<uint32_t>(nodes_.size());
}

uint32_t HnswIndex::GetTombstoneCount() const {
  std::shared_lock lock(mutex_);
  return static_cast<uint32_t>(nodes_.size() - active_count_);
}

size_t HnswIndex::MemoryUsage() const {
  std::shared_lock lock(mutex_);
  size_t bytes = sizeof(*this) + nodes_.capacity() * sizeof(Node) + stash_.capacity() * sizeof(float) +
                 vector_norms_.capacity() * sizeof(float) + compact_to_internal_.capacity() * sizeof(uint32_t);
  for (const auto& node : nodes_) {
    bytes += node.neighbors.capacity() * sizeof(std::vector<uint32_t>);
    for (const auto& layer : node.neighbors) {
      bytes += layer.capacity() * sizeof(uint32_t);
    }
  }
  return bytes;
}

size_t HnswIndex::StashBytes() const {
  std::shared_lock lock(mutex_);
  return stash_.capacity() * sizeof(float);
}

}  // namespace nvecd::vectors
