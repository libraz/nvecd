/**
 * @file main_logging_test.cpp
 * @brief The nvecd binary's handling of logging.file
 *
 * Runs the real binary: a configuration check leaves an existing log untouched,
 * an unopenable log file is a reported startup error rather than an abort, and
 * normal startup appends to the log instead of erasing it. Command-line usage
 * errors, the configuration check output and startup failures are checked on the
 * process's own stdout, stderr and exit status.
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../utils/private_directory.h"
#include "config/config.h"
#include "config/config_help.h"

namespace {

namespace fs = std::filesystem;

constexpr const char* kPreviousLog = "previous run log line\n";

/// The non-empty lines of @p contents, in order.
std::vector<std::string> Lines(const std::string& contents) {
  std::vector<std::string> lines;
  std::istringstream stream(contents);
  for (std::string line; std::getline(stream, line);) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

/// The line time in both formats: RFC 3339 local time with milliseconds and offset.
constexpr const char* kLineTime = R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}[+-]\d{2}:\d{2})";

/// Whether @p line is one JSON object whose first two keys are time (RFC 3339, milliseconds) and level.
::testing::AssertionResult IsJsonLogLine(const std::string& line) {
  const auto parsed = nlohmann::ordered_json::parse(line, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_object() || parsed.size() < 3) {
    return ::testing::AssertionFailure() << "not one JSON object: " << line;
  }
  auto key = parsed.begin();
  static const std::regex kTime(kLineTime);
  if (key.key() != "time" || !key->is_string() || !std::regex_match(key->get<std::string>(), kTime)) {
    return ::testing::AssertionFailure() << "first key is not an RFC 3339 time: " << line;
  }
  ++key;
  static const std::set<std::string> kLevels{"trace", "debug", "info", "warn", "error"};
  if (key.key() != "level" || !key->is_string() || kLevels.count(key->get<std::string>()) == 0) {
    return ::testing::AssertionFailure() << "second key is not a logging.level word: " << line;
  }
  return ::testing::AssertionSuccess();
}

/// An ephemeral loopback port that was free a moment ago.
int FreePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  socklen_t length = sizeof(address);
  int port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
    port = ntohs(address.sin_port);
  }
  ::close(fd);
  return port;
}

class MainLoggingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("nvecd_main_logging_" + std::to_string(::getpid()));
    fs::remove_all(root_);
    nvecd::test::CreatePrivateDirectories(root_ / "snapshots");
    fs::permissions(root_ / "snapshots", fs::perms::owner_all, fs::perm_options::replace);
  }
  void TearDown() override { fs::remove_all(root_); }

  fs::path WriteConfig(const fs::path& log_file, const std::string& extra_sections = "",
                       const fs::path& snapshot_dir = {}, const std::string& logging_keys = "",
                       const std::string& snapshot_keys = "") const {
    const fs::path config = root_ / "config.yaml";
    const fs::path snapshots = snapshot_dir.empty() ? root_ / "snapshots" : snapshot_dir;
    std::ofstream(config) << "api:\n  tcp:\n    bind: \"127.0.0.1\"\n    port: " << port_
                          << "\n  http:\n    enabled: false\n"
                          << "snapshot:\n  dir: \"" << snapshots.string() << "\"\n"
                          << snapshot_keys << "logging:\n  file: \"" << log_file.string() << "\"\n"
                          << logging_keys << extra_sections;
    return config;
  }

  /// Start the server on @p config until it accepts a connection, stop it, and return the log it wrote.
  std::string RunUntilAccepting(const fs::path& config, const fs::path& log) {
    const pid_t child = ::fork();
    if (child == 0) {
      ::execl(NVECD_BINARY, NVECD_BINARY, "-c", config.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!Accepting() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(child, SIGTERM);
    int status = 0;
    ::waitpid(child, &status, 0);
    return Read(log);
  }

  fs::path WritePreviousLog() const {
    const fs::path log = root_ / "nvecd.log";
    std::ofstream(log) << kPreviousLog;
    return log;
  }

  static std::string Read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  }

  /// Run the binary with @p args and return its raw wait status.
  static int Run(const std::vector<std::string>& args) {
    const pid_t child = ::fork();
    if (child == 0) {
      std::vector<char*> argv;
      argv.push_back(const_cast<char*>(NVECD_BINARY));
      for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
      }
      argv.push_back(nullptr);
      ::execv(NVECD_BINARY, argv.data());
      _exit(127);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    return status;
  }

  struct Captured {
    int status = 0;
    std::string out;
    std::string err;
  };

  /// Start the binary with @p args and @p env set in the child only; stdout and stderr go to files under root_.
  pid_t Launch(const std::vector<std::string>& args,
               const std::vector<std::pair<std::string, std::string>>& env = {}) const {
    const std::string out_path = (root_ / "child.out").string();
    const std::string err_path = (root_ / "child.err").string();
    const pid_t child = ::fork();
    if (child == 0) {
      const int out_fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      const int err_fd = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (out_fd < 0 || err_fd < 0 || ::dup2(out_fd, STDOUT_FILENO) < 0 || ::dup2(err_fd, STDERR_FILENO) < 0) {
        _exit(126);
      }
      for (const auto& [name, value] : env) {
        ::setenv(name.c_str(), value.c_str(), 1);
      }
      std::vector<char*> argv;
      argv.push_back(const_cast<char*>(NVECD_BINARY));
      for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
      }
      argv.push_back(nullptr);
      ::execv(NVECD_BINARY, argv.data());
      _exit(127);
    }
    return child;
  }

  /// Wait for @p child and return its status with everything it wrote.
  Captured Reap(pid_t child) const {
    Captured result;
    ::waitpid(child, &result.status, 0);
    result.out = Read(root_ / "child.out");
    result.err = Read(root_ / "child.err");
    return result;
  }

  Captured RunCaptured(const std::vector<std::string>& args,
                       const std::vector<std::pair<std::string, std::string>>& env = {}) const {
    return Reap(Launch(args, env));
  }

  /// One request line sent to port_; returns the reply up to and including the first CRLF.
  std::string Exchange(const std::string& line) const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port_));
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    std::string reply;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
      timeval timeout{5, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      static_cast<void>(::send(fd, line.data(), line.size(), 0));
      char buffer[256];
      while (reply.find("\r\n") == std::string::npos) {
        const ssize_t got = ::recv(fd, buffer, sizeof(buffer), 0);
        if (got <= 0) {
          break;
        }
        reply.append(buffer, static_cast<size_t>(got));
      }
    }
    ::close(fd);
    return reply;
  }

  /// Run the server on @p config with @p env in the child only; @p while_running runs once it accepts.
  Captured RunServer(const fs::path& config, const std::vector<std::pair<std::string, std::string>>& env,
                     const std::function<void()>& while_running) const {
    const pid_t child = Launch({"-c", config.string()}, env);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!Accepting() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    while_running();
    ::kill(child, SIGTERM);
    return Reap(child);
  }

  /// Whether the server accepts a TCP connection on port_.
  bool Accepting() const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port_));
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    const bool connected = ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return connected;
  }

  fs::path root_;
  int port_ = FreePort();
};

/// Occurrences of @p needle in @p contents.
size_t CountOf(const std::string& contents, const std::string& needle) {
  size_t found = 0;
  for (size_t at = contents.find(needle); at != std::string::npos; at = contents.find(needle, at + 1)) {
    ++found;
  }
  return found;
}

}  // namespace

TEST_F(MainLoggingTest, ConfigTestLeavesTheLogFileUntouched) {
  const auto log = WritePreviousLog();
  const int status = Run({"-t", "-c", WriteConfig(log).string()});
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  EXPECT_EQ(Read(log), kPreviousLog);
}

TEST_F(MainLoggingTest, UnopenableLogFileIsAReportedStartupError) {
  // The parent is a regular file, so the log can be neither created nor opened.
  std::ofstream(root_ / "not_a_directory") << "x";
  const int status = Run({"-c", WriteConfig(root_ / "not_a_directory" / "nvecd.log").string()});
  ASSERT_TRUE(WIFEXITED(status)) << "terminated by signal " << WTERMSIG(status);
  EXPECT_EQ(WEXITSTATUS(status), 1);
}

TEST_F(MainLoggingTest, StartupAppendsToTheExistingLog) {
  const auto log = WritePreviousLog();
  const std::string contents = RunUntilAccepting(WriteConfig(log), log);
  EXPECT_EQ(contents.rfind(kPreviousLog, 0), 0U) << contents;
  const auto starting = contents.find("server_starting");
  const auto started = contents.find("server_started");
  ASSERT_NE(starting, std::string::npos) << contents;
  ASSERT_NE(started, std::string::npos) << contents;
  EXPECT_LT(starting, started) << contents;
}

TEST_F(MainLoggingTest, WarnsOnceWhenAllowCidrsIsEmpty) {
  const auto log = root_ / "empty_acl.log";
  const std::string contents = RunUntilAccepting(WriteConfig(log, "network:\n  allow_cidrs: []\n"), log);

  EXPECT_EQ(CountOf(contents, "network_acl_empty"), 1U) << contents;
}

TEST_F(MainLoggingTest, WarnsOnceWhenAllowCidrsIsEmptyAndOnlyTheReplicationListenerAppliesIt) {
  // TCP and HTTP are off; the Unix socket ignores the list, but the replication listener on port_ applies it.
  const auto log = root_ / "replication_acl.log";
  // The socket path must fit sun_path and sit in a directory the user owns.
  const fs::path socket_dir = fs::path("/tmp") / ("nvecd_ml_" + std::to_string(::getpid()));
  nvecd::test::CreatePrivateDirectories(socket_dir);
  fs::permissions(socket_dir, fs::perms::owner_all, fs::perm_options::replace);
  const fs::path socket = socket_dir / "nvecd.sock";
  const fs::path config = root_ / "config.yaml";
  std::ofstream(config)
      << "api:\n  tcp:\n    enabled: false\n  http:\n    enabled: false\n"
      << "  unix_socket:\n    path: \"" << socket.string() << "\"\n"
      << "snapshot:\n  dir: \"" << (root_ / "snapshots").string() << "\"\n"
      << "logging:\n  file: \"" << log.string() << "\"\n"
      << "wal:\n  enabled: true\n  dir: \"" << (root_ / "wal").string() << "\"\n"
      << "replication:\n  initial_role: primary\n  listen:\n    enabled: true\n    bind: \"127.0.0.1\"\n    port: "
      << port_ << "\nnetwork:\n  allow_cidrs: []\n";
  const std::string contents = RunUntilAccepting(config, log);
  fs::remove_all(socket_dir);

  EXPECT_EQ(CountOf(contents, R"("event":"listener_started","listener":"replication")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"listener_disabled","listener":"tcp")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"listener_disabled","listener":"http")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, "network_acl_empty"), 1U) << contents;
}

constexpr const char* kWalWithoutSnapshotsLine = R"("level":"warn","event":"wal_without_snapshots")";
constexpr const char* kSchedulerDisabledLine =
    R"("event":"component_disabled","component":"snapshot_scheduler","reason":"interval_sec_zero")";

TEST_F(MainLoggingTest, WarnsOnceWhenTheWalRunsWithoutScheduledSnapshots) {
  const auto log = root_ / "wal_without_snapshots.log";
  const std::string wal = "wal:\n  enabled: true\n  dir: \"" + (root_ / "wal").string() + "\"\n";
  const std::string contents = RunUntilAccepting(WriteConfig(log, wal), log);
  EXPECT_EQ(CountOf(contents, "wal_without_snapshots"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, kWalWithoutSnapshotsLine), 1U) << contents;
  EXPECT_EQ(CountOf(contents, kSchedulerDisabledLine), 1U) << contents;
}

TEST_F(MainLoggingTest, NoWalWarningWhenSnapshotsAreScheduled) {
  const auto log = root_ / "wal_with_snapshots.log";
  const std::string wal = "wal:\n  enabled: true\n  dir: \"" + (root_ / "wal").string() + "\"\n";
  const std::string contents = RunUntilAccepting(WriteConfig(log, wal, {}, "", "  interval_sec: 60\n"), log);
  EXPECT_EQ(CountOf(contents, "wal_without_snapshots"), 0U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"component_started","component":"snapshot_scheduler")"), 1U) << contents;
}

TEST_F(MainLoggingTest, NoWalWarningWithoutAWal) {
  const auto log = root_ / "no_wal.log";
  const std::string contents = RunUntilAccepting(WriteConfig(log), log);
  EXPECT_EQ(CountOf(contents, "wal_without_snapshots"), 0U) << contents;
  EXPECT_EQ(CountOf(contents, kSchedulerDisabledLine), 1U) << contents;
}

TEST_F(MainLoggingTest, NoAclWarningWhenAllowCidrsIsConfigured) {
  const auto log = root_ / "configured_acl.log";
  const std::string contents =
      RunUntilAccepting(WriteConfig(log, "network:\n  allow_cidrs:\n    - \"127.0.0.1/32\"\n"), log);
  EXPECT_NE(contents.find("server_started"), std::string::npos) << contents;
  EXPECT_EQ(contents.find("network_acl_empty"), std::string::npos) << contents;
}

TEST_F(MainLoggingTest, NoAclWarningWithTheDefaultAllowCidrs) {
  const auto log = root_ / "default_acl.log";
  const std::string contents = RunUntilAccepting(WriteConfig(log), log);
  EXPECT_NE(contents.find("server_started"), std::string::npos) << contents;
  EXPECT_EQ(contents.find("network_acl_empty"), std::string::npos) << contents;
}

TEST_F(MainLoggingTest, EachListenerAndThePoolLogTheirLifecycleOnce) {
  const auto log = root_ / "lifecycle.log";
  const std::string contents = RunUntilAccepting(WriteConfig(log), log);

  // TCP is enabled; WriteConfig disables HTTP and replication has no WAL. The Unix socket has no switch, so an
  // empty path writes no listener line at all.
  EXPECT_EQ(CountOf(contents, R"("event":"listener_started","listener":"tcp")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"listener_stopped","listener":"tcp")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"listener_started")"), 1U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"listener_stopped")"), 1U) << contents;
  for (const std::string listener : {"http", "replication"}) {
    EXPECT_EQ(CountOf(contents, R"("event":"listener_disabled","listener":")" + listener + "\""), 1U)
        << listener << "\n"
        << contents;
  }
  EXPECT_EQ(CountOf(contents, R"("event":"listener_disabled")"), 2U) << contents;
  EXPECT_EQ(CountOf(contents, R"("listener":"unix_socket")"), 0U) << contents;
  EXPECT_EQ(CountOf(contents, R"("event":"component_stopped","component":"thread_pool"})"), 1U) << contents;

  const auto stopped = contents.find(R"("event":"server_stopped")");
  ASSERT_NE(stopped, std::string::npos) << contents;
  const std::string line = contents.substr(stopped, contents.find('\n', stopped) - stopped);
  EXPECT_NE(line.find(R"("total_commands_processed":)"), std::string::npos) << line;
  EXPECT_NE(line.find(R"("total_connections_received":)"), std::string::npos) << line;
  EXPECT_EQ(CountOf(contents, R"("event":"server_stopped")"), 1U) << contents;
}

TEST_F(MainLoggingTest, EveryJsonLogLineIsOneObjectLedByTimeAndLevel) {
  // An empty allow list adds a warn line to the info lines of a normal start.
  const auto log = root_ / "json.log";
  const std::string contents = RunUntilAccepting(WriteConfig(log, "network:\n  allow_cidrs: []\n"), log);
  const auto lines = Lines(contents);
  ASSERT_GE(lines.size(), 3U) << contents;
  std::set<std::string> levels;
  for (const auto& line : lines) {
    EXPECT_NE(line.front(), '[') << line;
    EXPECT_TRUE(IsJsonLogLine(line));
    const auto parsed = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_object() && parsed.contains("level") && parsed["level"].is_string()) {
      levels.insert(parsed["level"].get<std::string>());
    }
  }
  EXPECT_EQ(levels.count("info"), 1U) << contents;
  EXPECT_EQ(levels.count("warn"), 1U) << contents;
}

TEST_F(MainLoggingTest, TextLogLinesNameTheLevelWithTheConfigurationWord) {
  const auto log = root_ / "text.log";
  const std::string contents =
      RunUntilAccepting(WriteConfig(log, "network:\n  allow_cidrs: []\n", {}, "  json: false\n"), log);
  const auto lines = Lines(contents);
  ASSERT_GE(lines.size(), 3U) << contents;
  static const std::regex kPrefix(std::string(R"(\[)") + kLineTime +
                                  R"(\] \[(trace|debug|info|warn|error)\] event=.*)");
  for (const auto& line : lines) {
    EXPECT_TRUE(std::regex_match(line, kPrefix)) << line;
  }
  EXPECT_NE(contents.find("] [warn] event="), std::string::npos) << contents;
}

TEST_F(MainLoggingTest, SwitchingLoggingJsonAtRuntimeSwitchesTheLineShape) {
  const auto log = root_ / "switch.log";
  const fs::path config = WriteConfig(log);
  std::string to_text;
  std::string to_json;
  RunServer(config, {}, [&] {
    to_text = Exchange("SET logging.json false\r\n");
    to_json = Exchange("SET logging.json true\r\n");
  });
  EXPECT_EQ(to_text, "OK SET\r\n");
  EXPECT_EQ(to_json, "OK SET\r\n");

  // Each switch logs its own variable_changed line in the shape it switched to.
  const auto lines = Lines(Read(log));
  size_t text_line = lines.size();
  size_t json_line = lines.size();
  for (size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].find("variable=logging.json value=false") != std::string::npos) {
      text_line = i;
    } else if (lines[i].find(R"("variable":"logging.json","value":"true")") != std::string::npos) {
      json_line = i;
    }
  }
  ASSERT_LT(text_line, json_line) << Read(log);
  ASSERT_LT(json_line, lines.size()) << Read(log);
  for (size_t i = 0; i < text_line; ++i) {
    EXPECT_TRUE(IsJsonLogLine(lines[i]));
  }
  EXPECT_EQ(lines[text_line].front(), '[') << lines[text_line];
  EXPECT_NE(lines[text_line].find("] [info] event=variable_changed"), std::string::npos) << lines[text_line];
  for (size_t i = json_line; i < lines.size(); ++i) {
    EXPECT_TRUE(IsJsonLogLine(lines[i]));
  }
}

TEST_F(MainLoggingTest, RepeatedConfigPathIsAnError) {
  const auto config = WriteConfig(root_ / "nvecd.log").string();
  for (const auto& args : {std::vector<std::string>{"-t", config, "-c", config},
                           std::vector<std::string>{"-t", "-c", config, "-c", config}}) {
    const auto result = RunCaptured(args);
    ASSERT_TRUE(WIFEXITED(result.status));
    EXPECT_EQ(WEXITSTATUS(result.status), 2);
    EXPECT_EQ(result.err, "nvecd: more than one configuration file given (see nvecd --help)\n");
  }
}

TEST_F(MainLoggingTest, UnknownOptionExitsTwo) {
  const auto result = RunCaptured({"--bogus"});
  ASSERT_TRUE(WIFEXITED(result.status));
  EXPECT_EQ(WEXITSTATUS(result.status), 2);
  EXPECT_EQ(result.err, "nvecd: unknown option '--bogus' (see nvecd --help)\n");
}

TEST_F(MainLoggingTest, UnknownOptionUsageErrorsExitTwo) {
  struct Row {
    std::vector<std::string> args;
    std::string message;
  };
  const std::string suffix = " (see nvecd --help)\n";
  const std::vector<Row> rows = {
      {{"-x"}, "nvecd: unknown option '-x'"},
      {{"-c=some.yaml"}, "nvecd: unknown option '-c=some.yaml'"},
      {{"-c"}, "nvecd: option '-c' requires a file path"},
      {{"--config"}, "nvecd: option '--config' requires a file path"},
      {{"--config="}, "nvecd: option '--config' requires a file path"},
      {{"a.yaml", "b.yaml"}, "nvecd: more than one configuration file given"},
      {{"-c", "a.yaml", "--config=b.yaml"}, "nvecd: more than one configuration file given"},
      {{"--config=a.yaml", "b.yaml"}, "nvecd: more than one configuration file given"},
      {{"-t"}, "nvecd: option '-t' requires a configuration file"},
      {{"--config-test"}, "nvecd: option '--config-test' requires a configuration file"},
  };
  for (const auto& row : rows) {
    std::string label;
    for (const auto& arg : row.args) {
      label += arg + " ";
    }
    SCOPED_TRACE(label);
    const auto result = RunCaptured(row.args);
    ASSERT_TRUE(WIFEXITED(result.status));
    EXPECT_EQ(WEXITSTATUS(result.status), 2);
    EXPECT_EQ(result.err, row.message + suffix);
    EXPECT_EQ(result.out.find("config_load"), std::string::npos) << "usage errors precede the configuration";
    EXPECT_EQ(result.out.find("server_starting"), std::string::npos) << "usage errors precede startup";
  }
}

TEST_F(MainLoggingTest, ConfigTestPrintsTheShowBlock) {
  const auto config_path = WriteConfig(root_ / "nvecd.log", "security:\n  requirepass: \"hunter2-secret\"\n");
  const auto result = RunCaptured({"-t", "-c", config_path.string()});
  ASSERT_TRUE(WIFEXITED(result.status));
  EXPECT_EQ(WEXITSTATUS(result.status), 0);
  EXPECT_EQ(result.err, "");

  auto loaded = nvecd::config::LoadConfig(config_path.string());
  ASSERT_TRUE(loaded) << loaded.error().message();
  auto shown = nvecd::config::FormatConfigForDisplay(*loaded);
  ASSERT_TRUE(shown) << shown.error().message();
  const std::string expected = "Configuration file is valid\n\n" + *shown;
  ASSERT_GE(result.out.size(), expected.size()) << result.out;
  EXPECT_EQ(result.out.substr(result.out.size() - expected.size()), expected);
  EXPECT_NE(result.out.find("requirepass: \"***\""), std::string::npos) << result.out;
  EXPECT_EQ(result.out.find("hunter2-secret"), std::string::npos) << result.out;
}

TEST_F(MainLoggingTest, ConfigEqualsFormIsAccepted) {
  const auto config_path = WriteConfig(root_ / "nvecd.log");
  const auto equals = RunCaptured({"-t", "--config=" + config_path.string()});
  ASSERT_TRUE(WIFEXITED(equals.status));
  EXPECT_EQ(WEXITSTATUS(equals.status), 0);
  EXPECT_NE(equals.out.find("Configuration file is valid\n\n"), std::string::npos) << equals.out;

  const auto separate = RunCaptured({"-t", "-c", config_path.string()});
  ASSERT_TRUE(WIFEXITED(separate.status));
  const auto block = [](const std::string& out) { return out.substr(out.find("Configuration file is valid\n")); };
  EXPECT_EQ(block(equals.out), block(separate.out));
}

TEST_F(MainLoggingTest, StartFailureIsPrintedToStderr) {
  // A regular file in the way: neither directory can be created beneath it.
  std::ofstream(root_ / "not_a_directory") << "x";
  const fs::path blocked = root_ / "not_a_directory" / "dir";
  const std::string reason = std::strerror(ENOTDIR);

  const auto snapshot = RunCaptured({"-c", WriteConfig(root_ / "nvecd.log", "", blocked).string()});
  ASSERT_TRUE(WIFEXITED(snapshot.status)) << "terminated by signal " << WTERMSIG(snapshot.status);
  EXPECT_EQ(WEXITSTATUS(snapshot.status), 1);
  EXPECT_EQ(snapshot.err, "Error: snapshot.dir " + blocked.string() + ": " + reason + "\n");

  const auto wal = RunCaptured(
      {"-c",
       WriteConfig(root_ / "nvecd.log", "wal:\n  enabled: true\n  dir: \"" + blocked.string() + "\"\n").string()});
  ASSERT_TRUE(WIFEXITED(wal.status)) << "terminated by signal " << WTERMSIG(wal.status);
  EXPECT_EQ(WEXITSTATUS(wal.status), 1);
  EXPECT_EQ(wal.err, "Error: wal.dir " + blocked.string() + ": " + reason + "\n");
}

TEST_F(MainLoggingTest, SecretsFromEnvironmentReachTheServer) {
  constexpr const char* kSecret = "env-only-secret-value";
  const auto config_path = WriteConfig(root_ / "nvecd.log");

  std::string authenticated;
  std::string wrong;
  const auto result = RunServer(config_path, {{"NVECD_SECURITY_REQUIREPASS", kSecret}}, [&] {
    wrong = Exchange("AUTH not-the-secret\r\n");
    authenticated = Exchange(std::string("AUTH ") + kSecret + "\r\n");
  });

  EXPECT_EQ(authenticated, "OK AUTH\r\n");
  EXPECT_EQ(wrong.rfind("ERROR ", 0), 0U) << wrong;
  // The line is emitted once logging is configured, so it lands in logging.file beside the other startup lines.
  const std::string log = Read(root_ / "nvecd.log");
  const auto line_start = log.find("config_secret_from_env");
  ASSERT_NE(line_start, std::string::npos) << log;
  const std::string line = log.substr(line_start, log.find('\n', line_start) - line_start);
  EXPECT_NE(line.find("security.requirepass"), std::string::npos) << line;
  EXPECT_NE(line.find("NVECD_SECURITY_REQUIREPASS"), std::string::npos) << line;
  EXPECT_LT(log.find("config_loaded"), line_start) << log;
  EXPECT_NE(result.out.find("config_secret_from_env"), std::string::npos) << result.out;
  EXPECT_EQ(result.out.find(kSecret), std::string::npos) << result.out;
  EXPECT_EQ(result.err.find(kSecret), std::string::npos) << result.err;
  EXPECT_EQ(log.find(kSecret), std::string::npos) << log;
}

TEST_F(MainLoggingTest, ConfigVerifyIsRootedAtTheConfigurationFilesDirectory) {
  const fs::path conf_dir = root_ / "conf";
  nvecd::test::CreatePrivateDirectories(conf_dir);
  const fs::path config_path = conf_dir / "a.yaml";
  fs::rename(WriteConfig(root_ / "nvecd.log"), config_path);
  constexpr const char* kCandidate = "api:\n  tcp:\n    port: 6820\n";
  std::ofstream(conf_dir / "b.yaml") << kCandidate;
  std::ofstream(root_ / "snapshots" / "b.yaml") << kCandidate;

  std::string beside_config;
  std::string in_snapshot_dir;
  RunServer(config_path, {}, [&] {
    beside_config = Exchange("CONFIG VERIFY " + (conf_dir / "b.yaml").string() + "\r\n");
    in_snapshot_dir = Exchange("CONFIG VERIFY " + (root_ / "snapshots" / "b.yaml").string() + "\r\n");
  });

  EXPECT_EQ(beside_config.rfind("+OK\r\n", 0), 0U) << beside_config;
  EXPECT_EQ(in_snapshot_dir.rfind("ERROR ", 0), 0U) << in_snapshot_dir;
  EXPECT_NE(in_snapshot_dir.find("Configuration file is not accessible"), std::string::npos) << in_snapshot_dir;
}
