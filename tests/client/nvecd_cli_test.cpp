#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "canned_response_server.h"
#include "config/config.h"
#include "server/nvecd_server.h"

namespace {

struct CliRun {
  int exit_code = -1;
  std::string output;
};

// Run the CLI with the given arguments, feeding it @p input on stdin and
// collecting stdout and stderr together. stdin reaches end of file once @p input
// is written, so an interactive session ends without needing a quit command.
CliRun RunCliArgs(const std::vector<std::string>& args, const std::string& input = "") {
  int pipe_fds[2] = {-1, -1};
  int input_fds[2] = {-1, -1};
  if (::pipe(pipe_fds) != 0) {
    return {};
  }
  if (::pipe(input_fds) != 0) {
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    return {};
  }

  const pid_t child = ::fork();
  if (child == 0) {
    ::close(pipe_fds[0]);
    ::close(input_fds[1]);
    ::dup2(input_fds[0], STDIN_FILENO);
    ::dup2(pipe_fds[1], STDOUT_FILENO);
    ::dup2(pipe_fds[1], STDERR_FILENO);
    ::close(input_fds[0]);
    ::close(pipe_fds[1]);
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(NVECD_CLI_PATH));
    for (const std::string& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(NVECD_CLI_PATH, argv.data());
    _exit(127);
  }
  ::close(pipe_fds[1]);
  ::close(input_fds[0]);
  if (child < 0) {
    ::close(pipe_fds[0]);
    ::close(input_fds[1]);
    return {};
  }
  if (!input.empty()) {
    (void)::write(input_fds[1], input.data(), input.size());
  }
  ::close(input_fds[1]);

  CliRun run;
  std::array<char, 512> buffer{};
  ssize_t received = 0;
  while ((received = ::read(pipe_fds[0], buffer.data(), buffer.size())) > 0) {
    run.output.append(buffer.data(), static_cast<size_t>(received));
  }
  ::close(pipe_fds[0]);

  int status = 0;
  if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
    return run;
  }
  run.exit_code = WEXITSTATUS(status);
  return run;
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

