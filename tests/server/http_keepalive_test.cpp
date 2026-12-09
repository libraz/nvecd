/**
 * @file http_keepalive_test.cpp
 * @brief HTTP keep-alive connections, admission and worker accounting
 *
 * Idle keep-alive connections wait in the HTTP server's own event loop, not on
 * a worker thread. Admission counts a connection from accept to close, so the
 * counts are checked across every way a connection ends: idle timeout,
 * Connection: close, a peer reset before any request, and Stop().
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/http_server.h"
#include "server/http_task_queue.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd {
namespace {

using std::chrono::milliseconds;

constexpr milliseconds kReplyTimeout{2000};
constexpr char kServerBusyCode[] = "SERVER_BUSY";

/// Polls @p predicate until it holds or @p timeout passes; the last evaluation.
template <typename Predicate>
bool EventuallyTrue(Predicate predicate, milliseconds timeout = kReplyTimeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return predicate();
    }
    std::this_thread::sleep_for(milliseconds(2));
  }
  return true;
}

/// The sample of @p metric in a /metrics body; nullopt when it is absent.
std::optional<uint64_t> MetricSample(const std::string& body, const std::string& metric) {
  const std::string head = "\n" + metric + " ";
  const size_t at = body.find(head);
  if (at == std::string::npos) {
    return std::nullopt;
  }
  return std::stoull(body.substr(at + head.size()));
}

/// A client socket closed on destruction.
class RawConnection {
 public:
  explicit RawConnection(int port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd_ >= 0 && ::connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }
  ~RawConnection() { Close(); }
  RawConnection(const RawConnection&) = delete;
  RawConnection& operator=(const RawConnection&) = delete;

  bool connected() const { return fd_ >= 0; }

  void Close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  /// Close with an RST instead of a FIN.
  void Reset() {
    if (fd_ >= 0) {
      linger option{1, 0};
      ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, &option, sizeof(option));
      Close();
    }
  }

  bool Send(const std::string& method, const std::string& path, const std::string& body = "",
            bool close_after = false) {
    std::string request = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (close_after) {
      request += "Connection: close\r\n";
    }
    if (!body.empty()) {
      request += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "\r\n" + body;
    size_t sent = 0;
    while (sent < request.size()) {
      const ssize_t n = ::send(fd_, request.data() + sent, request.size() - sent, 0);
      if (n <= 0) {
        return false;
      }
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  struct Reply {
    int status = 0;
    std::string body;
  };

  /// One whole response, or nullopt when none completes within @p timeout.
  std::optional<Reply> Read(milliseconds timeout = kReplyTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      const size_t header_end = buffer_.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        const std::string head = buffer_.substr(0, header_end);
        size_t length = 0;
        const size_t at = head.find("Content-Length: ");
        if (at != std::string::npos) {
          length = std::stoul(head.substr(at + 16));
        }
        if (buffer_.size() >= header_end + 4 + length) {
          Reply reply;
          reply.status = std::stoi(head.substr(9, 3));
          reply.body = buffer_.substr(header_end + 4, length);
          buffer_.erase(0, header_end + 4 + length);
          return reply;
        }
      }
      if (!Fill(deadline)) {
        return std::nullopt;
      }
    }
  }

  /// True once the server has closed the connection, waiting up to @p timeout.
  bool ClosedByPeer(milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      const auto now = std::chrono::steady_clock::now();
      const int wait_ms =
          now >= deadline ? 0 : static_cast<int>(std::chrono::duration_cast<milliseconds>(deadline - now).count());
      pollfd entry{fd_, POLLIN, 0};
      if (::poll(&entry, 1, wait_ms) <= 0) {
        return false;
      }
      char byte = 0;
      const ssize_t n = ::recv(fd_, &byte, 1, 0);
      if (n <= 0) {
        return true;
      }
      buffer_.push_back(byte);
    }
  }

 private:
  bool Fill(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    pollfd entry{fd_, POLLIN, 0};
    const int wait_ms = static_cast<int>(std::chrono::duration_cast<milliseconds>(deadline - now).count());
    if (::poll(&entry, 1, wait_ms) <= 0) {
      return false;
    }
    char chunk[4096];
    const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      return false;
    }
    buffer_.append(chunk, static_cast<size_t>(n));
    return true;
  }

  int fd_ = -1;
  std::string buffer_;
};

class HttpKeepAliveTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_ = std::make_unique<config::Config>();
    config_->events.context_buffer_size = 50;
    config_->vectors.index_presize_dimension = 4;
    event_store_ = std::make_unique<events::EventStore>(config_->events);
    co_index_ = std::make_unique<events::CoOccurrenceIndex>();
    vector_store_ = std::make_unique<vectors::VectorStore>(config_->vectors);
    metadata_store_ = std::make_unique<vectors::MetadataStore>();
    similarity_engine_ =
        std::make_unique<similarity::SimilarityEngine>(event_store_.get(), co_index_.get(), vector_store_.get(),
                                                       config_->similarity, config_->vectors, metadata_store_.get());
    auto manager = config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager);
    variable_manager_ = std::move(*manager);
    cache_controller_ =
        std::make_unique<cache::SimilarityCacheController>(1024 * 1024, 0.1, 0, false, 1, true, &handler_ctx_.cache);
    variable_manager_->SetCacheController(cache_controller_.get());

    handler_ctx_.event_store = event_store_.get();
    handler_ctx_.co_index = co_index_.get();
    handler_ctx_.vector_store = vector_store_.get();
    handler_ctx_.metadata_store = metadata_store_.get();
    handler_ctx_.similarity_engine = similarity_engine_.get();
    handler_ctx_.cache_controller = cache_controller_.get();
    handler_ctx_.variable_manager = variable_manager_.get();
    handler_ctx_.config = config_.get();
    handler_ctx_.write_serialization_gate = &write_gate_;
  }

  void TearDown() override {
    if (server_) {
      server_->Stop();
      server_.reset();
    }
    cache_controller_.reset();
  }

  /// A configuration whose limits are all generous; each test tightens the one it checks.
  static server::HttpServerConfig BaseConfig() {
    server::HttpServerConfig config;
    config.bind = "127.0.0.1";
    config.port = 0;
    config.allow_cidrs = {"127.0.0.0/8"};
    config.worker_threads = 2;
    config.max_worker_threads = 16;
    config.max_connections = 64;
    config.max_connections_per_ip = 0;
    config.keep_alive_timeout_sec = 30;
    return config;
  }

  void StartServer(const server::HttpServerConfig& config) {
    server_ = std::make_unique<server::HttpServer>(config, &handler_ctx_);
    auto started = server_->Start();
    ASSERT_TRUE(started) << started.error().message();
    port_ = server_->GetPort();
    ASSERT_GT(port_, 0);
  }

  /// A connection that has had one answered request and now sits idle.
  std::unique_ptr<RawConnection> OpenIdle() {
    auto connection = std::make_unique<RawConnection>(port_);
    EXPECT_TRUE(connection->connected());
    EXPECT_TRUE(connection->Send("GET", "/health/live"));
    const auto reply = connection->Read();
    EXPECT_TRUE(reply.has_value()) << "no reply to the opening request";
    if (reply) {
      EXPECT_EQ(reply->status, 200);
    }
    return connection;
  }

  /// Status of one GET on a fresh connection, or 0 when no reply arrives.
  int FreshGetStatus(milliseconds timeout = kReplyTimeout) {
    RawConnection connection(port_);
    if (!connection.connected() || !connection.Send("GET", "/health/live")) {
      return 0;
    }
    const auto reply = connection.Read(timeout);
    return reply ? reply->status : 0;
  }

  uint64_t ActiveHttpConnections() const { return stats_.http_active_connections.load(); }

  std::unique_ptr<config::Config> config_;
  std::unique_ptr<events::EventStore> event_store_;
  std::unique_ptr<events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<vectors::VectorStore> vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<cache::SimilarityCacheController> cache_controller_;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager_;

  server::ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_gate_;
  server::HandlerContext handler_ctx_{
      .event_store = nullptr,
      .co_index = nullptr,
      .vector_store = nullptr,
      .metadata_store = nullptr,
      .similarity_engine = nullptr,
      .cache = nullptr,
      .stats = stats_,
      .config = nullptr,
      .loading = loading_,
      .read_only = read_only_,
      .dump_dir = "",
  };

  std::unique_ptr<server::HttpServer> server_;
  int port_ = 0;
};

TEST_F(HttpKeepAliveTest, IdleConnectionsHoldNoWorker) {
  auto config = BaseConfig();
  config.worker_threads = 1;
  config.max_worker_threads = 1;
  config.max_connections = 16;
  StartServer(config);

  std::vector<std::unique_ptr<RawConnection>> idle;
  for (int i = 0; i < 8; ++i) {
    idle.push_back(OpenIdle());
  }

  const auto started = std::chrono::steady_clock::now();
  EXPECT_EQ(FreshGetStatus(milliseconds(1000)), 200);
  EXPECT_LT(std::chrono::steady_clock::now() - started, milliseconds(1000));
}

TEST_F(HttpKeepAliveTest, StartsWhenTheThreadCeilingIsBelowTheWorkerCount) {
  auto config = BaseConfig();
  config.worker_threads = 4;
  config.max_worker_threads = 2;
  StartServer(config);

  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, AdmissionCountsParkedConnections) {
  auto config = BaseConfig();
  config.max_connections = 2;
  StartServer(config);

  auto first = OpenIdle();
  auto second = OpenIdle();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 2; })) << ActiveHttpConnections();

  RawConnection third(port_);
  ASSERT_TRUE(third.connected());
  ASSERT_TRUE(third.Send("GET", "/health/live"));
  const auto refused = third.Read();
  ASSERT_TRUE(refused.has_value()) << "the connection over the limit got no reply";
  EXPECT_EQ(refused->status, 503);
  const auto body = nlohmann::json::parse(refused->body);
  EXPECT_EQ(body["code"], kServerBusyCode);
  EXPECT_EQ(body["error"], "Too many connections (performance.max_connections)");

  first->Close();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 1; })) << ActiveHttpConnections();
  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, AdmissionSlotReturnsAfterIdleTimeout) {
  auto config = BaseConfig();
  config.max_connections = 1;
  config.keep_alive_timeout_sec = 1;
  StartServer(config);

  auto idle = OpenIdle();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 1; })) << ActiveHttpConnections();
  EXPECT_TRUE(idle->ClosedByPeer(milliseconds(3000)));
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 0; })) << ActiveHttpConnections();
  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, ConnectionCloseHeaderReleasesTheSlot) {
  auto config = BaseConfig();
  config.max_connections = 1;
  StartServer(config);

  RawConnection closing(port_);
  ASSERT_TRUE(closing.connected());
  ASSERT_TRUE(closing.Send("GET", "/health/live", "", /*close_after=*/true));
  const auto reply = closing.Read();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->status, 200);
  EXPECT_TRUE(closing.ClosedByPeer(kReplyTimeout));

  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 0; })) << ActiveHttpConnections();
  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, PerAddressLimitCountsParkedConnections) {
  auto config = BaseConfig();
  config.max_connections_per_ip = 1;
  StartServer(config);

  auto idle = OpenIdle();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 1; })) << ActiveHttpConnections();

  RawConnection second(port_);
  ASSERT_TRUE(second.connected());
  ASSERT_TRUE(second.Send("GET", "/health/live"));
  const auto refused = second.Read();
  ASSERT_TRUE(refused.has_value()) << "the second connection from the address got no reply";
  EXPECT_EQ(refused->status, 503);
  const auto body = nlohmann::json::parse(refused->body);
  EXPECT_EQ(body["code"], kServerBusyCode);
  EXPECT_EQ(body["error"], "Too many connections from this address (performance.max_connections_per_ip)");

  idle->Close();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 0; })) << ActiveHttpConnections();
  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, PerAddressCountReturnsWhenThePeerResetsBeforeItsFirstRequest) {
  auto config = BaseConfig();
  config.max_connections_per_ip = 1;
  StartServer(config);

  RawConnection silent(port_);
  ASSERT_TRUE(silent.connected());
  ASSERT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 1; })) << ActiveHttpConnections();
  silent.Reset();

  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 0; })) << ActiveHttpConnections();
  EXPECT_EQ(FreshGetStatus(), 200);
}

