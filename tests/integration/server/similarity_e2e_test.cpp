/**
 * @file similarity_e2e_test.cpp
 * @brief End-to-end tests for similarity search correctness via TCP
 *
 * Validates ordering, ranking, edge cases, and error handling for
 * SIM (events, vectors, fusion) and SIMV commands through the full
 * TCP server pipeline.
 */
// Model: using{omitted,events,vectors,fusion} x filter{none,all_match,some_match,none_match} x
// exclude{none,outside_candidates,includes_top} x diversify{none,cap_1,cap_ge_candidates} x explain{omitted,on}

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../../utils/private_directory.h"
#include "../search_reference.h"
#include "../test_server_fixture.h"
#include "../test_tcp_client.h"
#include "client/protocol_transport.h"

/**
 * @brief Fixture for similarity search E2E tests with 3-dimensional vectors
 */
class SimilarityE2ETest : public NvecdTestFixture {
 protected:
  void SetUp() override { SetUpServer(3); }
  void TearDown() override { TearDownServer(); }
};

// ---------------------------------------------------------------------------
// Test 1: Vector similarity ordering (cosine similarity)
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, VectorSimilarityOrdering) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item3 0.0 0.0 1.0")));

  auto resp = client.SendCommand("SIM item1 10 mode=vectors");
  ASSERT_TRUE(ContainsOK(resp));

  auto results = ParseSimResults(resp);
  ASSERT_GE(results.size(), 2u);

  // Find positions of item2 and item3
  int item2_pos = -1;
  int item3_pos = -1;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i].first == "item2") {
      item2_pos = static_cast<int>(i);
    }
    if (results[i].first == "item3") {
      item3_pos = static_cast<int>(i);
    }
  }

  EXPECT_NE(item2_pos, -1) << "item2 should appear in results";
  EXPECT_NE(item3_pos, -1) << "item3 should appear in results";
  EXPECT_LT(item2_pos, item3_pos) << "item2 should rank before item3 (closer to item1 by cosine similarity)";
}

// ---------------------------------------------------------------------------
// Test 2: Event co-occurrence ordering
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, EventCoOccurrenceOrdering) {
  TcpClient client("127.0.0.1", port_);

  // A and B co-occur in ctx1 and ctx2; A and C co-occur only in ctx1
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD A 100")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD B 90")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD C 80")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx2 ADD A 100")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx2 ADD B 90")));

  auto resp = client.SendCommand("SIM A 10 mode=events");
  ASSERT_TRUE(ContainsOK(resp));

  auto results = ParseSimResults(resp);

  // B co-occurs with A in 2 contexts, C in 1 context.
  // We must get at least 2 results containing both B and C.
  ASSERT_GE(results.size(), 2u) << "Expected at least 2 results";

  int b_pos = -1;
  int c_pos = -1;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i].first == "B") {
      b_pos = static_cast<int>(i);
    }
    if (results[i].first == "C") {
      c_pos = static_cast<int>(i);
    }
  }

  ASSERT_NE(b_pos, -1) << "B not found in results";
  ASSERT_NE(c_pos, -1) << "C not found in results";
  EXPECT_LT(b_pos, c_pos) << "B should rank before C (co-occurs with A in 2 contexts vs 1)";
}

// ---------------------------------------------------------------------------
// Test 3: Fusion combines both signals
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, FusionCombinesBothSignals) {
  TcpClient client("127.0.0.1", port_);
  PopulateBasicData(client);

  auto resp = client.SendCommand("SIM item1 10 mode=fusion");
  ASSERT_TRUE(ContainsOK(resp));

  int count = GetResultCount(resp);
  EXPECT_GT(count, 0) << "Fusion search should return results";
}

// ---------------------------------------------------------------------------
// Test 4: SIMV query vector ordering
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SimvQueryVectorOrdering) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET v1 1.0 0.0 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET v2 0.9 0.1 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET v3 0.0 0.0 1.0")));

  auto resp = client.SendCommand("SIMV 10 1.0 0.0 0.0");
  ASSERT_TRUE(ContainsOK(resp));

  auto results = ParseSimResults(resp);
  ASSERT_GE(results.size(), 1u);

  // v1 is the exact match for query [1,0,0], so it should rank first
  EXPECT_EQ(results[0].first, "v1") << "v1 should rank first as exact match for query vector";
}

