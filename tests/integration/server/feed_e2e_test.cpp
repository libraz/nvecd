/**
 * @file feed_e2e_test.cpp
 * @brief End-to-end tests for feed commands over TCP and HTTP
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
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../search_reference.h"
#include "../test_server_fixture.h"
#include "../test_tcp_client.h"
#include "client/protocol_transport.h"
#include "server/argument_validation.h"
#include "server/httplib_compat.h"
#include "server/score_format.h"

namespace {

using Vec3 = std::array<double, 3>;

constexpr size_t kSeedCount = 4;
constexpr size_t kCandidateCount = 60;
constexpr int kTopK = 10;
constexpr uint64_t kTimestampEpoch = 1730000000;
constexpr std::string_view kFeedContext = "feed_context";
constexpr char kOutsideCandidateId[] = "absent_outside_candidate";

using ScoredCandidate = nvecd::test::ScoredRow<float>;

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

std::string SeedId(size_t index) {
  return "feed_seed_" + std::to_string(index);
}

std::string TimestampArgument(uint64_t timestamp) {
  return "timestamp=" + std::to_string(timestamp);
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
  const std::string feed_context(kFeedContext);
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
  if (!SendExpected(client, "METASET " + std::string(kOutsideCandidateId) + " eligible:true,group:outside,class:keep",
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

/// The seed's current score in the feed context: what its events left, 0 once a DEL was the last of them.
int FeedContextScore(size_t seed_index, const MatrixCorpus& corpus) {
  int score = 0;
  for (const auto& event : corpus.context_events) {
    if (event.seed_index == seed_index) {
      score = event.is_delete ? 0 : std::min(100, score + event.score);
    }
  }
  return score;
}

size_t PositiveNeighborCount(size_t seed_index, const MatrixCorpus& corpus) {
  size_t count = 0;
  for (const auto& candidate : corpus.candidates) {
    if (candidate.event_scores[seed_index] > 0) {
      ++count;
    }
  }
  // Seeds pair with each other only in the feed context, at their current scores there.
  if (FeedContextScore(seed_index, corpus) > 0) {
    for (size_t other_seed = 0; other_seed < kSeedCount; ++other_seed) {
      if (other_seed != seed_index && FeedContextScore(other_seed, corpus) > 0) {
        ++count;
      }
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
  uint64_t timestamp = 0;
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
    state.timestamp = std::max(state.timestamp, event.timestamp);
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
  // A seed cap keeps the newest timestamps; equal timestamps go to the more recently changed state.
  std::sort(ordered_indexes.begin(), ordered_indexes.end(), [&states](size_t left, size_t right) {
    if (states[left].timestamp != states[right].timestamp) {
      return states[left].timestamp > states[right].timestamp;
    }
    return states[left].last_position > states[right].last_position;
  });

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
    excluded.insert(kOutsideCandidateId);
  }
  return excluded;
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
  const std::string_view diversify = row.diversify;
  const size_t group_limit = diversify == "cap_1" ? 1 : (diversify == "cap_ge_candidates" ? kCandidateCount : 0);
  return nvecd::test::ApplyGroupCap(std::move(ordered), kTopK, group_limit,
                                    [&corpus](const std::string& id) { return GroupForId(id, corpus); });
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
      const int pair_score = FeedContextScore(seed.index, corpus) * FeedContextScore(candidate_seed, corpus);
      raw_score += seed.weight * pair_score;
    }
    if (raw_score > 0.0) {
      source.push_back({id, static_cast<float>(raw_score)});
    }
  }
  std::sort(source.begin(), source.end(), nvecd::test::ScoreOrder<float>);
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
  std::sort(source.begin(), source.end(), nvecd::test::ScoreOrder<float>);
  return source;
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
  const auto normalized_events = both_sources ? nvecd::test::NormalizeScores(events) : events;
  const auto normalized_vectors = both_sources ? nvecd::test::NormalizeScores(vectors) : vectors;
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
    double configured_vector_weight = config.similarity.fusion_vector_weight;
    double configured_event_weight = config.similarity.fusion_event_weight;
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
      configured_vector_weight =
          config.similarity.adaptive_max_vector_weight -
          ratio * (config.similarity.adaptive_max_vector_weight - config.similarity.adaptive_min_vector_weight);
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
  std::sort(fused.begin(), fused.end(), nvecd::test::ScoreOrder<float>);
  return ApplyDiversify(std::move(fused), row, corpus);
}

std::string BuildRecCommand(const MatrixRow& row, const std::optional<std::string>& explicit_exclude,
                            uint32_t context_buffer_size) {
  std::ostringstream command;
  command << "REC " << kFeedContext << " " << kTopK;
  if (std::string_view(row.using_mode) != "omitted") {
    command << " mode=" << row.using_mode;
  }
  // adaptive= applies only to mode=fusion, which an omitted mode also is.
  const std::string_view using_mode = row.using_mode;
  const bool fusion_mode = using_mode == "omitted" || using_mode == "fusion";
  if (fusion_mode && std::string_view(row.adaptive) != "omitted") {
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
    command << " exclude=" << kOutsideCandidateId;
  }
  if (std::string_view(row.seeds) == "1") {
    command << " max_seeds=1";
  } else if (std::string_view(row.seeds) == "over_buffer") {
    command << " max_seeds=" << context_buffer_size + 1;
  }
  if (std::string_view(row.diversify) == "cap_1") {
    command << " diversify=group:1";
  } else if (std::string_view(row.diversify) == "cap_ge_candidates") {
    command << " diversify=group:" << kCandidateCount;
  }
  if (std::string_view(row.explain) == "on") {
    command << " explain=on";
  }
  return command.str();
}

bool ContainsId(const std::vector<std::pair<std::string, float>>& results, const std::string& id) {
  return std::any_of(results.begin(), results.end(), [&id](const auto& result) { return result.first == id; });
}

/// One row of the ranking option matrix, spelled with the level identifiers of the generated row table.
struct RankingRow {
  const char* name;
  const char* command;      ///< sim, rec_seed1, rec_seed3
  const char* using_mode;   ///< events, vectors, fusion
  const char* events_norm;  ///< unset, none, popularity
  const char* fusion;       ///< unset, linear, rrf
  const char* adaptive;     ///< unset, on, off
  const char* sources;      ///< both, no_seed_vector, no_seed_edges
  const char* filter;       ///< none, half
  const char* exclude;      ///< none, top2
  const char* diversify;    ///< none, field1
  const char* explain;      ///< off, on
  const char* explore;      ///< unset, zero, pool_over, pool_under
  const char* surface;      ///< tcp, http
};

/// An explore level: the wire value and the numbers the expectations are computed from.
struct ExploreLevel {
  std::string_view name;
  double ratio;
  double max_popularity;
  std::string_view wire;
};

// Warm pool items hold popularity kWarmPoolScore and cold ones none, so a threshold of 4 admits the
// whole pool and 0 admits only the cold items; 0.3 of top_k reserves 3 slots and 0.8 reserves 8.
constexpr std::array<ExploreLevel, 3> kExploreLevels = {{
    {"zero", 0.0, 0.0, "0:0"},
    {"pool_over", 0.3, 4.0, "0.3:4"},
    {"pool_under", 0.8, 0.0, "0.8:0"},
}};

constexpr size_t kTrioSize = 3;
constexpr size_t kColdPoolCount = 4;
constexpr size_t kWarmPoolCount = 6;
constexpr int kWarmPoolScore = 3;
constexpr std::string_view kHalfFilter = "class=nin(skip)";
constexpr std::string_view kDiversifyField = "group";
// Slot 0 is the lone seed of SIM and the one-seed REC; slots 1-3 are the three-seed context.
constexpr std::array<int, kTrioSize + 1> kRankingSeedScores = {40, 30, 50, 70};
// Seed vectors stay off the z axis, where the pool items sit, so pool items never lead a vector answer.
constexpr std::array<size_t, kTrioSize + 1> kRankingSeedVectors = {3, 0, 1, 3};

const ExploreLevel* FindExploreLevel(std::string_view name) {
  for (const ExploreLevel& level : kExploreLevels) {
    if (level.name == name) {
      return &level;
    }
  }
  return nullptr;
}

/// An item that only an explore row may return: a vector, metadata, and a popularity known by construction.
struct PoolItem {
  std::string id;
  int popularity = 0;
  bool skip_class = false;
  Vec3 vector{};
};

struct RankingCorpus {
  MatrixCorpus base;
  std::vector<PoolItem> pool;
  std::unordered_map<std::string, std::string> groups;  ///< Every item's diversify group, as sent by METASET
};

std::string RankingSeedId(std::string_view state, size_t slot) {
  return "rank_" + std::string(state) + (slot == 0 ? "_solo" : "_trio_" + std::to_string(slot - 1));
}

std::string RankingContextId(std::string_view state, bool trio) {
  return "rank_" + std::string(state) + (trio ? "_trio_ctx" : "_solo_ctx");
}

/// The matrix corpus plus, per source state, a lone seed and a three-seed context, and the explore pool.
bool PopulateRankingCorpus(TcpClient& client, RankingCorpus& corpus) {
  if (!PopulateMatrixCorpus(client, corpus.base)) {
    return false;
  }
  for (size_t seed_index = 0; seed_index < kSeedCount; ++seed_index) {
    corpus.groups[corpus.base.seeds[seed_index].id] = "seed" + std::to_string(seed_index);
  }
  for (const auto& candidate : corpus.base.candidates) {
    corpus.groups[candidate.id] = "group" + std::to_string(candidate.group);
  }
  corpus.groups[kOutsideCandidateId] = "outside";

  for (const std::string_view state : {"both", "no_seed_vector", "no_seed_edges"}) {
    const bool with_vectors = state != "no_seed_vector";
    const bool with_edges = state != "no_seed_edges";
    for (size_t slot = 0; slot <= kTrioSize; ++slot) {
      const std::string id = RankingSeedId(state, slot);
      const std::string score = std::to_string(kRankingSeedScores[slot]);
      if (!SendExpected(client,
                        "EVENT " + RankingContextId(state, slot != 0) + " ADD " + id + " " + score + " " +
                            TimestampArgument(kTimestampEpoch + 10 * slot),
                        "OK EVENT\r\n")) {
        return false;
      }
      if (!SendExpected(client, FormatMetadataCommand(id, id, "keep"), "OK METASET\r\n")) {
        return false;
      }
      corpus.groups[id] = id;
      if (with_vectors &&
          !SendExpected(client, FormatVectorCommand(id, SeedVectors()[kRankingSeedVectors[slot]]), "OK VECSET\r\n")) {
        return false;
      }
      if (!with_edges) {
        continue;
      }
      const std::string graph = id + "_graph";
      if (!SendExpected(client,
                        "EVENT " + graph + " ADD " + id + " " + score + " " + TimestampArgument(kTimestampEpoch),
                        "OK EVENT\r\n")) {
        return false;
      }
      for (size_t candidate_index = 0; candidate_index < kCandidateCount; ++candidate_index) {
        if (!SendExpected(client,
                          "EVENT " + graph + " ADD " + CandidateId(candidate_index) + " " +
                              std::to_string(CandidateEventScore(slot, candidate_index)) + " " +
                              TimestampArgument(kTimestampEpoch),
                          "OK EVENT\r\n")) {
          return false;
        }
      }
    }
  }

  for (size_t index = 0; index < kColdPoolCount + kWarmPoolCount; ++index) {
    const bool warm = index >= kColdPoolCount;
    const size_t rank = warm ? index - kColdPoolCount : index;
    PoolItem item{std::string(warm ? "pool_warm_" : "pool_cold_") + std::to_string(rank), warm ? kWarmPoolScore : 0,
                  rank % 2 == 0, Vec3{0.02 + 0.01 * static_cast<double>(index), 0.03, 1.0}};
    if (!SendExpected(client, FormatVectorCommand(item.id, item.vector), "OK VECSET\r\n")) {
      return false;
    }
    if (!SendExpected(client, FormatMetadataCommand(item.id, item.id, item.skip_class ? "skip" : "keep"),
                      "OK METASET\r\n")) {
      return false;
    }
    corpus.groups[item.id] = item.id;
    // Alone in its context, the event adds popularity and no edge.
    if (warm && !SendExpected(client,
                              "EVENT " + item.id + "_ctx ADD " + item.id + " " + std::to_string(kWarmPoolScore) + " " +
                                  TimestampArgument(kTimestampEpoch),
                              "OK EVENT\r\n")) {
      return false;
    }
    corpus.pool.push_back(std::move(item));
  }
  return true;
}

/// One SIM or REC request of the ranking matrix; an empty option string is not sent.
struct RankingRequest {
  bool rec = false;
  std::string target;  ///< Item id for SIM, context id for REC
  std::string using_mode;
  std::string events_norm;
  std::string fusion;
  std::string adaptive;
  bool filter_half = false;
  std::vector<std::string> exclude;
  bool diversify = false;
  bool explain = false;
  const ExploreLevel* explore = nullptr;
};

std::string OptionValue(const char* level) {
  return std::string_view(level) == "unset" ? std::string() : std::string(level);
}

/// Clears the options the request's mode ignores, which the server refuses: adaptive and fusion_method need
/// fusion, events_norm needs events or fusion.
void DropIneffectiveOptions(RankingRequest& request) {
  if (request.using_mode != "fusion") {
    request.adaptive.clear();
    request.fusion.clear();
  }
  if (request.using_mode == "vectors") {
    request.events_norm.clear();
  }
}

RankingRequest RequestForRow(const RankingRow& row) {
  const std::string_view command = row.command;
  RankingRequest request;
  request.rec = command != "sim";
  request.target =
      command == "sim" ? RankingSeedId(row.sources, 0) : RankingContextId(row.sources, command == "rec_seed3");
  request.using_mode = row.using_mode;
  request.events_norm = OptionValue(row.events_norm);
  request.fusion = OptionValue(row.fusion);
  request.adaptive = OptionValue(row.adaptive);
  DropIneffectiveOptions(request);
  request.filter_half = std::string_view(row.filter) == "half";
  request.diversify = std::string_view(row.diversify) == "field1";
  request.explain = std::string_view(row.explain) == "on";
  request.explore = FindExploreLevel(row.explore);
  return request;
}

std::string TcpCommand(const RankingRequest& request) {
  std::ostringstream command;
  command << (request.rec ? "REC " : "SIM ") << request.target << " " << kTopK << " mode=" << request.using_mode;
  if (!request.events_norm.empty()) {
    command << " events_norm=" << request.events_norm;
  }
  if (!request.fusion.empty()) {
    command << " fusion_method=" << request.fusion;
  }
  if (!request.adaptive.empty()) {
    command << " adaptive=" << request.adaptive;
  }
  if (request.filter_half) {
    command << " filter=" << kHalfFilter;
  }
  for (size_t index = 0; index < request.exclude.size(); ++index) {
    command << (index == 0 ? " exclude=" : "|") << request.exclude[index];
  }
  if (request.diversify) {
    command << " diversify=" << kDiversifyField << ":1";
  }
  if (request.explain) {
    command << " explain=on";
  }
  if (request.explore != nullptr) {
    command << " explore=" << request.explore->wire;
  }
  return command.str();
}

nlohmann::json HttpBody(const RankingRequest& request) {
  nlohmann::json body = {{request.rec ? "ctx" : "id", request.target}, {"top_k", kTopK}, {"mode", request.using_mode}};
  if (!request.events_norm.empty()) {
    body["events_norm"] = request.events_norm;
  }
  if (!request.fusion.empty()) {
    body["fusion_method"] = request.fusion;
  }
  if (!request.adaptive.empty()) {
    body["adaptive"] = request.adaptive == "on";
  }
  if (request.filter_half) {
    body["filter"] = std::string(kHalfFilter);
  }
  if (!request.exclude.empty()) {
    body["exclude"] = request.exclude;
  }
  if (request.diversify) {
    body["diversify"] = {{"field", std::string(kDiversifyField)}, {"limit", 1}};
  }
  if (request.explain) {
    body["explain"] = true;
  }
  if (request.explore != nullptr) {
    body["explore"] = {{"ratio", request.explore->ratio}, {"max_popularity", request.explore->max_popularity}};
  }
  return body;
}

/// A result row with its score as the shared fixed-precision text, which both surfaces denote.
struct WireRow {
  std::string id;
  std::string score;
};

bool operator==(const WireRow& left, const WireRow& right) {
  return left.id == right.id && left.score == right.score;
}

/// One answer in a surface-neutral form: explain rows use the TCP line format on both surfaces.
struct WireAnswer {
  std::string error;  ///< Empty for a successful answer
  std::vector<WireRow> results;
  std::vector<std::string> explain;
  std::optional<std::vector<WireRow>> explored;
};

bool operator==(const WireAnswer& left, const WireAnswer& right) {
  return left.error == right.error && left.results == right.results && left.explain == right.explain &&
         left.explored == right.explored;
}

std::string Describe(const WireAnswer& answer) {
  if (!answer.error.empty()) {
    return "ERROR " + answer.error;
  }
  std::ostringstream out;
  out << "results:";
  for (const auto& row : answer.results) {
    out << ' ' << row.id << '=' << row.score;
  }
  for (const auto& line : answer.explain) {
    out << " | " << line;
  }
  if (answer.explored) {
    out << " explored:";
    for (const auto& row : *answer.explored) {
      out << ' ' << row.id << '=' << row.score;
    }
  }
  return out.str();
}

std::vector<WireRow> WireRows(const std::vector<nvecd::client::transport::ParsedSearchResult>& rows) {
  std::vector<WireRow> wire;
  wire.reserve(rows.size());
  for (const auto& row : rows) {
    wire.push_back({row.id, nvecd::server::FormatScore(row.score)});
  }
  return wire;
}

WireAnswer FromTcp(const std::string& response) {
  WireAnswer answer;
  const std::string_view prefix = nvecd::client::transport::kErrorPrefix;
  if (response.rfind(prefix, 0) == 0) {
    const size_t end = response.find("\r\n");
    answer.error = response.substr(prefix.size(), end == std::string::npos ? std::string::npos : end - prefix.size());
    return answer;
  }
  const auto parsed = nvecd::client::transport::ParseSearchResponse(response);
  if (!parsed) {
    answer.error = "unparsable response: " + response;
    return answer;
  }
  answer.results = WireRows(parsed->results);
  for (const auto line : parsed->explain) {
    answer.explain.emplace_back(line);
  }
  if (parsed->explore_block) {
    answer.explored = WireRows(parsed->explored);
  }
  return answer;
}

std::vector<WireRow> JsonWireRows(const nlohmann::json& rows) {
  std::vector<WireRow> wire;
  for (const auto& row : rows) {
    wire.push_back({row.at("id").get<std::string>(),
                    nvecd::server::FormatScore(static_cast<float>(row.at("score").get<double>()))});
  }
  return wire;
}

/// Render an HTTP explain object as the TCP explain line, through the shared component order.
std::string ExplainLine(const std::string& id, const nlohmann::json& explain) {
  nvecd::similarity::ScoreBreakdown breakdown;
  const auto optional_component = [&explain](const char* name, std::optional<float>& component) {
    if (explain.contains(name)) {
      component = static_cast<float>(explain.at(name).get<double>());
    }
  };
  optional_component("event_score", breakdown.event_score);
  optional_component("event_score_normalized", breakdown.event_score_normalized);
  optional_component("vector_score", breakdown.vector_score);
  optional_component("vector_score_normalized", breakdown.vector_score_normalized);
  breakdown.event_weight = static_cast<float>(explain.at("event_weight").get<double>());
  breakdown.vector_weight = static_cast<float>(explain.at("vector_weight").get<double>());
  std::string line = id;
  nvecd::server::ForEachExplainComponent(breakdown, [&line](const char* name, float value) {
    line += std::string(" ") + name + "=" + nvecd::server::FormatScore(value);
  });
  if (explain.contains("seeds")) {
    const auto seeds = explain.at("seeds").get<std::vector<std::string>>();
    for (size_t index = 0; index < seeds.size(); ++index) {
      line += (index == 0 ? " seeds=" : "|") + seeds[index];
    }
  }
  return line;
}

WireAnswer FromHttp(const httplib::Result& response) {
  WireAnswer answer;
  if (!response) {
    answer.error = "no HTTP response";
    return answer;
  }
  const auto body = nlohmann::json::parse(response->body, nullptr, false);
  if (body.is_discarded()) {
    answer.error = "unparsable body: " + response->body;
    return answer;
  }
  if (response->status != 200) {
    answer.error = body.value("code", "") + " " + body.value("error", "status " + std::to_string(response->status));
    return answer;
  }
  answer.results = JsonWireRows(body.at("results"));
  for (const auto& row : body.at("results")) {
    if (row.contains("explain")) {
      answer.explain.push_back(ExplainLine(row.at("id").get<std::string>(), row.at("explain")));
    }
  }
  if (body.contains("explored")) {
    answer.explored = JsonWireRows(body.at("explored"));
  }
  return answer;
}

bool ContainsWireId(const std::vector<WireRow>& rows, const std::string& id) {
  return std::any_of(rows.begin(), rows.end(), [&id](const WireRow& row) { return row.id == id; });
}

/// Every id the two row lists share carries the same score text.
void ExpectSharedIdsScoreAlike(const std::vector<WireRow>& rows, const std::vector<WireRow>& reference,
                               const std::string& what) {
  for (const WireRow& row : rows) {
    for (const WireRow& other : reference) {
      if (other.id == row.id) {
        EXPECT_EQ(row.score, other.score) << what << ": " << row.id;
      }
    }
  }
}

void ExpectOnePerGroup(const std::vector<WireRow>& rows, const RankingCorpus& corpus, const std::string& what) {
  std::set<std::string> seen;
  for (const WireRow& row : rows) {
    const auto group = corpus.groups.find(row.id);
    ASSERT_NE(group, corpus.groups.end()) << what << ": " << row.id;
    EXPECT_TRUE(seen.insert(group->second).second) << what << ": second row of group " << group->second;
  }
}

/// Each explained row's score equals event_weight * event_score_normalized + vector_weight * vector_score_normalized.
void ExpectExplainReconstructsScores(const WireAnswer& answer) {
  constexpr double kReconstructionTolerance = 1.0e-4;
  // Every printed value is off by up to half a display unit, scaled by what multiplies it.
  const double half_unit = 0.5 * std::pow(10.0, -nvecd::server::kScorePrecision);
  ASSERT_EQ(answer.explain.size(), answer.results.size());
  for (size_t index = 0; index < answer.explain.size(); ++index) {
    std::istringstream tokens(answer.explain[index]);
    std::string token;
    tokens >> token;
    EXPECT_EQ(token, answer.results[index].id);
    std::unordered_map<std::string, double> components;
    while (tokens >> token) {
      const size_t equals = token.find('=');
      ASSERT_NE(equals, std::string::npos) << answer.explain[index];
      if (token.compare(0, equals, "seeds") != 0) {
        components[token.substr(0, equals)] = std::stod(token.substr(equals + 1));
      }
    }
    const double event_weight = components["event_weight"];
    const double event_score_normalized = components["event_score_normalized"];
    const double vector_weight = components["vector_weight"];
    const double vector_score_normalized = components["vector_score_normalized"];
    const double tolerance =
        kReconstructionTolerance + half_unit * (1.0 + event_weight + std::abs(event_score_normalized) + vector_weight +
                                                std::abs(vector_score_normalized));
    EXPECT_NEAR(std::stod(answer.results[index].score),
                event_weight * event_score_normalized + vector_weight * vector_score_normalized, tolerance)
        << answer.explain[index];
  }
}

}  // namespace

class FeedE2E : public NvecdTestFixture {
 protected:
  void SetUp() override {
    config_.events.temporal_half_life_sec = 10.0;
    config_.similarity.sample_size = 0;
    config_.api.http.enabled = true;
    config_.api.http.bind = "127.0.0.1";
    config_.api.http.port = 0;
    SetUpServer(3);
    ASSERT_GT(server_->GetHttpPort(), 0);
    http_ = std::make_unique<httplib::Client>("127.0.0.1", server_->GetHttpPort());
  }
  void TearDown() override {
    http_.reset();
    TearDownServer();
  }

  std::unique_ptr<httplib::Client> http_;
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

  const std::vector<std::string> unfiltered_queries = {"SIM query_item 10 mode=fusion", "REC feed_ctx 10", "TOP 10"};
  for (const auto& query : unfiltered_queries) {
    const std::string response = client.SendCommand(query);
    ASSERT_TRUE(ContainsOK(response)) << query << ": " << response;
    const auto results = ParseSimResults(response);
    EXPECT_TRUE(ContainsId(results, "hidden_vector")) << query;
    EXPECT_TRUE(ContainsId(results, "hidden_vectorless")) << query;
  }

  const std::vector<std::string> queries = {"SIM query_item 10 mode=fusion filter=published=true",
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
    const std::string_view scenario = row.seed_vectors;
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
    const auto expected = ReferenceResults(row, corpus, scenario, config_, explicit_exclude);

    const std::string command = BuildRecCommand(row, explicit_exclude, config_.events.context_buffer_size);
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
      EXPECT_NEAR(parsed->results[result_index].score, expected[result_index].score,
                  static_cast<float>(nvecd::test::kWireScoreTolerance))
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

  const std::vector<std::string> queries = {"SIM del_seed 10 mode=events", "SIMV 10 1.0 0.0 0.0", "REC del_feed 10",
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
  const auto event_count = ParseResponseField(client.SendCommand("INFO"), "total_events");
  ASSERT_FALSE(event_count.empty());
  EXPECT_EQ(client.SendCommand("EVENT del_graph ADD del_item 100"), "OK EVENT\r\n");
  EXPECT_EQ(ParseResponseField(client.SendCommand("INFO"), "total_events"), event_count);
  EXPECT_EQ(client.SendCommand("VECSET del_item 1.0 0.0 0.0"), "ERROR GONE Item is deleted: del_item\r\n");
  EXPECT_EQ(client.SendCommand("METASET del_item published:true"), "ERROR GONE Item is deleted: del_item\r\n");
  for (size_t index = 0; index < queries.size(); ++index) {
    const std::string response = client.SendCommand(queries[index]);
    EXPECT_EQ(response, after_delete[index]) << queries[index];
    EXPECT_FALSE(ContainsId(ParseSimResults(response), "del_item")) << queries[index];
  }
}

// Model: command x using x events_norm x fusion x adaptive x sources x filter x exclude x diversify x explain x explore
// x surface, pairwise, with every triple of {using, events_norm, fusion, sources}; explore only on REC.
TEST_F(FeedE2E, RankingOptionMatrix) {
  constexpr std::array<RankingRow, 38> kRows = {{
      {"r01", "rec_seed3", "fusion", "none", "linear", "off", "no_seed_edges", "half", "top2", "field1", "off",
       "pool_over", "http"},
      {"r02", "rec_seed1", "events", "unset", "rrf", "unset", "both", "none", "none", "none", "off", "zero", "tcp"},
      {"r03", "rec_seed3", "vectors", "none", "unset", "on", "no_seed_vector", "none", "top2", "none", "on", "zero",
       "http"},
      {"r04", "sim", "fusion", "popularity", "linear", "unset", "no_seed_vector", "half", "none", "field1", "on",
       "unset", "tcp"},
      {"r05", "rec_seed1", "vectors", "popularity", "rrf", "on", "both", "half", "top2", "field1", "on", "pool_under",
       "http"},
      {"r06", "rec_seed1", "events", "none", "unset", "off", "no_seed_edges", "half", "none", "none", "on",
       "pool_under", "tcp"},
      {"r07", "sim", "vectors", "unset", "rrf", "off", "no_seed_edges", "none", "top2", "field1", "off", "unset",
       "http"},
      {"r08", "rec_seed3", "events", "popularity", "linear", "on", "both", "none", "none", "field1", "on", "pool_over",
       "tcp"},
      {"r09", "rec_seed3", "events", "unset", "linear", "unset", "no_seed_vector", "none", "top2", "none", "off",
       "pool_under", "http"},
      {"r10", "rec_seed1", "vectors", "popularity", "linear", "unset", "no_seed_edges", "none", "none", "none", "on",
       "pool_under", "http"},
      {"r11", "rec_seed1", "fusion", "unset", "unset", "on", "both", "none", "top2", "field1", "off", "pool_under",
       "tcp"},
      {"r12", "rec_seed3", "fusion", "popularity", "rrf", "off", "no_seed_vector", "none", "top2", "none", "off",
       "pool_over", "tcp"},
      {"r13", "sim", "events", "popularity", "unset", "on", "no_seed_vector", "none", "none", "field1", "on", "unset",
       "tcp"},
      {"r14", "rec_seed1", "vectors", "unset", "linear", "on", "no_seed_vector", "half", "none", "field1", "on", "zero",
       "http"},
      {"r15", "sim", "fusion", "none", "rrf", "on", "both", "none", "none", "none", "off", "unset", "http"},
      {"r16", "rec_seed3", "fusion", "none", "unset", "off", "both", "none", "top2", "none", "off", "zero", "tcp"},
      {"r17", "rec_seed1", "fusion", "unset", "unset", "unset", "no_seed_edges", "half", "none", "field1", "off",
       "pool_over", "http"},
      {"r18", "rec_seed3", "vectors", "unset", "linear", "unset", "both", "none", "top2", "field1", "on", "pool_over",
       "tcp"},
      {"r19", "rec_seed3", "events", "none", "unset", "unset", "both", "half", "top2", "field1", "on", "pool_under",
       "http"},
      {"r20", "rec_seed1", "vectors", "popularity", "unset", "off", "no_seed_edges", "none", "top2", "none", "off",
       "zero", "tcp"},
      {"r21", "rec_seed3", "fusion", "unset", "linear", "on", "no_seed_edges", "none", "top2", "field1", "on", "unset",
       "tcp"},
      {"r22", "rec_seed3", "fusion", "unset", "rrf", "off", "no_seed_vector", "half", "none", "none", "off",
       "pool_over", "http"},
      {"r23", "rec_seed3", "events", "popularity", "rrf", "off", "no_seed_edges", "half", "none", "field1", "on",
       "pool_under", "tcp"},
      {"r24", "rec_seed1", "vectors", "popularity", "unset", "unset", "both", "none", "none", "none", "off",
       "pool_under", "http"},
      {"r25", "rec_seed1", "fusion", "none", "unset", "unset", "no_seed_vector", "half", "top2", "none", "on", "unset",
       "http"},
      {"r26", "rec_seed1", "events", "unset", "unset", "off", "both", "half", "top2", "none", "off", "pool_under",
       "tcp"},
      {"r27", "rec_seed1", "vectors", "popularity", "rrf", "off", "no_seed_vector", "none", "none", "none", "on",
       "zero", "tcp"},
      {"r28", "sim", "vectors", "unset", "unset", "on", "no_seed_vector", "none", "none", "field1", "on", "unset",
       "tcp"},
      {"r29", "rec_seed3", "vectors", "none", "linear", "off", "both", "none", "none", "field1", "on", "pool_over",
       "tcp"},
      {"r30", "rec_seed3", "events", "none", "rrf", "on", "no_seed_vector", "none", "top2", "none", "on", "zero",
       "http"},
      {"r31", "sim", "fusion", "none", "rrf", "off", "no_seed_edges", "half", "top2", "none", "off", "unset", "http"},
      {"r32", "rec_seed3", "events", "none", "linear", "on", "no_seed_vector", "none", "none", "field1", "on", "unset",
       "http"},
      {"r33", "rec_seed3", "vectors", "none", "rrf", "on", "both", "none", "top2", "none", "on", "pool_over", "http"},
      {"r34", "rec_seed1", "fusion", "popularity", "unset", "unset", "no_seed_vector", "half", "none", "none", "on",
       "pool_over", "tcp"},
      {"r35", "rec_seed1", "vectors", "none", "linear", "unset", "no_seed_edges", "none", "none", "field1", "on",
       "pool_over", "http"},
      {"r36", "sim", "fusion", "popularity", "linear", "on", "both", "none", "none", "none", "off", "unset", "tcp"},
      {"r37", "rec_seed1", "events", "unset", "linear", "unset", "no_seed_edges", "none", "none", "field1", "on",
       "zero", "tcp"},
      {"r38", "rec_seed1", "fusion", "popularity", "linear", "unset", "no_seed_edges", "half", "top2", "none", "off",
       "pool_over", "http"},
  }};
  static_assert(kRows.size() == 38);

  TcpClient client("127.0.0.1", port_);
  RankingCorpus corpus;
  ASSERT_TRUE(PopulateRankingCorpus(client, corpus));
  const auto ask = [&](const RankingRequest& request, std::string_view surface) {
    if (surface == "tcp") {
      return FromTcp(client.SendCommand(TcpCommand(request)));
    }
    return FromHttp(http_->Post(request.rec ? "/rec" : "/sim", HttpBody(request).dump(), "application/json"));
  };

  for (const RankingRow& row : kRows) {
    SCOPED_TRACE(row.name);
    const std::string_view surface = row.surface;
    const std::string_view state = row.sources;
    const bool sim = std::string_view(row.command) == "sim";
    const bool one_seed = std::string_view(row.command) != "rec_seed3";
    RankingRequest request = RequestForRow(row);

    // Exclude the two leading rows of the same request without exclude, or of its fusion form when it has fewer.
    if (std::string_view(row.exclude) == "top2") {
      RankingRequest unexcluded = request;
      unexcluded.explore = nullptr;
      WireAnswer leading = ask(unexcluded, surface);
      if (leading.results.size() < 2) {
        unexcluded.using_mode = "fusion";
        DropIneffectiveOptions(unexcluded);
        leading = ask(unexcluded, surface);
      }
      ASSERT_GE(leading.results.size(), 2U) << Describe(leading);
      request.exclude = {leading.results[0].id, leading.results[1].id};
    }
    SCOPED_TRACE(TcpCommand(request));
    const WireAnswer answer = ask(request, surface);

    // SIM by vectors on an item without a vector answers with no rows, as REC does.
    const bool expect_empty = sim && request.using_mode == "vectors" && state == "no_seed_vector";
    if (expect_empty) {
      ASSERT_TRUE(answer.error.empty()) << answer.error;
      EXPECT_TRUE(answer.results.empty()) << Describe(answer);
    } else {
      ASSERT_TRUE(answer.error.empty()) << answer.error;
      EXPECT_LE(answer.results.size(), static_cast<size_t>(kTopK));
      EXPECT_EQ(answer.explain.size(), request.explain ? answer.results.size() : 0U) << Describe(answer);
      EXPECT_EQ(answer.explored.has_value(), request.explore != nullptr) << Describe(answer);
    }

    // The other surface gives the same rows, scores, explain, explored rows and error text.
    const WireAnswer other_surface = ask(request, surface == "tcp" ? "http" : "tcp");
    EXPECT_TRUE(other_surface == answer) << Describe(answer) << "\nother surface: " << Describe(other_surface);

    // Spelling out the default events_norm and fusion answers the same as leaving them out.
    RankingRequest respelled = request;
    bool any_respelled = false;
    if (respelled.events_norm.empty() || respelled.events_norm == nvecd::server::kEventsNormNone) {
      respelled.events_norm = respelled.events_norm.empty() ? std::string(nvecd::server::kEventsNormNone) : "";
      any_respelled = true;
    }
    if (respelled.fusion.empty() || respelled.fusion == nvecd::server::kFusionLinear) {
      respelled.fusion = respelled.fusion.empty() ? std::string(nvecd::server::kFusionLinear) : "";
      any_respelled = true;
    }
    DropIneffectiveOptions(respelled);
    if (any_respelled) {
      const WireAnswer respelled_answer = ask(respelled, surface);
      EXPECT_TRUE(respelled_answer == answer) << Describe(answer) << "\nrespelled: " << Describe(respelled_answer);
    }

    // A one-seed REC whose context holds only the seed answers as SIM on that seed, explore aside.
    if (one_seed) {
      RankingRequest plain = request;
      plain.explore = nullptr;
      RankingRequest counterpart = plain;
      counterpart.rec = sim;
      counterpart.target = sim ? RankingContextId(state, false) : RankingSeedId(state, 0);
      const WireAnswer plain_answer = ask(plain, surface);
      const WireAnswer counterpart_answer = ask(counterpart, surface);
      const WireAnswer& sim_answer = sim ? plain_answer : counterpart_answer;
      const WireAnswer& rec_answer = sim ? counterpart_answer : plain_answer;
      ASSERT_TRUE(rec_answer.error.empty()) << rec_answer.error;
      ASSERT_TRUE(sim_answer.error.empty()) << sim_answer.error;
      EXPECT_TRUE(sim_answer.results == rec_answer.results)
          << "SIM: " << Describe(sim_answer) << "\nREC: " << Describe(rec_answer);
    }

    if (expect_empty) {
      continue;
    }

    if (request.explain) {
      ExpectExplainReconstructsScores(answer);
    }

    // The cap only drops rows: what remains keeps the score it has in the uncapped answer.
    if (request.diversify) {
      ExpectOnePerGroup(answer.results, corpus, "diversified rows");
      RankingRequest uncapped = request;
      uncapped.diversify = false;
      const WireAnswer uncapped_answer = ask(uncapped, surface);
      ASSERT_TRUE(uncapped_answer.error.empty()) << uncapped_answer.error;
      ExpectSharedIdsScoreAlike(answer.results, uncapped_answer.results, "rows against the uncapped answer");
      if (answer.explored && uncapped_answer.explored) {
        ExpectSharedIdsScoreAlike(*answer.explored, *uncapped_answer.explored,
                                  "explored rows against the uncapped answer");
      }
    }

    // Fusion with candidates from one source only answers as that source alone.
    if (request.using_mode == "fusion" && state != "both") {
      RankingRequest alone = request;
      alone.using_mode = state == "no_seed_vector" ? "events" : "vectors";
      DropIneffectiveOptions(alone);
      const WireAnswer alone_answer = ask(alone, surface);
      ASSERT_TRUE(alone_answer.error.empty()) << alone_answer.error;
      if (request.diversify) {
        ExpectSharedIdsScoreAlike(answer.results, alone_answer.results, "fusion rows against the lone source");
      } else {
        EXPECT_TRUE(answer.results == alone_answer.results)
            << Describe(answer) << "\nlone source: " << Describe(alone_answer);
        EXPECT_TRUE(answer.explored == alone_answer.explored)
            << Describe(answer) << "\nlone source: " << Describe(alone_answer);
      }
    }

    if (request.explore != nullptr) {
      ASSERT_TRUE(answer.explored.has_value());
      RankingRequest unexplored = request;
      unexplored.explore = nullptr;
      const WireAnswer baseline = ask(unexplored, surface);
      ASSERT_TRUE(baseline.error.empty()) << baseline.error;
      const ExploreLevel& level = *request.explore;
      const size_t slots = static_cast<size_t>(
          std::min(kTopK, static_cast<int>(std::floor(static_cast<double>(kTopK) * level.ratio + 0.5))));
      // Explorable: popularity within the threshold, admitted by the filter and exclude, and not an unexplored row.
      std::set<std::string> explorable;
      for (const PoolItem& item : corpus.pool) {
        if (item.popularity <= level.max_popularity && !(request.filter_half && item.skip_class) &&
            std::find(request.exclude.begin(), request.exclude.end(), item.id) == request.exclude.end() &&
            !ContainsWireId(baseline.results, item.id)) {
          explorable.insert(item.id);
        }
      }
      // Without a seed vector there is no query vector, so no slot is filled.
      const bool query_vector = state != "no_seed_vector";
      if (query_vector && level.name == "pool_over") {
        ASSERT_GT(explorable.size(), slots);
      }
      if (query_vector && level.name == "pool_under") {
        ASSERT_GT(explorable.size(), 0U);
        ASSERT_LT(explorable.size(), slots);
      }
      const std::vector<WireRow>& explored = *answer.explored;
      EXPECT_EQ(explored.size(), query_vector ? std::min(slots, explorable.size()) : 0U) << Describe(answer);
      EXPECT_LE(answer.results.size() + explored.size(), static_cast<size_t>(kTopK));

      // The main rows are the head of the unexplored answer, with their explain lines.
      const size_t kept = std::min(baseline.results.size(), static_cast<size_t>(kTopK) - explored.size());
      const std::vector<WireRow> head(baseline.results.begin(), baseline.results.begin() + kept);
      EXPECT_TRUE(answer.results == head) << Describe(answer) << "\nunexplored: " << Describe(baseline);
      if (request.explain) {
        ASSERT_EQ(baseline.explain.size(), baseline.results.size());
        const std::vector<std::string> head_explain(baseline.explain.begin(), baseline.explain.begin() + kept);
        EXPECT_TRUE(answer.explain == head_explain) << Describe(answer) << "\nunexplored: " << Describe(baseline);
      }
      for (size_t index = 0; index < explored.size(); ++index) {
        EXPECT_EQ(explorable.count(explored[index].id), 1U) << explored[index].id;
        if (index > 0) {
          EXPECT_GE(std::stod(explored[index - 1].score), std::stod(explored[index].score)) << explored[index].id;
        }
      }
      if (request.diversify) {
        std::vector<WireRow> combined = baseline.results;
        combined.insert(combined.end(), explored.begin(), explored.end());
        ExpectOnePerGroup(combined, corpus, "unexplored rows and explored rows");
      }
    }
  }
}