TEST_F(HttpKeepAliveTest, StopClosesParkedConnectionsAndZeroesTheCount) {
  StartServer(BaseConfig());

  std::vector<std::unique_ptr<RawConnection>> idle;
  for (int i = 0; i < 3; ++i) {
    idle.push_back(OpenIdle());
  }
  ASSERT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 3; })) << ActiveHttpConnections();

  auto stopped = std::async(std::launch::async, [this] { server_->Stop(); });
  ASSERT_EQ(stopped.wait_for(std::chrono::seconds(5)), std::future_status::ready) << "Stop() did not return";

  EXPECT_EQ(ActiveHttpConnections(), 0U);
  for (auto& connection : idle) {
    EXPECT_TRUE(connection->ClosedByPeer(kReplyTimeout));
  }
}

TEST_F(HttpKeepAliveTest, ConnectionCarriesRequestsWithoutACap) {
  StartServer(BaseConfig());

  RawConnection connection(port_);
  ASSERT_TRUE(connection.connected());
  for (int i = 1; i <= 101; ++i) {
    ASSERT_TRUE(connection.Send("GET", "/health/live")) << "request " << i;
    const auto reply = connection.Read();
    ASSERT_TRUE(reply.has_value()) << "no reply to request " << i;
    ASSERT_EQ(reply->status, 200) << "request " << i;
  }
}

