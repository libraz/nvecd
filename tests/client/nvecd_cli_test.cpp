#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "canned_response_server.h"
#include "client/protocol_transport.h"
#include "config/config.h"
#include "server/command_table.h"
#include "server/nvecd_server.h"
#include "utils/response_words.h"
#include "version.h"

namespace {

struct CliRun {
  int exit_code = -1;
  std::string out;
  std::string err;
  std::string output;  ///< out followed by err
};

// Run the CLI with the given arguments, feeding it @p input on stdin and
// collecting stdout and stderr separately. stdin reaches end of file once @p input
// is written, so an interactive session ends without needing a quit command.
CliRun RunCliArgs(const std::vector<std::string>& args, const std::string& input = "") {
  int out_fds[2] = {-1, -1};
  int err_fds[2] = {-1, -1};
  int input_fds[2] = {-1, -1};
  if (::pipe(out_fds) != 0 || ::pipe(err_fds) != 0 || ::pipe(input_fds) != 0) {
    return {};
  }

  const pid_t child = ::fork();
  if (child == 0) {
    ::dup2(input_fds[0], STDIN_FILENO);
    ::dup2(out_fds[1], STDOUT_FILENO);
    ::dup2(err_fds[1], STDERR_FILENO);
    for (const int fd : {out_fds[0], out_fds[1], err_fds[0], err_fds[1], input_fds[0], input_fds[1]}) {
      ::close(fd);
    }
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(NVECD_CLI_PATH));
    for (const std::string& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(NVECD_CLI_PATH, argv.data());
    _exit(127);
  }
  ::close(out_fds[1]);
  ::close(err_fds[1]);
  ::close(input_fds[0]);
  if (child < 0) {
    ::close(out_fds[0]);
    ::close(err_fds[0]);
    ::close(input_fds[1]);
    return {};
  }
  if (!input.empty()) {
    (void)::write(input_fds[1], input.data(), input.size());
  }
  ::close(input_fds[1]);

  CliRun run;
  std::array<pollfd, 2> streams = {{{out_fds[0], POLLIN, 0}, {err_fds[0], POLLIN, 0}}};
  std::array<std::string*, 2> sinks = {&run.out, &run.err};
  size_t open_streams = streams.size();
  while (open_streams > 0 && ::poll(streams.data(), streams.size(), -1) > 0) {
    for (size_t index = 0; index < streams.size(); ++index) {
      if (streams[index].fd < 0 || streams[index].revents == 0) {
        continue;
      }
      std::array<char, 512> buffer{};
      const ssize_t received = ::read(streams[index].fd, buffer.data(), buffer.size());
      if (received > 0) {
        sinks[index]->append(buffer.data(), static_cast<size_t>(received));
      } else {
        ::close(streams[index].fd);
        streams[index].fd = -1;
        --open_streams;
      }
    }
  }
  run.output = run.out + run.err;

  int status = 0;
  if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
    return run;
  }
  run.exit_code = WEXITSTATUS(status);
  return run;
}

/**
 * @brief Loopback peer that accepts one connection, reads one request and drops it
 *
 * The listener closes before the connection does, so a client that reconnects
 * after seeing the drop is refused.
 */
class DroppingPeer {
 public:
  DroppingPeer() {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    // The CLI is forked from this process; an inherited listener would accept its reconnect.
    ::fcntl(listener_, F_SETFD, FD_CLOEXEC);
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t address_length = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
    if (listener_ < 0 || ::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener_, 1) != 0 ||
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &address_length) != 0) {
      return;
    }
    port_ = ntohs(address.sin_port);
    worker_ = std::thread([this]() {
      const int connection = ::accept(listener_, nullptr, nullptr);
      ::close(listener_);
      if (connection >= 0) {
        std::array<char, 256> buffer{};
        (void)::recv(connection, buffer.data(), buffer.size(), 0);
        ::close(connection);
      }
    });
  }

  ~DroppingPeer() {
    if (worker_.joinable()) {
      worker_.join();
    } else if (listener_ >= 0) {
      ::close(listener_);
    }
  }

  DroppingPeer(const DroppingPeer&) = delete;
  DroppingPeer& operator=(const DroppingPeer&) = delete;
  DroppingPeer(DroppingPeer&&) = delete;
  DroppingPeer& operator=(DroppingPeer&&) = delete;

  [[nodiscard]] uint16_t Port() const { return port_; }

 private:
  int listener_ = -1;
  uint16_t port_ = 0;
  std::thread worker_;
};

