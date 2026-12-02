/**
 * @file default_config_test.cpp
 * @brief A server with default replication and memory settings behaves as a plain single node
 *
 * Defaults: no replication listener, no replication state file, no WAL kept
 * past a checkpoint, no memory guard, and the existing replies and HTTP status
 * codes unchanged. Without replication, REPLICATION STATUS reports a primary
 * with no link and FOLLOW, PROMOTE and HANDOVER are refused as not enabled.
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>

#include "config/config.h"
#include "replication_fixture.h"

namespace nvecd::test {
namespace {

void ExpectDefaultReplicationAndMemory(const config::Config& config) {
  EXPECT_FALSE(config.replication.listen.enabled);
  EXPECT_EQ(config.replication.listen.bind, "127.0.0.1");
  EXPECT_EQ(config.replication.listen.port, 11019);
  EXPECT_EQ(config.replication.password, "");
  EXPECT_EQ(config.replication.timeout_ms, 10000U);
  EXPECT_EQ(config.replication.wal_retain_mb, 1024U);
  EXPECT_EQ(config.replication.max_lag_mb, 4096U);
  EXPECT_EQ(config.replication.initial_role, "primary");
  EXPECT_EQ(config.memory.limit_mb, 0U);
}

class DefaultConfigTest : public ReplicationFixture {
 protected:
  /// A standalone node whose replication and memory sections are the defaults.
  size_t AddDefaultNode() {
    const size_t node = AddNode(NodeRole::kStandalone);
    Node(node).config.replication = config::ReplicationConfig{};
    Node(node).config.memory = config::MemoryConfig{};
    return node;
  }

  /// WAL segment files in @p dir, named wal-NNNNNN.log.
  static size_t SegmentCount(const std::filesystem::path& dir) {
    static const std::regex kSegmentName("wal-[0-9]{6}\\.log");
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      if (entry.is_regular_file() && std::regex_match(entry.path().filename().string(), kSegmentName)) {
        ++count;
      }
    }
    return count;
  }
};

TEST_F(DefaultConfigTest, DefaultConstructedConfigHasReplicationOffAndNoMemoryLimit) {
  ExpectDefaultReplicationAndMemory(config::Config{});
}

TEST_F(DefaultConfigTest, ConfigFileWithoutReplicationOrMemorySectionLoadsTheDefaults) {
  const auto path = root_ / "minimal.yaml";
  {
    std::ofstream out(path);
    out << "events:\n  context_buffer_size: 10\n\nvectors:\n  index_presize_dimension: 3\n";
  }
  auto loaded = config::LoadConfig(path.string());
  ASSERT_TRUE(loaded) << loaded.error().message();
  ExpectDefaultReplicationAndMemory(*loaded);
}

TEST_F(DefaultConfigTest, DefaultServerOpensNoReplicationListener) {
  const size_t node = AddDefaultNode();
  ASSERT_TRUE(StartNode(node));
  EXPECT_EQ(Node(node).server->GetReplicationPort(), 0);

  // Nothing of this server listens on the default replication port; a listener there belongs to another process.
  try {
    TcpClient connected(kLoopback, static_cast<uint16_t>(config::defaults::kReplicationPort));
    GTEST_SKIP() << "port " << config::defaults::kReplicationPort
                 << " accepts a connection; another process holds it, so the refusal cannot be observed";
  } catch (const std::exception&) {
    SUCCEED() << "connect to the default replication port is refused";
  }
}

TEST_F(DefaultConfigTest, DefaultServerWritesNoReplicationStateFile) {
  const size_t node = AddDefaultNode();
  ASSERT_TRUE(StartNode(node));
  ASSERT_EQ(Send(node, "VECSET item1 1.0 0.0 0.0"), "OK VECSET\r\n");
  ASSERT_EQ(Send(node, "EVENT ctx1 ADD item1 100 timestamp=1000"), "OK EVENT\r\n");
  const auto state_file = Node(node).wal_dir / "replication.state";
  EXPECT_FALSE(std::filesystem::exists(state_file));

  ASSERT_EQ(Send(node, "DUMP SAVE round.nvec").rfind("OK DUMP_SAVED", 0), 0U);
  ASSERT_EQ(Send(node, "DUMP LOAD round.nvec").rfind("OK DUMP_LOADED", 0), 0U);
  EXPECT_FALSE(std::filesystem::exists(state_file));

  StopNode(node);
  EXPECT_FALSE(std::filesystem::exists(state_file));
}

TEST_F(DefaultConfigTest, DefaultServerReportsReplicationAndMemoryDefaultsThroughConfigAndVariables) {
  const size_t node = AddDefaultNode();
  ASSERT_TRUE(StartNode(node));

  const std::string shown = Send(node, "CONFIG SHOW replication");
  EXPECT_EQ(shown.find("+OK\r\n"), 0U) << shown;
  EXPECT_NE(shown.find("enabled: false"), std::string::npos) << shown;
  EXPECT_NE(shown.find("port: 11019"), std::string::npos) << shown;
  EXPECT_NE(shown.find("initial_role: \"primary\""), std::string::npos) << shown;

  EXPECT_EQ(Send(node, "GET replication.wal_retain_mb"),
            "OK VARIABLES 1\r\nreplication.wal_retain_mb: 1024 (mutable)\r\nEND\r\n");
  EXPECT_EQ(Send(node, "GET replication.max_lag_mb"),
            "OK VARIABLES 1\r\nreplication.max_lag_mb: 4096 (mutable)\r\nEND\r\n");
  EXPECT_EQ(Send(node, "GET memory.limit_mb"), "OK VARIABLES 1\r\nmemory.limit_mb: 0 (mutable)\r\nEND\r\n");
  EXPECT_EQ(InfoField(node, "memory_limited"), "0");
}

TEST_F(DefaultConfigTest, DefaultServerKeepsNoWalSegmentPastACheckpoint) {
  const size_t node = AddDefaultNode();
  // Small segments so the writes below span several of them.
  Node(node).config.wal.max_file_size_bytes = 4096;
  ASSERT_TRUE(StartNode(node));
  for (int n = 0; n < 300; ++n) {
    ASSERT_EQ(Send(node, "VECSET item" + std::to_string(n) + " 1.0 0.5 0.25"), "OK VECSET\r\n");
  }
  ASSERT_GT(SegmentCount(Node(node).wal_dir), 1U);

  ASSERT_EQ(Send(node, "DUMP SAVE checkpoint.nvec").rfind("OK DUMP_SAVED", 0), 0U);
  EXPECT_TRUE(WaitUntil([&] { return SegmentCount(Node(node).wal_dir) == 1; }, kReplicationWaitDeadline,
                        "only the open WAL segment to remain past the checkpoint"));
}

TEST_F(DefaultConfigTest, DefaultServerKeepsExistingRepliesAndHttpStatuses) {
  const size_t node = AddDefaultNode();
  ASSERT_TRUE(StartNode(node));

  EXPECT_EQ(Send(node, "VECSET item1 1.0 0.0 0.0"), "OK VECSET\r\n");
  EXPECT_EQ(Send(node, "VECSET item2 1.0 2.0"), "ERROR ARG Vector dimension mismatch: expected 3, got 2\r\n");
  EXPECT_EQ(Send(node, "EVENT ctx1 ADD item1 100 timestamp=1000"), "OK EVENT\r\n");
  EXPECT_EQ(Send(node, "SIM nonexistent 10 mode=vectors"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(Send(node, "SIM nonexistent 10 mode=events"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(Send(node, "METASET item1 category:a"), "OK METASET\r\n");
  EXPECT_EQ(Send(node, "VECDEL item1"), "OK VECDEL\r\n");
  EXPECT_EQ(Send(node, "CTXGET nobody"), "OK CTXGET 0\r\nEND\r\n");

  EXPECT_EQ(HttpGet(node, "/health/ready").status, 200);
  EXPECT_EQ(HttpGet(node, "/info").status, 200);
  EXPECT_EQ(HttpPost(node, "/vecset", R"({"id":"item3","vector":[0.0,0.0,1.0]})").status, 200);
  EXPECT_EQ(HttpPost(node, "/sim", R"({"id":"item3","top_k":5,"mode":"vectors"})").status, 200);
}

TEST_F(DefaultConfigTest, ServerWithoutWalReportsStatusAndRefusesRoleChangesAsNotEnabled) {
  const size_t node = AddDefaultNode();
  Node(node).config.wal = config::WalConfig{};
  Node(node).config.wal.dir = Node(node).wal_dir.string();
  ASSERT_TRUE(StartNode(node));

  constexpr const char* kNotEnabled = "ERROR CONFLICT replication is not enabled\r\n";
  const std::string status = Send(node, "REPLICATION STATUS");
  EXPECT_EQ(status.rfind("OK REPLICATION_STATUS\r\n", 0), 0U) << status;
  EXPECT_NE(status.find("role: primary"), std::string::npos) << status;
  EXPECT_NE(status.find("replication_link_state: none"), std::string::npos) << status;
  EXPECT_EQ(Send(node, "REPLICATION FOLLOW 127.0.0.1 11019"), kNotEnabled);
  EXPECT_EQ(Send(node, "REPLICATION PROMOTE"), kNotEnabled);
  EXPECT_EQ(Send(node, "REPLICATION HANDOVER 127.0.0.1 11019 5000"), kNotEnabled);
}

TEST_F(DefaultConfigTest, WalServerWithoutReplicationListenerAnswersPromoteWithAlreadyPrimary) {
  const size_t node = AddDefaultNode();
  ASSERT_TRUE(StartNode(node));
  EXPECT_EQ(Send(node, "REPLICATION PROMOTE"), "ERROR CONFLICT already primary\r\n");
}

}  // namespace
}  // namespace nvecd::test
