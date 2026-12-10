/**
 * @file http_server.cpp
 * @brief HTTP server implementation
 */

#include "server/http_server.h"

#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_map>

#include "config/config.h"
#include "server/handlers/info_fields.h"
#include "server/handlers/info_handler.h"
#include "server/http_body_parser.h"
#include "server/http_error_body.h"
#include "server/http_status.h"
#include "server/http_surface.h"
#include "server/http_task_queue.h"
#include "server/listener_errors.h"
#include "server/refusal_log.h"
#include "server/refusals.h"
#include "server/send_once.h"
#include "server/write_admission.h"
#include "utils/network_utils.h"
#include "utils/string_utils.h"
#include "utils/structured_log.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {

/// Challenge sent with every 401, so a client learns the scheme the server expects.
constexpr char kWwwAuthenticate[] = "Bearer realm=\"nvecd\"";

/// Response::user_data key set once a request has passed the address check and the rate limit.
constexpr char kAdmittedBeforeRouting[] = "nvecd.admitted_before_routing";

class AdmissionControlledHttpServer final : public httplib::Server {
 public:
  /// @p admits_address decides the allow-list at accept; @p allow_list_empty tags its refusal log.
  AdmissionControlledHttpServer(std::shared_ptr<ConnectionBudget> budget,
                                std::function<bool(const std::string&)> admits_address, bool allow_list_empty,
                                ServerStats& stats, RefusalLog& refusal_log)
      : budget_(std::move(budget)),
        admits_address_(std::move(admits_address)),
        allow_list_empty_(allow_list_empty),
        stats_(stats),
        refusal_log_(refusal_log) {
    set_accept_handler([this](socket_t socket) { return Admit(socket); });
  }

  /// Keep idle keep-alive connections in the event loop; false when it cannot be set up.
  bool EnableKeepAliveParking() {
    set_keep_alive_parking(true);
    return parking_ != nullptr;
  }

 private:
  /// A connection the accept handler admitted; giving it up returns its slot.
  struct AdmittedConnection final : KeepAliveConnection {
    AdmittedConnection(socket_t socket, AdmissionControlledHttpServer& server, std::string admitted_peer)
        : KeepAliveConnection(socket, server),
          owner(server),
          peer(std::move(admitted_peer)),
          strm(socket, server.read_timeout_sec_, server.read_timeout_usec_, server.write_timeout_sec_,
               server.write_timeout_usec_) {}
    ~AdmittedConnection() override { owner.Release(peer); }
    AdmittedConnection(const AdmittedConnection&) = delete;
    AdmittedConnection& operator=(const AdmittedConnection&) = delete;
    AdmittedConnection(AdmittedConnection&&) = delete;
    AdmittedConnection& operator=(AdmittedConnection&&) = delete;

    bool serve() override { return serve_on(strm); }
    void release_buffers() override { strm.release_buffer(); }

    AdmissionControlledHttpServer& owner;
    std::string peer;
    // Kept across requests: it may hold the start of a pipelined request.
    httplib::detail::SocketStream strm;
  };

  /// Take a connection slot for @p peer in the order TCP uses: budget, allow-list, per-address limit.
  std::optional<utils::Error> Acquire(const std::string& peer) {
    if (!budget_->TryAcquire()) {
      stats_.connections_refused_limit.fetch_add(1, std::memory_order_relaxed);
      refusal_log_.ConnectionLimitReached(peer, budget_->Used(), budget_->Max());
      return refusal::TooManyConnections();
    }
    if (!admits_address_(peer)) {
      budget_->Release();
      stats_.connections_refused_acl.fetch_add(1, std::memory_order_relaxed);
      auto denied = refusal::AccessDenied();
      refusal_log_.ConnectionRejectedAcl(peer, denied, allow_list_empty_);
      return denied;
    }
    if (!budget_->TryAcquireAddress(peer)) {
      budget_->Release();
      stats_.connections_refused_per_ip.fetch_add(1, std::memory_order_relaxed);
      refusal_log_.PerIpLimitReached(peer, budget_->AddressCount(peer), budget_->MaxPerAddress());
      return refusal::TooManyConnectionsFromAddress();
    }
    stats_.http_active_connections.fetch_add(1, std::memory_order_relaxed);
    return std::nullopt;
  }

  /// The whole response to a connection refused before its request is read.
  static std::string RefusalResponse(const utils::Error& refusal) {
    const utils::ErrorClass error_class = utils::ClassifyErrorCode(refusal.code());
    const int status = ErrorClassHttpStatus(error_class);
    const std::string body = ErrorBodyJson(error_class, refusal.message()).dump();
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + httplib::status_message(status) + "\r\n";
    response += "Content-Type: application/json\r\n";
    response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    if (ErrorClassRetryAfter(error_class)) {
      response += "Retry-After: 1\r\n";
    }
    response += "Connection: close\r\n\r\n";
    return response + body;
  }

  void Release(const std::string& peer) {
    budget_->ReleaseAddress(peer);
    budget_->Release();
    stats_.http_active_connections.fetch_sub(1, std::memory_order_relaxed);
  }

