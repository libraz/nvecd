/**
 * @file feed_e2e_test.cpp
 * @brief End-to-end tests for feed commands over TCP
 */

// Model:using{omitted,events,vectors,fusion} x adaptive{omitted,on,off} x filter{none,all_match,some_match,none_match}
// x exclude_seen{omitted,on,off} x exclude{none,outside_candidates,includes_top} x seeds{omitted,1,over_buffer} x
// diversify{none,cap_1,cap_ge_candidates} x explain{omitted,on} x seed_vectors{all,some,none}

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../test_server_fixture.h"
#include "../test_tcp_client.h"
#include "client/protocol_transport.h"

namespace {

using Vec3 = std::array<double, 3>;

constexpr size_t kSeedCount = 4;
constexpr size_t kCandidateCount = 60;
constexpr int kTopK = 10;
constexpr uint64_t kTimestampEpoch = 1730000000;
constexpr float kWireScoreTolerance = 0.00011F;
// Above 1024, this tolerance is below one float step, so scores must match exactly.

struct SeedSpec {
  std::string id;
  int score = 0;
  Vec3 vector{};
};

struct ContextEventSpec {
  size_t seed_index = 0;
  int score = 0;
  uint64_t timestamp = 0;
  bool is_delete = false;
};

struct CandidateSpec {
  std::string id;
  Vec3 vector{};
  int group = 0;
  bool skip_class = false;
  std::array<int, kSeedCount> event_scores{};
};

struct MatrixCorpus {
  std::array<SeedSpec, kSeedCount> seeds;
  std::vector<ContextEventSpec> context_events;
  std::vector<CandidateSpec> candidates;
};

struct MatrixRow {
  const char* using_mode;
  const char* adaptive;
  const char* filter;
  const char* exclude_seen;
  const char* exclude;
  const char* seeds;
  const char* diversify;
  const char* explain;
  const char* seed_vectors;
};

struct ScoredCandidate {
  std::string id;
  float score = 0.0F;
};

const std::array<Vec3, kSeedCount>& SeedVectors() {
  static const std::array<Vec3, kSeedCount> vectors = {
      {{1.0, 0.15, 0.1}, {0.15, 1.0, 0.2}, {0.1, 0.2, 1.0}, {0.65, 0.55, 0.5}}};
  return vectors;
}

Vec3 CandidateVector(size_t index) {
  return {0.22 + static_cast<double>(index % 19) * 0.031, 0.17 + static_cast<double>((index * 7) % 23) * 0.027,
          0.19 + static_cast<double>((index * 11) % 29) * 0.021};
}

int CandidateEventScore(size_t seed_index, size_t candidate_index) {
  return 5 + static_cast<int>((candidate_index * 17 + seed_index * 29 + candidate_index * seed_index * 7) % 96);
}

std::string CandidateId(size_t index) {
  std::ostringstream stream;
  stream << "candidate_" << std::setw(2) << std::setfill('0') << index;
  return stream.str();
}

std::string SeedScenario(std::string_view seed_vectors) {
  if (seed_vectors == "all") {
    return "all";
  }
  if (seed_vectors == "some") {
    return "some";
  }
  return "none";
}

std::string SeedId(size_t index) {
  return "feed_seed_" + std::to_string(index);
}

std::string TimestampArgument(uint64_t timestamp) {
  return "timestamp=" + std::to_string(timestamp);
}

std::string FeedContext() {
  return "feed_context";
}

bool HasSeedVector(std::string_view scenario, size_t index) {
  return scenario == "all" || (scenario == "some" && (index == 0 || index == 3));
}

std::string FormatNumber(double value) {
  std::ostringstream stream;
  stream << std::fixed << std::setprecision(6) << value;
  return stream.str();
}

std::string FormatVectorCommand(const std::string& id, const Vec3& vector) {
  return "VECSET " + id + " " + FormatNumber(vector[0]) + " " + FormatNumber(vector[1]) + " " + FormatNumber(vector[2]);
}

std::string FormatMetadataCommand(const std::string& id, const std::string& group, const std::string& category) {
  return "METASET " + id + " eligible:true,group:" + group + ",class:" + category;
}

bool SendExpected(TcpClient& client, const std::string& command, const std::string& expected) {
  const std::string response = client.SendCommand(command);
  if (response != expected) {
    ADD_FAILURE() << command << " returned [" << response << "] instead of [" << expected << "]";
    return false;
  }
  return true;
}

bool PopulateMatrixCorpus(TcpClient& client, MatrixCorpus& corpus) {
  constexpr std::array<int, kSeedCount> kSeedScores = {19, 37, 58, 83};
  constexpr std::array<uint64_t, kSeedCount> kSeedTimestampOffsets = {60, 0, 70, 10};
  const std::string feed_context = FeedContext();
  for (size_t seed_index = 0; seed_index < kSeedCount; ++seed_index) {
    const uint64_t timestamp = kTimestampEpoch + kSeedTimestampOffsets[seed_index];
    SeedSpec seed{SeedId(seed_index), kSeedScores[seed_index], SeedVectors()[seed_index]};
    corpus.seeds[seed_index] = seed;
    if (!SendExpected(client,
                      "EVENT " + feed_context + " ADD " + seed.id + " " + std::to_string(seed.score) + " " +
                          TimestampArgument(timestamp),
                      "OK EVENT\r\n")) {
      return false;
    }
    corpus.context_events.push_back({seed_index, seed.score, timestamp, false});
    if (!SendExpected(client, FormatMetadataCommand(seed.id, "seed" + std::to_string(seed_index), "keep"),
                      "OK METASET\r\n")) {
      return false;
    }
    if (!SendExpected(client, FormatVectorCommand(seed.id, seed.vector), "OK VECSET\r\n")) {
      return false;
    }

    const std::string graph_context = "feed_graph_" + std::to_string(seed_index);
    if (!SendExpected(client,
                      "EVENT " + graph_context + " ADD " + seed.id + " " + std::to_string(seed.score) + " " +
                          TimestampArgument(kTimestampEpoch),
                      "OK EVENT\r\n")) {
      return false;
    }
    for (size_t candidate_index = 0; candidate_index < kCandidateCount; ++candidate_index) {
      const std::string id = CandidateId(candidate_index);
      const int score = CandidateEventScore(seed_index, candidate_index);
      if (!SendExpected(client,
                        "EVENT " + graph_context + " ADD " + id + " " + std::to_string(score) + " " +
                            TimestampArgument(kTimestampEpoch),
                        "OK EVENT\r\n")) {
        return false;
      }
    }
  }

  constexpr size_t kDeletedSeedIndex = 2;
  constexpr uint64_t kDeleteTimestamp = kTimestampEpoch + 220;
  if (!SendExpected(client,
                    "EVENT " + feed_context + " DEL " + corpus.seeds[kDeletedSeedIndex].id + " " +
                        TimestampArgument(kDeleteTimestamp),
                    "OK EVENT\r\n")) {
    return false;
  }
  corpus.context_events.push_back({kDeletedSeedIndex, 0, kDeleteTimestamp, true});

  corpus.candidates.reserve(kCandidateCount);
  for (size_t index = 0; index < kCandidateCount; ++index) {
    CandidateSpec candidate{
        CandidateId(index), CandidateVector(index), static_cast<int>(index % 5), index % 2 == 0, {}};
    for (size_t seed_index = 0; seed_index < kSeedCount; ++seed_index) {
      candidate.event_scores[seed_index] = CandidateEventScore(seed_index, index);
    }
    if (!SendExpected(client, FormatVectorCommand(candidate.id, candidate.vector), "OK VECSET\r\n")) {
      return false;
    }
    const std::string category = candidate.skip_class ? "skip" : "keep";
    if (!SendExpected(client, FormatMetadataCommand(candidate.id, "group" + std::to_string(candidate.group), category),
                      "OK METASET\r\n")) {
      return false;
    }
    corpus.candidates.push_back(std::move(candidate));
  }
  if (!SendExpected(client, "METASET absent_outside_candidate eligible:true,group:outside,class:keep",
                    "OK METASET\r\n")) {
    return false;
  }
  return true;
}

bool SetSeedVectors(TcpClient& client, const MatrixCorpus& corpus, std::string_view scenario,
                    std::array<bool, kSeedCount>& current_state) {
  for (size_t seed_index = 0; seed_index < kSeedCount; ++seed_index) {
    const bool desired = HasSeedVector(scenario, seed_index);
    if (desired == current_state[seed_index]) {
      continue;
    }
    const std::string id = corpus.seeds[seed_index].id;
    const std::string command = desired ? FormatVectorCommand(id, corpus.seeds[seed_index].vector) : "VECDEL " + id;
    const std::string expected = desired ? "OK VECSET\r\n" : "OK VECDEL\r\n";
    if (!SendExpected(client, command, expected)) {
      return false;
    }
    current_state[seed_index] = desired;
  }
  return true;
}

double Norm(const Vec3& vector) {
  double sum = 0.0;
  for (double component : vector) {
    sum += component * component;
  }
  return std::sqrt(sum);
}

Vec3 Unit(const Vec3& vector) {
  const double norm = Norm(vector);
  return {vector[0] / norm, vector[1] / norm, vector[2] / norm};
}

double Cosine(const Vec3& left, const Vec3& right) {
  const double left_norm = Norm(left);
  const double right_norm = Norm(right);
  return (left[0] * right[0] + left[1] * right[1] + left[2] * right[2]) / (left_norm * right_norm);
}

size_t PositiveNeighborCount(size_t seed_index, const MatrixCorpus& corpus) {
  size_t count = 0;
  for (const auto& candidate : corpus.candidates) {
    if (candidate.event_scores[seed_index] > 0) {
      ++count;
    }
  }
  for (size_t other_seed = 0; other_seed < kSeedCount; ++other_seed) {
    if (other_seed != seed_index && corpus.seeds[other_seed].score > 0) {
      ++count;
    }
  }
  return count;
}

bool AdmitsFilter(const std::string& id, std::string_view filter, const MatrixCorpus& corpus) {
  if (filter == "none") {
    return true;
  }
  if (filter == "none_match") {
    return false;
  }
  if (filter == "all_match") {
    return true;
  }
  for (const auto& seed : corpus.seeds) {
    if (seed.id == id) {
      return true;
    }
  }
  for (const auto& candidate : corpus.candidates) {
    if (candidate.id == id) {
      return !candidate.skip_class;
    }
  }
  return false;
}

struct WeightedSeed {
  size_t index = 0;
  double weight = 0.0;
};

struct SeedState {
  double weight = 0.0;
  size_t last_position = 0;
  bool last_is_delete = false;
};

std::vector<WeightedSeed> SelectedSeeds(const MatrixRow& row, const MatrixCorpus& corpus, double half_life_sec) {
  if (corpus.context_events.empty()) {
    return {};
  }

  uint64_t reference_timestamp = 0;
  for (const auto& event : corpus.context_events) {
    reference_timestamp = std::max(reference_timestamp, event.timestamp);
  }

  constexpr double kMinimumDecay = 1.0e-6;
  const bool decay_enabled = half_life_sec > 0.0;
  const double inverse_half_life = decay_enabled ? 1.0 / half_life_sec : 0.0;
  std::array<SeedState, kSeedCount> states{};
  for (size_t position = 0; position < corpus.context_events.size(); ++position) {
    const ContextEventSpec& event = corpus.context_events[position];
    SeedState& state = states[event.seed_index];
    state.last_position = position;
    state.last_is_delete = event.is_delete;
    if (event.is_delete) {
      continue;
    }

    double decay = 1.0;
    if (decay_enabled && event.timestamp != reference_timestamp) {
      const double age = static_cast<double>(reference_timestamp - event.timestamp);
      decay = std::max(std::exp2(-age * inverse_half_life), kMinimumDecay);
    }
    state.weight += static_cast<double>(event.score) * decay;
  }

  std::vector<size_t> ordered_indexes;
  ordered_indexes.reserve(kSeedCount);
  for (size_t index = 0; index < states.size(); ++index) {
    if (!states[index].last_is_delete && states[index].weight > 0.0) {
      ordered_indexes.push_back(index);
    }
  }
  std::sort(ordered_indexes.begin(), ordered_indexes.end(),
            [&states](size_t left, size_t right) { return states[left].last_position > states[right].last_position; });

  const size_t requested_count = std::string_view(row.seeds) == "1" ? 1 : ordered_indexes.size();
  if (ordered_indexes.size() > requested_count) {
    ordered_indexes.resize(requested_count);
  }
  if (ordered_indexes.empty()) {
    return {};
  }
  if (ordered_indexes.size() == 1) {
    return {{ordered_indexes.front(), 1.0}};
  }

  double total_weight = 0.0;
  for (size_t index : ordered_indexes) {
    total_weight += states[index].weight;
  }
  std::vector<WeightedSeed> selected;
  selected.reserve(ordered_indexes.size());
  for (size_t index : ordered_indexes) {
    selected.push_back({index, states[index].weight / total_weight});
  }
  return selected;
}

std::unordered_set<std::string> ExcludedIds(const MatrixRow& row, const MatrixCorpus& corpus,
                                            const std::optional<std::string>& explicit_exclude) {
  std::unordered_set<std::string> excluded;
  if (std::string_view(row.exclude_seen) != "off") {
    for (const auto& event : corpus.context_events) {
      excluded.insert(SeedId(event.seed_index));
    }
  }
  if (explicit_exclude) {
    excluded.insert(*explicit_exclude);
  }
  if (std::string_view(row.exclude) == "outside_candidates") {
    excluded.insert("absent_outside_candidate");
  }
  return excluded;
}

bool ScoreOrder(const ScoredCandidate& left, const ScoredCandidate& right) {
  if (left.score != right.score) {
    return left.score > right.score;
  }
  return left.id < right.id;
}

std::optional<int> GroupForId(const std::string& id, const MatrixCorpus& corpus) {
  for (size_t index = 0; index < kSeedCount; ++index) {
    if (SeedId(index) == id) {
      return 100 + static_cast<int>(index);
    }
  }
  for (const auto& candidate : corpus.candidates) {
    if (candidate.id == id) {
      return candidate.group;
    }
  }
  return std::nullopt;
}

std::vector<ScoredCandidate> ApplyDiversify(std::vector<ScoredCandidate> ordered, const MatrixRow& row,
                                            const MatrixCorpus& corpus) {
  std::vector<ScoredCandidate> selected;
  selected.reserve(kTopK);
  std::unordered_map<int, int> counts;
  const bool cap_one = std::string_view(row.diversify) == "cap_1";
  for (const auto& candidate : ordered) {
    if (cap_one) {
      const auto group = GroupForId(candidate.id, corpus);
      if (group && counts[*group] >= 1) {
        continue;
      }
      if (group) {
        ++counts[*group];
      }
    }
    selected.push_back(candidate);
    if (selected.size() == kTopK) {
      break;
    }
  }
  return selected;
}

std::vector<ScoredCandidate> EventSource(const MatrixRow& row, const MatrixCorpus& corpus,
                                         const std::vector<WeightedSeed>& selected,
                                         const std::optional<std::string>& explicit_exclude) {
  const auto excluded = ExcludedIds(row, corpus, explicit_exclude);
  std::vector<ScoredCandidate> source;
  for (size_t candidate_index = 0; candidate_index < kCandidateCount; ++candidate_index) {
    const CandidateSpec& candidate = corpus.candidates[candidate_index];
    if (!AdmitsFilter(candidate.id, row.filter, corpus) || excluded.count(candidate.id) != 0) {
      continue;
    }
    double raw_score = 0.0;
    for (const WeightedSeed& seed : selected) {
      const int pair_score = corpus.seeds[seed.index].score * candidate.event_scores[seed.index];
      raw_score += seed.weight * pair_score;
    }
    if (raw_score > 0.0) {
      source.push_back({candidate.id, static_cast<float>(raw_score)});
    }
  }

  for (size_t candidate_seed = 0; candidate_seed < kSeedCount; ++candidate_seed) {
    const std::string id = SeedId(candidate_seed);
    if (!AdmitsFilter(id, row.filter, corpus) || excluded.count(id) != 0) {
      continue;
    }
    double raw_score = 0.0;
    for (const WeightedSeed& seed : selected) {
      if (seed.index == candidate_seed) {
        continue;
      }
      const int pair_score = corpus.seeds[seed.index].score * corpus.seeds[candidate_seed].score;
      raw_score += seed.weight * pair_score;
    }
    if (raw_score > 0.0) {
      source.push_back({id, static_cast<float>(raw_score)});
    }
  }
  std::sort(source.begin(), source.end(), ScoreOrder);
  return source;
}

std::vector<ScoredCandidate> VectorSource(const MatrixRow& row, const MatrixCorpus& corpus, std::string_view scenario,
                                          const std::vector<WeightedSeed>& selected,
                                          const std::optional<std::string>& explicit_exclude) {
  std::vector<WeightedSeed> vector_seeds;
  double vector_weight_sum = 0.0;
  for (const WeightedSeed& seed : selected) {
    if (HasSeedVector(scenario, seed.index)) {
      vector_seeds.push_back(seed);
      vector_weight_sum += seed.weight;
    }
  }
  if (vector_seeds.empty()) {
    return {};
  }

  Vec3 query{};
  if (vector_seeds.size() == 1) {
    query = corpus.seeds[vector_seeds.front().index].vector;
  } else {
    for (const WeightedSeed& seed : vector_seeds) {
      const double weight = seed.weight / vector_weight_sum;
      const Vec3 unit = Unit(corpus.seeds[seed.index].vector);
      for (size_t dimension = 0; dimension < query.size(); ++dimension) {
        query[dimension] += weight * unit[dimension];
      }
    }
  }
  const auto excluded = ExcludedIds(row, corpus, explicit_exclude);
  std::vector<ScoredCandidate> source;
  for (const auto& candidate : corpus.candidates) {
    if (!AdmitsFilter(candidate.id, row.filter, corpus) || excluded.count(candidate.id) != 0) {
      continue;
    }
    const double score = Cosine(query, candidate.vector);
    if (score >= 0.0) {
      source.push_back({candidate.id, static_cast<float>(score)});
    }
  }
  for (size_t seed_index = 0; seed_index < kSeedCount; ++seed_index) {
    if (!HasSeedVector(scenario, seed_index)) {
      continue;
    }
    const std::string id = SeedId(seed_index);
    if (!AdmitsFilter(id, row.filter, corpus) || excluded.count(id) != 0) {
      continue;
    }
    const double score = Cosine(query, corpus.seeds[seed_index].vector);
    if (score >= 0.0) {
      source.push_back({id, static_cast<float>(score)});
    }
  }
  std::sort(source.begin(), source.end(), ScoreOrder);
  return source;
}

std::vector<ScoredCandidate> NormalizeSource(const std::vector<ScoredCandidate>& source) {
  if (source.empty()) {
    return {};
  }
  float minimum = source.front().score;
  float maximum = source.front().score;
  for (const auto& candidate : source) {
    minimum = std::min(minimum, candidate.score);
    maximum = std::max(maximum, candidate.score);
  }
  std::vector<ScoredCandidate> normalized;
  normalized.reserve(source.size());
  if (source.size() <= 1 || maximum - minimum < 1.0e-4F) {
    for (const auto& candidate : source) {
      normalized.push_back({candidate.id, std::clamp(candidate.score, 0.0F, 1.0F)});
    }
    return normalized;
  }
  const double range = static_cast<double>(maximum - minimum);
  for (const auto& candidate : source) {
    normalized.push_back({candidate.id, static_cast<float>((static_cast<double>(candidate.score - minimum)) / range)});
  }
  return normalized;
}

std::vector<ScoredCandidate> ReferenceResults(const MatrixRow& row, const MatrixCorpus& corpus,
                                              std::string_view scenario, const nvecd::config::Config& config,
                                              const std::optional<std::string>& explicit_exclude = std::nullopt) {
  const std::string_view mode = std::string_view(row.using_mode) == "omitted" ? "fusion" : row.using_mode;
  const auto selected = SelectedSeeds(row, corpus, config.events.temporal_half_life_sec);
  std::vector<ScoredCandidate> events;
  std::vector<ScoredCandidate> vectors;
  if (mode == "events" || mode == "fusion") {
    events = EventSource(row, corpus, selected, explicit_exclude);
  }
  if (mode == "vectors" || mode == "fusion") {
    vectors = VectorSource(row, corpus, scenario, selected, explicit_exclude);
  }

  if (mode == "events" || mode == "vectors") {
    auto& source = mode == "events" ? events : vectors;
    return ApplyDiversify(std::move(source), row, corpus);
  }

  const size_t fusion_fetch = std::min<size_t>(static_cast<size_t>(kTopK) * 3, config.similarity.max_top_k);
  if (events.size() > fusion_fetch) {
    events.resize(fusion_fetch);
  }
  if (vectors.size() > fusion_fetch) {
    vectors.resize(fusion_fetch);
  }
  const bool both_sources = !events.empty() && !vectors.empty();
  const auto normalized_events = both_sources ? NormalizeSource(events) : events;
  const auto normalized_vectors = both_sources ? NormalizeSource(vectors) : vectors;
  std::unordered_map<std::string, float> event_scores;
  std::unordered_map<std::string, float> vector_scores;
  for (const auto& candidate : normalized_events) {
    event_scores.emplace(candidate.id, candidate.score);
  }
  for (const auto& candidate : normalized_vectors) {
    vector_scores.emplace(candidate.id, candidate.score);
  }

  float event_weight = 0.0F;
  float vector_weight = 0.0F;
  if (both_sources) {
    double configured_vector_weight = config.similarity.fusion_alpha;
    double configured_event_weight = config.similarity.fusion_beta;
    const bool adaptive = std::string_view(row.adaptive) == "on" ||
                          (std::string_view(row.adaptive) == "omitted" && config.similarity.adaptive_fusion);
    if (adaptive) {
      double weighted_neighbors = 0.0;
      for (const WeightedSeed& seed : selected) {
        const double positive_neighbors = static_cast<double>(PositiveNeighborCount(seed.index, corpus));
        weighted_neighbors += seed.weight * positive_neighbors;
      }
      const double maturity = std::round(weighted_neighbors);
      const double ratio = std::min(1.0, maturity / config.similarity.adaptive_maturity_threshold);
      configured_vector_weight = config.similarity.adaptive_max_alpha -
                                 ratio * (config.similarity.adaptive_max_alpha - config.similarity.adaptive_min_alpha);
      configured_event_weight = 1.0 - configured_vector_weight;
    }
    const double configured_total = configured_vector_weight + configured_event_weight;
    vector_weight = static_cast<float>(configured_vector_weight / configured_total);
    event_weight = static_cast<float>(configured_event_weight / configured_total);
  } else if (!events.empty()) {
    event_weight = 1.0F;
  } else if (!vectors.empty()) {
    vector_weight = 1.0F;
  }

  std::set<std::string> ids;
  for (const auto& candidate : events) {
    ids.insert(candidate.id);
  }
  for (const auto& candidate : vectors) {
    ids.insert(candidate.id);
  }
  std::vector<ScoredCandidate> fused;
  fused.reserve(ids.size());
  for (const std::string& id : ids) {
    const auto event = event_scores.find(id);
    const auto vector = vector_scores.find(id);
    const bool from_events = event != event_scores.end();
    const bool from_vectors = vector != vector_scores.end();
    const float event_score = from_events ? event->second : 0.0F;
    const float vector_score = from_vectors ? vector->second : 0.0F;
    fused.push_back({id, static_cast<float>(event_weight * event_score + vector_weight * vector_score)});
  }
  std::sort(fused.begin(), fused.end(), ScoreOrder);
  return ApplyDiversify(std::move(fused), row, corpus);
}

std::string BuildRecCommand(const MatrixRow& row, const std::optional<std::string>& explicit_exclude) {
  std::ostringstream command;
  command << "REC " << FeedContext() << " " << kTopK;
  if (std::string_view(row.using_mode) != "omitted") {
    command << " using=" << row.using_mode;
  }
  if (std::string_view(row.adaptive) != "omitted") {
    command << " adaptive=" << row.adaptive;
  }
  if (std::string_view(row.filter) == "all_match") {
    command << " filter=eligible=true";
  } else if (std::string_view(row.filter) == "some_match") {
    command << " filter=class=nin(skip)";
  } else if (std::string_view(row.filter) == "none_match") {
    command << " filter=eligible=false";
  }
  if (std::string_view(row.exclude_seen) != "omitted") {
    command << " exclude_seen=" << row.exclude_seen;
  }
  if (explicit_exclude) {
    command << " exclude=" << *explicit_exclude;
  } else if (std::string_view(row.exclude) == "outside_candidates") {
    command << " exclude=absent_outside_candidate";
  }
  if (std::string_view(row.seeds) == "1") {
    command << " seeds=1";
  } else if (std::string_view(row.seeds) == "over_buffer") {
    command << " seeds=101";
  }
  if (std::string_view(row.diversify) == "cap_1") {
    command << " diversify=group:1";
  } else if (std::string_view(row.diversify) == "cap_ge_candidates") {
    command << " diversify=group:100";
  }
  if (std::string_view(row.explain) == "on") {
    command << " explain=on";
  }
  return command.str();
}

bool ContainsId(const std::vector<std::pair<std::string, float>>& results, const std::string& id) {
  return std::any_of(results.begin(), results.end(), [&id](const auto& result) { return result.first == id; });
}

}  // namespace

