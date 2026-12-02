/**
 * @file write_admission_test.cpp
 * @brief Exhaustive tests of the write admission table
 */

#include "server/write_admission.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace {

using namespace nvecd;
using namespace nvecd::server;

constexpr std::array<CommandClass, 5> kAllClasses = {CommandClass::kGrowthWrite, CommandClass::kDeleteWrite,
                                                     CommandClass::kRead, CommandClass::kDumpLoad,
                                                     CommandClass::kDumpSave};
constexpr std::array<CommandClass, 2> kWriteClasses = {CommandClass::kGrowthWrite, CommandClass::kDeleteWrite};

const char* ClassName(CommandClass command) {
  switch (command) {
    case CommandClass::kGrowthWrite:
      return "growth write";
    case CommandClass::kDeleteWrite:
      return "delete write";
    case CommandClass::kRead:
      return "read";
    case CommandClass::kDumpLoad:
      return "DUMP LOAD";
    case CommandClass::kDumpSave:
      return "DUMP SAVE";
  }
  return "?";
}

const char* OriginName(WriteOrigin origin) {
  switch (origin) {
    case WriteOrigin::kClient:
      return "client";
    case WriteOrigin::kReplicated:
      return "replicated";
    case WriteOrigin::kStartupReplay:
      return "startup replay";
  }
  return "?";
}

/// Every combination of the five admission flags.
std::vector<WriteAdmissionState> AllStates() {
  std::vector<WriteAdmissionState> states;
  for (unsigned bits = 0; bits < 32; ++bits) {
    WriteAdmissionState state;
    state.durability_failed = (bits & 1U) != 0;
    state.lock_snapshot = (bits & 2U) != 0;
    state.replica = (bits & 4U) != 0;
    state.role_change = (bits & 8U) != 0;
    state.memory_limited = (bits & 16U) != 0;
    states.push_back(state);
  }
  return states;
}

std::string Describe(CommandClass command, WriteOrigin origin, const WriteAdmissionState& state) {
  return std::string(OriginName(origin)) + " " + ClassName(command) +
         " durability_failed=" + std::to_string(state.durability_failed) +
         " lock_snapshot=" + std::to_string(state.lock_snapshot) + " replica=" + std::to_string(state.replica) +
         " role_change=" + std::to_string(state.role_change) +
         " memory_limited=" + std::to_string(state.memory_limited);
}

/// One row of the acceptance table: when it matches, and what it decides.
struct Row {
  std::function<bool(CommandClass, WriteOrigin, const WriteAdmissionState&)> matches;
  WriteAdmission outcome;
};

WriteAdmission Admit() {
  return WriteAdmission{};
}

WriteAdmission Refuse(const char* message, int http_status, bool retry_after, bool close_connection) {
  WriteAdmission refusal;
  refusal.admitted = false;
  refusal.message = message;
  refusal.http_status = http_status;
  refusal.retry_after = retry_after;
  refusal.close_connection = close_connection;
  return refusal;
}

WriteAdmission StopLink() {
  WriteAdmission refusal;
  refusal.admitted = false;
  refusal.stop_link = true;
  return refusal;
}

bool IsStoreWrite(CommandClass command) {
  return command == CommandClass::kGrowthWrite || command == CommandClass::kDeleteWrite;
}

/// The acceptance table, top to bottom; the first matching row decides.
const std::vector<Row>& Table() {
  using S = WriteAdmissionState;
  static const std::vector<Row> rows = {
      {[](CommandClass, WriteOrigin o, const S&) { return o == WriteOrigin::kStartupReplay; }, Admit()},
      {[](CommandClass, WriteOrigin o, const S& s) { return o == WriteOrigin::kReplicated && !s.replica; }, StopLink()},
      {[](CommandClass, WriteOrigin o, const S& s) { return o == WriteOrigin::kReplicated && s.durability_failed; },
       StopLink()},
      {[](CommandClass, WriteOrigin o, const S&) { return o == WriteOrigin::kReplicated; }, Admit()},
      {[](CommandClass c, WriteOrigin, const S&) { return c == CommandClass::kRead; }, Admit()},
      {[](CommandClass c, WriteOrigin, const S& s) {
         return s.durability_failed && (IsStoreWrite(c) || c == CommandClass::kDumpLoad);
       },
       Refuse("READONLY Persistence failure; writes are refused until restart", 503, false, false)},
      {[](CommandClass, WriteOrigin, const S& s) { return s.role_change; },
       Refuse("READONLY Role change in progress", 503, true, false)},
      {[](CommandClass c, WriteOrigin, const S& s) { return s.replica && IsStoreWrite(c); },
       Refuse("READONLY Replica; writes go to the primary", 503, true, true)},
      {[](CommandClass c, WriteOrigin, const S& s) { return s.replica && c == CommandClass::kDumpLoad; },
       Refuse("DUMP LOAD is not allowed on a replica", 409, false, false)},
      {[](CommandClass c, WriteOrigin, const S& s) { return s.lock_snapshot && IsStoreWrite(c); },
       Refuse("READONLY Snapshot in progress", 503, false, false)},
      {[](CommandClass c, WriteOrigin, const S& s) { return s.memory_limited && c == CommandClass::kGrowthWrite; },
       Refuse("NOMEMORY Memory limit reached; delete data or raise memory.limit_mb", 507, false, false)},
      {[](CommandClass, WriteOrigin, const S&) { return true; }, Admit()},
  };
  return rows;
}

WriteAdmission Expected(CommandClass command, WriteOrigin origin, const WriteAdmissionState& state) {
  for (const auto& row : Table()) {
    if (row.matches(command, origin, state)) {
      return row.outcome;
    }
  }
  ADD_FAILURE() << "no row matched";
  return Admit();
}