TEST_F(HttpKeepAliveTest, IdleConnectionClosesAtTheKeepAliveTimeout) {
  auto config = BaseConfig();
  config.keep_alive_timeout_sec = 1;
  StartServer(config);

  auto idle = OpenIdle();
  const auto answered = std::chrono::steady_clock::now();
  EXPECT_FALSE(idle->ClosedByPeer(milliseconds(300)));
  const auto remaining =
      milliseconds(2500) - std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - answered);
  EXPECT_TRUE(idle->ClosedByPeer(remaining));
}

TEST_F(HttpKeepAliveTest, HttpConnectionFiguresFollowOpenConnections) {
  StartServer(BaseConfig());

  std::vector<std::unique_ptr<RawConnection>> open;
  for (int i = 0; i < 3; ++i) {
    open.push_back(OpenIdle());
  }
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 3; })) << ActiveHttpConnections();
  EXPECT_GE(stats_.http_total_connections.load(), 3U);
  EXPECT_EQ(stats_.active_connections.load(), 0U) << "HTTP connections leaked into the TCP gauge";

  ASSERT_TRUE(open.back()->Send("GET", "/metrics"));
  const auto metrics = open.back()->Read();
  ASSERT_TRUE(metrics.has_value());
  ASSERT_EQ(metrics->status, 200);
  EXPECT_EQ(MetricSample(metrics->body, "nvecd_http_active_connections"), 3U);
  const auto received = MetricSample(metrics->body, "nvecd_http_connections_received_total");
  ASSERT_TRUE(received.has_value());
  EXPECT_GE(*received, 3U);

  open.front()->Close();
  EXPECT_TRUE(EventuallyTrue([&] { return ActiveHttpConnections() == 2; })) << ActiveHttpConnections();
  EXPECT_GE(stats_.http_total_connections.load(), 3U);
}

