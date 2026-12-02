/**
 * @file write_admission_e2e_test.cpp
 * @brief Which commands a node admits for each role, sync state and memory state
 *
 * Parameter model (pairwise, all 2-way combinations covered in 12 rows):
 *   role           : primary | replica | standby
 *   sync           : synced | syncing | stale
 *   memory_limited : no | yes
 *   command        : write | read | admin
 * Constraints:
 *   IF role = primary THEN sync = synced    (a primary has no source to lag behind)
 *   IF role = standby THEN sync = stale     (a standby has data and no source)
 *
 * States: syncing = a replica that has never synced, holding its load session;
 * stale = a synced replica whose primary has stopped; standby = a former
 * primary started with the standby option; memory_limited = SET
 * memory.limit_mb 1, observed through INFO memory_limited.
 * Commands: write = VECSET, read = SIM, admin = INFO.
 *
 * Expected outcome, in gate order:
 *   1. The loading gate answers first for writes and reads on a node that is
 *      loading, so a syncing replica returns LOADING for both.
 *   2. A replica or standby refuses a write with READONLY Replica and closes
 *      the connection, whether or not memory is limited.
 *   3. A memory-limited primary refuses a growing write with NOMEMORY.
 *   4. Reads and INFO are admitted otherwise.
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "replication_fixture.h"

namespace nvecd::test {
namespace {

enum class Role : uint8_t { kPrimary, kReplica, kStandby };
enum class Sync : uint8_t { kSynced, kSyncing, kStale };
enum class Command : uint8_t { kWrite, kRead, kAdmin };
enum class Outcome : uint8_t { kAdmitted, kLoading, kReplicaRefusal, kNoMemory };

struct AdmissionCase {
  Role role;
  Sync sync;
  bool memory_limited;
  Command command;
  Outcome expected;
};

const char* RoleName(Role role) {
  switch (role) {
    case Role::kPrimary:
      return "Primary";
    case Role::kReplica:
      return "Replica";
    case Role::kStandby:
      return "Standby";
  }
  return "?";
}

const char* SyncName(Sync sync) {
  switch (sync) {
    case Sync::kSynced:
      return "Synced";
    case Sync::kSyncing:
      return "Syncing";
    case Sync::kStale:
      return "Stale";
  }
  return "?";
}

const char* CommandName(Command command) {
  switch (command) {
    case Command::kWrite:
      return "Write";
    case Command::kRead:
      return "Read";
    case Command::kAdmin:
      return "Admin";
  }
  return "?";
}

// Generated pairwise rows; the expected column follows the gate order in the file comment.
const AdmissionCase kCases[] = {
    {Role::kReplica, Sync::kSyncing, true, Command::kAdmin, Outcome::kAdmitted},
    {Role::kPrimary, Sync::kSynced, false, Command::kAdmin, Outcome::kAdmitted},
    {Role::kReplica, Sync::kStale, false, Command::kWrite, Outcome::kReplicaRefusal},
    {Role::kPrimary, Sync::kSynced, true, Command::kWrite, Outcome::kNoMemory},
    {Role::kStandby, Sync::kStale, true, Command::kRead, Outcome::kAdmitted},
    {Role::kStandby, Sync::kStale, true, Command::kAdmin, Outcome::kAdmitted},
    {Role::kReplica, Sync::kSyncing, false, Command::kRead, Outcome::kLoading},
    {Role::kPrimary, Sync::kSynced, true, Command::kRead, Outcome::kAdmitted},
    {Role::kReplica, Sync::kSyncing, false, Command::kWrite, Outcome::kLoading},
    {Role::kStandby, Sync::kStale, false, Command::kAdmin, Outcome::kAdmitted},
    {Role::kReplica, Sync::kSynced, false, Command::kWrite, Outcome::kReplicaRefusal},
    {Role::kStandby, Sync::kStale, true, Command::kWrite, Outcome::kReplicaRefusal},
};

constexpr const char* kSeedVector = "VECSET seed 1.0 0.0 0.0";
constexpr const char* kWriteCommand = "VECSET probe 0.0 1.0 0.0";
constexpr const char* kReadCommand = "SIM seed 5 mode=vectors";
constexpr const char* kAdminCommand = "INFO";

class WriteAdmissionE2ETest : public ReplicationFixture, public ::testing::WithParamInterface<AdmissionCase> {
 protected:
  /// Bring a node into the case's role and sync state; returns its index.
  size_t PrepareTarget(const AdmissionCase& c) {
    switch (c.role) {
      case Role::kPrimary: {
        const size_t primary = AddNode(NodeRole::kPrimary);
        EXPECT_TRUE(StartNode(primary));
        EXPECT_EQ(Send(primary, kSeedVector), "OK VECSET\r\n");
        return primary;
      }
      case Role::kStandby: {
        const size_t node = AddNode(NodeRole::kPrimary);
        EXPECT_TRUE(StartNode(node));
        EXPECT_EQ(Send(node, kSeedVector), "OK VECSET\r\n");
        EXPECT_TRUE(RestartNode(node, NodeStart::kStandby));
        return node;
      }
      case Role::kReplica:
        break;
    }
    if (c.sync == Sync::kSyncing) {
      // Never synced and no source: the replica holds its load session.
      const size_t replica = AddNode(NodeRole::kReplica);
      EXPECT_TRUE(StartNode(replica));
      return replica;
    }
    EXPECT_TRUE(StartPrimaryAndReplica());
    EXPECT_EQ(Send(0, kSeedVector), "OK VECSET\r\n");
    EXPECT_TRUE(WaitForCaughtUp(1, 0));
    if (c.sync == Sync::kStale) {
      StopNode(0);
      EXPECT_TRUE(WaitUntil([&] { return StatusField(1, "replication_link_state") != "streaming"; },
                            kReplicationWaitDeadline, "node1 link to leave streaming"));
    }
    return 1;
  }

  ::testing::AssertionResult LimitMemory(size_t index) {
    const std::string reply = Send(index, "SET memory.limit_mb 1");
    if (reply != "OK SET\r\n") {
      return ::testing::AssertionFailure() << "SET memory.limit_mb 1: " << reply;
    }
    return WaitUntil([&] { return InfoField(index, "memory_limited") == "1"; }, kReplicationWaitDeadline,
                     Node(index).name + " INFO memory_limited == 1");
  }
};

TEST_P(WriteAdmissionE2ETest, CommandIsAdmittedOrRefusedPerRoleSyncAndMemoryState) {
  const AdmissionCase& c = GetParam();
  const size_t target = PrepareTarget(c);
  ASSERT_FALSE(HasFailure());
  if (c.memory_limited) {
    ASSERT_TRUE(LimitMemory(target));
  }

  const char* command = c.command == Command::kWrite  ? kWriteCommand
                        : c.command == Command::kRead ? kReadCommand
                                                      : kAdminCommand;
  auto client = Connect(target);
  client->SetReceiveTimeout(kCommandReceiveDeadline);
  const std::string reply = client->SendCommand(command);

  switch (c.expected) {
    case Outcome::kAdmitted:
      if (c.command == Command::kAdmin) {
        EXPECT_EQ(reply.rfind("OK INFO", 0), 0U) << reply;
      } else if (c.command == Command::kRead) {
        EXPECT_EQ(reply.rfind("OK RESULTS", 0), 0U) << reply;
      } else {
        EXPECT_EQ(reply, "OK VECSET\r\n");
      }
      break;
    case Outcome::kLoading:
      EXPECT_EQ(reply, "ERROR LOADING Snapshot load in progress\r\n");
      break;
    case Outcome::kReplicaRefusal:
      EXPECT_EQ(reply, "ERROR READONLY Replica; writes go to the primary\r\n");
      // The refusal closes the connection.
      EXPECT_EQ(client->SendCommand("INFO"), "");
      break;
    case Outcome::kNoMemory:
      EXPECT_EQ(reply, "ERROR NOMEMORY Memory limit reached; delete data or raise memory.limit_mb\r\n");
      break;
  }
}

INSTANTIATE_TEST_SUITE_P(PairwiseStates, WriteAdmissionE2ETest, ::testing::ValuesIn(kCases),
                         [](const ::testing::TestParamInfo<AdmissionCase>& info) {
                           const AdmissionCase& c = info.param;
                           return std::to_string(info.index) + "_" + RoleName(c.role) + SyncName(c.sync) +
                                  (c.memory_limited ? "MemoryLimited" : "") + CommandName(c.command);
                         });

}  // namespace
}  // namespace nvecd::test
