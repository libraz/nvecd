/**
 * @file release_0_7_0_recovery_test.cpp
 * @brief Startup recovery of data directories written by release 0.7.0
 *
 * Each fixture under tests/storage/fixtures/release_0_7_0 is a data directory
 * a 0.7.0 server left behind after the commands in commands.txt: wal_only
 * holds the WAL alone, snapshot_and_wal a DUMP SAVE snapshot plus the WAL tail
 * written after it. The fixture bytes are never modified; every case recovers
 * a temporary copy with the normal server startup and reads it back through
 * nvecd-cli, the same client that recorded the 0.7.0 replies in expected.txt.
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config/config.h"
#include "server/nvecd_server.h"
#include "storage/wal.h"

#ifndef NVECD_RELEASE_0_7_0_FIXTURES
#error "NVECD_RELEASE_0_7_0_FIXTURES must name the fixture directory"
#endif
#ifndef NVECD_CLI_BINARY
#error "NVECD_CLI_BINARY must name the nvecd-cli binary"
#endif

namespace nvecd {
namespace {

namespace fs = std::filesystem;

const fs::path kFixtureRoot{NVECD_RELEASE_0_7_0_FIXTURES};

std::string ReadText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

std::vector<std::string> ReadLines(const fs::path& path) {
  std::vector<std::string> lines;
  std::istringstream in(ReadText(path));
  for (std::string line; std::getline(in, line);) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

/// Everything nvecd-cli prints for one command, as drive scripts capture it.
std::string RunCli(uint16_t port, const std::string& command) {
  const std::string invocation =
      std::string(NVECD_CLI_BINARY) + " -h 127.0.0.1 -p " + std::to_string(port) + " " + command + " 2>&1";
  FILE* pipe = ::popen(invocation.c_str(), "r");
  if (pipe == nullptr) {
    return "<popen failed>\n";
  }
  std::string output;
  char buffer[4096];
  for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0;) {
    output.append(buffer, n);
  }
  ::pclose(pipe);
  return output;
}

/// Drop the line starting with @p key, keeping every other byte.
std::string WithoutLine(const std::string& text, const std::string& key) {
  std::string kept;
  std::istringstream in(text);
  for (std::string line; std::getline(in, line);) {
    if (line.rfind(key, 0) != 0) {
      kept += line + "\n";
    }
  }
  return kept;
}

class Release070RecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("nvecd_release_0_7_0_" + std::to_string(::getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_);
  }

  void TearDown() override {
    if (server_) {
      server_->Stop();
      server_.reset();
    }
    std::error_code ignored;
    fs::remove_all(root_, ignored);
  }

  /// Copy the fixture's wal/ and, when present, snapshots/ into a fresh directory under the test root.
  fs::path CopyFixture(const std::string& fixture, const std::string& copy) {
    const fs::path source = kFixtureRoot / fixture;
    const fs::path target = root_ / copy;
    fs::create_directories(target / "snapshots");
    fs::copy(source / "wal", target / "wal", fs::copy_options::recursive);
    if (fs::exists(source / "snapshots")) {
      fs::copy(source / "snapshots", target / "snapshots", fs::copy_options::recursive);
    }
    return target;
  }

  /// The settings release 0.7.0 ran with that decide what the stores hold and how reads answer.
  static config::Config ConfigFor(const fs::path& data) {
    config::Config config;
    config.api.tcp.bind = "127.0.0.1";
    config.api.tcp.port = 0;
    config.api.http.enabled = false;
    config.network.allow_cidrs = {"127.0.0.1/32"};
    config.snapshot.dir = (data / "snapshots").string();
    config.snapshot.default_filename = "nvecd.nvec";
    config.snapshot.mode = "lock";
    config.snapshot.interval_sec = 0;
    config.events.context_buffer_size = 50;
    config.events.dedup_window_sec = 0;
    // Alpha 1.0 makes the maintenance ticks in the log, and any taken during the test, leave scores unchanged.
    config.events.decay_interval_sec = 1;
    config.events.decay_factor = 1.0;
    config.vectors.index_presize_dimension = 4;
    config.vectors.distance_metric = "cosine";
    config.similarity.index_type = "flat";
    config.cache.enabled = false;
    config.wal.enabled = true;
    config.wal.dir = (data / "wal").string();
    config.wal.include_vectors = true;
    return config;
  }

  /// Records per operation in the fixture's log, decoded by this release's WAL reader.
  std::map<std::string, int> RecordCounts(const std::string& fixture) {
    const fs::path copy = CopyFixture(fixture, fixture + "_decoded");
    storage::WriteAheadLog wal;
    storage::WriteAheadLog::Config wal_config;
    wal_config.directory = (copy / "wal").string();
    auto opened = wal.Open(wal_config);
    EXPECT_TRUE(opened) << opened.error().message();
    std::map<std::string, int> counts;
    if (!opened) {
      return counts;
    }
    const std::map<storage::WalOpType, std::string> names = {
        {storage::WalOpType::kVecSet, "VecSet"},
        {storage::WalOpType::kVecDel, "VecDel"},
        {storage::WalOpType::kEventAdd, "EventAdd"},
        {storage::WalOpType::kEventDel, "EventDel"},
        {storage::WalOpType::kMetaSet, "MetaSet"},
        {storage::WalOpType::kMetaDel, "MetaDel"},
        {storage::WalOpType::kCoOccurrenceMaintenance, "Maintenance"},
        {storage::WalOpType::kItemDel, "ItemDel"},
        {storage::WalOpType::kCtxDel, "CtxDel"},
    };
    auto replayed = wal.Replay(0, [&](const storage::WalRecord& record) { ++counts[names.at(record.op)]; });
    EXPECT_TRUE(replayed) << replayed.error().message();
    wal.Close();
    return counts;
  }

  /// Recover a copy of @p fixture with the normal startup and render the read set the way expected.txt was recorded.
  std::string RecoverAndRead(const std::string& fixture) {
    const fs::path data = CopyFixture(fixture, fixture + "_served");
    server_ = std::make_unique<server::NvecdServer>(ConfigFor(data));
    auto started = server_->Start();
    EXPECT_TRUE(started) << started.error().message();
    if (!started) {
      return "<startup recovery failed: " + started.error().message() + ">\n";
    }
    const uint16_t port = server_->GetPort();
    std::string rendered;
    for (const auto& command : ReadLines(kFixtureRoot / "reads.txt")) {
      rendered += "> " + command + "\n" + RunCli(port, command);
    }
    rendered += "> INFO (counts)\n";
    std::istringstream info(RunCli(port, "INFO"));
    for (std::string line; std::getline(info, line);) {
      // expected.txt was recorded by release 0.7.0, which named these counts differently.
      static const std::pair<const char*, const char*> kRenamed[] = {{"tracked_ids:", "id_count:"},
                                                                     {"contexts:", "ctx_count:"},
                                                                     {"vectors:", "vector_count:"},
                                                                     {"total_events:", "event_count:"}};
      for (const auto& [key, recorded] : kRenamed) {
        if (line.rfind(key, 0) == 0) {
          rendered += recorded + line.substr(std::string(key).size()) + "\n";
        }
      }
    }
    return rendered;
  }

  /// Hard failure, not a skip, when any committed piece of @p fixture is gone.
  static void RequireFixture(const std::string& fixture, const std::vector<std::string>& files) {
    for (const auto& file : std::vector<std::string>{"commands.txt", "reads.txt"}) {
      ASSERT_TRUE(fs::is_regular_file(kFixtureRoot / file)) << "release 0.7.0 fixture file missing: " << file;
    }
    for (const auto& file : files) {
      ASSERT_TRUE(fs::is_regular_file(kFixtureRoot / fixture / file))
          << "release 0.7.0 fixture file missing: " << fixture << "/" << file;
    }
  }

  fs::path root_;
  std::unique_ptr<server::NvecdServer> server_;
};

TEST_F(Release070RecoveryTest, WalOnlyDirectoryWrittenByRelease070RecoversEveryRead) {
  ASSERT_NO_FATAL_FAILURE(RequireFixture("wal_only", {"wal/wal-000001.log", "expected.txt"}));

  const std::map<std::string, int> expected_counts = {
      {"Maintenance", 3}, {"EventAdd", 10}, {"EventDel", 2}, {"VecSet", 6},
      {"MetaSet", 2},     {"VecDel", 1},    {"ItemDel", 1},  {"CtxDel", 1},
  };
  EXPECT_EQ(RecordCounts("wal_only"), expected_counts);

  EXPECT_EQ(RecoverAndRead("wal_only"), ReadText(kFixtureRoot / "wal_only" / "expected.txt"));
}

TEST_F(Release070RecoveryTest, SnapshotAndWalDirectoryWrittenByRelease070RecoversEveryRead) {
  ASSERT_NO_FATAL_FAILURE(RequireFixture("snapshot_and_wal", {"snapshots/nvecd.nvec", "snapshots/nvecd.nvec.walseq",
                                                              "wal/wal-000002.log", "expected.txt"}));

  const std::map<std::string, int> expected_counts = {
      {"Maintenance", 3},
      {"EventAdd", 1},
      {"VecSet", 1},
      {"VecDel", 1},
  };
  EXPECT_EQ(RecordCounts("snapshot_and_wal"), expected_counts);

  // total_events counts events accepted since start; a restart from a snapshot does not restore it.
  EXPECT_EQ(WithoutLine(RecoverAndRead("snapshot_and_wal"), "event_count:"),
            WithoutLine(ReadText(kFixtureRoot / "snapshot_and_wal" / "expected.txt"), "event_count:"));
}

}  // namespace
}  // namespace nvecd