TEST_F(HttpKeepAliveTest, BusyWorkerGaugeCountsRequestsInsideHandlers) {
  StartServer(BaseConfig());
  const std::string event = R"({"ctx":"user","type":"ADD","id":"item","score":1})";

  std::vector<std::unique_ptr<RawConnection>> writers;
  {
    std::unique_lock held(write_gate_);
    for (int i = 0; i < 2; ++i) {
      writers.push_back(std::make_unique<RawConnection>(port_));
      ASSERT_TRUE(writers.back()->connected());
      ASSERT_TRUE(writers.back()->Send("POST", "/event", event));
    }
    EXPECT_TRUE(EventuallyTrue([&] { return stats_.http_busy_workers.load() == 2; }))
        << stats_.http_busy_workers.load();

    // The reading request is itself on a worker.
    RawConnection reader(port_);
    ASSERT_TRUE(reader.connected());
    ASSERT_TRUE(reader.Send("GET", "/metrics"));
    const auto metrics = reader.Read();
    ASSERT_TRUE(metrics.has_value());
    ASSERT_EQ(metrics->status, 200);
    EXPECT_EQ(MetricSample(metrics->body, "nvecd_http_busy_workers"), 3U);
  }

  for (auto& writer : writers) {
    const auto reply = writer->Read();
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply->status, 200);
  }
  EXPECT_TRUE(EventuallyTrue([&] { return stats_.http_busy_workers.load() == 0; })) << stats_.http_busy_workers.load();
}

TEST(HttpTaskQueueTest, CountsBusyJobs) {
  std::atomic<uint64_t> busy{0};
  server::HttpTaskQueue queue(2, 2, busy);
  std::promise<void> release;
  const std::shared_future<void> released = release.get_future().share();
  std::atomic<int> finished{0};

  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(queue.enqueue([released, &finished] {
      released.wait();
      finished.fetch_add(1);
    }));
  }
  EXPECT_TRUE(EventuallyTrue([&] { return busy.load() == 2; })) << busy.load();

  release.set_value();
  EXPECT_TRUE(EventuallyTrue([&] { return finished.load() == 2 && busy.load() == 0; })) << busy.load();
  queue.shutdown();
}

TEST(HttpTaskQueueTest, CountReturnsWhenAJobThrows) {
  std::atomic<uint64_t> busy{0};
  server::HttpTaskQueue queue(1, 1, busy);
  std::atomic<bool> threw{false};
  std::atomic<bool> ran_after{false};

  ASSERT_TRUE(queue.enqueue([&threw] {
    threw = true;
    throw std::runtime_error("job failure");
  }));
  ASSERT_TRUE(queue.enqueue([&ran_after] { ran_after = true; }));

  EXPECT_TRUE(EventuallyTrue([&] { return threw.load() && ran_after.load(); }));
  EXPECT_TRUE(EventuallyTrue([&] { return busy.load() == 0; })) << busy.load();
  queue.shutdown();
}

}  // namespace
}  // namespace nvecd
