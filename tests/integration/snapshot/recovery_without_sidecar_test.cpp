/**
 * @file recovery_without_sidecar_test.cpp
 * @brief Startup recovery over snapshots that carry no WAL checkpoint sidecar
 *
 * With the WAL enabled and no checkpointed snapshot, the newest sidecar-less snapshot is adopted
 * at checkpoint 0 when wal.dir holds no records, and startup is refused when it does. Rows span
 * WAL enabled/disabled, sidecar present/absent, WAL records present/absent and 0/1/2 snapshots.
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "../../utils/private_directory.h"
#include "config/config.h"
#include "server/nvecd_server.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "test_tcp_client.h"
#include "utils/error.h"

namespace fs = std::filesystem;

using namespace nvecd;

namespace {

/// One row of the case table.
struct Case {
  const char* name;
  bool wal_enabled;
  bool sidecar;  ///< The newest snapshot carries a checkpoint sidecar
  bool records;  ///< wal.dir holds records before the start under test
  int snapshots;
};

/// Outcome of one server lifetime.
struct Lifetime {
  bool started = false;
  utils::ErrorCode code = utils::ErrorCode::kSuccess;
  std::string error;
  std::vector<std::string> replies;
};

config::Config MakeConfig(const fs::path& root, bool wal_enabled) {
  config::Config config;
  config.api.tcp.bind = "127.0.0.1";
  config.api.tcp.port = 0;
  config.api.http.enabled = false;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.perf.max_connections = 10;
  config.perf.thread_pool_size = 2;
  config.snapshot.dir = (root / "snapshots").string();
  config.snapshot.mode = "lock";
  config.snapshot.interval_sec = 0;
  config.wal.enabled = wal_enabled;
  config.wal.dir = (root / "wal").string();
  config.wal.sync_on_write = true;
  return config;
}

/// Start a server over @p config, send @p commands, stop it.
Lifetime RunLifetime(const config::Config& config, const std::vector<std::string>& commands) {
  Lifetime lifetime;
  server::NvecdServer server(config);
  auto started = server.Start();
  if (!started) {
    lifetime.code = started.error().code();
    lifetime.error = started.error().message();
    return lifetime;
  }
  lifetime.started = true;
  {
    TcpClient client("127.0.0.1", server.GetPort());
    for (const auto& command : commands) {
      lifetime.replies.push_back(client.SendCommand(command));
    }
  }
  server.Stop();
  return lifetime;
}

/// Vector count from an INFO reply, or -1.
int VectorCount(const std::string& info) {
  const std::string key = "vectors: ";
  const auto at = info.find(key);
  return at == std::string::npos ? -1 : std::stoi(info.substr(at + key.size()));
}

const std::vector<std::string> kAllIds = {"snap1", "snap2", "walA", "walB"};

bool Refused(const Case& c) {
  return c.wal_enabled && !c.sidecar && c.records && c.snapshots >= 1;
}

/// Vectors a started server holds: the newest snapshot, plus the WAL tail beyond its checkpoint.
std::set<std::string> ExpectedVectors(const Case& c) {
  std::set<std::string> ids;
  for (int index = 1; index <= c.snapshots; ++index) {
    ids.insert("snap" + std::to_string(index));
  }
  if (c.wal_enabled && c.records) {
    ids.insert("walB");
    if (!c.sidecar) {
      ids.insert("walA");
    }
  }
  return ids;
}

/// Sidecars on disk after the start: the one given, or the one written when the snapshot was adopted.
std::set<std::string> ExpectedSidecars(const Case& c) {
  const bool adopted = c.wal_enabled && !c.sidecar && !c.records && c.snapshots >= 1;
  if (c.snapshots >= 1 && (c.sidecar || adopted)) {
    return {"snap" + std::to_string(c.snapshots) + ".nvec.walseq"};
  }
  return {};
}

// Every valid combination: pairwise leaves out sidecar-less rows with two snapshots, which pick the
// newest candidate, so the full product of the constrained model is listed.
const std::vector<Case> kCases = {
    {"WalOff_NoSidecar_NoRecords_0Snapshots", false, false, false, 0},
    {"WalOff_NoSidecar_NoRecords_1Snapshot", false, false, false, 1},
    {"WalOff_NoSidecar_NoRecords_2Snapshots", false, false, false, 2},
    {"WalOn_NoSidecar_NoRecords_0Snapshots", true, false, false, 0},
    {"WalOn_NoSidecar_NoRecords_1Snapshot", true, false, false, 1},
    {"WalOn_NoSidecar_NoRecords_2Snapshots", true, false, false, 2},
    {"WalOn_NoSidecar_Records_0Snapshots", true, false, true, 0},
    {"WalOn_NoSidecar_Records_1Snapshot", true, false, true, 1},
    {"WalOn_NoSidecar_Records_2Snapshots", true, false, true, 2},
    {"WalOn_Sidecar_NoRecords_1Snapshot", true, true, false, 1},
    {"WalOn_Sidecar_NoRecords_2Snapshots", true, true, false, 2},
    {"WalOn_Sidecar_Records_1Snapshot", true, true, true, 1},
    {"WalOn_Sidecar_Records_2Snapshots", true, true, true, 2},
};

}  // namespace

class RecoveryWithoutSidecar : public ::testing::TestWithParam<Case> {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() /
            ("nvecd_recovery_no_sidecar_" + std::to_string(static_cast<unsigned>(::getpid())) + "_" + GetParam().name);
    fs::remove_all(root_);
    nvecd::test::CreatePrivateDirectories(root_ / "snapshots");
    nvecd::test::CreatePrivateDirectories(root_ / "wal");
  }

  void TearDown() override { fs::remove_all(root_); }

  fs::path SnapshotPath(int index) const { return root_ / "snapshots" / ("snap" + std::to_string(index) + ".nvec"); }

  /// Write two WAL records through a WAL-enabled lifetime that has no snapshot, and return the sequence of the first.
  uint64_t WriteWalRecords() {
    const auto lifetime = RunLifetime(MakeConfig(root_, true), {"VECSET walA 1 0", "VECSET walB 0 1"});
    EXPECT_TRUE(lifetime.started) << lifetime.error;
    uint64_t first = 0;
    uint64_t second = 0;
    storage::WriteAheadLog wal;
    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = (root_ / "wal").string();
    EXPECT_TRUE(wal.Open(wal_config).has_value());
    auto scanned = wal.Replay(1, [&](const storage::WalRecord& record) {
      const std::string body(record.payload.begin(), record.payload.end());
      if (body.find("walA") != std::string::npos) {
        first = record.sequence;
      }
      if (body.find("walB") != std::string::npos) {
        second = record.sequence;
      }
    });
    EXPECT_TRUE(scanned.has_value());
    wal.Close();
    EXPECT_GT(first, 0U);
    EXPECT_GT(second, first);
    return first;
  }

  /// Save @p count snapshots with the WAL off, each holding every earlier one's vectors, oldest first.
  void WriteSnapshots(int count) {
    const auto base = fs::file_time_type::clock::now() - std::chrono::hours(1);
    for (int index = 1; index <= count; ++index) {
      const auto saved = RunLifetime(MakeConfig(root_, false), {"VECSET snap" + std::to_string(index) + " 1 0",
                                                                "DUMP SAVE snap" + std::to_string(index) + ".nvec"});
      ASSERT_TRUE(saved.started) << saved.error;
      ASSERT_EQ(saved.replies.size(), 2U);
      ASSERT_NE(saved.replies[1].find("OK DUMP_SAVED"), std::string::npos) << saved.replies[1];
      fs::last_write_time(SnapshotPath(index), base + std::chrono::seconds(index));
    }
  }

  std::set<std::string> Sidecars() const {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(root_ / "snapshots")) {
      if (entry.path().extension() == storage::kWalCheckpointSuffix) {
        names.insert(entry.path().filename().string());
      }
    }
    return names;
  }

  /// Check a started lifetime's INFO and SIMV replies against @p expected.
  static void ExpectVectors(const Lifetime& lifetime, const std::set<std::string>& expected) {
    ASSERT_EQ(lifetime.replies.size(), 2U);
    for (const auto& id : kAllIds) {
      const bool present = lifetime.replies[0].find(id) != std::string::npos;
      EXPECT_EQ(present, expected.count(id) == 1U) << id << ": " << lifetime.replies[0];
    }
    EXPECT_EQ(VectorCount(lifetime.replies[1]), static_cast<int>(expected.size())) << lifetime.replies[1];
  }

  fs::path root_;
};

TEST_P(RecoveryWithoutSidecar, StartsOrRefusesAndLeavesTheExpectedSidecars) {
  const Case& c = GetParam();
  uint64_t checkpoint = 0;
  if (c.wal_enabled && c.records) {
    checkpoint = WriteWalRecords();
  }
  WriteSnapshots(c.snapshots);
  if (c.sidecar) {
    ASSERT_TRUE(storage::WriteWalCheckpoint(SnapshotPath(c.snapshots).string(), checkpoint).has_value());
  }

  const config::Config config = MakeConfig(root_, c.wal_enabled);
  const auto lifetime = RunLifetime(config, {"SIMV 10 1 0", "INFO"});

  if (Refused(c)) {
    EXPECT_FALSE(lifetime.started);
    EXPECT_EQ(lifetime.code, utils::ErrorCode::kSnapshotLoadFailed);
    EXPECT_EQ(lifetime.error, "snapshot " + SnapshotPath(c.snapshots).string() + " has no WAL checkpoint and wal.dir " +
                                  config.wal.dir + " holds records; move one of them aside");
    EXPECT_TRUE(Sidecars().empty());
    return;
  }

  ASSERT_TRUE(lifetime.started) << lifetime.error;
  ExpectVectors(lifetime, ExpectedVectors(c));
  EXPECT_EQ(Sidecars(), ExpectedSidecars(c));
  for (const auto& name : Sidecars()) {
    const auto snapshot = (root_ / "snapshots" / fs::path(name).stem()).string();
    const auto stored = storage::ReadWalCheckpoint(snapshot);
    ASSERT_TRUE(stored.has_value()) << name << ": " << stored.error().message();
    EXPECT_EQ(*stored, checkpoint) << name;
  }

  // The next start sees the same state, adopted snapshots included.
  const auto again = RunLifetime(config, {"SIMV 10 1 0", "INFO"});
  ASSERT_TRUE(again.started) << again.error;
  ExpectVectors(again, ExpectedVectors(c));
  EXPECT_EQ(Sidecars(), ExpectedSidecars(c));
}

INSTANTIATE_TEST_SUITE_P(Matrix, RecoveryWithoutSidecar, ::testing::ValuesIn(kCases),
                         [](const ::testing::TestParamInfo<Case>& info) { return std::string(info.param.name); });