// ---------------------------------------------------------------------------
// Test 5: Top-K limit respected
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, TopKLimitRespected) {
  TcpClient client("127.0.0.1", port_);

  // Add 20 vectors with slightly different values
  for (int i = 0; i < 20; ++i) {
    float x = 1.0f - static_cast<float>(i) * 0.04f;
    float y = static_cast<float>(i) * 0.04f;
    std::string cmd = "VECSET item_" + std::to_string(i) + " " + std::to_string(x) + " " + std::to_string(y) + " 0.0";
    ASSERT_TRUE(ContainsOK(client.SendCommand(cmd)));
  }

  auto resp = client.SendCommand("SIM item_0 5 mode=vectors");
  ASSERT_TRUE(ContainsOK(resp));

  int count = GetResultCount(resp);
  EXPECT_LE(count, 5) << "Result count should not exceed top-K limit of 5";
}

// ---------------------------------------------------------------------------
// Test 6: Top-K zero
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, TopKZero) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));

  auto resp = client.SendCommand("SIM item1 0 mode=vectors");

  // Should return 0 results or an error
  if (ContainsOK(resp)) {
    int count = GetResultCount(resp);
    EXPECT_EQ(count, 0) << "Top-K 0 should return 0 results";
  } else {
    EXPECT_TRUE(ContainsError(resp)) << "Top-K 0 should return an error if not OK";
  }
}

// ---------------------------------------------------------------------------
// Test 7: SIM on non-existent ID
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SimNonExistentId) {
  TcpClient client("127.0.0.1", port_);

  for (const char* mode : {"events", "vectors", "fusion"}) {
    EXPECT_EQ(client.SendCommand(std::string("SIM nonexistent 10 mode=") + mode), "OK RESULTS 0\r\nEND\r\n") << mode;
  }
}

// ---------------------------------------------------------------------------
// Test 8: SIMV dimension mismatch
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SimvDimensionMismatch) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));

  // Send 2-dim vector to a 3-dim server
  auto resp = client.SendCommand("SIMV 10 1.0 2.0");
  EXPECT_TRUE(ContainsError(resp)) << "SIMV with wrong dimension should return an error";
}

// ---------------------------------------------------------------------------
// Test 9: SIM vectors mode with only events (no vectors)
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SimVectorsOnlyEventsMode) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));

  auto resp = client.SendCommand("SIM item1 10 mode=vectors");

  // Should handle gracefully: OK with 0 results or error
  if (ContainsOK(resp)) {
    int count = GetResultCount(resp);
    EXPECT_EQ(count, 0) << "SIM vectors with no vectors stored should return 0 results";
  } else {
    EXPECT_TRUE(ContainsError(resp));
  }
}

// ---------------------------------------------------------------------------
// Test 10: SIM events mode with only vectors (no events)
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SimEventsOnlyVectorsMode) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.9 0.1 0.0")));

  auto resp = client.SendCommand("SIM item1 10 mode=events");

  // Should handle gracefully: OK with 0 results or error
  if (ContainsOK(resp)) {
    int count = GetResultCount(resp);
    EXPECT_EQ(count, 0) << "SIM events with no events stored should return 0 results";
  } else {
    EXPECT_TRUE(ContainsError(resp));
  }
}

// ---------------------------------------------------------------------------
// Test 11: Vector overwrite updates similarity results
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, VectorOverwrite) {
  TcpClient client("127.0.0.1", port_);

  // Set item1 to [1,0,0], then overwrite to [0,1,0]
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 1.0 0.0 0.0")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item1 0.0 1.0 0.0")));

  // item2 is close to the new item1 [0,1,0]
  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET item2 0.0 0.9 0.1")));

  auto resp = client.SendCommand("SIM item1 10 mode=vectors");
  ASSERT_TRUE(ContainsOK(resp));

  auto results = ParseSimResults(resp);
  ASSERT_GE(results.size(), 1u);

  // item2 should be the closest to the overwritten item1 [0,1,0]
  EXPECT_EQ(results[0].first, "item2") << "item2 should be closest to overwritten item1 vector [0,1,0]";
}

