/**
 * @file tcp_rate_limit_test.cpp
 * @brief Rate limiting on the TCP surface of a real NvecdServer
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "config/config.h"
#include "server/nvecd_server.h"

namespace {

/// One request/response exchange over a fresh loopback connection.
std::string SendTcpCommand(uint16_t port, const std::string& command) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return "";
  }
  const std::string request = command + "\r\n";
  ::send(fd, request.data(), request.size(), 0);
  char buffer[4096];
  const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
  ::close(fd);
  return received > 0 ? std::string(buffer, static_cast<size_t>(received)) : "";
}

/// Scratch directory removed when the test ends.
struct ScratchDir {
  explicit ScratchDir(const std::string& tag)
      : path(std::filesystem::temp_directory_path() / (tag + "_" + std::to_string(::getpid()))) {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~ScratchDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  ScratchDir(const ScratchDir&) = delete;
  ScratchDir& operator=(const ScratchDir&) = delete;
  std::filesystem::path path;
};

/// A server on a loopback port that admits one request per second from an address.
nvecd::config::Config RateLimitedConfig(const ScratchDir& scratch) {
  nvecd::config::Config config;
  config.snapshot.dir = (scratch.path / "snapshots").string();
  config.api.tcp.bind = "127.0.0.1";
  config.api.tcp.port = 0;
  config.api.http.enabled = false;
  config.network.allow_cidrs = {"127.0.0.1/32"};
  config.perf.thread_pool_size = 2;
  config.events.decay_interval_sec = 0;
  config.api.rate_limiting.enabled = true;
  config.api.rate_limiting.capacity = 1;
  config.api.rate_limiting.refill_rate = 1;
  config.api.rate_limiting.max_clients = 10;
  return config;
}

/// Sends the default logger's lines to @c output until destroyed, then restores the previous logger.
class DefaultLoggerSwap {
 public:
  DefaultLoggerSwap()
      : previous_(spdlog::default_logger()),
        logger_(std::make_shared<spdlog::logger>("tcp-rate-limit-test",
                                                 std::make_shared<spdlog::sinks::ostream_sink_mt>(output))) {
    logger_->set_pattern("%v");
    spdlog::set_default_logger(logger_);
  }
  ~DefaultLoggerSwap() { spdlog::set_default_logger(previous_); }
  DefaultLoggerSwap(const DefaultLoggerSwap&) = delete;
  DefaultLoggerSwap& operator=(const DefaultLoggerSwap&) = delete;

  /// Everything logged so far.
  std::string Logged() {
    logger_->flush();
    return output.str();
  }

  std::ostringstream output;

 private:
  std::shared_ptr<spdlog::logger> previous_;
  std::shared_ptr<spdlog::logger> logger_;
};

}  // namespace

TEST(TcpRateLimit, RequestOverCapacityIsRefusedWithoutSideEffects) {
  ScratchDir scratch("nvecd_tcp_rate_limit");
  nvecd::server::NvecdServer server(RateLimitedConfig(scratch));
  ASSERT_TRUE(server.Start());
  const uint16_t port = server.GetPort();

  EXPECT_EQ(SendTcpCommand(port, "VECSET admitted 1 0").rfind("OK", 0), 0U);
  const std::string refused = SendTcpCommand(port, "VECSET refused 0 1");
  EXPECT_NE(refused.find("ERROR RATELIMIT Rate limit exceeded"), std::string::npos) << refused;

  // The refused line is one failed VECSET, like any other rejected command.
  const auto& stats = server.GetStats();
  const size_t vecset = nvecd::server::GroupIndex(nvecd::server::CommandGroup::kVecset);
  EXPECT_EQ(stats.total_commands.load(), 2U);
  EXPECT_EQ(stats.failed_commands.load(), 1U);
  EXPECT_EQ(stats.calls_by_group[vecset].load(), 2U);
  EXPECT_EQ(stats.failed_by_group[vecset].load(), 1U);

  // One token refills per second; spend it on reading back the store.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  const std::string info = SendTcpCommand(port, "INFO");
  const auto pos = info.find("vectors: ");
  ASSERT_NE(pos, std::string::npos) << info;
  EXPECT_EQ(std::stoul(info.substr(pos + 9)), 1U);

  server.Stop();
}

TEST(TcpRateLimit, RefusalIsLoggedWithTheHttpWordAndField) {
  DefaultLoggerSwap log;  // declared before the server, so it outlives the server's threads
  ScratchDir scratch("nvecd_tcp_rate_limit_log");
  nvecd::server::NvecdServer server(RateLimitedConfig(scratch));
  ASSERT_TRUE(server.Start());
  const uint16_t port = server.GetPort();

  EXPECT_EQ(SendTcpCommand(port, "VECSET admitted 1 0").rfind("OK", 0), 0U);
  EXPECT_NE(SendTcpCommand(port, "VECSET refused 0 1").find("ERROR RATELIMIT"), std::string::npos);
  server.Stop();

  const std::string logged = log.Logged();
  std::istringstream lines(logged);
  std::string line;
  int refusals = 0;
  while (std::getline(lines, line)) {
    if (line.find(R"("type":"request_rate_limited")") == std::string::npos) {
      continue;
    }
    ++refusals;
    EXPECT_NE(line.find(R"("event":"server_warning")"), std::string::npos) << line;
    EXPECT_NE(line.find(R"("client_ip":"127.0.0.1")"), std::string::npos) << line;
  }
  EXPECT_EQ(refusals, 1) << logged;
}