/// A loopback port nothing listens on: bound once, then released.
uint16_t RefusedPort() {
  const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t address_length = sizeof(address);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  (void)::bind(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  (void)::getsockname(probe, reinterpret_cast<sockaddr*>(&address), &address_length);
  ::close(probe);
  return ntohs(address.sin_port);
}

/// Positional arguments of a synopsis before and after its options slot; all of them come before when it has none.
std::pair<std::string, std::string> SplitAtOptionsSlot(std::string_view synopsis) {
  const size_t slot = synopsis.find(nvecd::server::command_table::kOptionsSlot);
  if (slot == std::string_view::npos) {
    return {std::string(synopsis), ""};
  }
  const auto trim = [](std::string_view text) {
    while (!text.empty() && text.front() == ' ') {
      text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
      text.remove_suffix(1);
    }
    return std::string(text);
  };
  return {trim(synopsis.substr(0, slot)),
          trim(synopsis.substr(slot + nvecd::server::command_table::kOptionsSlot.size()))};
}

/// The help text of one command form, as nvecd-cli renders it from the command table.
std::string ExpectedHelpLine(const nvecd::server::command_table::CommandSpec& spec) {
  const auto [before, after] = SplitAtOptionsSlot(spec.synopsis);
  std::string text(spec.verb);
  for (const std::string_view part : {spec.subcommand, std::string_view(before)}) {
    if (!part.empty()) {
      text.append(" ").append(part);
    }
  }
  for (const auto& option : nvecd::server::command_table::kSearchOptions) {
    if ((spec.search_options & option.bit) != 0) {
      text.append(" [").append(option.name).append("=").append(option.value_hint).append("]");
    }
  }
  std::istringstream extra{std::string(spec.extra_options)};
  for (std::string name; extra >> name;) {
    text.append(" [").append(name).append("=<value>]");
  }
  if (!after.empty()) {
    text.append(" ").append(after);
  }
  return text;
}

int RunCli(uint16_t port, const char* password) {
  const pid_t child = ::fork();
  if (child == 0) {
    const int null_fd = ::open("/dev/null", O_WRONLY);
    if (null_fd >= 0) {
      ::dup2(null_fd, STDOUT_FILENO);
      ::dup2(null_fd, STDERR_FILENO);
      ::close(null_fd);
    }
    ::setenv("NVECD_CLI_TEST_PASSWORD", password, 1);
    const std::string port_text = std::to_string(port);
    ::execl(NVECD_CLI_PATH, NVECD_CLI_PATH, "-h", "127.0.0.1", "-p", port_text.c_str(), "--password-env",
            "NVECD_CLI_TEST_PASSWORD", "VECSET", "cli-auth-item", "1", "0", "0", nullptr);
    _exit(127);
  }
  if (child < 0) {
    return -1;
  }
  int status = 0;
  if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
}

TEST(NvecdCliTest, OneShotSecretAuthAndCommandUseOneConnection) {
  std::array<char, 40> directory_template{};
  const std::string template_text = "/tmp/nvecd-cli-test.XXXXXX";
  std::copy(template_text.begin(), template_text.end(), directory_template.begin());
  char* directory = ::mkdtemp(directory_template.data());
  ASSERT_NE(directory, nullptr);

  nvecd::config::Config config;
  config.api.tcp.port = 0;
  config.api.http.enabled = false;
  config.security.requirepass = "correct-password";
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.vectors.index_presize_dimension = 3;
  config.snapshot.dir = directory;
  config.snapshot.mode = "lock";

  {
    nvecd::server::NvecdServer server(config);
    const auto started = server.Start();
    ASSERT_TRUE(started) << started.error().message();
    ASSERT_GT(server.GetPort(), 0);

    EXPECT_EQ(RunCli(server.GetPort(), "wrong-password"), 1);
    EXPECT_EQ(RunCli(server.GetPort(), "correct-password"), 0);
    server.Stop();
  }

  std::filesystem::remove_all(directory);
}

TEST(NvecdCliTest, ARefusedDebugCommandLeavesTheNextSearchReadable) {
  // Framing comes from each reply's first line, so a refused DEBUG ON cannot
  // make the next search wait for a block; it prints its results at once.
  nvecd::testing::CannedResponseServer server({"(error) debug refused\r\n", "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "DEBUG ON\nSIM item 1 mode=vectors\n");

  EXPECT_EQ(run.output.find("SERVER_TIMEOUT"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("item (score: 0.9000)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, DebugBlockAfterSearchResultsIsPrintedVerbatim) {
  nvecd::testing::CannedResponseServer server(
      {"OK DEBUG_ON\r\n",
       "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 2\r\nvector_score: 0.5\r\nevent_score: 0.25\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "DEBUG ON\nSIM item 1 mode=vectors\n");

  EXPECT_NE(run.output.find("item (score: 0.9000)"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("# DEBUG 2"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("vector_score: 0.5"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("event_score: 0.25"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, PrintsTheExploreBlock) {
  nvecd::testing::CannedResponseServer server({
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLAIN 1\r\nitem event_score=2\r\n# EXPLORE 2\r\ncold1 0.61\r\ncold2 "
      "0.4\r\nEND\r\n",
      "OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n",
      "OK RESULTS 1\r\npopular 12.5\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                                "REC reader 3 explain=on explore=0.5:3\nREC nobody 3 explore=0.5:3\nTOP 1\n");

  EXPECT_EQ(run.output.find("SERVER_TIMEOUT"), std::string::npos) << run.output;
  const size_t result = run.output.find("1) item (score: 0.9)");
  const size_t explain = run.output.find("# EXPLAIN 1\nitem event_score=2\n");
  const size_t explore = run.output.find("# EXPLORE 2\n1) cold1 (score: 0.61)\n2) cold2 (score: 0.4)\n");
  ASSERT_NE(result, std::string::npos) << run.output;
  ASSERT_NE(explain, std::string::npos) << run.output;
  ASSERT_NE(explore, std::string::npos) << run.output;
  EXPECT_LT(result, explain);
  EXPECT_LT(explain, explore);
  EXPECT_NE(run.output.find("(0 results)\n# EXPLORE 0\n"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("1) popular (score: 12.5)"), std::string::npos) << run.output;
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{
                                   "REC reader 3 explain=on explore=0.5:3\n",
                                   "REC nobody 3 explore=0.5:3\n",
                                   "TOP 1\n",
                               }));
}

TEST(NvecdCliTest, DebugStateDoesNotChangeFramingAcrossWhitespaceVariantsAndCommands) {
  // A search reply is read whole with or without a DEBUG block, whatever DEBUG
  // spelling came before, and the reply after it is unaffected.
  nvecd::testing::CannedResponseServer server({
      "OK DEBUG_ON\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 1\r\nmode: vectors\r\nEND\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n",
      "OK DEBUG_OFF\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 1\r\nmode: popularity\r\nEND\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n",
      "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                 "DEBUG\tON\nSIM item 1 mode=vectors\nSIM item 1 mode=vectors\nDEBUG  OFF\nSIM item 1 mode=vectors\n"
                 "TOP 1\nREC reader 1\n");

  EXPECT_EQ(run.output.find("SERVER_TIMEOUT"), std::string::npos) << run.output;
  EXPECT_NE(run.out.find("Debug mode enabled\n"), std::string::npos) << run.output;
  EXPECT_NE(run.out.find("Debug mode disabled\n"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("mode: vectors"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("mode: popularity"), std::string::npos) << run.output;
  constexpr std::string_view kResultLine = "item (score: 0.9000)";
  size_t found = 0;
  for (size_t at = run.output.find(kResultLine); at != std::string::npos;
       at = run.output.find(kResultLine, at + kResultLine.size())) {
    ++found;
  }
  EXPECT_EQ(found, 5U) << run.output;
  EXPECT_EQ(run.output.find("Invalid search response"), std::string::npos) << run.output;
  EXPECT_EQ(server.Commands().size(), 7U);
}

TEST(NvecdCliTest, SearchPrintingFollowsTheReplyNotTheCommand) {
  // A RESULTS reply is printed as a search whichever command produced it, and
  // the END line is not printed.
  nvecd::testing::CannedResponseServer server({"OK RESULTS 1\r\nEND 0.5\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "INFO"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_NE(run.output.find("(1 results)\n1) END (score: 0.5)\n"), std::string::npos) << run.output;
  EXPECT_EQ(run.output.find("\nEND\n"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, MalformedSearchResultHasNonzeroExitStatus) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 1\r\nitem not-a-score\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "SIMV", "1", "0.5"});
  EXPECT_EQ(run.exit_code, 3) << run.output;
  EXPECT_NE(run.err.find("(error) Invalid search response"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ABareErrorReplyIsPrintedWithoutCrashing) {
  nvecd::testing::CannedResponseServer server({"ERROR\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "INFO"});
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_EQ(run.err, "(error) ERROR\n") << run.output;
  EXPECT_EQ(run.out, "") << run.output;
}

TEST(NvecdCliTest, AnErrorReplyKeepsItsClassToken) {
  nvecd::testing::CannedResponseServer server({"ERROR NOTFOUND Item not found: missing\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "SIM", "missing", "5"});
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_EQ(run.err, "(error) NOTFOUND Item not found: missing\n") << run.output;
  EXPECT_EQ(run.out, "") << run.output;
}

TEST(NvecdCliTest, ConnectsOverAUnixSocket) {
  const std::string path = nvecd::testing::CannedResponseServer::UniqueUnixSocketPath();
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"}, false, std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(server.Listening());

  const CliRun run = RunCliArgs({"-s", path, "PING"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(run.out, "pong\n") << run.output;
  ASSERT_EQ(server.Commands().size(), 1U);
  EXPECT_EQ(server.Commands()[0], "PING\n");
}

TEST(NvecdCliTest, SocketAndHostAreMutuallyExclusive) {
  const CliRun with_host = RunCliArgs({"-s", "/tmp/nvecd-never-created.sock", "-h", "127.0.0.1", "PING"});
  EXPECT_EQ(with_host.exit_code, 2) << with_host.output;
  EXPECT_EQ(with_host.err, "nvecd-cli: -s cannot be combined with -h or -p\n") << with_host.output;

  const CliRun with_port = RunCliArgs({"-p", "1", "-s", "/tmp/nvecd-never-created.sock", "PING"});
  EXPECT_EQ(with_port.exit_code, 2) << with_port.output;
  EXPECT_EQ(with_port.err, "nvecd-cli: -s cannot be combined with -h or -p\n") << with_port.output;
}

TEST(NvecdCliTest, DumpInfoPrintsTheWholeBlockAndTheNextReplyStaysAligned) {
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n", "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                                "DUMP INFO /tmp/snap.dmp\nSIM item 1 mode=vectors\n");

  EXPECT_NE(run.out.find("DUMP_INFO /tmp/snap.dmp\nversion: 1\nstores: 3\nEND\n"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("item (score: 0.9000)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ReplicationStatusPrintsTheWholeSectionAndTheNextReplyStaysAligned) {
  nvecd::testing::CannedResponseServer server(
      {"OK REPLICATION_STATUS\n\n# Replication\nrole: primary\n"
       "replica0: addr=10.0.0.2:7001,state=streaming,acked_sequence=4,lag_records=0,lag_ms=0\nEND\r\n",
       "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                                "REPLICATION STATUS\nSIM item 1 mode=vectors\n");

  EXPECT_NE(run.output.find("replica0: addr=10.0.0.2:7001"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("item (score: 0.9000)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, OneShotRefusesEmptyArgumentsAndEmbeddedLineBreaks) {
  nvecd::testing::CannedResponseServer server({"OK first\r\n"});
  ASSERT_GT(server.Port(), 0);
  const std::string port = std::to_string(server.Port());

  // The empty argument would otherwise vanish from the joined line and shift
  // the vector components onto the id.
  const CliRun empty = RunCliArgs({"-h", "127.0.0.1", "-p", port, "VECSET", "", "1", "0", "0"});
  EXPECT_EQ(empty.exit_code, 2) << empty.output;
  EXPECT_EQ(empty.err, "nvecd-cli: empty command argument\n") << empty.output;

  const CliRun injected = RunCliArgs({"-h", "127.0.0.1", "-p", port, "INFO\nVECDEL victim"});
  EXPECT_EQ(injected.exit_code, 2) << injected.output;
  EXPECT_NE(injected.err.find("cannot carry"), std::string::npos) << injected.output;
  // Both are refused before connecting.
  EXPECT_EQ(server.Accepted(), 0U);
}

TEST(NvecdCliTest, ASilentServerIsReportedAsATimeoutNotAsAGenericReceiveFailure) {
  // The CLI has to call the same condition a timeout that the client library
  // reports as a timeout error code. A receive deadline expires as EAGAIN on
  // some platforms and as ETIMEDOUT on others, so recognising only one of them
  // makes the two surfaces disagree about what happened.
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listener, 0);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener, 1), 0);
  socklen_t address_length = sizeof(address);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);
  const uint16_t port = ntohs(address.sin_port);

  std::thread peer([listener]() {
    const int connection = ::accept(listener, nullptr, nullptr);
    if (connection >= 0) {
      std::array<char, 64> buffer{};
      (void)::recv(connection, buffer.data(), buffer.size(), 0);  // Take the command, answer nothing
      (void)::recv(connection, buffer.data(), buffer.size(), 0);  // Wait for the CLI to give up
      ::close(connection);
    }
    ::close(listener);
  });

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(port), "INFO"});
  EXPECT_EQ(run.exit_code, 3) << run.output;
  EXPECT_NE(run.err.find("(error) SERVER_TIMEOUT"), std::string::npos) << run.output;
  peer.join();
}

TEST(NvecdCliTest, AServerClosingMidFrameIsReportedAsAnIncompleteFrame) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 2\r\nitem 0.9\r\n"}, true);
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "SIM", "item", "2"});
  EXPECT_EQ(run.exit_code, 3) << run.output;
  EXPECT_NE(run.err.find("(error) Protocol response ended before its frame was complete"), std::string::npos)
      << run.output;
}

TEST(NvecdCliTest, AReplyPastTheBufferLimitIsRefusedWithTheLimitInMiB) {
  nvecd::testing::FloodingPeer peer(nvecd::client::transport::kMaxBufferedResponseBytes);
  ASSERT_GT(peer.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(peer.Port()), "INFO"});
  EXPECT_EQ(run.exit_code, 3) << run.output;
  EXPECT_NE(run.err.find("(error) Protocol response exceeds 64 MiB limit"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, HostOptionAcceptsAHostnameAndNamesAResolutionFailure) {
  std::array<char, 40> directory_template{};
  const std::string template_text = "/tmp/nvecd-cli-host.XXXXXX";
  std::copy(template_text.begin(), template_text.end(), directory_template.begin());
  char* directory = ::mkdtemp(directory_template.data());
  ASSERT_NE(directory, nullptr);

  nvecd::config::Config config;
  config.api.tcp.port = 0;
  config.api.http.enabled = false;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.vectors.index_presize_dimension = 3;
  config.snapshot.dir = directory;
  config.snapshot.mode = "lock";

  {
    nvecd::server::NvecdServer server(config);
    const auto started = server.Start();
    ASSERT_TRUE(started) << started.error().message();
    ASSERT_GT(server.GetPort(), 0);

    const std::string port_text = std::to_string(server.GetPort());

    // -h is documented as a hostname and the usage text's own example passes
    // "localhost", so a name has to connect exactly as a numeric address does.
    const CliRun by_name = RunCliArgs({"-h", "localhost", "-p", port_text, "INFO"});
    EXPECT_EQ(by_name.exit_code, 0) << by_name.output;
    const CliRun by_address = RunCliArgs({"-h", "127.0.0.1", "-p", port_text, "INFO"});
    EXPECT_EQ(by_address.exit_code, 0) << by_address.output;

    // The .invalid top-level domain is reserved precisely so it never resolves.
    const CliRun unresolvable = RunCliArgs({"-h", "nvecd-no-such-host.invalid", "-p", port_text, "INFO"});
    EXPECT_EQ(unresolvable.exit_code, 3) << unresolvable.output;
    EXPECT_NE(unresolvable.err.find("Failed to resolve host"), std::string::npos) << unresolvable.output;
    EXPECT_EQ(unresolvable.output.find("Invalid address"), std::string::npos) << unresolvable.output;

    server.Stop();
  }

  std::filesystem::remove_all(directory);
}

TEST(NvecdCliTest, ExitStatusFollowsTheModeOutputAndErrorSourceMatrix) {
  // Pairwise over mode x output x error source. An interactive session keeps
  // going after a server error and ends 0 at end of input.
  enum class Source { kNone, kUsage, kServer, kTransport };
  struct Row {
    bool one_shot;
    bool raw;
    Source source;
    int exit_code;
  };
  constexpr std::array<Row, 9> kRows = {{
      {true, false, Source::kTransport, 3},
      {false, true, Source::kUsage, 2},
      {false, false, Source::kServer, 0},
      {true, true, Source::kServer, 1},
      {true, true, Source::kNone, 0},
      {false, true, Source::kTransport, 3},
      {false, false, Source::kNone, 0},
      {true, true, Source::kUsage, 2},
      {true, false, Source::kUsage, 2},
  }};
  constexpr std::string_view kSearchReply = "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n";
  constexpr std::string_view kErrorReply = "ERROR GONE Item is deleted: item42\r\n";

  for (size_t index = 0; index < kRows.size(); ++index) {
    const Row& row = kRows[index];
    SCOPED_TRACE("row " + std::to_string(index) + (row.one_shot ? " one-shot" : " interactive") +
                 (row.raw ? " raw" : " human"));
    nvecd::testing::CannedResponseServer server(
        {std::string(row.source == Source::kServer ? kErrorReply : kSearchReply)});
    std::optional<DroppingPeer> peer;
    if (row.source == Source::kTransport) {
      peer.emplace();
    }
    const uint16_t port = peer ? peer->Port() : server.Port();
    ASSERT_GT(port, 0);

    std::vector<std::string> args = {"-h", "127.0.0.1", "-p", std::to_string(port)};
    if (row.raw) {
      args.emplace_back("--raw");
    }
    if (row.source == Source::kUsage) {
      args.emplace_back("--bogus");
    }
    if (row.one_shot) {
      args.insert(args.end(), {"SIM", "item42", "5"});
    }
    const CliRun run = RunCliArgs(args, row.one_shot ? "" : "SIM item42 5\n");

    EXPECT_EQ(run.exit_code, row.exit_code) << run.output;
    switch (row.source) {
      case Source::kNone:
        EXPECT_EQ(run.err.find("(error)"), std::string::npos) << run.output;
        if (row.raw) {
          EXPECT_NE(run.out.find(kSearchReply), std::string::npos) << run.output;
        } else {
          EXPECT_NE(run.out.find("(1 results)\n1) item (score: 0.9000)\n"), std::string::npos) << run.output;
        }
        break;
      case Source::kUsage:
        EXPECT_EQ(run.err, "nvecd-cli: unknown option '--bogus' (see nvecd-cli --help)\n") << run.output;
        EXPECT_EQ(run.out, "") << run.output;
        EXPECT_EQ(server.Accepted(), 0U);
        break;
      case Source::kServer:
        EXPECT_NE(run.err.find(row.raw ? std::string(kErrorReply) : "(error) GONE Item is deleted: item42\n"),
                  std::string::npos)
            << run.output;
        EXPECT_EQ(run.out.find("GONE"), std::string::npos) << run.output;
        break;
      case Source::kTransport:
        EXPECT_NE(run.err.find("(error) SERVER_DISCONNECTED"), std::string::npos) << run.output;
        if (!row.one_shot) {
          EXPECT_NE(run.err.find("Connection to server lost"), std::string::npos) << run.output;
          EXPECT_NE(run.err.find("Reconnect failed"), std::string::npos) << run.output;
        }
        break;
    }
  }
}

TEST(NvecdCliTest, ExitStatusOfAFlagErrorIsTwoAndNamesTheFlag) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);
  const std::string port = std::to_string(server.Port());

  struct Case {
    std::vector<std::string> args;
    std::string err;
  };
  const std::vector<Case> cases = {
      {{"-p", "0", "INFO"}, "nvecd-cli: -p: Invalid port: 0 (must be 1 to 65535)\n"},
      {{"--port", "65536", "INFO"}, "nvecd-cli: --port: Invalid port: 65536 (must be 1 to 65535)\n"},
      {{"-p", "x1", "INFO"}, "nvecd-cli: -p: Invalid port: x1 (must be 1 to 65535)\n"},
      {{"-p", port, "--retry", "-1", "INFO"},
       "nvecd-cli: --retry: Invalid retry count: -1 (must be 0 to 2147483647)\n"},
      {{"-p", port, "--retry"}, "nvecd-cli: --retry requires a value\n"},
      {{"-p", port, "--host"}, "nvecd-cli: --host requires a value\n"},
      {{"-p", port, "-s", "", "INFO"}, "nvecd-cli: -s requires a value\n"},
      {{"-p", port, "--password-file", "/nonexistent", "--password-env", "HOME", "INFO"},
       "nvecd-cli: --password-file and --password-env are mutually exclusive\n"},
      {{"-p", port, "--password-env", "NVECD_CLI_TEST_UNSET_VARIABLE", "INFO"},
       "nvecd-cli: --password-env: environment variable is not set\n"},
  };
  for (const Case& test_case : cases) {
    const CliRun run = RunCliArgs(test_case.args);
    EXPECT_EQ(run.exit_code, 2) << run.output;
    EXPECT_EQ(run.err, test_case.err);
    EXPECT_EQ(run.out, "") << run.output;
  }
  EXPECT_EQ(server.Accepted(), 0U);
}

TEST(NvecdCliTest, ExitStatusIsThreeWhenTheServerRefusesTheConnection) {
  const CliRun one_shot = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(RefusedPort()), "INFO"});
  EXPECT_EQ(one_shot.exit_code, 3) << one_shot.output;
  EXPECT_NE(one_shot.err.find("Connection failed"), std::string::npos) << one_shot.output;

  const CliRun interactive = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(RefusedPort())}, "INFO\n");
  EXPECT_EQ(interactive.exit_code, 3) << interactive.output;
}

TEST(NvecdCliTest, ExitStatusShowsALaterRetryOverridesWaitReady) {
  // --retry 0 after --wait-ready leaves a single attempt, so a refusal fails at once.
  const CliRun run =
      RunCliArgs({"--wait-ready", "--retry", "0", "-h", "127.0.0.1", "-p", std::to_string(RefusedPort()), "INFO"});
  EXPECT_EQ(run.exit_code, 3) << run.output;
  EXPECT_EQ(run.err.find("Retrying"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ExitStatusIsZeroAfterAnInteractiveSessionReconnects) {
  // The first session drops mid-reply; the reconnect reaches the second, and
  // the dropped command is not sent again.
  nvecd::testing::CannedResponseServer server(std::vector<nvecd::testing::CannedResponseServer::Session>{
      {{"OK RESULTS 2\r\nitem 0.9000\r\n"}, true},
      {{"OK pong\r\n"}, false},
  });
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "SIM item 2\nPING\n");
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_NE(run.err.find("Connection to server lost"), std::string::npos) << run.output;
  EXPECT_NE(run.err.find("Reconnected"), std::string::npos) << run.output;
  EXPECT_NE(run.out.find("pong\n"), std::string::npos) << run.output;
  EXPECT_EQ(server.Accepted(), 2U);
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"SIM item 2\n", "PING\n"}));
}

TEST(NvecdCliTest, UnknownFlagIsRefusedBeforeConnecting) {
  for (const std::string flag : {"--bogus", "-x", "-", "--Raw"}) {
    const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(RefusedPort()), flag, "INFO"});
    EXPECT_EQ(run.exit_code, 2) << run.output;
    EXPECT_EQ(run.err, "nvecd-cli: unknown option '" + flag + "' (see nvecd-cli --help)\n");
    EXPECT_EQ(run.out, "") << run.output;
  }
}

TEST(NvecdCliTest, UnknownFlagAfterDoubleDashIsPartOfTheCommand) {
  nvecd::testing::CannedResponseServer server({"OK fine\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "--", "--bogus", "-x"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"--bogus -x\n"}));
}

TEST(NvecdCliTest, UnknownFlagCheckLeavesTheLongFormsAccepted) {
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"});
  ASSERT_GT(server.Port(), 0);
  const CliRun tcp = RunCliArgs({"--host", "127.0.0.1", "--port", std::to_string(server.Port()), "PING"});
  EXPECT_EQ(tcp.exit_code, 0) << tcp.output;
  EXPECT_EQ(tcp.out, "pong\n") << tcp.output;

  const std::string path = nvecd::testing::CannedResponseServer::UniqueUnixSocketPath();
  nvecd::testing::CannedResponseServer unix_server({"OK pong\r\n"}, false, std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(unix_server.Listening());
  const CliRun unix_socket = RunCliArgs({"--socket", path, "PING"});
  EXPECT_EQ(unix_socket.exit_code, 0) << unix_socket.output;
  EXPECT_EQ(unix_socket.out, "pong\n") << unix_socket.output;
}

TEST(NvecdCliTest, VersionPrintsTheProjectVersion) {
  const CliRun run = RunCliArgs({"--version"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(run.out, "nvecd-cli " + nvecd::Version::String() + "\n");
}

TEST(NvecdCliTest, RawModePrintsEachReplyByteForByte) {
  const std::vector<std::string> replies = {
      "OK RESULTS 2\r\nitem 0.9000\r\nother 12.5000\r\n# DEBUG 1\r\nmode: vectors\r\nEND\r\n",
      "OK DEBUG_ON\r\n",
      "OK VARIABLES 1\r\ncache.enabled: true (mutable)\r\nEND\r\n",
      "+OK\r\nline\r\nEND\r\n",
  };
  nvecd::testing::CannedResponseServer server(replies);
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"--raw", "-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                                "SIM item 2\nDEBUG ON\nGET cache.enabled\nPING\n");
  EXPECT_EQ(run.exit_code, 0) << run.output;
  size_t at = 0;
  for (const std::string& reply : replies) {
    const size_t found = run.out.find(reply, at);
    ASSERT_NE(found, std::string::npos) << reply << "\n" << run.output;
    at = found + reply.size();
  }
  EXPECT_EQ(run.err.find("(error)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, RawModeOneShotOutputIsExactlyTheReply) {
  constexpr std::string_view kReply = "OK CTXGET 1\r\nitem 60 1730000010\r\nEND\r\n";
  nvecd::testing::CannedResponseServer server({std::string(kReply)});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"--raw", "-h", "127.0.0.1", "-p", std::to_string(server.Port()), "CTXGET", "ctx"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(run.out, kReply);
}

TEST(NvecdCliTest, RawModeWritesAServerErrorVerbatimToStderr) {
  nvecd::testing::CannedResponseServer server({"ERROR GONE Item is deleted: item42\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"--raw", "-h", "127.0.0.1", "-p", std::to_string(server.Port()), "SIM", "item42", "5"});
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_EQ(run.err, "ERROR GONE Item is deleted: item42\r\n");
  EXPECT_EQ(run.out, "");
}

TEST(NvecdCliTest, GetPrintsTheValueAlone) {
  nvecd::testing::CannedResponseServer server({"OK VARIABLES 1\r\ncache.enabled: true (mutable)\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "GET", "cache.enabled"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(run.out, "true\n");
}

TEST(NvecdCliTest, StatusRepliesFollowTheReplyWordTable) {
  // A word with a table row shows its text; any other word shows itself, and block bodies stay verbatim.
  std::vector<std::string> replies;
  std::string input;
  std::string expected;
  for (const auto& entry : nvecd::utils::kReplyWordTexts) {
    replies.push_back("OK " + std::string(entry.word) + "\r\n");
    input += "PING\n";
    expected += std::string(entry.text) + "\n";
  }
  // A translated word followed by more text keeps that text.
  static_assert(nvecd::utils::kReplyWordTexts[0].word == nvecd::utils::kReplyDebugOn);
  replies.insert(replies.end(), {"OK " + std::string(nvecd::utils::kReplyDebugOn) + " extra\r\n", "OK SET\r\n",
                                 "OK DUMP_SAVED /tmp/a.nvec\r\n", "OK\r\n",
                                 "OK VARIABLES 1\r\ncache.enabled: true (mutable)\r\nEND\r\n", "+OK\r\nEND\r\n"});
  input += "PING\nSET cache.ttl_sec 600\nDUMP SAVE /tmp/a.nvec\nPING\nSHOW VARIABLES LIKE cache.enabled\nPING\n";
  nvecd::testing::CannedResponseServer server(replies);
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, input);
  EXPECT_EQ(run.exit_code, 0) << run.output;
  size_t at = 0;
  for (const std::string& text :
       {expected, std::string(nvecd::utils::kReplyWordTexts[0].text) + " extra\n", std::string("SET\n"),
        std::string("DUMP_SAVED /tmp/a.nvec\n"), std::string("OK\n"),
        std::string("VARIABLES 1\ncache.enabled: true (mutable)\nEND\n"), std::string("+OK\nEND\n")}) {
    const size_t found = run.out.find(text, at);
    ASSERT_NE(found, std::string::npos) << text << "\n" << run.output;
    at = found + text.size();
  }
  EXPECT_EQ(run.out.find('\r'), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ReplyWordTableKeysAreWordsTheServerSends) {
  // Each row names the command that makes the server answer with its word.
  const std::vector<std::pair<std::string_view, std::string>> producers = {
      {nvecd::utils::kReplyDebugOn, "DEBUG ON"},
      {nvecd::utils::kReplyDebugOff, "DEBUG OFF"},
  };
  const auto& table = nvecd::utils::kReplyWordTexts;
  for (size_t i = 0; i < table.size(); ++i) {
    EXPECT_FALSE(table[i].word.empty()) << i;
    EXPECT_FALSE(table[i].text.empty()) << table[i].word;
    for (size_t j = i + 1; j < table.size(); ++j) {
      EXPECT_NE(table[i].word, table[j].word) << "duplicate key " << table[i].word;
    }
  }

  std::array<char, 40> directory_template{};
  const std::string template_text = "/tmp/nvecd-cli-words.XXXXXX";
  std::copy(template_text.begin(), template_text.end(), directory_template.begin());
  char* directory = ::mkdtemp(directory_template.data());
  ASSERT_NE(directory, nullptr);
  nvecd::config::Config config;
  config.api.tcp.port = 0;
  config.api.http.enabled = false;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.vectors.index_presize_dimension = 3;
  config.snapshot.dir = directory;
  config.snapshot.mode = "lock";
  {
    nvecd::server::NvecdServer server(config);
    const auto started = server.Start();
    ASSERT_TRUE(started) << started.error().message();
    for (const auto& entry : table) {
      const auto producer = std::find_if(producers.begin(), producers.end(),
                                         [&entry](const auto& candidate) { return candidate.first == entry.word; });
      ASSERT_NE(producer, producers.end()) << "no command known to produce " << entry.word;
      std::vector<std::string> args = {"--raw", "-h", "127.0.0.1", "-p", std::to_string(server.GetPort())};
      std::istringstream words(producer->second);
      for (std::string word; words >> word;) {
        args.push_back(word);
      }
      const CliRun run = RunCliArgs(args);
      EXPECT_EQ(run.exit_code, 0) << run.output;
      EXPECT_EQ(run.out, "OK " + std::string(entry.word) + "\r\n") << producer->second;
    }
    server.Stop();
  }
  std::filesystem::remove_all(directory);
}

TEST(NvecdCliTest, SearchScoresKeepTheServerText) {
  nvecd::testing::CannedResponseServer server(
      {"OK RESULTS 2\r\nitem 7150.0000\r\nother 0.9000\r\n# EXPLORE 1\r\ncold 0.6100\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "REC", "ctx", "2"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_EQ(
      run.out,
      "(2 results)\n1) item (score: 7150.0000)\n2) other (score: 0.9000)\n# EXPLORE 1\n1) cold (score: 0.6100)\n");
}

TEST(NvecdCliTest, GeneratedHelpListsEveryCommandFormWithItsOptions) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun interactive = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  const CliRun usage = RunCliArgs({"--help"});
  EXPECT_EQ(usage.exit_code, 0) << usage.output;
  for (const auto& spec : nvecd::server::command_table::kCommands) {
    const std::string line = "  " + ExpectedHelpLine(spec) + "\n";
    EXPECT_NE(interactive.out.find(line), std::string::npos) << "help lacks " << line << interactive.output;
    EXPECT_NE(usage.out.find(line), std::string::npos) << "--help lacks " << line << usage.output;
  }
  for (const auto& option : nvecd::server::command_table::kSearchOptions) {
    const std::string text = " [" + std::string(option.name) + "=";
    EXPECT_NE(interactive.out.find(text), std::string::npos) << option.name;
  }
  EXPECT_TRUE(server.Commands().empty());
}

TEST(NvecdCliTest, GeneratedHelpPutsOptionsAtTheOptionsSlot) {
  const CliRun usage = RunCliArgs({"--help"});
  size_t slotted = 0;
  for (const auto& spec : nvecd::server::command_table::kCommands) {
    if (spec.synopsis.find(nvecd::server::command_table::kOptionsSlot) == std::string_view::npos) {
      continue;
    }
    ++slotted;
    const std::string line = "  " + ExpectedHelpLine(spec) + "\n";
    EXPECT_NE(usage.out.find(line), std::string::npos) << line << usage.output;
    // The positional arguments after the slot close the line, after every option.
    const std::string after = SplitAtOptionsSlot(spec.synopsis).second;
    EXPECT_GT(line.rfind(" " + after + "\n"), line.rfind(']')) << line;
  }
  EXPECT_EQ(usage.out.find(nvecd::server::command_table::kOptionsSlot), std::string::npos) << usage.output;
  EXPECT_GT(slotted, 0U);
}

TEST(NvecdCliTest, GeneratedHelpUsageAlsoListsEveryFlag) {
  const CliRun usage = RunCliArgs({"--help"});
  for (const std::string_view flag : {"--password-file FILE", "--password-env NAME", "--wait-ready", "--raw",
                                      "--version", "-h, --host HOST", "-p, --port PORT", "-s, --socket PATH"}) {
    EXPECT_NE(usage.out.find(flag), std::string::npos) << flag;
  }
}

TEST(NvecdCliTest, GeneratedHelpAndQuitIgnoreLetterCase) {
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "HeLp\nQUIT\nPING\n");
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_NE(run.out.find("Commands:\n"), std::string::npos) << run.output;
  // Piped input: no farewell on stdout, and QUIT ends the session before PING is sent.
  EXPECT_EQ(run.out.find("Bye!"), std::string::npos) << run.output;
  EXPECT_TRUE(server.Commands().empty());
}

}  // namespace