// ---------------------------------------------------------------------------
// Test 12: EVENT SET via TCP
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, EventSetViaTCP) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 50")));

  // SET updates item2's score
  auto resp = client.SendCommand("EVENT ctx1 SET item2 100");
  EXPECT_TRUE(ContainsOK(resp)) << "EVENT SET should return OK";

  // SET replaces item2's score, so the pair is 100 * 100 and nothing of the 50 remains.
  resp = client.SendCommand("SIM item1 10 mode=events");
  EXPECT_EQ(resp, "OK RESULTS 1\r\nitem2 10000.0000\r\nEND\r\n");
}

// ---------------------------------------------------------------------------
// Test 13: EVENT DEL via TCP
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, EventDelViaTCP) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item1 100")));
  ASSERT_TRUE(ContainsOK(client.SendCommand("EVENT ctx1 ADD item2 90")));

  auto resp = client.SendCommand("EVENT ctx1 DEL item2");
  EXPECT_TRUE(ContainsOK(resp)) << "EVENT DEL should return OK";

  // DEL takes item2's score to 0, which retracts the pair.
  EXPECT_EQ(client.SendCommand("SIM item1 10 mode=events"), "OK RESULTS 0\r\nEND\r\n");
}

// ---------------------------------------------------------------------------
// Test 14: Empty store search should not crash
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, EmptyStoreSearch) {
  TcpClient client("127.0.0.1", port_);

  auto resp = client.SendCommand("SIM nonexistent 10 mode=events");

  EXPECT_EQ(resp, "OK RESULTS 0\r\nEND\r\n");
}

// ---------------------------------------------------------------------------
// Test 15: Empty store SIMV should not crash
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, EmptyStoreSimv) {
  TcpClient client("127.0.0.1", port_);

  auto resp = client.SendCommand("SIMV 10 1.0 0.0 0.0");

  EXPECT_EQ(resp, "OK RESULTS 0\r\nEND\r\n");
}

// ---------------------------------------------------------------------------
// A result row whose id is END is data, not the end of the reply
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, ResultRowNamedEndDoesNotEndTheReply) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_EQ(client.SendCommand("VECSET item1 1.0 0.0 0.0"), "OK VECSET\r\n");
  ASSERT_EQ(client.SendCommand("VECSET END 0.95 0.05 0.0"), "OK VECSET\r\n");
  ASSERT_EQ(client.SendCommand("VECSET item2 0.8 0.2 0.0"), "OK VECSET\r\n");

  const auto resp = client.SendCommand("SIM item1 10 mode=vectors");
  ASSERT_EQ(resp.rfind("OK RESULTS 2\r\nEND ", 0), 0U) << resp;
  const std::string tail = "\r\nEND\r\n";
  ASSERT_GE(resp.size(), tail.size());
  EXPECT_EQ(resp.compare(resp.size() - tail.size(), tail.size(), tail), 0) << resp;
  const auto results = ParseSimResults(resp);
  ASSERT_EQ(results.size(), 2U) << resp;
  EXPECT_EQ(results[0].first, "END");
  EXPECT_EQ(results[1].first, "item2");

  // The reply was consumed whole, so the next reply is not shifted.
  EXPECT_EQ(client.SendCommand("VECSET after 1.0 1.0 0.0"), "OK VECSET\r\n");
}

// ---------------------------------------------------------------------------
// Test 16: Single item store (no peers to compare against)
// ---------------------------------------------------------------------------

TEST_F(SimilarityE2ETest, SingleItemStore) {
  TcpClient client("127.0.0.1", port_);

  ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET only1 1.0 0.0 0.0")));

  auto resp = client.SendCommand("SIM only1 10 mode=vectors");
  ASSERT_TRUE(ContainsOK(resp));

  int count = GetResultCount(resp);
  EXPECT_EQ(count, 0) << "Single item store should return 0 results (no other items to compare)";
}

// ---------------------------------------------------------------------------
// Test 17: ANN index covers snapshot and WAL-tail vectors after a restart
// ---------------------------------------------------------------------------