  // Runs on the event-loop thread, before the request is read. The peer is
  // resolved once and keys both the slot taken here and its release, so the
  // two cannot disagree when the peer has gone by the time the connection ends.
  // A refusal goes out in one non-blocking send, so the loop never waits on a
  // peer; httplib closes the socket when this returns false.
  bool Admit(socket_t socket) {
    std::string peer;
    int peer_port = 0;
    httplib::detail::get_remote_ip_and_port(socket, peer, peer_port);
    if (const auto refused = Acquire(peer)) {
      SendOnce(socket, RefusalResponse(*refused));
      return false;
    }
    stats_.http_total_connections.fetch_add(1, std::memory_order_relaxed);
    admitted_peer_ = std::move(peer);
    return true;
  }

  // httplib calls this right after Admit() accepted the same socket, on the same thread.
  std::shared_ptr<KeepAliveConnection> new_keep_alive_connection(socket_t socket) override {
    return std::make_shared<AdmittedConnection>(socket, *this, std::move(admitted_peer_));
  }

  const std::shared_ptr<ConnectionBudget> budget_;
  const std::function<bool(const std::string&)> admits_address_;
  const bool allow_list_empty_;
  ServerStats& stats_;
  RefusalLog& refusal_log_;
  /// Peer of the socket Admit() last accepted; event-loop thread only.
  std::string admitted_peer_;
};

/**
 * @brief Decode a base64 string.
 * @return Decoded bytes, or nullopt if the input is not valid base64.
 */
std::optional<std::string> Base64Decode(const std::string& input) {
  static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::array<int, 256> lookup{};
  lookup.fill(-1);
  for (size_t i = 0; i < kAlphabet.size(); ++i) {
    lookup[static_cast<unsigned char>(kAlphabet[i])] = static_cast<int>(i);
  }

  // The accumulator holds only the bits not yet emitted (at most 14), so the
  // unsigned shift never overflows whatever the input length.
  std::string out;
  uint32_t accum = 0;
  int bits = 0;
  for (char ch : input) {
    if (ch == '=') {
      break;
    }
    int value = lookup[static_cast<unsigned char>(ch)];
    if (value < 0) {
      return std::nullopt;
    }
    accum = (accum << 6) | static_cast<uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((accum >> bits) & 0xFFU));
      accum &= (1U << bits) - 1U;
    }
  }
  return out;
}

static_assert(CPPHTTPLIB_REQUEST_URI_MAX_LENGTH == kMaxRequestTargetBytes,
              "httplib's target limit is the documented one");

int64_t NowUnixSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool LoadInProgress(const HandlerContext* handler_context) {
  return handler_context != nullptr && handler_context->loading.load(std::memory_order_acquire);
}

/// Admit a search: loading is checked before and after the store access is taken.
bool AdmitSearch(const HandlerContext* handler_context, SnapshotCoordinator::AccessGuard* access) {
  if (LoadInProgress(handler_context)) {
    return false;
  }
  if (handler_context != nullptr) {
    *access = handler_context->snapshot_coordinator.AcquireStoreAccess(StoreAccess::kSearch);
  }
  return !LoadInProgress(handler_context);
}

}  // namespace

