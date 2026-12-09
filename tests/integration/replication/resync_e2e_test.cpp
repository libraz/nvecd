/**
 * @file resync_e2e_test.cpp
 * @brief How a reconnecting or returning node resynchronises with its primary
 *
 * A replica back inside the primary's retained WAL resumes the stream; one
 * whose position fell out of it reloads a full copy, and replication_full_syncs
 * tells the two apart. A full sync cut mid-transfer leaves the replica
 * unreadable until the next one completes; one cut right after the snapshot
 * serves the snapshot image alone until the records arrive. A replica the
 * primary cannot serve is refused with a reason and keeps its role. After the
 * primary is lost the replica is promoted, and the old primary, started as a
 * standby, follows the new one; a tail it wrote that the new primary never saw
 * is refused unless the FOLLOW discards it.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "replication_fixture.h"
#include "switching_proxy.h"

namespace nvecd::test {
namespace {

constexpr const char* kLoadingRefusal = "ERROR LOADING Snapshot load in progress\r\n";
/// Vectors wide enough that a few hundred of them make a snapshot several times the cut offset.
constexpr int kWideDimension = 128;
constexpr int kWideVectorCount = 400;
/// Inside the snapshot transfer: the FULLSYNC frame is far smaller, the snapshot far larger.
constexpr uint64_t kCutInsideSnapshotBytes = 64 * 1024;
/// Heartbeats every timeout/4 = 150 s, so none lands inside a measured byte range.
constexpr uint32_t kQuietLinkTimeoutMs = 600000;

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

class ResyncE2ETest : public ReplicationFixture {
 protected:
  void TearDown() override {
    proxy_.Stop();
    ReplicationFixture::TearDown();
  }

  /// @p count VECSETs named @p prefix<n> on @p index.
  void WriteVectors(size_t index, const std::string& prefix, int count) {
    for (int n = 0; n < count; ++n) {
      ASSERT_EQ(Send(index, "VECSET " + prefix + std::to_string(n) + " " + std::to_string(n % 7 + 1) + ".0 0.5 1.0"),
                "OK VECSET\r\n")
          << prefix << n;
    }
  }

  /// @p count VECSETs of kWideDimension components named @p prefix<n> on @p index.
  void WriteWideVectors(size_t index, const std::string& prefix, int count) {
    for (int n = 0; n < count; ++n) {
      std::string command = "VECSET " + prefix + std::to_string(n);
      for (int component = 0; component < kWideDimension; ++component) {
        command += " " + std::to_string((n + component) % 11 + 1) + ".0";
      }
      ASSERT_EQ(Send(index, command), "OK VECSET\r\n") << prefix << n;
    }
  }

  /// Events with explicit timestamps from @p first_timestamp so recency order is the same on every node.
  void WriteEvents(size_t index, const std::string& context, int count, int first_timestamp) {
    for (int n = 0; n < count; ++n) {
      ASSERT_EQ(Send(index, "EVENT " + context + " ADD item" + std::to_string(n) + " " + std::to_string(n % 100 + 1) +
                                " timestamp=" + std::to_string(first_timestamp + n)),
                "OK EVENT\r\n");
    }
  }

  /// Start the two laid-out nodes 0 (primary) and 1 (replica) and link them.
  ::testing::AssertionResult StartLaidOutPair() {
    if (auto ok = StartNode(0); !ok) {
      return ok;
    }
    if (auto ok = StartNode(1); !ok) {
      return ok;
    }
    const std::string reply = Follow(1, 0);
    if (!StartsWith(reply, "OK REPLICATION_FOLLOWING")) {
      return ::testing::AssertionFailure() << "REPLICATION FOLLOW failed: " << reply;
    }
    return WaitForLinkState(1, "streaming");
  }

  /// Promote node 1 after node 0 is gone, leaving node 0 stopped with whatever it wrote last.
  void LosePrimaryAndPromoteReplica() {
    StopNode(0);
    ASSERT_TRUE(WaitUntil([&] { return StatusField(1, "replication_link_state") != "streaming"; },
                          kReplicationWaitDeadline, "node1 to notice the primary is gone"));
    const std::string promoted = Promote(1);
    ASSERT_TRUE(StartsWith(promoted, "OK REPLICATION_PROMOTED replication_history_id=")) << promoted;
    EXPECT_EQ(StatusField(1, "role"), "primary");
    WriteVectors(1, "after_promote", 5);
  }

  // ---- Full sync through the proxy ------------------------------------------

  /// Node 0 as a wide primary holding kWideVectorCount vectors, with proxy_ in front of its replication listener.
  void StartWidePrimaryBehindProxy() {
    const size_t primary = AddNode(NodeRole::kPrimary, kWideDimension);
    Node(primary).config.replication.timeout_ms = kQuietLinkTimeoutMs;
    ASSERT_TRUE(StartNode(primary));
    WriteWideVectors(primary, "base", kWideVectorCount);
    ASSERT_TRUE(proxy_.Start());
    proxy_.SetUpstream(kLoopback, Node(primary).replication_port);
  }

  /// A fresh, empty wide replica, started and not yet following.
  size_t StartWideReplica() {
    const size_t replica = AddNode(NodeRole::kReplica, kWideDimension);
    Node(replica).config.replication.timeout_ms = kQuietLinkTimeoutMs;
    EXPECT_TRUE(StartNode(replica));
    return replica;
  }

  std::string FollowThroughProxy(size_t replica) {
    return Send(replica, "REPLICATION FOLLOW " + std::string(kLoopback) + " " + std::to_string(proxy_.port()));
  }

  ::testing::AssertionResult WaitForCut() {
    return WaitUntil([&] { return proxy_.DropTripped(); }, kReplicationWaitDeadline, "the proxy cut to trip");
  }

  /// The replica holds its load session: reads are refused and it is not ready.
  void ExpectUnreadable(size_t replica) {
    EXPECT_EQ(Send(replica, "SIM base0 5 mode=vectors"), kLoadingRefusal);
    EXPECT_EQ(Send(replica, "CTXGET ctx"), kLoadingRefusal);
    const HttpReply ready = HttpGet(replica, "/health/ready");
    EXPECT_EQ(ready.status, 503) << ready.body;
    EXPECT_NE(StatusField(replica, "replication_link_state"), "streaming");
  }

  /// Poll reads until the link streams; every reply is LOADING or a result over the complete dataset.
  void ExpectNoPartialReadsUntilStreaming(size_t replica) {
    const std::string last = "base" + std::to_string(kWideVectorCount - 1);
    std::vector<std::string> partial;
    ASSERT_TRUE(WaitUntil(
        [&] {
          bool all_ok = true;
          for (const std::string& id : {std::string("base0"), last}) {
            const std::string reply = Send(replica, "SIM " + id + " 5 mode=vectors");
            if (reply != kLoadingRefusal && !StartsWith(reply, "OK RESULTS")) {
              partial.push_back(id + ": " + reply);
            }
            all_ok = all_ok && StartsWith(reply, "OK RESULTS");
          }
          return all_ok && StatusField(replica, "replication_link_state") == "streaming";
        },
        kReplicationWaitDeadline, "the replica to stream and serve the complete dataset"));
    EXPECT_TRUE(partial.empty()) << partial.size() << " reads served an incomplete dataset, first: " << partial.front();
  }

  SwitchingProxy proxy_;
};

TEST_F(ResyncE2ETest, ReplicaReconnectingInsideRetainedWalResumesWithoutAFullSync) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteEvents(0, "ctx", 20, 1000);
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  const auto primary_full_syncs = StatusNumber(0, "replication_full_syncs");
  ASSERT_TRUE(primary_full_syncs.has_value());

  StopNode(1);
  WriteVectors(0, "while_down", 20);
  WriteEvents(0, "ctx", 20, 2000);

  ASSERT_TRUE(StartNode(1));
  ASSERT_TRUE(WaitForLinkState(1, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  // The counter is per process: the restarted replica has received none since it started.
  EXPECT_EQ(StatusNumber(0, "replication_full_syncs"), primary_full_syncs);
  EXPECT_EQ(StatusNumber(1, "replication_full_syncs"), 0U);
  EXPECT_TRUE(NodesEquivalent(0, 1));
}

TEST_F(ResyncE2ETest, ReplicaReconnectingPastRetainedWalReloadsFullCopyAndConverges) {
  AddNode(NodeRole::kPrimary);
  AddNode(NodeRole::kReplica);
  // Small segments so the checkpoint below deletes the one holding the replica's position; nothing is retained.
  Node(0).config.wal.max_file_size_bytes = 4096;
  Node(0).config.replication.wal_retain_mb = 0;
  ASSERT_TRUE(StartLaidOutPair());
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  const auto primary_full_syncs = StatusNumber(0, "replication_full_syncs");
  ASSERT_TRUE(primary_full_syncs.has_value());

  StopNode(1);
  WriteVectors(0, "while_down", 300);
  ASSERT_EQ(Send(0, "DUMP SAVE checkpoint.nvec").rfind("OK DUMP_SAVED", 0), 0U);
  WriteVectors(0, "after_checkpoint", 20);

  ASSERT_TRUE(StartNode(1));
  ASSERT_TRUE(WaitForLinkState(1, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  EXPECT_EQ(StatusNumber(0, "replication_full_syncs"), *primary_full_syncs + 1);
  EXPECT_EQ(StatusNumber(1, "replication_full_syncs"), 1U);
  EXPECT_TRUE(NodesEquivalent(0, 1));
}

TEST_F(ResyncE2ETest, FullSyncCutDuringSnapshotTransferKeepsReplicaUnreadableUntilTheNextFullSync) {
  StartWidePrimaryBehindProxy();
  ASSERT_FALSE(HasFatalFailure());
  const size_t replica = StartWideReplica();
  ASSERT_FALSE(HasFailure());

  proxy_.DropAfterUpstreamBytes(kCutInsideSnapshotBytes);
  ASSERT_TRUE(StartsWith(FollowThroughProxy(replica), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForCut());
  ExpectUnreadable(replica);

  // The proxy stays partitioned across the restart, so nothing completes behind the assertions.
  ASSERT_TRUE(RestartNode(replica));
  ExpectUnreadable(replica);

  proxy_.SetUpstream(kLoopback, Node(0).replication_port);
  ExpectNoPartialReadsUntilStreaming(replica);
  ASSERT_TRUE(WaitForCaughtUp(replica, 0));
  const HttpReply ready = HttpGet(replica, "/health/ready");
  EXPECT_EQ(ready.status, 200) << ready.body;
  EXPECT_EQ(StatusNumber(replica, "replication_full_syncs"), 1U);
  EXPECT_TRUE(NodesEquivalent(0, replica));
}

TEST_F(ResyncE2ETest, FullSyncCutAfterSnapshotEndServesOnlyTheSnapshotImageUntilRecordsArrive) {
  StartWidePrimaryBehindProxy();
  ASSERT_FALSE(HasFatalFailure());
  // The recovery base a full sync sends; records written after it follow SNAPSHOT_END.
  ASSERT_EQ(Send(0, "DUMP SAVE base.nvec").rfind("OK DUMP_SAVED", 0), 0U);

  // Calibration: with no record after the base, a session's bytes at streaming end exactly at SNAPSHOT_END.
  const size_t calibration = StartWideReplica();
  ASSERT_FALSE(HasFailure());
  ASSERT_TRUE(StartsWith(FollowThroughProxy(calibration), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(calibration, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(calibration, 0));
  const auto calibrated = proxy_.UpstreamBytesPerConnection();
  ASSERT_FALSE(calibrated.empty());
  const uint64_t snapshot_end = *std::max_element(calibrated.begin(), calibrated.end());
  ASSERT_GT(snapshot_end, kCutInsideSnapshotBytes);
  StopNode(calibration);

  WriteWideVectors(0, "post", 5);
  const size_t replica = StartWideReplica();
  ASSERT_FALSE(HasFailure());
  proxy_.DropAfterUpstreamBytes(snapshot_end);
  ASSERT_TRUE(StartsWith(FollowThroughProxy(replica), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForCut());
  ASSERT_TRUE(WaitUntil([&] { return HttpGet(replica, "/health/ready").status == 200; }, kReplicationWaitDeadline,
                        "the replica to install the snapshot it received whole"));

  // Partitioned across the restart: the replica serves the snapshot image and none of the records after it.
  ASSERT_TRUE(RestartNode(replica));
  EXPECT_EQ(HttpGet(replica, "/health/ready").status, 200);
  EXPECT_TRUE(StartsWith(Send(replica, "SIM base0 5 mode=vectors"), "OK RESULTS"));
  EXPECT_TRUE(
      StartsWith(Send(replica, "SIM base" + std::to_string(kWideVectorCount - 1) + " 5 mode=vectors"), "OK RESULTS"));
  EXPECT_EQ(Send(replica, "SIM post0 5 mode=vectors"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(StatusNumber(replica, "replication_full_syncs"), 0U);

  proxy_.SetUpstream(kLoopback, Node(0).replication_port);
  ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(replica, 0));
  EXPECT_TRUE(StartsWith(Send(replica, "SIM post4 5 mode=vectors"), "OK RESULTS"));
  // The records resumed the installed image; no second full sync was needed.
  EXPECT_EQ(StatusNumber(replica, "replication_full_syncs"), 0U);
  EXPECT_TRUE(NodesEquivalent(0, replica));
}

// A state file that cannot be read leaves the standby with no history and a sync pending.
TEST_F(ResyncE2ETest, ReplicaStartedWithSyncPendingRefusesReadsUntilSynced) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  StopNode(1);
  {
    std::ofstream corrupt(Node(1).wal_dir / "replication.state", std::ios::binary | std::ios::trunc);
    corrupt << "not a replication state file";
  }
  ASSERT_TRUE(StartNode(1, NodeStart::kStandby));
  EXPECT_EQ(StatusField(1, "role"), "replica");
  EXPECT_EQ(Send(1, "SIM before0 5 mode=vectors"), kLoadingRefusal);
  const HttpReply not_ready = HttpGet(1, "/health/ready");
  EXPECT_EQ(not_ready.status, 503) << not_ready.body;

  ASSERT_TRUE(StartsWith(Follow(1, 0), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(1, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  const HttpReply ready = HttpGet(1, "/health/ready");
  EXPECT_EQ(ready.status, 200) << ready.body;
  EXPECT_EQ(StatusNumber(1, "replication_full_syncs"), 1U);
  EXPECT_TRUE(NodesEquivalent(0, 1));
}

TEST_F(ResyncE2ETest, ReplicaIsRefusedAfterDumpLoadOnPrimaryAndFollowsAgainWithAFullSync) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteVectors(0, "saved", 10);
  ASSERT_EQ(Send(0, "DUMP SAVE loaded.nvec").rfind("OK DUMP_SAVED", 0), 0U);
  WriteVectors(0, "dropped", 10);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  const auto primary_full_syncs = StatusNumber(0, "replication_full_syncs");
  const auto replica_full_syncs = StatusNumber(1, "replication_full_syncs");
  ASSERT_TRUE(primary_full_syncs.has_value());
  ASSERT_TRUE(replica_full_syncs.has_value());

  // DUMP LOAD starts a new history; the replica's history is no longer in the primary's lineage.
  ASSERT_EQ(Send(0, "DUMP LOAD loaded.nvec").rfind("OK DUMP_LOADED", 0), 0U);
  ASSERT_TRUE(WaitForLinkState(1, "refused_unknown_history"));
  EXPECT_EQ(StatusField(1, "role"), "replica");
  EXPECT_EQ(Follow(1, 0), "ERROR CONFLICT follow refused: unknown_history\r\n");

  ASSERT_TRUE(StartsWith(Follow(1, 0, /*discard=*/true), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(1, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  EXPECT_EQ(StatusNumber(0, "replication_full_syncs"), *primary_full_syncs + 1);
  EXPECT_EQ(StatusNumber(1, "replication_full_syncs"), *replica_full_syncs + 1);

  auto content = Capture(1);
  ASSERT_TRUE(content) << content.error().message();
  EXPECT_EQ(content->vectors.count("saved0"), 1U);
  EXPECT_EQ(content->vectors.count("dropped0"), 0U);
  EXPECT_TRUE(NodesEquivalent(0, 1));
}