namespace {

bool ReplyListsAll(const std::string& reply, const std::vector<std::string>& ids) {
  for (const auto& id : ids) {
    if (reply.find(id) == std::string::npos) {
      return false;
    }
  }
  return true;
}

/// Restart the server over its snapshot and WAL and expect SIMV to see every vector.
void ExpectAnnCoversRecoveredVectors(const std::string& index_type) {
  const auto root = fs::temp_directory_path() /
                    ("nvecd_ann_restart_" + index_type + "_" + std::to_string(static_cast<unsigned>(::getpid())));
  fs::remove_all(root);
  nvecd::test::CreatePrivateDirectories(root / "snapshots");
  nvecd::test::CreatePrivateDirectories(root / "wal");

  nvecd::config::Config config;
  config.api.tcp.bind = "127.0.0.1";
  config.api.tcp.port = 0;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.perf.max_connections = 10;
  config.perf.thread_pool_size = 2;
  config.snapshot.dir = (root / "snapshots").string();
  config.snapshot.mode = "lock";
  config.snapshot.interval_sec = 0;
  config.wal.enabled = true;
  config.wal.dir = (root / "wal").string();
  config.wal.sync_on_write = true;
  config.vectors.index_presize_dimension = 3;
  config.events.context_buffer_size = 100;
  config.similarity.default_top_k = 10;
  config.similarity.max_top_k = 100;
  config.similarity.index_type = index_type;
  // Small IVF geometry so a handful of vectors trains and seals; probing every
  // cell makes the result exact.
  config.similarity.ivf_nlist = 2;
  config.similarity.ivf_nprobe = 2;
  config.similarity.ivf_train_threshold = 4;
  config.similarity.ivf_seal_threshold = 4;

  const std::vector<std::string> snapshot_ids = {"snap_a", "snap_b", "snap_c", "snap_d"};
  const std::vector<std::string> tail_ids = {"tail_a", "tail_b"};

  {
    nvecd::server::NvecdServer server(config);
    ASSERT_TRUE(server.Start().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TcpClient client("127.0.0.1", server.GetPort());
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET snap_a 1.0 0.0 0.0")));
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET snap_b 0.9 0.1 0.0")));
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET snap_c 0.8 0.2 0.0")));
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET snap_d 0.0 1.0 0.0")));
    ASSERT_NE(client.SendCommand("DUMP SAVE").find("OK"), std::string::npos);
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET tail_a 0.95 0.05 0.0")));
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET tail_b 0.0 0.0 1.0")));
    client.Close();
    server.Stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  {
    nvecd::server::NvecdServer server(config);
    ASSERT_TRUE(server.Start().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TcpClient client("127.0.0.1", server.GetPort());

    // IVF trains and seals in the background after the rebuild, so allow it time.
    std::string reply;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
      reply = client.SendCommand("SIMV 10 1.0 0.0 0.0");
      if (ReplyListsAll(reply, snapshot_ids) && ReplyListsAll(reply, tail_ids)) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    } while (std::chrono::steady_clock::now() < deadline);
    EXPECT_TRUE(ReplyListsAll(reply, snapshot_ids)) << index_type << " lost snapshot vectors: " << reply;
    EXPECT_TRUE(ReplyListsAll(reply, tail_ids)) << index_type << " lost WAL-tail vectors: " << reply;

    // A write after recovery goes through the incremental path onto the rebuilt index.
    ASSERT_TRUE(ContainsOK(client.SendCommand("VECSET post_restart 0.99 0.01 0.0")));
    reply = client.SendCommand("SIMV 10 1.0 0.0 0.0");
    EXPECT_TRUE(ReplyListsAll(reply, snapshot_ids)) << index_type << ": " << reply;
    EXPECT_TRUE(ReplyListsAll(reply, tail_ids)) << index_type << ": " << reply;
    EXPECT_NE(reply.find("post_restart"), std::string::npos) << index_type << ": " << reply;

    client.Close();
    server.Stop();
  }

  fs::remove_all(root);
}

}  // namespace

TEST(AnnRestartRecoveryE2ETest, HnswIndexCoversSnapshotAndWalTailAfterRestart) {
  ExpectAnnCoversRecoveredVectors("hnsw");
}

TEST(AnnRestartRecoveryE2ETest, IvfIndexCoversSnapshotAndWalTailAfterRestart) {
  ExpectAnnCoversRecoveredVectors("ivf");
}

namespace {

constexpr int kMatrixTopK = 3;
constexpr int kMatrixCandidateCount = 12;
constexpr char kOutsideItemId[] = "outside";
constexpr int kSeedEventValue = 10;

using ExpectedMatrixRow = nvecd::test::ScoredRow<double>;

struct MatrixCandidate {
  std::string id;
  int seed_event_value = 0;
  int item_event_value = 0;
  double vector_x = 0.0;
  double vector_y = 0.0;
  std::string segment;
  std::string group;
  bool published = false;
};

std::vector<MatrixCandidate> MakeMatrixCandidates() {
  std::vector<MatrixCandidate> candidates;
  const std::array<std::string, 4> groups = {"group_a", "group_b", "group_c", "group_d"};
  for (int index = 0; index < kMatrixCandidateCount; ++index) {
    const double x = static_cast<double>(kMatrixCandidateCount - index);
    const double y = static_cast<double>(index + 1);
    const std::string id = index < 10 ? "cand_0" + std::to_string(index) : "cand_" + std::to_string(index);
    candidates.push_back({id, kSeedEventValue, index + 1, x, y,
                          index % 3 == 0 ? "green" : (index % 3 == 1 ? "red" : "blue"),
                          groups[static_cast<size_t>(index / 3)], true});
  }
  return candidates;
}

bool MatchesMatrixFilter(const MatrixCandidate& candidate, std::string_view filter) {
  if (filter == "all_match") {
    return candidate.published;
  }
  if (filter == "some_match") {
    return candidate.segment != "red" && candidate.segment != "blue";
  }
  if (filter == "none_match") {
    return !candidate.published;
  }
  return true;
}

std::vector<ExpectedMatrixRow> MatrixSourceScores(const std::vector<MatrixCandidate>& candidates,
                                                  std::string_view filter,
                                                  const std::unordered_set<std::string>& excluded, bool events,
                                                  size_t fetch_limit) {
  std::vector<ExpectedMatrixRow> scores;
  for (const auto& candidate : candidates) {
    if (MatchesMatrixFilter(candidate, filter) && excluded.count(candidate.id) == 0) {
      const double score = events ? static_cast<double>(candidate.seed_event_value * candidate.item_event_value)
                                  : candidate.vector_x / std::sqrt(candidate.vector_x * candidate.vector_x +
                                                                   candidate.vector_y * candidate.vector_y);
      scores.push_back({candidate.id, score});
    }
  }
  std::sort(scores.begin(), scores.end(), nvecd::test::ScoreOrder<double>);
  if (scores.size() > fetch_limit) {
    scores.resize(fetch_limit);
  }
  return scores;
}

std::vector<ExpectedMatrixRow> ReferenceMatrixSearch(const nvecd::config::Config& config,
                                                     const std::vector<MatrixCandidate>& candidates,
                                                     std::string_view using_mode, std::string_view filter,
                                                     const std::unordered_set<std::string>& excluded,
                                                     std::string_view diversify) {
  const bool events = using_mode == "events" || using_mode == "fusion" || using_mode == "omitted";
  const bool vectors = using_mode == "vectors" || using_mode == "fusion" || using_mode == "omitted";
  const size_t fetch_limit = using_mode == "fusion" || using_mode == "omitted"
                                 ? std::min<size_t>(kMatrixTopK * 3, config.similarity.max_top_k)
                                 : candidates.size();
  const auto event_scores =
      events ? MatrixSourceScores(candidates, filter, excluded, true, fetch_limit) : std::vector<ExpectedMatrixRow>{};
  const auto vector_scores =
      vectors ? MatrixSourceScores(candidates, filter, excluded, false, fetch_limit) : std::vector<ExpectedMatrixRow>{};

  std::vector<ExpectedMatrixRow> ranked;
  if (using_mode == "events") {
    ranked = event_scores;
  } else if (using_mode == "vectors") {
    ranked = vector_scores;
  } else if (event_scores.empty()) {
    ranked = vector_scores;
  } else if (vector_scores.empty()) {
    ranked = event_scores;
  } else {
    struct Components {
      std::optional<double> event;
      std::optional<double> vector;
    };
    const auto normalized_events = nvecd::test::NormalizeScores(event_scores);
    const auto normalized_vectors = nvecd::test::NormalizeScores(vector_scores);
    std::map<std::string, Components> merged;
    for (const auto& row : normalized_events) {
      merged[row.id].event = row.score;
    }
    for (const auto& row : normalized_vectors) {
      merged[row.id].vector = row.score;
    }
    double event_weight = config.similarity.fusion_event_weight;
    double vector_weight = config.similarity.fusion_vector_weight;
    const double weight_sum = event_weight + vector_weight;
    if (weight_sum > 0.0) {
      event_weight /= weight_sum;
      vector_weight /= weight_sum;
    } else {
      return {};
    }
    for (const auto& [id, components] : merged) {
      ranked.push_back(
          {id, event_weight * components.event.value_or(0.0) + vector_weight * components.vector.value_or(0.0)});
    }
    std::sort(ranked.begin(), ranked.end(), nvecd::test::ScoreOrder<double>);
  }

  const size_t group_limit = diversify == "cap_1" ? 1 : (diversify == "cap_ge_candidates" ? kMatrixCandidateCount : 0);
  const auto group_for_id = [&candidates](const std::string& id) -> std::optional<std::string> {
    const auto candidate = std::find_if(candidates.begin(), candidates.end(),
                                        [&id](const MatrixCandidate& item) { return item.id == id; });
    if (candidate == candidates.end()) {
      return std::nullopt;
    }
    return candidate->group;
  };
  return nvecd::test::ApplyGroupCap(std::move(ranked), kMatrixTopK, group_limit, group_for_id);
}

std::string MatrixFilterOption(std::string_view filter) {
  if (filter == "all_match") {
    return " filter=published:true";
  }
  if (filter == "some_match") {
    return " filter=segment=nin(red|blue)";
  }
  if (filter == "none_match") {
    return " filter=published:false";
  }
  return {};
}

}  // namespace

TEST_F(SimilarityE2ETest, SimOptionMatrix) {
  TcpClient setup("127.0.0.1", port_);
  ASSERT_TRUE(ContainsOK(setup.SendCommand("VECSET seed 1.0 0.0 0.0")));

  const auto candidates = MakeMatrixCandidates();
  for (size_t index = 0; index < candidates.size(); ++index) {
    const auto& candidate = candidates[index];
    const std::string context = "event_" + std::to_string(index);
    ASSERT_TRUE(
        ContainsOK(setup.SendCommand("EVENT " + context + " ADD seed " + std::to_string(candidate.seed_event_value))));
    ASSERT_TRUE(ContainsOK(setup.SendCommand("EVENT " + context + " ADD " + candidate.id + " " +
                                             std::to_string(candidate.item_event_value))));
    ASSERT_TRUE(ContainsOK(setup.SendCommand("VECSET " + candidate.id + " " + std::to_string(candidate.vector_x) + " " +
                                             std::to_string(candidate.vector_y) + " 0")));
    ASSERT_TRUE(ContainsOK(setup.SendCommand("METASET " + candidate.id + " group:" + candidate.group +
                                             ",segment:" + candidate.segment + ",published:true")));
  }
  ASSERT_TRUE(ContainsOK(
      setup.SendCommand("METASET " + std::string(kOutsideItemId) + " group:outside,segment:green,published:false")));

  TcpClient wire("127.0.0.1", port_);
  const auto debug_reply = wire.SendCommand("DEBUG ON");
  ASSERT_EQ(debug_reply, "OK DEBUG_ON\r\n");

  struct MatrixCase {
    std::string_view using_mode;
    std::string_view filter;
    std::string_view exclude;
    std::string_view diversify;
    std::string_view explain;
  };
  const MatrixCase cases[] = {
      {"omitted", "some_match", "none", "cap_1", "omitted"},
      {"vectors", "none_match", "outside_candidates", "cap_ge_candidates", "omitted"},
      {"omitted", "all_match", "includes_top", "none", "on"},
      {"events", "all_match", "outside_candidates", "cap_1", "omitted"},
      {"events", "none", "none", "cap_ge_candidates", "on"},
      {"events", "some_match", "includes_top", "none", "omitted"},
      {"fusion", "some_match", "outside_candidates", "cap_ge_candidates", "on"},
      {"fusion", "none", "includes_top", "cap_1", "omitted"},
      {"fusion", "none_match", "none", "none", "on"},
      {"vectors", "all_match", "none", "none", "on"},
      {"omitted", "none", "outside_candidates", "none", "omitted"},
      {"fusion", "all_match", "includes_top", "none", "omitted"},
      {"vectors", "none_match", "includes_top", "cap_1", "on"},
      {"vectors", "some_match", "includes_top", "cap_ge_candidates", "on"},
      {"vectors", "none", "outside_candidates", "cap_1", "omitted"},
      {"omitted", "none_match", "includes_top", "cap_ge_candidates", "on"},
      {"vectors", "all_match", "outside_candidates", "cap_ge_candidates", "on"},
      {"events", "none_match", "outside_candidates", "cap_1", "omitted"},
  };

  for (const auto& matrix_case : cases) {
    std::unordered_set<std::string> excluded;
    if (matrix_case.exclude == "outside_candidates") {
      excluded.insert(kOutsideItemId);
    } else if (matrix_case.exclude == "includes_top") {
      std::string_view top_filter = matrix_case.filter;
      auto top_rows = ReferenceMatrixSearch(config_, candidates, matrix_case.using_mode, top_filter, {}, "none");
      if (top_rows.empty()) {
        top_filter = "none";
        top_rows = ReferenceMatrixSearch(config_, candidates, matrix_case.using_mode, top_filter, {}, "none");
      }
      ASSERT_FALSE(top_rows.empty());
      excluded.insert(top_rows.front().id);
    }

    const auto expected = ReferenceMatrixSearch(config_, candidates, matrix_case.using_mode, matrix_case.filter,
                                                excluded, matrix_case.diversify);
    std::string command = "SIM seed " + std::to_string(kMatrixTopK);
    if (matrix_case.using_mode != "omitted") {
      command += " mode=" + std::string(matrix_case.using_mode);
    }
    command += MatrixFilterOption(matrix_case.filter);
    if (matrix_case.exclude == "outside_candidates") {
      command += " exclude=" + std::string(kOutsideItemId);
    } else if (matrix_case.exclude == "includes_top") {
      command += " exclude=" + *excluded.begin();
    }
    if (matrix_case.diversify == "cap_1") {
      command += " diversify=group:1";
    } else if (matrix_case.diversify == "cap_ge_candidates") {
      command += " diversify=group:" + std::to_string(kMatrixCandidateCount);
    }
    if (matrix_case.explain == "on") {
      command += " explain=" + std::string(matrix_case.explain);
    }

    const auto response = wire.SendCommand(command);
    const auto parsed = nvecd::client::transport::ParseSearchResponse(response);
    ASSERT_TRUE(parsed.has_value()) << command << ": " << response;
    ASSERT_EQ(parsed->results.size(), expected.size()) << command << ": " << response;
    ASSERT_EQ(response.compare(0, std::string("OK RESULTS ").size(), "OK RESULTS "), 0);
    for (size_t index = 0; index < expected.size(); ++index) {
      EXPECT_EQ(parsed->results[index].id, expected[index].id) << command;
      EXPECT_NEAR(parsed->results[index].score, expected[index].score, nvecd::test::kWireScoreTolerance)
          << command << " " << expected[index].id;
    }

    size_t trailer = response.find('\n') + 1;
    for (size_t index = 0; index < expected.size(); ++index) {
      const size_t newline = response.find('\n', trailer);
      ASSERT_NE(newline, std::string::npos) << command << ": " << response;
      trailer = newline + 1;
    }
    if (matrix_case.explain == "on") {
      const std::string header = "# EXPLAIN " + std::to_string(expected.size()) + "\r\n";
      ASSERT_EQ(response.compare(trailer, header.size(), header), 0) << command << ": " << response;
      ASSERT_FALSE(parsed->explain_block.empty()) << command;
      ASSERT_EQ(parsed->explain.size(), expected.size()) << command;
      trailer += header.size();
      for (size_t index = 0; index < expected.size(); ++index) {
        std::string_view explanation = parsed->explain[index];
        EXPECT_EQ(nvecd::client::transport::NextToken(explanation), expected[index].id) << command;
        const size_t newline = response.find('\n', trailer);
        ASSERT_NE(newline, std::string::npos) << command << ": " << response;
        trailer = newline + 1;
      }
    } else {
      EXPECT_TRUE(parsed->explain.empty()) << command;
      EXPECT_EQ(response.find("# EXPLAIN"), std::string::npos) << command;
    }
    ASSERT_EQ(response.compare(trailer, std::string("# DEBUG ").size(), "# DEBUG "), 0)
        << command << ": DEBUG must follow the expected response trailer: " << response;
    EXPECT_EQ(std::string(parsed->debug_block) + "END\r\n", response.substr(trailer)) << command;
  }
}