HttpServer::HttpServer(HttpServerConfig config, HandlerContext* handler_context, RateLimiter* rate_limiter,
                       std::shared_ptr<ConnectionBudget> connection_budget)
    : config_(std::move(config)), handler_context_(handler_context), rate_limiter_(rate_limiter) {
  bound_port_.store(config_.port, std::memory_order_release);
  parsed_allow_cidrs_ = utils::ParseCidrList(config_.allow_cidrs);
  parsed_monitoring_allow_cidrs_ = utils::ParseCidrList(config_.monitoring_allow_cidrs);

  // Standalone HTTP users do not have NvecdServer's shared limiter. Build a
  // local one from the same config instead of silently bypassing rate limits.
  const config::Config* const full_config = handler_context_ != nullptr ? handler_context_->config : nullptr;
  if (rate_limiter_ == nullptr && full_config != nullptr && full_config->api.rate_limiting.enabled) {
    const auto& rate = full_config->api.rate_limiting;
    owned_rate_limiter_ = std::make_unique<RateLimiter>(rate.capacity, rate.refill_rate, rate.max_clients);
    rate_limiter_ = owned_rate_limiter_.get();
  }

  // Standalone HTTP users have no budget shared with other listeners; build one from the same config.
  if (connection_budget == nullptr) {
    connection_budget = std::make_shared<ConnectionBudget>(config_.max_connections, config_.max_connections_per_ip);
  }
  // An address in neither list is refused at accept; a monitoring-only address is admitted and judged per route.
  auto admits_address = [allow = parsed_allow_cidrs_,
                         monitoring = parsed_monitoring_allow_cidrs_](const std::string& peer) {
    return utils::IsIPAllowed(peer, allow) || utils::IsIPAllowed(peer, monitoring);
  };
  server_ =
      std::make_unique<AdmissionControlledHttpServer>(std::move(connection_budget), std::move(admits_address),
                                                      parsed_allow_cidrs_.empty(), EffectiveStats(), refusal_log_);
  const size_t worker_threads = std::max<size_t>(1, config_.worker_threads);
  const size_t max_worker_threads = std::max(worker_threads, config_.max_worker_threads);
  std::atomic<uint64_t>* const busy_workers = &EffectiveStats().http_busy_workers;
  server_->new_task_queue = [worker_threads, max_worker_threads, busy_workers] {
    return new HttpTaskQueue(worker_threads, max_worker_threads, *busy_workers);
  };

  // Replace httplib's default socket options. On POSIX those set SO_REUSEPORT
  // and, being the other arm of the same #ifdef, no SO_REUSEADDR at all. Under
  // SO_REUSEPORT a second instance binds the same port instead of being
  // refused: the kernel then splits incoming connections between two servers
  // holding two different datasets, and a client gets answers from whichever
  // one it happened to reach. Set SO_REUSEADDR only, matching
  // ConnectionAcceptor, so a duplicate bind fails while a restart over a
  // socket still in TIME_WAIT keeps working.
  //
  // POSIX only. A Windows port must not reuse this callback as written:
  // SO_REUSEADDR there permits hijacking a port another process already holds,
  // which is the opposite of what is wanted, and httplib's own default pairs it
  // with SO_EXCLUSIVEADDRUSE for exactly that reason.
  server_->set_socket_options([](::socket_t sock) {
    const int enable = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) < 0) {
      nvecd::utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Operation(utils::kLogOpSetsockopt)
          .Field(utils::kLogFieldOption, "SO_REUSEADDR")
          .Field(utils::kLogFieldError, std::string(strerror(errno)))
          .Error();
    }
  });

  // Set timeouts
  server_->set_read_timeout(config_.read_timeout_sec, 0);
  server_->set_write_timeout(config_.write_timeout_sec, 0);
  // An idle connection waits in the event loop, so it costs no worker while it
  // stays open; 0 lifts httplib's per-connection request count.
  server_->set_keep_alive_timeout(config_.keep_alive_timeout_sec);
  server_->set_keep_alive_max_count(0);

  // Bound the request body size. httplib defaults CPPHTTPLIB_PAYLOAD_MAX_LENGTH
  // to SIZE_MAX, so without this an unbounded body could exhaust memory.
  if (config_.max_payload_bytes > 0) {
    server_->set_payload_max_length(config_.max_payload_bytes);
  }

  // Setup network ACL before registering routes
  SetupAccessControl();

  // Setup routes
  SetupRoutes();

  // httplib answers unknown routes, unsupported methods, oversized bodies and targets, content and
  // transfer codings and ranges itself; give those the {"error": ...} body every other failure carries.
  // httplib has no 405: a known path it could not route under the request's
  // method comes back as 404 (or 400 for a method it keeps no table for).
  server_->set_error_handler([this](const httplib::Request& req, httplib::Response& res) {
    if (!res.body.empty()) {
      return httplib::Server::HandlerResponse::Unhandled;
    }
    // A request httplib refused before pre-routing still meets the address check and the rate limit first.
    if (res.user_data.get<bool>(kAdmittedBeforeRouting) == nullptr && RefuseBeforeRouting(req, res)) {
      return httplib::Server::HandlerResponse::Handled;
    }
    if (res.status == kHttpPayloadTooLarge || res.status == kHttpUriTooLong) {
      // A body past the limit or a too-long target is the request buffer limit: logged and counted as TCP's.
      refusal_log_.RequestBufferLimitReached(req.remote_addr);
      if (const auto command = RouteCommand(req)) {
        CommandStatsScope::CountRefusal(EffectiveStats(), &ServerStats::requests_refused_buffer_limit, *command);
      } else {
        EffectiveStats().CountRequestRefused(&ServerStats::requests_refused_buffer_limit);
      }
      SendFailure(res, refusal::RequestTooLarge());
      return httplib::Server::HandlerResponse::Handled;
    }
    if (res.status == kHttpNotFound || res.status == kHttpBadRequest) {
      if (auto allow = MethodNotAllowed(req)) {
        res.status = kHttpMethodNotAllowed;
        res.set_header("Allow", *allow);
      }
    }
    if (res.status == kHttpBadRequest || res.status == kHttpRangeNotSatisfiable || res.status == kHttpNotImplemented) {
      CountTransportFailure(req);
    }
    SendTransportError(res, res.status);
    return httplib::Server::HandlerResponse::Handled;
  });

  // Setup CORS if enabled
  if (config_.cors_enabled) {
    SetupCors();
  }
}

HttpServer::~HttpServer() {
  Stop();
}

ServerStats& HttpServer::EffectiveStats() {
  if (handler_context_ != nullptr) {
    return handler_context_->stats;
  }
  return stats_;
}

const ServerStats& HttpServer::EffectiveStats() const {
  return const_cast<HttpServer*>(this)->EffectiveStats();
}

std::string_view HttpServer::RouteMethodName(RouteMethod method) {
  switch (method) {
    case RouteMethod::kGet:
      return "GET";
    case RouteMethod::kPost:
      return "POST";
  }
  return "";
}

void HttpServer::RegisterHandler(RouteMethod method, const std::string& path, httplib::Server::Handler handler) {
  route_methods_[path].push_back(method);
  switch (method) {
    case RouteMethod::kGet:
      server_->Get(path, std::move(handler));
      return;
    case RouteMethod::kPost:
      server_->Post(path, std::move(handler));
      return;
  }
}

