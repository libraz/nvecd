/**
 * @file replication_e2e_test.cpp
 * @brief A replica following a primary converges to the primary's stores
 *
 * Covers convergence after a mixed write workload, the read and readiness
 * gate of a replica that has never synced, and decay epoch crossings that
 * reach the replica only as replicated records, before and after a promotion,
 * and popularity-normalized scores read on the replica.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "replication_fixture.h"

namespace nvecd::test {
namespace {

constexpr const char* kLoadingRefusal = "ERROR LOADING Snapshot load in progress\r\n";
/// One decay at alpha 0.5 halves an edge; a score above this share of its pre-decay value did not decay.
constexpr double kDecayedFraction = 0.9;
/// Scores travel with four decimals; one display unit is 1e-4.
constexpr double kDisplayUnitsPerScore = 1e4;

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

class ReplicationE2ETest : public ReplicationFixture {
 protected:
  /// Every replicated write type, with explicit event timestamps so both nodes see the same recency order.
  void RunMixedWorkload(size_t primary) {
    const std::vector<std::pair<std::string, std::string>> steps = {
        {"EVENT ctx1 ADD item1 100 timestamp=1000", "OK EVENT\r\n"},
        {"EVENT ctx1 ADD item2 80 timestamp=1001", "OK EVENT\r\n"},
        {"EVENT ctx1 SET item3 60 timestamp=1002", "OK EVENT\r\n"},
        {"EVENT ctx2 ADD item1 50 timestamp=1003", "OK EVENT\r\n"},
        {"EVENT ctx2 ADD item4 40 timestamp=1004", "OK EVENT\r\n"},
        {"EVENT ctx3 ADD item5 30 timestamp=1005", "OK EVENT\r\n"},
        {"EVENT ctx3 ADD item6 20 timestamp=1006", "OK EVENT\r\n"},
        {"EVENT ctx1 DEL item2 timestamp=1007", "OK EVENT\r\n"},
        {"VECSET item1 1.0 0.0 0.0", "OK VECSET\r\n"},
        {"VECSET item2 0.0 1.0 0.0", "OK VECSET\r\n"},
        {"VECSET item3 0.0 0.0 1.0", "OK VECSET\r\n"},
        {"VECSET item4 0.5 0.5 0.0", "OK VECSET\r\n"},
        {"VECSET item6 0.2 0.2 0.6", "OK VECSET\r\n"},
        {"METASET item1 category:a", "OK METASET\r\n"},
        {"METASET item3 category:b", "OK METASET\r\n"},
        {"VECDEL item4", "OK VECDEL\r\n"},
        {"ITEMDEL item6", "OK ITEMDEL\r\n"},
        {"CTXDEL ctx3", "OK CTXDEL\r\n"},
    };
    for (const auto& [command, expected] : steps) {
      ASSERT_EQ(Send(primary, command), expected) << command;
    }
  }

  /// Raw events-only SIM scores of @p item's neighbours on @p index, keyed by id.
  std::map<std::string, double> EventScores(size_t index, const std::string& item) {
    std::map<std::string, double> scores;
    for (const auto& [id, score] : ParseSimResults(Send(index, "SIM " + item + " 10 mode=events"))) {
      scores[id] = score;
    }
    return scores;
  }

  /// Lay out a primary and a replica with a 1 s decay interval and alpha 0.5, start both and link them.
  ::testing::AssertionResult StartDecayingPair() {
    const size_t primary = AddNode(NodeRole::kPrimary);
    const size_t replica = AddNode(NodeRole::kReplica);
    for (const size_t index : {primary, replica}) {
      Node(index).config.events.decay_interval_sec = 1;
      Node(index).config.events.decay_factor = 0.5;
    }
    if (auto ok = StartNode(primary); !ok) {
      return ok;
    }
    if (auto ok = StartNode(replica); !ok) {
      return ok;
    }
    const std::string reply = Follow(replica, primary);
    if (!StartsWith(reply, "OK REPLICATION_FOLLOWING")) {
      return ::testing::AssertionFailure() << "REPLICATION FOLLOW failed: " << reply;
    }
    return WaitForLinkState(replica, "streaming");
  }

  /**
   * @brief Let @p primary cross a decay and check named edges dropped
   *
   * Pre-decay values come from the wire: a capture here would checkpoint and
   * truncate the WAL. No client write is in flight, so every WAL advance is a
   * decay tick; the first tick only records its timestamp, so two advances
   * include a real decay.
   */
  void CrossDecayOn(size_t primary) {
    const auto before = EventScores(primary, "item1");
    ASSERT_EQ(before.count("item3"), 1U) << "item1 has no events neighbour item3";
    ASSERT_EQ(before.count("item4"), 1U) << "item1 has no events neighbour item4";

    const auto start_sequence = StatusNumber(primary, "wal_sequence");
    ASSERT_TRUE(start_sequence.has_value());
    ASSERT_TRUE(WaitUntil(
        [&] {
          const auto now = StatusNumber(primary, "wal_sequence");
          return now && *now >= *start_sequence + 2;
        },
        kReplicationWaitDeadline, Node(primary).name + " wal_sequence to advance by two decay ticks"));

    const auto after = EventScores(primary, "item1");
    for (const char* neighbour : {"item3", "item4"}) {
      const auto it = after.find(neighbour);
      if (it != after.end()) {
        EXPECT_LT(it->second, before.at(neighbour) * kDecayedFraction)
            << "item1 -> " << neighbour << " did not drop across the decay crossing";
      }
    }
  }

  /// End of a scenario: capture both nodes at one primary sequence, retrying when a tick lands in between.
  void ExpectEquivalentAtOneSequence(size_t primary, size_t replica) {
    std::optional<StoreContent> primary_content;
    std::optional<StoreContent> replica_content;
    std::string last_failure;
    ASSERT_TRUE(WaitUntil(
        [&] {
          const auto target = StatusNumber(primary, "wal_sequence");
          if (!target) {
            last_failure = "primary reports no wal_sequence";
            return false;
          }
          if (auto applied = WaitForAppliedSequence(replica, *target); !applied) {
            last_failure = applied.message();
            return false;
          }
          auto captured_primary = Capture(primary);
          auto captured_replica = Capture(replica);
          const auto settled = StatusNumber(primary, "wal_sequence");
          if (!captured_primary || !captured_replica || !settled || *settled != *target) {
            last_failure = "a decay tick landed during the capture";
            return false;
          }
          primary_content = std::move(*captured_primary);
          replica_content = std::move(*captured_replica);
          return true;
        },
        kReplicationWaitDeadline, "a capture of both nodes at one primary sequence"))
        << last_failure;
    EXPECT_TRUE(StoreContentEquivalent(*primary_content, *replica_content, Node(primary).name, Node(replica).name));
  }
};