void ExpectSame(const WriteAdmission& actual, const WriteAdmission& expected) {
  EXPECT_EQ(actual.admitted, expected.admitted);
  EXPECT_EQ(actual.message, expected.message);
  EXPECT_EQ(actual.http_status, expected.http_status);
  EXPECT_EQ(actual.retry_after, expected.retry_after);
  EXPECT_EQ(actual.close_connection, expected.close_connection);
  EXPECT_EQ(actual.stop_link, expected.stop_link);
}

TEST(WriteAdmissionTest, ClientCommandsFollowTheTableInEveryState) {
  for (const auto command : kAllClasses) {
    for (const auto& state : AllStates()) {
      SCOPED_TRACE(Describe(command, WriteOrigin::kClient, state));
      ExpectSame(EvaluateWriteAdmission(command, WriteOrigin::kClient, state),
                 Expected(command, WriteOrigin::kClient, state));
    }
  }
}

TEST(WriteAdmissionTest, ReplicatedAndReplayedWritesFollowTheTableInEveryState) {
  for (const auto origin : {WriteOrigin::kReplicated, WriteOrigin::kStartupReplay}) {
    for (const auto command : kWriteClasses) {
      for (const auto& state : AllStates()) {
        SCOPED_TRACE(Describe(command, origin, state));
        ExpectSame(EvaluateWriteAdmission(command, origin, state), Expected(command, origin, state));
      }
    }
  }
}

TEST(WriteAdmissionTest, SpotChecksPinTheTableItself) {
  WriteAdmissionState replica;
  replica.replica = true;
  replica.memory_limited = true;
  replica.lock_snapshot = true;
  const auto client_write = EvaluateWriteAdmission(CommandClass::kGrowthWrite, WriteOrigin::kClient, replica);
  EXPECT_EQ(client_write.message, "READONLY Replica; writes go to the primary");
  EXPECT_TRUE(client_write.close_connection);
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kGrowthWrite, WriteOrigin::kReplicated, replica).admitted);
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kDumpSave, WriteOrigin::kClient, replica).admitted);

  WriteAdmissionState failed;
  failed.durability_failed = true;
  failed.replica = true;
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kDumpSave, WriteOrigin::kClient, failed).admitted);
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kDeleteWrite, WriteOrigin::kReplicated, failed).stop_link);
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kDeleteWrite, WriteOrigin::kStartupReplay, failed).admitted);

  WriteAdmissionState memory;
  memory.memory_limited = true;
  EXPECT_TRUE(EvaluateWriteAdmission(CommandClass::kDeleteWrite, WriteOrigin::kClient, memory).admitted);
  EXPECT_EQ(EvaluateWriteAdmission(CommandClass::kGrowthWrite, WriteOrigin::kClient, memory).http_status, 507);
}

TEST(WriteAdmissionTest, CommandClassOfCoversEveryCommandType) {
  for (int raw = 0; raw <= static_cast<int>(CommandType::kCount); ++raw) {
    const auto type = static_cast<CommandType>(raw);
    SCOPED_TRACE(CommandTypeToString(type));
    CommandClass expected = CommandClass::kRead;
    switch (type) {
      case CommandType::kVecset:
      case CommandType::kMetaset:
      case CommandType::kEvent:
        expected = CommandClass::kGrowthWrite;
        break;
      case CommandType::kVecdel:
      case CommandType::kItemdel:
      case CommandType::kCtxdel:
        expected = CommandClass::kDeleteWrite;
        break;
      case CommandType::kDumpLoad:
        expected = CommandClass::kDumpLoad;
        break;
      case CommandType::kDumpSave:
        expected = CommandClass::kDumpSave;
        break;
      default:
        break;
    }
    EXPECT_EQ(CommandClassOf(type, events::EventType::ADD), expected);
  }
}

TEST(WriteAdmissionTest, EventClassFollowsItsEventType) {
  EXPECT_EQ(CommandClassOf(CommandType::kEvent, events::EventType::ADD), CommandClass::kGrowthWrite);
  EXPECT_EQ(CommandClassOf(CommandType::kEvent, events::EventType::SET), CommandClass::kGrowthWrite);
  EXPECT_EQ(CommandClassOf(CommandType::kEvent, events::EventType::DEL), CommandClass::kDeleteWrite);

  Command del;
  del.type = CommandType::kEvent;
  del.event_type = events::EventType::DEL;
  EXPECT_EQ(CommandClassOf(del), CommandClass::kDeleteWrite);
}

TEST(WriteAdmissionTest, ReadAdmissionStateReadsEveryFlag) {
  ServerStats stats;
  std::atomic<bool> loading{false};
  std::atomic<bool> read_only{false};
  HandlerContext ctx{.stats = stats, .loading = loading, .read_only = read_only};

  const auto cleared = ReadAdmissionState(ctx);
  EXPECT_FALSE(cleared.durability_failed);
  EXPECT_FALSE(cleared.lock_snapshot);
  EXPECT_FALSE(cleared.replica);
  EXPECT_FALSE(cleared.role_change);
  EXPECT_FALSE(cleared.memory_limited);

  ctx.durability_failed.store(true);
  read_only.store(true);
  ctx.replica_role.store(true);
  ctx.role_change.store(true);
  ctx.memory_limited.store(true);
  const auto set = ReadAdmissionState(ctx);
  EXPECT_TRUE(set.durability_failed);
  EXPECT_TRUE(set.lock_snapshot);
  EXPECT_TRUE(set.replica);
  EXPECT_TRUE(set.role_change);
  EXPECT_TRUE(set.memory_limited);
}

}  // namespace