std::optional<std::string> HttpServer::MethodNotAllowed(const httplib::Request& req) const {
  const auto found = route_methods_.find(req.path);
  if (found == route_methods_.end()) {
    return std::nullopt;
  }
  std::string allow;
  for (const RouteMethod method : found->second) {
    const std::string_view name = RouteMethodName(method);
    // httplib routes HEAD through the GET table.
    if (req.method == name || (method == RouteMethod::kGet && req.method == "HEAD")) {
      return std::nullopt;
    }
    if (!allow.empty()) {
      allow += ", ";
    }
    allow += name;
    if (method == RouteMethod::kGet) {
      allow += ", HEAD";
    }
  }
  if (config_.cors_enabled) {
    allow += ", OPTIONS";
  }
  return allow;
}

bool HttpServer::RefuseRequestShape(RouteMethod method, const httplib::Request& req, httplib::Response& res) {
  // A GET route reads its query string and ignores any body.
  if (method != RouteMethod::kPost) {
    return false;
  }
  // An empty body needs no header, so a route whose body is optional can be called bare.
  if (!req.body.empty() && !IsJsonMediaType(req.get_header_value("Content-Type"))) {
    SendError(res, kHttpUnsupportedMediaType, utils::ErrorClass::kSyntax, "Content-Type must be application/json");
    return true;
  }
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return true;
  }
  return false;
}

std::string HttpServer::RouteKey(std::string_view method, std::string_view path) {
  std::string key(method);
  key += ' ';
  key += path;
  return key;
}

std::optional<CommandType> HttpServer::RouteCommand(const httplib::Request& req) const {
  auto found = route_commands_.find(RouteKey(req.method, req.path));
  if (found == route_commands_.end()) {
    return std::nullopt;
  }
  return found->second;
}

void HttpServer::CountTransportFailure(const httplib::Request& req) {
  if (const auto command = RouteCommand(req)) {
    CommandStatsScope::CountFailure(EffectiveStats(), *command);
  }
}

void HttpServer::SendTransportError(httplib::Response& res, int status_code) {
  SendError(res, status_code, TransportErrorClass(status_code), httplib::status_message(status_code));
}

void HttpServer::InvokeHandler(RouteHandler handler, const httplib::Request& req, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    (this->*handler)(req, res);
  } catch (const std::exception& e) {
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Type(utils::kLogException)
        .Field(utils::kLogFieldMethod, req.method)
        .Field(utils::kLogFieldRoute, req.path)
        .ClientIp(req.remote_addr)
        .Field(utils::kLogFieldError, e.what())
        .Error();
    SendFailure(res, refusal::Internal());
  }
}

bool HttpServer::AdmitRouteRequest(RouteMethod method, CommandType command, const httplib::Request& req,
                                   httplib::Response& res) {
  // Credentials are checked here rather than inside each handler, so a route
  // cannot serve a gated operation to an uncredentialed caller by omitting a
  // check of its own. The rejection happens before the handler reads any
  // state or assembles any body.
  if (GetCommandPrivilege(command) != CommandPrivilege::kRead) {
    if (auto refused = Unauthorized(req)) {
      refusal_log_.RequestRejectedAuth(req.remote_addr, *refused);
      EffectiveStats().CountRequestRefused(&ServerStats::requests_refused_auth);
      SendFailure(res, *refused);
      return false;
    }
  }
  return !RefuseRequestShape(method, req, res);
}