// The follower holds a vector of its own dimension, so it starts as a primary
// that accepts the write and then asks to follow.
TEST_F(ResyncE2ETest, FollowWithDifferentVectorDimensionIsRefusedAndRoleIsKept) {
  const size_t primary = AddNode(NodeRole::kPrimary, 3);
  const size_t follower = AddNode(NodeRole::kPrimary, 4);
  ASSERT_TRUE(StartNode(primary));
  ASSERT_TRUE(StartNode(follower));
  WriteVectors(primary, "item", 3);
  ASSERT_EQ(Send(follower, "VECSET own0 1.0 0.5 1.0 2.0"), "OK VECSET\r\n");

  EXPECT_EQ(Follow(follower, primary), "ERROR CONFLICT follow refused: dimension\r\n");
  EXPECT_EQ(StatusField(follower, "role"), "primary");
  EXPECT_EQ(StatusField(primary, "replication_replicas"), "0");
}

// An empty replica holds no vectors, so its configured dimension is not compared.
TEST_F(ResyncE2ETest, EmptyReplicaWithDifferentConfiguredDimensionIsAcceptedAndConverges) {
  const size_t primary = AddNode(NodeRole::kPrimary, 3);
  const size_t replica = AddNode(NodeRole::kReplica, 4);
  ASSERT_TRUE(StartNode(primary));
  ASSERT_TRUE(StartNode(replica));
  WriteVectors(primary, "item", 3);

  ASSERT_TRUE(StartsWith(Follow(replica, primary), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(replica, primary));
  EXPECT_TRUE(NodesEquivalent(primary, replica));
}

TEST_F(ResyncE2ETest, FollowWithWrongPasswordIsRefusedAndRoleIsKept) {
  const size_t primary = AddNode(NodeRole::kPrimary);
  const size_t replica = AddNode(NodeRole::kReplica);
  Node(primary).config.replication.password = "primary-secret";
  Node(replica).config.replication.password = "other-secret";
  ASSERT_TRUE(StartNode(primary));
  ASSERT_TRUE(StartNode(replica));

  EXPECT_EQ(Follow(replica, primary), "ERROR CONFLICT follow refused: auth\r\n");
  EXPECT_EQ(StatusField(replica, "role"), "replica");
}

// A differing fingerprinted events.* setting changes how replicated records are
// interpreted but does not stop the stream: both ends report it and the link
// streams. negative_weight is inert here because negative_signals is off.
TEST_F(ResyncE2ETest, EventsConfigMismatchIsReportedOnBothNodesWithoutRefusingTheLink) {
  const size_t primary = AddNode(NodeRole::kPrimary);
  const size_t replica = AddNode(NodeRole::kReplica);
  Node(replica).config.events.negative_weight = 0.25;
  ASSERT_TRUE(StartNode(primary));
  ASSERT_TRUE(StartNode(replica));

  ASSERT_TRUE(StartsWith(Follow(replica, primary), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(replica, "streaming"));
  EXPECT_TRUE(WaitForStatusField(replica, "replication_config_mismatch", "1"));
  EXPECT_TRUE(WaitForStatusField(primary, "replication_config_mismatch", "1"));
}

TEST_F(ResyncE2ETest, ReplicaIsPromotedAfterPrimaryLossAndAcceptsWrites) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  LosePrimaryAndPromoteReplica();
  EXPECT_EQ(Send(1, "SIM before0 5 mode=vectors").rfind("OK RESULTS", 0), 0U);
  EXPECT_EQ(Promote(1), "ERROR CONFLICT already primary\r\n");
}

TEST_F(ResyncE2ETest, OldPrimaryStartedAsStandbyFollowsNewPrimaryAndConverges) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));
  LosePrimaryAndPromoteReplica();

  ASSERT_TRUE(StartNode(0, NodeStart::kStandby));
  EXPECT_EQ(StatusField(0, "role"), "replica");
  EXPECT_EQ(Send(0, "VECSET standby_write 1.0 0.0 0.0"), "ERROR READONLY Replica; writes go to the primary\r\n");

  ASSERT_TRUE(StartsWith(Follow(0, 1), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(0, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(0, 1));
  EXPECT_TRUE(NodesEquivalent(1, 0));
}

TEST_F(ResyncE2ETest, OldPrimaryWithDivergedTailIsRefusedUnlessFollowDiscardsIt) {
  ASSERT_TRUE(StartPrimaryAndReplica());
  WriteVectors(0, "before", 20);
  ASSERT_TRUE(WaitForCaughtUp(1, 0));

  // A tail only the old primary holds: written while its replica was down.
  StopNode(1);
  WriteVectors(0, "lost_tail", 5);
  StopNode(0);
  ASSERT_TRUE(StartNode(1));
  const std::string promoted = Promote(1);
  ASSERT_TRUE(StartsWith(promoted, "OK REPLICATION_PROMOTED replication_history_id=")) << promoted;
  WriteVectors(1, "after_promote", 5);

  ASSERT_TRUE(StartNode(0, NodeStart::kStandby));
  EXPECT_EQ(Follow(0, 1), "ERROR CONFLICT follow refused: diverged\r\n");
  EXPECT_EQ(StatusField(0, "role"), "replica");

  ASSERT_TRUE(StartsWith(Follow(0, 1, /*discard=*/true), "OK REPLICATION_FOLLOWING"));
  ASSERT_TRUE(WaitForLinkState(0, "streaming"));
  ASSERT_TRUE(WaitForCaughtUp(0, 1));

  auto content = Capture(0);
  ASSERT_TRUE(content) << content.error().message();
  EXPECT_EQ(content->vectors.count("lost_tail0"), 0U);
  EXPECT_EQ(content->vectors.count("after_promote0"), 1U);
  EXPECT_TRUE(NodesEquivalent(1, 0));
}

}  // namespace
}  // namespace nvecd::test