TEST_F(ReplicationE2ETest, ReplicaMatchesPrimaryAfterMixedWriteWorkload) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  RunMixedWorkload(0);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  EXPECT_EQ(Send(1, "SIM item1 10 mode=vectors").rfind("OK RESULTS", 0), 0U);
  EXPECT_TRUE(NodesEquivalent(0, 1));
}

TEST_F(ReplicationE2ETest, NeverSyncedReplicaRefusesReadsAndIsNotReadyUntilItSyncs) {
  const size_t primary = AddNode(NodeRole::kPrimary);
  const size_t replica = AddNode(NodeRole::kReplica);
  ASSERT_TRUE(StartNode(primary));
  ASSERT_TRUE(StartNode(replica));
  RunMixedWorkload(primary);

  EXPECT_EQ(Send(replica, "SIM item1 10 mode=vectors"), kLoadingRefusal);
  EXPECT_EQ(Send(replica, "CTXGET ctx1"), kLoadingRefusal);
  const HttpReply not_ready = HttpGet(replica, "/health/ready");
  EXPECT_EQ(not_ready.status, 503) << not_ready.body;

  ASSERT_EQ(Follow(replica, primary).rfind("OK REPLICATION_FOLLOWING", 0), 0U);
  ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(replica, primary));

  const HttpReply ready = HttpGet(replica, "/health/ready");
  EXPECT_EQ(ready.status, 200) << ready.body;
  EXPECT_EQ(Send(replica, "SIM item1 10 mode=vectors").rfind("OK RESULTS", 0), 0U);
  EXPECT_TRUE(NodesEquivalent(primary, replica));
}