void HttpServer::RegisterRoute(RouteMethod method, const std::string& path, CommandType command, RouteHandler handler) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, method, command, handler](const httplib::Request& req, httplib::Response& res) {
    // Accounted on every exit path, including the rejections below.
    CommandStatsScope stats_scope(EffectiveStats(), command);

    if (!AdmitRouteRequest(method, command, req, res)) {
      return;
    }

    InvokeHandler(handler, req, res);

    if (res.status >= kHttpOk && res.status < kHttpBadRequest) {
      stats_scope.MarkSucceeded();
    }
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::RegisterBatchRoute(RouteMethod method, const std::string& path, CommandType command,
                                    RouteHandler handler) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, method, command, handler](const httplib::Request& req, httplib::Response& res) {
    if (!AdmitRouteRequest(method, command, req, res)) {
      CountWholeRequestFailure(command);
      return;
    }
    InvokeHandler(handler, req, res);
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::CountWholeRequestFailure(CommandType command) {
  CommandStatsScope::CountFailure(EffectiveStats(), command);
}

void HttpServer::RegisterMonitoringRoute(const std::string& path, RouteHandler handler) {
  RegisterHandler(RouteMethod::kGet, path,
                  [this, handler](const httplib::Request& req, httplib::Response& res) { (this->*handler)(req, res); });
  monitoring_routes_.insert(RouteKey(RouteMethodName(RouteMethod::kGet), path));
}

bool HttpServer::IsMonitoringRoute(const httplib::Request& req) const {
  const std::string_view method = req.method == "HEAD" ? std::string_view("GET") : std::string_view(req.method);
  return monitoring_routes_.count(RouteKey(method, req.path)) != 0;
}

void HttpServer::SetupRoutes() {
  // Each route names the TCP command it is the HTTP form of. That single
  // declaration decides both the authorization gate (via GetCommandPrivilege)
  // and which per-type counter the request lands in, so the two surfaces
  // cannot drift apart on either.

  // nvecd-specific operations
  RegisterRoute(RouteMethod::kPost, "/event", CommandType::kEvent, &HttpServer::HandleEvent);
  RegisterBatchRoute(RouteMethod::kPost, "/events", CommandType::kEvent, &HttpServer::HandleEvents);
  RegisterRoute(RouteMethod::kPost, "/vecset", CommandType::kVecset, &HttpServer::HandleVecset);
  RegisterRoute(RouteMethod::kPost, "/vecdel", CommandType::kVecdel, &HttpServer::HandleVecdel);
  RegisterRoute(RouteMethod::kPost, "/metaset", CommandType::kMetaset, &HttpServer::HandleMetaset);
  RegisterRoute(RouteMethod::kPost, "/itemdel", CommandType::kItemdel, &HttpServer::HandleItemdel);
  RegisterRoute(RouteMethod::kPost, "/ctxdel", CommandType::kCtxdel, &HttpServer::HandleCtxdel);
  RegisterRoute(RouteMethod::kGet, "/ctxget", CommandType::kCtxget, &HttpServer::HandleCtxget);
  RegisterRoute(RouteMethod::kPost, "/sim", CommandType::kSim, &HttpServer::HandleSim);
  RegisterRoute(RouteMethod::kPost, "/simv", CommandType::kSimv, &HttpServer::HandleSimv);
  RegisterRoute(RouteMethod::kPost, "/rec", CommandType::kRec, &HttpServer::HandleRec);
  RegisterRoute(RouteMethod::kPost, "/top", CommandType::kTop, &HttpServer::HandleTop);

  // MygramDB-compatible operations
  RegisterRoute(RouteMethod::kGet, "/info", CommandType::kInfo, &HttpServer::HandleInfo);
  RegisterRoute(RouteMethod::kGet, "/config", CommandType::kConfigShow, &HttpServer::HandleConfig);

  // Cache management
  RegisterRoute(RouteMethod::kGet, "/cache/stats", CommandType::kCacheStats, &HttpServer::HandleCacheStats);
  RegisterRoute(RouteMethod::kPost, "/cache/clear", CommandType::kCacheClear, &HttpServer::HandleCacheClear);
  RegisterRoute(RouteMethod::kPost, "/cache/enable", CommandType::kCacheEnable, &HttpServer::HandleCacheEnable);
  RegisterRoute(RouteMethod::kPost, "/cache/disable", CommandType::kCacheDisable, &HttpServer::HandleCacheDisable);

  // Snapshot management
  RegisterRoute(RouteMethod::kPost, "/dump/save", CommandType::kDumpSave, &HttpServer::HandleDumpSave);
  RegisterRoute(RouteMethod::kPost, "/dump/load", CommandType::kDumpLoad, &HttpServer::HandleDumpLoad);
  RegisterRoute(RouteMethod::kGet, "/dump/verify", CommandType::kDumpVerify, &HttpServer::HandleDumpVerify);
  RegisterRoute(RouteMethod::kGet, "/dump/info", CommandType::kDumpInfo, &HttpServer::HandleDumpInfo);
  RegisterRoute(RouteMethod::kGet, "/dump/status", CommandType::kDumpStatus, &HttpServer::HandleDumpStatus);

  // Replication
  RegisterRoute(RouteMethod::kGet, "/replication/status", CommandType::kReplicationStatus,
                &HttpServer::HandleReplicationStatus);
  RegisterRoute(RouteMethod::kPost, "/replication/follow", CommandType::kReplicationFollow,
                &HttpServer::HandleReplicationFollow);
  RegisterRoute(RouteMethod::kPost, "/replication/promote", CommandType::kReplicationPromote,
                &HttpServer::HandleReplicationPromote);
  RegisterRoute(RouteMethod::kPost, "/replication/handover", CommandType::kReplicationHandover,
                &HttpServer::HandleReplicationHandover);

  // Endpoints without a TCP counterpart: liveness/readiness probes and the
  // metrics scrape are transport concerns, not protocol commands, so they are
  // neither gated nor counted as commands.
  RegisterMonitoringRoute("/health", &HttpServer::HandleHealth);
  RegisterMonitoringRoute("/health/live", &HttpServer::HandleHealthLive);
  RegisterMonitoringRoute("/health/ready", &HttpServer::HandleHealthReady);
  RegisterMonitoringRoute("/health/detail", &HttpServer::HandleHealthDetail);
  RegisterMonitoringRoute("/health/primary", &HttpServer::HandleHealthPrimary);
  RegisterMonitoringRoute("/metrics", &HttpServer::HandleMetrics);
}

void HttpServer::SetupAccessControl() {
  server_->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
    if (RefuseBeforeRouting(req, res)) {
      return httplib::Server::HandlerResponse::Handled;
    }
    // No route serves byte ranges or decodes a content coding; refusing either whatever its value keeps
    // httplib from slicing a JSON reply or reading a coded body as plain.
    if (req.has_header("Range") || req.has_header("Content-Encoding")) {
      CountTransportFailure(req);
      SendTransportError(res, req.has_header("Range") ? kHttpRangeNotSatisfiable : kHttpUnsupportedMediaType);
      return httplib::Server::HandlerResponse::Handled;
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });
}