class FeedE2E : public NvecdTestFixture {
 protected:
  void SetUp() override {
    config_.events.temporal_half_life_sec = 10.0;
    SetUpServer(3);
  }
  void TearDown() override { TearDownServer(); }
};

TEST_F(FeedE2E, UnpublishedItemNeverAppears) {
  TcpClient client("127.0.0.1", port_);
  const std::vector<std::pair<std::string, std::string>> writes = {
      {"EVENT feed_ctx ADD query_item 100", "OK EVENT\r\n"},
      {"EVENT feed_graph ADD query_item 100", "OK EVENT\r\n"},
      {"EVENT feed_graph ADD hidden_vector 100", "OK EVENT\r\n"},
      {"EVENT feed_graph ADD hidden_vectorless 95", "OK EVENT\r\n"},
      {"EVENT feed_graph ADD visible_item 90", "OK EVENT\r\n"},
      {"VECSET query_item 1.0 0.0 0.0", "OK VECSET\r\n"},
      {"VECSET hidden_vector 0.99 0.02 0.0", "OK VECSET\r\n"},
      {"VECSET visible_item 0.92 0.18 0.0", "OK VECSET\r\n"},
      {"METASET query_item published:true", "OK METASET\r\n"},
      {"METASET hidden_vector published:false", "OK METASET\r\n"},
      {"METASET hidden_vectorless published:false", "OK METASET\r\n"},
      {"METASET visible_item published:true", "OK METASET\r\n"}};
  for (const auto& [command, expected] : writes) {
    ASSERT_TRUE(SendExpected(client, command, expected));
  }

  const std::vector<std::string> unfiltered_queries = {"SIM query_item 10 using=fusion", "REC feed_ctx 10", "TOP 10"};
  for (const auto& query : unfiltered_queries) {
    const std::string response = client.SendCommand(query);
    ASSERT_TRUE(ContainsOK(response)) << query << ": " << response;
    const auto results = ParseSimResults(response);
    EXPECT_TRUE(ContainsId(results, "hidden_vector")) << query;
    EXPECT_TRUE(ContainsId(results, "hidden_vectorless")) << query;
  }

  const std::vector<std::string> queries = {"SIM query_item 10 using=fusion filter=published=true",
                                            "SIMV 10 filter=published=true 1.0 0.0 0.0",
                                            "REC feed_ctx 10 filter=published=true", "TOP 10 filter=published=true"};
  for (const auto& query : queries) {
    const std::string response = client.SendCommand(query);
    ASSERT_TRUE(ContainsOK(response)) << query << ": " << response;
    const auto results = ParseSimResults(response);
    ASSERT_FALSE(results.empty()) << query;
    EXPECT_FALSE(ContainsId(results, "hidden_vector")) << query;
    EXPECT_FALSE(ContainsId(results, "hidden_vectorless")) << query;
    EXPECT_TRUE(ContainsId(results, "visible_item")) << query;
  }
}