    EXPECT_NE(RunCli(server.GetPort(), "wrong-password"), 0);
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
  EXPECT_NE(run.output.find("item (score: 0.9)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, DebugBlockAfterSearchResultsIsPrintedVerbatim) {
  nvecd::testing::CannedResponseServer server(
      {"OK DEBUG_ON\r\n",
       "OK RESULTS 1\r\nitem 0.9000\r\n# DEBUG 2\r\nvector_score: 0.5\r\nevent_score: 0.25\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "DEBUG ON\nSIM item 1 mode=vectors\n");

  EXPECT_NE(run.output.find("item (score: 0.9)"), std::string::npos) << run.output;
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

TEST(NvecdCliTest, HelpListsTheRankingOptions) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("[events_norm=none|popularity] [fusion_method=linear|rrf]\n"), std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("[max_seeds=<n>] [events_norm=none|popularity] [fusion_method=linear|rrf]\n"),
            std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("      [explore=<ratio>:<max_popularity>]\n"), std::string::npos) << run.output;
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
  EXPECT_NE(run.output.find("Debug mode enabled"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("Debug mode disabled"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("mode: vectors"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("mode: popularity"), std::string::npos) << run.output;
  constexpr std::string_view kResultLine = "item (score: 0.9)";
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
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_NE(run.output.find("Invalid search response"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ABareErrorReplyIsPrintedWithoutCrashing) {
  nvecd::testing::CannedResponseServer server({"ERROR\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "INFO"});
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_NE(run.output.find("(error)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, AnErrorReplyKeepsItsClassToken) {
  nvecd::testing::CannedResponseServer server({"ERROR NOTFOUND Item not found: missing\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port()), "SIM", "missing", "5"});
  EXPECT_EQ(run.exit_code, 1) << run.output;
  EXPECT_NE(run.output.find("(error) NOTFOUND Item not found: missing"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, ConnectsOverAUnixSocket) {
  const std::string path = nvecd::testing::CannedResponseServer::UniqueUnixSocketPath();
  nvecd::testing::CannedResponseServer server({"OK pong\r\n"}, false, std::chrono::milliseconds::zero(), path);
  ASSERT_TRUE(server.Listening());

  const CliRun run = RunCliArgs({"-s", path, "PING"});
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_NE(run.output.find("pong"), std::string::npos) << run.output;
  ASSERT_EQ(server.Commands().size(), 1U);
  EXPECT_EQ(server.Commands()[0], "PING\n");
}

TEST(NvecdCliTest, SocketAndHostAreMutuallyExclusive) {
  const CliRun with_host = RunCliArgs({"-s", "/tmp/nvecd-never-created.sock", "-h", "127.0.0.1", "PING"});
  EXPECT_NE(with_host.exit_code, 0) << with_host.output;
  EXPECT_NE(with_host.output.find("-s cannot be combined with -h or -p"), std::string::npos) << with_host.output;

  const CliRun with_port = RunCliArgs({"-p", "1", "-s", "/tmp/nvecd-never-created.sock", "PING"});
  EXPECT_NE(with_port.exit_code, 0) << with_port.output;
  EXPECT_NE(with_port.output.find("-s cannot be combined with -h or -p"), std::string::npos) << with_port.output;
}

TEST(NvecdCliTest, InteractiveHelpListsStatusCacheToggleAndAuthCommands) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("DUMP STATUS"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("CACHE ENABLE"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("CACHE DISABLE"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("AUTH <password>"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, HelpListsFeedCommands) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("ITEMDEL <id>"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("CTXDEL <ctx>"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("REC <ctx> <top_k> [mode=<mode>]"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("TOP <top_k>"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("VECDEL <id>"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("Delete vector"), std::string::npos) << run.output;
  EXPECT_EQ(run.output.find("Delete vector and its metadata"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, HelpListsCtxget) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("CTXGET <ctx>"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, InteractiveSessionExitsWhenTheServerClosesMidResponse) {
  nvecd::testing::CannedResponseServer server({"OK RESULTS 2\r\nitem 0.9000\r\n"}, /*close_after_script=*/true);
  ASSERT_GT(server.Port(), 0);

  const CliRun run =
      RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "SIM item 2 mode=vectors\nINFO\n");

  EXPECT_NE(run.output.find("Connection to server lost"), std::string::npos) << run.output;
  EXPECT_EQ(run.output.find("Not connected"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, DumpInfoPrintsTheWholeBlockAndTheNextReplyStaysAligned) {
  nvecd::testing::CannedResponseServer server(
      {"OK DUMP_INFO /tmp/snap.dmp\r\nversion: 1\r\nstores: 3\r\nEND\r\n", "OK RESULTS 1\r\nitem 0.9000\r\nEND\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())},
                                "DUMP INFO /tmp/snap.dmp\nSIM item 1 mode=vectors\n");

  EXPECT_NE(run.output.find("stores: 3"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("item (score: 0.9)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, HelpNamesFilepathArguments) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("  CONFIG VERIFY <filepath>           - Validate a configuration file\n"),
            std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("  DUMP SAVE [filepath]               - Save snapshot to disk\n"), std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("  DUMP LOAD <filepath>               - Load snapshot from disk\n"), std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("  DUMP VERIFY <filepath>             - Verify snapshot integrity\n"), std::string::npos)
      << run.output;
  EXPECT_NE(run.output.find("  DUMP INFO <filepath>               - Show snapshot metadata\n"), std::string::npos)
      << run.output;
  EXPECT_EQ(run.output.find("<filename>"), std::string::npos) << run.output;
  EXPECT_EQ(run.output.find("[filename]"), std::string::npos) << run.output;
  EXPECT_EQ(run.output.find("<file>"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, HelpListsReplicationCommands) {
  nvecd::testing::CannedResponseServer server({"OK\r\n"});
  ASSERT_GT(server.Port(), 0);

  const CliRun run = RunCliArgs({"-h", "127.0.0.1", "-p", std::to_string(server.Port())}, "help\n");
  EXPECT_NE(run.output.find("REPLICATION STATUS"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("REPLICATION FOLLOW <host> <port> [DISCARD]"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("REPLICATION PROMOTE [FORCE]"), std::string::npos) << run.output;
  EXPECT_NE(run.output.find("REPLICATION HANDOVER <host> <port> <timeout_ms>"), std::string::npos) << run.output;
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
  EXPECT_NE(run.output.find("item (score: 0.9)"), std::string::npos) << run.output;
}

TEST(NvecdCliTest, OneShotRefusesEmptyArgumentsAndEmbeddedLineBreaks) {
  nvecd::testing::CannedResponseServer server({"OK first\r\n"});
  ASSERT_GT(server.Port(), 0);
  const std::string port = std::to_string(server.Port());

  // The empty argument would otherwise vanish from the joined line and shift
  // the vector components onto the id.
  const CliRun empty = RunCliArgs({"-h", "127.0.0.1", "-p", port, "VECSET", "", "1", "0", "0"});
  EXPECT_EQ(empty.exit_code, 1) << empty.output;
  EXPECT_NE(empty.output.find("empty command argument"), std::string::npos) << empty.output;

  const CliRun injected = RunCliArgs({"-h", "127.0.0.1", "-p", port, "INFO\nVECDEL victim"});
  EXPECT_EQ(injected.exit_code, 1) << injected.output;
  EXPECT_NE(injected.output.find("cannot carry"), std::string::npos) << injected.output;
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
  EXPECT_NE(run.output.find("SERVER_TIMEOUT"), std::string::npos) << run.output;
  peer.join();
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
    EXPECT_NE(unresolvable.exit_code, 0);
    EXPECT_NE(unresolvable.output.find("Failed to resolve host"), std::string::npos) << unresolvable.output;
    EXPECT_EQ(unresolvable.output.find("Invalid address"), std::string::npos) << unresolvable.output;

    server.Stop();
  }

  std::filesystem::remove_all(directory);
}

}  // namespace