bool HttpServer::RefuseBeforeRouting(const httplib::Request& req, httplib::Response& res) {
  // Every refused request counts in its refusal row; one to a command route is also
  // one failed command of that route's group, as a refused TCP line is.
  auto refuse = [&](std::atomic<uint64_t> ServerStats::*why, const utils::Error& error) {
    if (const auto command = RouteCommand(req)) {
      CommandStatsScope::CountRefusal(EffectiveStats(), why, *command);
    } else {
      EffectiveStats().CountRequestRefused(why);
    }
    SendFailure(res, error);
    return true;
  };
  const bool allowed = utils::IsIPAllowed(req.remote_addr, parsed_allow_cidrs_) ||
                       (IsMonitoringRoute(req) && utils::IsIPAllowed(req.remote_addr, parsed_monitoring_allow_cidrs_));
  if (!allowed) {
    const auto denied = refusal::AccessDenied();
    refusal_log_.RequestRejectedAcl(req.remote_addr, denied, parsed_allow_cidrs_.empty());
    return refuse(&ServerStats::requests_refused_acl, denied);
  }

  const auto rate_limit_key = RateLimitKey(req.remote_addr);
  if (rate_limiter_ != nullptr && rate_limit_key && !rate_limiter_->Allow(std::string(*rate_limit_key))) {
    refusal_log_.RequestRateLimited(req.remote_addr);
    return refuse(&ServerStats::requests_refused_rate_limit, refusal::RateLimited());
  }
  res.user_data.set(kAdmittedBeforeRouting, true);
  return false;
}

void HttpServer::SetupCors() {
  // When no origin is configured, omit the Access-Control-Allow-Origin header
  // entirely. Emitting "null" would advertise the special "null" origin (used by
  // sandboxed iframes, file:// pages, etc.) as allowed, which is a footgun. The
  // other CORS headers are still set so a deployment can front the server with a
  // proxy that injects the appropriate origin.
  const std::string allow_origin = config_.cors_allow_origin;
  const bool has_origin = !allow_origin.empty();

  // CORS preflight
  server_->Options(".*", [allow_origin, has_origin](const httplib::Request& /*req*/, httplib::Response& res) {
    if (has_origin) {
      res.set_header("Access-Control-Allow-Origin", allow_origin);
    }
    res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization");
    res.status = kHttpNoContent;
  });

  // Add CORS headers to all responses
  server_->set_post_routing_handler(
      [allow_origin, has_origin](const httplib::Request& /*req*/, httplib::Response& res) {
        if (has_origin) {
          res.set_header("Access-Control-Allow-Origin", allow_origin);
        }
      });
}

nvecd::utils::Expected<void, nvecd::utils::Error> HttpServer::Start() {
  using nvecd::utils::ErrorCode;
  using nvecd::utils::MakeError;
  using nvecd::utils::MakeUnexpected;

  std::lock_guard lifecycle_lock(lifecycle_mutex_);
  if (running_ || (server_thread_ && server_thread_->joinable())) {
    auto error = MakeError(ErrorCode::kNetworkAlreadyRunning, "HTTP server already running");
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpHttpServerStart)
        .Field(utils::kLogFieldError, error.to_string())
        .Error();
    return MakeUnexpected(error);
  }

  // Without the event loop httplib falls back to serving each connection on a
  // worker, a path that never ends an AdmittedConnection and so never returns
  // its admission slot.
  if (!static_cast<AdmissionControlledHttpServer&>(*server_).EnableKeepAliveParking()) {
    auto error = MakeError(ErrorCode::kNetworkListenFailed, "HTTP server could not set up its connection event loop");
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpHttpServerStart)
        .Field(utils::kLogFieldError, error.to_string())
        .Error();
    return MakeUnexpected(error);
  }

  // An IPv4 literal, like the TCP listener; the configuration load refuses anything else, this guards direct use.
  if (!nvecd::utils::ParseIPv4(config_.bind)) {
    auto error = listener_error::InvalidBindAddress(config_.bind);
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpHttpServerBind)
        .Field(utils::kLogFieldBind, config_.bind)
        .Field(utils::kLogFieldPort, static_cast<uint64_t>(config_.port))
        .Field(utils::kLogFieldError, error.to_string())
        .Error();
    return MakeUnexpected(error);
  }

  // Port 0 means "let the OS choose"; bind_to_any_port reports back what the
  // listening socket actually got, so GetPort() can answer truthfully.
  errno = 0;
  const int bound_port = config_.port == 0 ? server_->bind_to_any_port(config_.bind)
                                           : (server_->bind_to_port(config_.bind, config_.port) ? config_.port : -1);
  if (bound_port <= 0) {
    // The listener sets SO_REUSEADDR only, so EADDRINUSE here means another
    // process already holds the port. Report that as its own condition: an
    // operator who started a second instance needs to know that, not just that
    // a bind failed.
    auto error = listener_error::BindFailed(config_.bind, config_.port, errno);
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Operation(utils::kLogOpHttpServerBind)
        .Field(utils::kLogFieldBind, config_.bind)
        .Field(utils::kLogFieldPort, static_cast<uint64_t>(config_.port))
        .Field(utils::kLogFieldError, error.to_string())
        .Error();
    return MakeUnexpected(error);
  }
  bound_port_.store(bound_port, std::memory_order_release);

  running_ = true;
  server_thread_ = std::make_unique<std::thread>([this]() {
    const bool listened = server_->listen_after_bind();
    running_.store(false, std::memory_order_release);
    if (!listened) {
      nvecd::utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Operation(utils::kLogOpHttpServerListen)
          .Field(utils::kLogFieldBind, config_.bind)
          .Field(utils::kLogFieldPort, static_cast<uint64_t>(bound_port_.load(std::memory_order_acquire)))
          .Error();
    }
  });
  server_->wait_until_ready();
  if (!server_->is_running()) {
    server_thread_->join();
    bound_port_.store(config_.port, std::memory_order_release);
    auto error = MakeError(ErrorCode::kNetworkListenFailed, "HTTP listener stopped during startup on " + config_.bind +
                                                                ":" + std::to_string(bound_port));
    return MakeUnexpected(error);
  }

  return {};
}