TEST_F(FeedE2E, RecOptionMatrix) {
  constexpr std::array<MatrixRow, 24> kRows = {{
      {"events", "off", "none_match", "off", "includes_top", "1", "cap_ge_candidates", "omitted", "none"},
      {"omitted", "omitted", "none", "omitted", "outside_candidates", "1", "cap_1", "on", "all"},
      {"omitted", "on", "all_match", "on", "none", "over_buffer", "none", "omitted", "some"},
      {"vectors", "off", "all_match", "omitted", "outside_candidates", "omitted", "none", "on", "none"},
      {"fusion", "omitted", "some_match", "off", "includes_top", "omitted", "cap_1", "omitted", "some"},
      {"fusion", "off", "none", "on", "none", "over_buffer", "cap_ge_candidates", "on", "all"},
      {"events", "omitted", "some_match", "on", "none", "over_buffer", "cap_1", "on", "none"},
      {"vectors", "on", "none_match", "omitted", "includes_top", "over_buffer", "cap_ge_candidates", "on", "some"},
      {"events", "on", "none", "off", "outside_candidates", "over_buffer", "none", "on", "some"},
      {"vectors", "omitted", "none", "omitted", "includes_top", "over_buffer", "none", "omitted", "all"},
      {"fusion", "on", "none_match", "on", "outside_candidates", "1", "none", "omitted", "some"},
      {"omitted", "omitted", "none_match", "off", "none", "omitted", "cap_ge_candidates", "on", "all"},
      {"fusion", "omitted", "all_match", "on", "includes_top", "1", "cap_ge_candidates", "on", "all"},
      {"omitted", "off", "some_match", "omitted", "outside_candidates", "1", "cap_ge_candidates", "on", "none"},
      {"vectors", "on", "some_match", "omitted", "none", "1", "cap_1", "omitted", "all"},
      {"fusion", "on", "none", "on", "none", "omitted", "none", "omitted", "none"},
      {"events", "off", "some_match", "omitted", "includes_top", "omitted", "none", "omitted", "some"},
      {"omitted", "on", "none_match", "on", "includes_top", "omitted", "none", "on", "all"},
      {"vectors", "on", "all_match", "off", "none", "omitted", "cap_1", "on", "none"},
      {"fusion", "on", "none", "omitted", "outside_candidates", "over_buffer", "cap_ge_candidates", "on", "none"},
      {"events", "on", "all_match", "off", "includes_top", "over_buffer", "none", "on", "some"},
      {"events", "off", "some_match", "omitted", "outside_candidates", "1", "cap_1", "omitted", "all"},
      {"events", "on", "none_match", "omitted", "includes_top", "omitted", "cap_1", "on", "all"},
      {"vectors", "off", "some_match", "on", "includes_top", "1", "none", "omitted", "all"},
  }};
  static_assert(kRows.size() == 24);

  TcpClient client("127.0.0.1", port_);
  MatrixCorpus corpus;
  ASSERT_TRUE(PopulateMatrixCorpus(client, corpus));
  ASSERT_EQ(client.SendCommand("DEBUG ON"), "OK DEBUG_ON\r\n");
  std::array<bool, kSeedCount> current_seed_vectors = {true, true, true, true};

  for (size_t row_index = 0; row_index < kRows.size(); ++row_index) {
    const MatrixRow& row = kRows[row_index];
    const std::string scenario = SeedScenario(row.seed_vectors);
    ASSERT_TRUE(SetSeedVectors(client, corpus, scenario, current_seed_vectors)) << "row " << row_index;
    std::optional<std::string> explicit_exclude;
    if (std::string_view(row.exclude) == "includes_top") {
      MatrixRow baseline_row = row;
      baseline_row.exclude = "none";
      auto baseline = ReferenceResults(baseline_row, corpus, scenario, config_);
      if (baseline.empty()) {
        baseline_row.filter = "none";
        baseline = ReferenceResults(baseline_row, corpus, scenario, config_);
      }
      ASSERT_FALSE(baseline.empty()) << "row " << row_index;
      explicit_exclude = baseline.front().id;
    }
    ASSERT_TRUE(!explicit_exclude || !explicit_exclude->empty()) << "row " << row_index;
    const auto expected = ReferenceResults(row, corpus, scenario, config_, explicit_exclude);

    const std::string command = BuildRecCommand(row, explicit_exclude);
    const std::string response = client.SendCommand(command);
    ASSERT_FALSE(response.empty()) << " row " << row_index;
    if (std::string_view(row.explain) == "on") {
      ASSERT_NE(response.find("# EXPLAIN "), std::string::npos) << "row " << row_index;
      ASSERT_LT(response.find("# EXPLAIN "), response.find("# DEBUG ")) << "row " << row_index;
    } else {
      EXPECT_EQ(response.find("# EXPLAIN "), std::string::npos) << "row " << row_index;
    }

    const auto parsed = nvecd::client::transport::ParseSearchResponse(response);
    ASSERT_TRUE(parsed.has_value()) << response << " row " << row_index;
    ASSERT_FALSE(parsed->debug_block.empty()) << "row " << row_index;
    ASSERT_EQ(parsed->results.size(), expected.size()) << "row " << row_index << ": " << command;
    for (size_t result_index = 0; result_index < expected.size(); ++result_index) {
      EXPECT_EQ(parsed->results[result_index].id, expected[result_index].id)
          << "row " << row_index << " result " << result_index;
      EXPECT_NEAR(parsed->results[result_index].score, expected[result_index].score, kWireScoreTolerance)
          << "row " << row_index << " result " << result_index;
    }

    if (std::string_view(row.explain) == "on") {
      ASSERT_EQ(parsed->explain.size(), expected.size()) << "row " << row_index;
      std::ostringstream explain_header;
      explain_header << "# EXPLAIN " << expected.size();
      EXPECT_NE(response.find(explain_header.str()), std::string::npos) << "row " << row_index;
      for (size_t result_index = 0; result_index < expected.size(); ++result_index) {
        const std::string_view line = parsed->explain[result_index];
        const size_t first_space = line.find(' ');
        ASSERT_NE(first_space, std::string_view::npos) << "row " << row_index;
        EXPECT_EQ(line.substr(0, first_space), expected[result_index].id) << "row " << row_index;
      }
    } else {
      EXPECT_TRUE(parsed->explain.empty()) << "row " << row_index;
      EXPECT_TRUE(parsed->explain_block.empty()) << "row " << row_index;
    }
  }
}

