/**
 * @file memory_limit_e2e_test.cpp
 * @brief A memory limit refuses growing writes and keeps reads and deletes working
 *
 * The limit is set at runtime with SET memory.limit_mb. A limit far below any
 * process's RSS trips the guard; one far above it clears the guard. The guard
 * samples RSS periodically, so every transition is awaited through INFO.
 */

#include <gtest/gtest.h>

#include <string>

#include "replication_fixture.h"

namespace nvecd::test {
namespace {

constexpr const char* kNoMemoryRefusal =
    "ERROR NOMEMORY Memory limit reached; delete data or raise memory.limit_mb\r\n";
/// Below the RSS of any running server.
constexpr const char* kTrippingLimitMb = "1";
/// Far above the RSS of a test server and within the accepted range.
constexpr const char* kClearingLimitMb = "1048576";

class MemoryLimitE2ETest : public ReplicationFixture {
 protected:
  void SetUp() override {
    ReplicationFixture::SetUp();
    node_ = AddNode(NodeRole::kStandalone);
    ASSERT_TRUE(StartNode(node_));
    for (const char* command : {"VECSET item1 1.0 0.0 0.0", "VECSET item2 0.0 1.0 0.0", "VECSET item3 0.0 0.0 1.0"}) {
      ASSERT_EQ(Send(node_, command), "OK VECSET\r\n");
    }
    ASSERT_EQ(Send(node_, "EVENT ctx1 ADD item1 100 timestamp=1000"), "OK EVENT\r\n");
    ASSERT_EQ(Send(node_, "EVENT ctx1 ADD item2 90 timestamp=1001"), "OK EVENT\r\n");
  }

  ::testing::AssertionResult SetLimitAndWait(const std::string& limit_mb, const std::string& limited) {
    const std::string reply = Send(node_, "SET memory.limit_mb " + limit_mb);
    if (reply != "OK SET\r\n") {
      return ::testing::AssertionFailure() << "SET memory.limit_mb " << limit_mb << ": " << reply;
    }
    return WaitUntil([&] { return InfoField(node_, "memory_limited") == limited; }, kReplicationWaitDeadline,
                     "INFO memory_limited == " + limited);
  }

  size_t node_ = 0;
};

TEST_F(MemoryLimitE2ETest, LimitBelowRssRefusesGrowingWritesOverTcp) {
  ASSERT_TRUE(SetLimitAndWait(kTrippingLimitMb, "1"));
  EXPECT_EQ(InfoField(node_, "memory_limit_bytes"), "1048576");

  EXPECT_EQ(Send(node_, "VECSET item4 0.5 0.5 0.0"), kNoMemoryRefusal);
  EXPECT_EQ(Send(node_, "EVENT ctx1 ADD item3 80 timestamp=1002"), kNoMemoryRefusal);
  EXPECT_EQ(Send(node_, "EVENT ctx1 SET item3 80 timestamp=1003"), kNoMemoryRefusal);
  EXPECT_EQ(Send(node_, "METASET item1 category:a"), kNoMemoryRefusal);
}

TEST_F(MemoryLimitE2ETest, LimitBelowRssKeepsReadsAndDeletesWorking) {
  ASSERT_TRUE(SetLimitAndWait(kTrippingLimitMb, "1"));

  EXPECT_EQ(Send(node_, "SIM item1 5 mode=vectors").rfind("OK RESULTS", 0), 0U);
  EXPECT_EQ(Send(node_, "CTXGET ctx1").rfind("OK CTXGET", 0), 0U);
  EXPECT_EQ(Send(node_, "INFO").rfind("OK INFO", 0), 0U);
  EXPECT_EQ(Send(node_, "EVENT ctx1 DEL item2 timestamp=1004"), "OK EVENT\r\n");
  EXPECT_EQ(Send(node_, "VECDEL item3"), "OK VECDEL\r\n");
  EXPECT_EQ(Send(node_, "ITEMDEL item2"), "OK ITEMDEL\r\n");
  EXPECT_EQ(Send(node_, "CTXDEL ctx1"), "OK CTXDEL\r\n");
}

TEST_F(MemoryLimitE2ETest, LimitBelowRssRefusesGrowingWritesOverHttpWith507) {
  ASSERT_TRUE(SetLimitAndWait(kTrippingLimitMb, "1"));

  const HttpReply refused = HttpPost(node_, "/vecset", R"({"id":"item4","vector":[0.5,0.5,0.0]})");
  EXPECT_EQ(refused.status, 507) << refused.body;
  EXPECT_NE(refused.body.find("NOMEMORY"), std::string::npos) << refused.body;
  EXPECT_TRUE(refused.retry_after.empty()) << refused.retry_after;

  const HttpReply read = HttpPost(node_, "/sim", R"({"id":"item1","top_k":5,"mode":"vectors"})");
  EXPECT_EQ(read.status, 200) << read.body;
}

TEST_F(MemoryLimitE2ETest, RaisingLimitAboveRssAdmitsWritesAgain) {
  ASSERT_TRUE(SetLimitAndWait(kTrippingLimitMb, "1"));
  ASSERT_EQ(Send(node_, "VECSET item4 0.5 0.5 0.0"), kNoMemoryRefusal);

  ASSERT_TRUE(SetLimitAndWait(kClearingLimitMb, "0"));
  EXPECT_EQ(Send(node_, "VECSET item4 0.5 0.5 0.0"), "OK VECSET\r\n");
  EXPECT_EQ(Send(node_, "METASET item4 category:a"), "OK METASET\r\n");
}

TEST_F(MemoryLimitE2ETest, ZeroLimitTurnsTheGuardOff) {
  ASSERT_TRUE(SetLimitAndWait(kTrippingLimitMb, "1"));

  ASSERT_TRUE(SetLimitAndWait("0", "0"));
  EXPECT_EQ(InfoField(node_, "memory_limit_bytes"), "0");
  EXPECT_EQ(Send(node_, "VECSET item4 0.5 0.5 0.0"), "OK VECSET\r\n");
}

}  // namespace
}  // namespace nvecd::test