void HttpServer::Stop() {
  std::lock_guard lifecycle_lock(lifecycle_mutex_);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  const bool has_thread = server_thread_ && server_thread_->joinable();
  if (!was_running && !has_thread) {
    return;
  }

  if (server_) {
    server_->stop();
  }

  if (has_thread) {
    server_thread_->join();
  }

  // Nothing is bound any more, so stop reporting the port that was.
  bound_port_.store(config_.port, std::memory_order_release);
}

void HttpServer::SendJson(httplib::Response& res, int status_code, const nlohmann::json& body) {
  res.status = status_code;
  // Stored ids may predate UTF-8 validation; replace invalid bytes instead of throwing.
  res.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void HttpServer::SendError(httplib::Response& res, int status_code, utils::ErrorClass error_class,
                           std::string_view message) {
  if (ErrorClassRetryAfter(error_class)) {
    res.set_header("Retry-After", "1");
  }
  if (error_class == utils::ErrorClass::kNoAuth || error_class == utils::ErrorClass::kWrongPass) {
    res.set_header("WWW-Authenticate", kWwwAuthenticate);
  }
  SendJson(res, status_code, ErrorBodyJson(error_class, message));
}

void HttpServer::SendFailure(httplib::Response& res, const utils::Error& error) {
  const utils::ErrorClass error_class = utils::ClassifyErrorCode(error.code());
  SendError(res, ErrorClassHttpStatus(error_class), error_class, error.message());
}

void HttpServer::SendRefusal(httplib::Response& res, const WriteAdmission& refusal) {
  if (refusal.close_connection) {
    res.set_header("Connection", "close");
  }
  SendFailure(res, refusal.error);
}

bool HttpServer::RefuseWrite(httplib::Response& res, CommandClass command) {
  WriteAdmission refusal;
  if (!WriteRefused(handler_context_, command, &refusal)) {
    return false;
  }
  SendRefusal(res, refusal);
  return true;
}

bool HttpServer::AdmitSearchOrReply(httplib::Response& res, SnapshotCoordinator::AccessGuard* access) {
  if (AdmitSearch(handler_context_, access)) {
    return true;
  }
  SendFailure(res, refusal::Loading());
  return false;
}

std::optional<utils::Error> HttpServer::Unauthorized(const httplib::Request& req) const {
  // No password configured: every request is authorized (matches TCP behavior).
  if (config_.requirepass.empty()) {
    return std::nullopt;
  }

  if (!req.has_header("Authorization")) {
    return refusal::AuthRequired();
  }
  const std::string auth = req.get_header_value("Authorization");

  // "Bearer <password>"
  static constexpr std::string_view kBearerPrefix = "Bearer ";
  if (auth.size() > kBearerPrefix.size() && auth.compare(0, kBearerPrefix.size(), kBearerPrefix) == 0 &&
      utils::ConstantTimeEquals(auth.substr(kBearerPrefix.size()), config_.requirepass)) {
    return std::nullopt;
  }

  // "Basic base64(user:password)" - the username is ignored, only the password
  // is compared, mirroring TCP AUTH which validates the password alone.
  static constexpr std::string_view kBasicPrefix = "Basic ";
  if (auth.size() > kBasicPrefix.size() && auth.compare(0, kBasicPrefix.size(), kBasicPrefix) == 0) {
    auto decoded = Base64Decode(auth.substr(kBasicPrefix.size()));
    if (decoded) {
      auto colon = decoded->find(':');
      const std::string password = (colon == std::string::npos) ? *decoded : decoded->substr(colon + 1);
      if (utils::ConstantTimeEquals(password, config_.requirepass)) {
        return std::nullopt;
      }
    }
  }

  return refusal::WrongPassword();
}

//
// Health check handlers (MygramDB-compatible, Kubernetes-ready)
//

void HttpServer::HandleHealth(const httplib::Request& /*req*/, httplib::Response& res) {
  json response;
  response["status"] = kStatusOk;
  response["timestamp"] = NowUnixSeconds();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthLive(const httplib::Request& /*req*/, httplib::Response& res) {
  // Liveness probe: Always return 200 OK if the process is running
  // This is used by orchestrators (Kubernetes, Docker) to detect deadlocks
  json response;
  response["status"] = kHealthAlive;
  response["timestamp"] = NowUnixSeconds();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthReady(const httplib::Request& /*req*/, httplib::Response& res) {
  // Readiness probe: Return 200 OK if ready to accept traffic, 503 otherwise
  const bool is_ready = !LoadInProgress(handler_context_);

  json response;
  if (is_ready) {
    response["status"] = kHealthReady;
    response["loading"] = false;
  } else {
    response["status"] = kHealthNotReady;
    response["loading"] = true;
    response["reason"] = kHealthLoading;
  }
  response["timestamp"] = NowUnixSeconds();
  SendJson(res, is_ready ? kHttpOk : kHttpServiceUnavailable, response);
}

void HttpServer::HandleHealthPrimary(const httplib::Request& /*req*/, httplib::Response& res) {
  // A memory limit or a lock-mode save keeps the node primary: the VIP must not lose its only writer.
  json response;
  std::string reason;
  if (handler_context_ == nullptr) {
    // Without a handler context there is no replication and nothing that stops writes.
  } else if (handler_context_->replica_role.load(std::memory_order_acquire)) {
    reason = replication::kRoleReplica;
  } else if (handler_context_->role_change.load(std::memory_order_acquire)) {
    reason = kHealthRoleChangeInProgress;
  } else if (handler_context_->durability_failed.load(std::memory_order_acquire)) {
    reason = kHealthDurabilityFailed;
  }
  response["status"] = reason.empty() ? std::string_view(replication::kRolePrimary) : kHealthNotPrimary;
  if (!reason.empty()) {
    response["reason"] = reason;
  }
  response["timestamp"] = NowUnixSeconds();
  SendJson(res, reason.empty() ? kHttpOk : kHttpServiceUnavailable, response);
}

void HttpServer::HandleHealthDetail(const httplib::Request& /*req*/, httplib::Response& res) {
  json response;
  const bool is_loading = LoadInProgress(handler_context_);
  response["status"] = is_loading ? kHealthDegraded : kHealthHealthy;
  response["timestamp"] = NowUnixSeconds();

  const auto inputs = handlers::GatherIntrospectionInputs(handler_context_, EffectiveStats());
  response["uptime_seconds"] = handlers::InfoFieldJson("uptime_seconds", inputs);

  json components;
  components[std::string(kHealthComponentServer)] = {{"status", is_loading ? kHealthLoading : kHealthReady},
                                                     {"loading", is_loading}};

  // Each store's figures under the keys INFO gives them.
  const auto component = [&](std::string_view name, std::initializer_list<std::string_view> keys) {
    json obj;
    for (const auto key : keys) {
      obj[std::string(key)] = handlers::InfoFieldJson(key, inputs);
    }
    obj["status"] = kStatusOk;
    components[std::string(name)] = obj;
  };
  if (handler_context_ != nullptr && handler_context_->event_store) {
    component(kHealthComponentEventStore, {"contexts", "total_events"});
  }
  if (handler_context_ != nullptr && handler_context_->vector_store) {
    component(kHealthComponentVectorStore, {"vectors", "dimension"});
  }
  if (handler_context_ != nullptr && handler_context_->co_index) {
    component(kHealthComponentCooccurrenceIndex, {"tracked_ids"});
  }
  if (handler_context_ != nullptr && handler_context_->metadata_store) {
    component(kHealthComponentMetadataStore, {"metadata_items"});
  }
  response["components"] = components;

  SendJson(res, kHttpOk, response);
}

//
// Metrics handler (Prometheus-compatible)
//

void HttpServer::HandleMetrics(const httplib::Request& req, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    // Use TCP server's stats if available (includes all protocol stats), otherwise use HTTP-only stats
    const ServerStats& effective_stats = EffectiveStats();

    std::ostringstream metrics;

    // Per-group commands; the series sum to the total.
    const auto group_stats = effective_stats.CommandGroupStats();
    metrics << "# HELP nvecd_commands_total Total commands processed\n";
    metrics << "# TYPE nvecd_commands_total counter\n";
    for (const auto& stat : group_stats) {
      metrics << "nvecd_commands_total{command=\"" << CommandGroupName(stat.group) << "\"} " << stat.calls << "\n";
    }
    metrics << "\n";
    metrics << "# HELP nvecd_commands_failed_total Commands that did not succeed\n";
    metrics << "# TYPE nvecd_commands_failed_total counter\n";
    for (const auto& stat : group_stats) {
      metrics << "nvecd_commands_failed_total{command=\"" << CommandGroupName(stat.group) << "\"} " << stat.failed
              << "\n";
    }
    metrics << "\n";

    metrics << handlers::FormatInfoMetrics(handlers::GatherIntrospectionInputs(handler_context_, effective_stats));

    res.status = kHttpOk;
    res.set_content(metrics.str(), "text/plain; version=0.0.4; charset=utf-8");

  } catch (const std::exception& e) {
    nvecd::utils::StructuredLog()
        .Event(utils::kLogServerError)
        .Type(utils::kLogException)
        .Field(utils::kLogFieldMethod, req.method)
        .Field(utils::kLogFieldRoute, req.path)
        .ClientIp(req.remote_addr)
        .Field(utils::kLogFieldError, e.what())
        .Error();
    SendFailure(res, refusal::Internal());
  }
}

}  // namespace nvecd::server