TEST_F(FeedE2E, ItemdelHidesItemFromEveryQuery) {
  TcpClient client("127.0.0.1", port_);
  const std::vector<std::pair<std::string, std::string>> writes = {
      {"EVENT del_feed ADD del_seed 100 timestamp=1730000000", "OK EVENT\r\n"},
      {"EVENT del_graph ADD del_seed 100 timestamp=1730000000", "OK EVENT\r\n"},
      {"EVENT del_graph ADD del_item 95 timestamp=1730000000", "OK EVENT\r\n"},
      {"EVENT del_graph ADD del_peer 65 timestamp=1730000000", "OK EVENT\r\n"},
      {"VECSET del_seed 1.0 0.0 0.0", "OK VECSET\r\n"},
      {"VECSET del_item 0.96 0.24 0.0", "OK VECSET\r\n"},
      {"VECSET del_peer 0.72 0.5 0.15", "OK VECSET\r\n"},
      {"METASET del_seed published:true,group:seed", "OK METASET\r\n"},
      {"METASET del_item published:true,group:item", "OK METASET\r\n"},
      {"METASET del_peer published:true,group:peer", "OK METASET\r\n"}};
  for (const auto& [command, expected] : writes) {
    ASSERT_TRUE(SendExpected(client, command, expected));
  }

  const std::vector<std::string> queries = {"SIM del_seed 10 using=events", "SIMV 10 1.0 0.0 0.0", "REC del_feed 10",
                                            "TOP 10"};
  std::vector<std::string> after_delete;
  for (size_t index = 0; index < queries.size(); ++index) {
    const std::string response = client.SendCommand(queries[index]);
    ASSERT_TRUE(ContainsOK(response)) << queries[index] << ": " << response;
    EXPECT_TRUE(ContainsId(ParseSimResults(response), "del_item")) << queries[index];
  }

  EXPECT_EQ(client.SendCommand("ITEMDEL del_item"), "OK ITEMDEL\r\n");
  for (const auto& query : queries) {
    const std::string response = client.SendCommand(query);
    ASSERT_TRUE(ContainsOK(response)) << query << ": " << response;
    EXPECT_FALSE(ContainsId(ParseSimResults(response), "del_item")) << query;
    after_delete.push_back(response);
  }
  const auto event_count = ParseResponseField(client.SendCommand("INFO"), "event_count");
  ASSERT_FALSE(event_count.empty());
  EXPECT_EQ(client.SendCommand("EVENT del_graph ADD del_item 100"), "OK EVENT\r\n");
  EXPECT_EQ(ParseResponseField(client.SendCommand("INFO"), "event_count"), event_count);
  EXPECT_EQ(client.SendCommand("VECSET del_item 1.0 0.0 0.0"), "ERROR Item is deleted: del_item\r\n");
  EXPECT_EQ(client.SendCommand("METASET del_item published:true"), "ERROR Item is deleted: del_item\r\n");
  for (size_t index = 0; index < queries.size(); ++index) {
    const std::string response = client.SendCommand(queries[index]);
    EXPECT_EQ(response, after_delete[index]) << queries[index];
    EXPECT_FALSE(ContainsId(ParseSimResults(response), "del_item")) << queries[index];
  }
}