// The primary's decay tick appends a maintenance record and the replica applies
// it; a replica decays only through that record, never on its own clock.
TEST_F(ReplicationE2ETest, DecayEpochOnPrimaryReachesReplicaAsTheSameEdges) {
  ASSERT_TRUE(StartDecayingPair());
  RunMixedWorkload(0);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  CrossDecayOn(0);
  ExpectEquivalentAtOneSequence(0, 1);
}

// After a promotion the new primary decays and the old primary, now its replica,
// follows that decay through the replicated record alone.
TEST_F(ReplicationE2ETest, NodesStayEquivalentAcrossDecayAfterPromotion) {
  ASSERT_TRUE(StartDecayingPair());
  RunMixedWorkload(0);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  StopNode(0);
  ASSERT_TRUE(WaitUntil([&] { return StatusField(1, "replication_link_state") != "streaming"; },
                        kReplicationWaitDeadline, "node1 to notice the primary is gone"));
  const std::string promoted = Promote(1);
  ASSERT_TRUE(StartsWith(promoted, "OK REPLICATION_PROMOTED replication_history_id=")) << promoted;
  ASSERT_TRUE(StartNode(0, NodeStart::kStandby));
  ASSERT_TRUE(StartsWith(Follow(0, 1), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(0, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(0, 1));

  CrossDecayOn(1);
  ExpectEquivalentAtOneSequence(1, 0);
}

TEST_F(ReplicationE2ETest, NormalizedScoresMatchOnTheReplica) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  // s co-occurs with hub in c1 to c3 and with niche in c1 and c2; hub alone fills c4 to c8.
  for (const char* event :
       {"EVENT c1 ADD s 1 timestamp=1000", "EVENT c1 ADD hub 1 timestamp=1001", "EVENT c1 ADD niche 1 timestamp=1002",
        "EVENT c2 ADD s 1 timestamp=1003", "EVENT c2 ADD hub 1 timestamp=1004", "EVENT c2 ADD niche 1 timestamp=1005",
        "EVENT c3 ADD s 1 timestamp=1006", "EVENT c3 ADD hub 1 timestamp=1007", "EVENT c4 ADD hub 1 timestamp=1008",
        "EVENT c5 ADD hub 1 timestamp=1009", "EVENT c6 ADD hub 1 timestamp=1010", "EVENT c7 ADD hub 1 timestamp=1011",
        "EVENT c8 ADD hub 1 timestamp=1012"}) {
    ASSERT_EQ(Send(0, event), "OK EVENT\r\n") << event;
  }
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  const std::string request = "SIM s 10 mode=events events_norm=popularity";
  // niche 2 / sqrt(3 * 2) leads hub 3 / sqrt(3 * 8), the reverse of the raw order.
  const std::string primary_reply = Send(0, request);
  ASSERT_EQ(primary_reply, "OK RESULTS 2\r\nniche 0.8165\r\nhub 0.6124\r\nEND\r\n");

  std::map<std::string, float> primary_scores;
  for (const auto& [id, score] : ParseSimResults(primary_reply)) {
    primary_scores[id] = score;
  }
  std::map<std::string, float> replica_scores;
  for (const auto& [id, score] : ParseSimResults(Send(1, request))) {
    replica_scores[id] = score;
  }
  ASSERT_EQ(replica_scores.size(), primary_scores.size());
  for (const auto& [id, score] : primary_scores) {
    const auto it = replica_scores.find(id);
    ASSERT_NE(it, replica_scores.end()) << id << " is missing on the replica";
    const auto units = [](float value) { return std::lround(static_cast<double>(value) * kDisplayUnitsPerScore); };
    EXPECT_LE(std::abs(units(it->second) - units(score)), 1L) << id;
  }
}

}  // namespace
}  // namespace nvecd::test
