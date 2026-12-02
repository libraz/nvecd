/**
 * @file http_server.cpp
 * @brief HTTP server implementation
 *
 * Reference: ../mygram-db/src/server/http_server.cpp
 * Reusability: 80% (infrastructure, health endpoints)
 * Adapted for: nvecd vector operations
 */

#include "server/http_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_map>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/command_parser.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/http_body_parser.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/wal_codec.h"
#include "server/write_admission.h"
#include "similarity/similarity_result.h"
#include "storage/snapshot_fork.h"
#include "storage/wal.h"
#include "utils/memory_utils.h"
#include "utils/network_utils.h"
#include "utils/number_format.h"
#include "utils/string_utils.h"
#include "utils/structured_log.h"
#include "utils/wire_limits.h"
#include "vectors/vector_store.h"
#include "version.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {
// HTTP status codes
constexpr int kHttpOk = 200;
constexpr int kHttpNoContent = 204;
constexpr int kHttpBadRequest = 400;
constexpr int kHttpUnauthorized = 401;
constexpr int kHttpForbidden = 403;
constexpr int kHttpTooManyRequests = 429;
constexpr int kHttpNotFound = 404;
constexpr int kHttpConflict = 409;
constexpr int kHttpGone = 410;
constexpr int kHttpUnprocessableEntity = 422;
constexpr int kHttpInternalServerError = 500;
constexpr int kHttpServiceUnavailable = 503;
constexpr char kServerLoadingMessage[] = "Server is loading, please try again later";

class AdmissionControlledHttpServer final : public httplib::Server {
 public:
  AdmissionControlledHttpServer(size_t max_connections, size_t max_connections_per_ip)
      : max_connections_(max_connections), max_connections_per_ip_(max_connections_per_ip) {}

 private:
  bool Acquire(const std::string& peer) {
    std::lock_guard<std::mutex> lock(admission_mutex_);
    if (max_connections_ != 0 && active_connections_ >= max_connections_) {
      return false;
    }
    const auto current = active_by_ip_.find(peer);
    const size_t peer_count = current == active_by_ip_.end() ? 0 : current->second;
    if (max_connections_per_ip_ != 0 && peer_count >= max_connections_per_ip_) {
      return false;
    }
    ++active_connections_;
    ++active_by_ip_[peer];
    return true;
  }

  void Release(const std::string& peer) {
    std::lock_guard<std::mutex> lock(admission_mutex_);
    if (active_connections_ > 0) {
      --active_connections_;
    }
    auto current = active_by_ip_.find(peer);
    if (current != active_by_ip_.end() && --current->second == 0) {
      active_by_ip_.erase(current);
    }
  }

  // Mirrors the base implementation, with admission control in front of it. The
  // peer address is resolved once and used both to key the per-IP limit and to
  // populate the request, so the limit counts the same peer the handlers see.
  bool process_and_close_socket(socket_t socket) override {
    std::string remote_addr;
    int remote_port = 0;
    httplib::detail::get_remote_ip_and_port(socket, remote_addr, remote_port);

    if (!Acquire(remote_addr)) {
      // A refused connection is closed outright rather than drained: there is
      // no response to flush, and draining would hold the slot the limit just
      // declined to grant.
      httplib::detail::shutdown_socket(socket);
      httplib::detail::close_socket(socket);
      return false;
    }
    const auto release = httplib::detail::scope_exit([this, &remote_addr]() { Release(remote_addr); });

    std::string local_addr;
    int local_port = 0;
    httplib::detail::get_local_ip_and_port(socket, local_addr, local_port);

    bool websocket_upgraded = false;
    const bool result = serve_guarded([&]() {
      return httplib::detail::process_server_socket(
          svr_sock_, socket, keep_alive_max_count_, keep_alive_timeout_sec_, read_timeout_sec_, read_timeout_usec_,
          write_timeout_sec_, write_timeout_usec_,
          [&](httplib::Stream& stream, bool close_connection, bool& connection_closed) {
            return process_request(stream, remote_addr, remote_port, local_addr, local_port, close_connection,
                                   connection_closed, nullptr, &websocket_upgraded);
          });
    });

    httplib::detail::drain_and_close_socket(socket);
    return result;
  }

  const size_t max_connections_;
  const size_t max_connections_per_ip_;
  std::mutex admission_mutex_;
  size_t active_connections_ = 0;
  std::unordered_map<std::string, size_t> active_by_ip_;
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

/**
 * @brief Map a domain error code to an appropriate HTTP status code.
 *
 * Keeps HTTP status semantics aligned with the typed error returned by the
 * shared handlers, instead of sniffing POSIX error strings.
 */
int ErrorCodeToHttpStatus(utils::ErrorCode code) {
  switch (code) {
    case utils::ErrorCode::kVectorNotFound:
    case utils::ErrorCode::kNotFound:
    case utils::ErrorCode::kStorageFileNotFound:
    case utils::ErrorCode::kConfigFileNotFound:
      return kHttpNotFound;
    case utils::ErrorCode::kInvalidArgument:
    case utils::ErrorCode::kCommandInvalidArgument:
    case utils::ErrorCode::kCommandMissingArgument:
    case utils::ErrorCode::kCommandInvalidTopK:
    case utils::ErrorCode::kCommandInvalidVector:
    case utils::ErrorCode::kCommandSyntaxError:
    case utils::ErrorCode::kCommandParseError:
    case utils::ErrorCode::kEventInvalidScore:
    // Raised by the identifier rules for EVENT context and item ids.
    case utils::ErrorCode::kEventStoreError:
    case utils::ErrorCode::kVectorDimensionMismatch:
    case utils::ErrorCode::kVectorInvalidDimension:
      return kHttpBadRequest;
    case utils::ErrorCode::kPermissionDenied:
      return kHttpForbidden;
    case utils::ErrorCode::kSnapshotAlreadyInProgress:
    // The node's replication role does not allow the operation.
    case utils::ErrorCode::kReplicationRoleConflict:
      return kHttpConflict;
    // The id was permanently deleted; writes to it are refused for good.
    case utils::ErrorCode::kEventItemDeleted:
      return kHttpGone;
    // The snapshot file itself is unusable, not the request.
    case utils::ErrorCode::kSnapshotLoadFailed:
    case utils::ErrorCode::kSnapshotVerifyFailed:
    case utils::ErrorCode::kSnapshotInfoFailed:
      return kHttpUnprocessableEntity;
    // Durability could not accept the write. The state is unchanged and the
    // condition is transient from the client's point of view, so it is
    // reported as unavailable rather than as a request defect.
    case utils::ErrorCode::kWalWriteError:
    case utils::ErrorCode::kWalNotOpen:
    case utils::ErrorCode::kWalRotationFailed:
    // Snapshot admission refused because the server is shutting down.
    case utils::ErrorCode::kCancelled:
      return kHttpServiceUnavailable;
    default:
      return kHttpInternalServerError;
  }
}

/**
 * @brief Admission for a write or dump on the HTTP surface
 *
 * Loading is checked here for store writes; everything else is the decision TCP uses.
 *
 * @return true when the command must be refused, with the refusal in @p refusal
 */
bool WriteRefused(const HandlerContext* handler_context, CommandClass command, WriteAdmission* refusal) {
  if (handler_context == nullptr) {
    return false;
  }
  const bool store_write = command == CommandClass::kGrowthWrite || command == CommandClass::kDeleteWrite;
  if (store_write && handler_context->loading.load(std::memory_order_acquire)) {
    refusal->admitted = false;
    refusal->message = kServerLoadingMessage;
    refusal->http_status = kHttpServiceUnavailable;
    return true;
  }
  *refusal = EvaluateWriteAdmission(command, WriteOrigin::kClient, ReadAdmissionState(*handler_context));
  return !refusal->admitted;
}

/// Set the headers a write refusal asks for; the caller sends the error body.
void SetRefusalHeaders(httplib::Response& res, const WriteAdmission& refusal) {
  if (refusal.retry_after) {
    res.set_header("Retry-After", "1");
  }
  if (refusal.close_connection) {
    res.set_header("Connection", "close");
  }
}

bool LoadInProgress(const HandlerContext* handler_context) {
  return handler_context != nullptr && handler_context->loading.load(std::memory_order_acquire);
}

/**
 * @brief Admit a store write, refusing it before it waits on the snapshot gate
 *
 * The refusal is re-checked once admitted, as on TCP.
 *
 * @return true when admitted with @p access held; false with the refusal in @p refusal
 */
bool AdmitWrite(const HandlerContext* handler_context, CommandClass command, SnapshotCoordinator::AccessGuard* access,
                WriteAdmission* refusal) {
  if (WriteRefused(handler_context, command, refusal)) {
    return false;
  }
  if (handler_context == nullptr) {
    return true;
  }
  *access = handler_context->snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
  return !WriteRefused(handler_context, command, refusal);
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

HttpServer::HttpServer(HttpServerConfig config, HandlerContext* handler_context, const config::Config* full_config,
                       std::atomic<bool>* loading, ServerStats* tcp_stats, RateLimiter* rate_limiter)
    : config_(std::move(config)),
      handler_context_(handler_context),
      full_config_(full_config),
      loading_(loading),
      tcp_stats_(tcp_stats),
      rate_limiter_(rate_limiter) {
  bound_port_.store(config_.port, std::memory_order_release);
  parsed_allow_cidrs_ = utils::ParseCidrList(config_.allow_cidrs);
  parsed_monitoring_allow_cidrs_ = utils::ParseCidrList(config_.monitoring_allow_cidrs);

  // Standalone HTTP users do not have NvecdServer's shared limiter. Build a
  // local one from the same config instead of silently bypassing rate limits.
  if (rate_limiter_ == nullptr && full_config_ != nullptr && full_config_->api.rate_limiting.enable) {
    const auto& rate = full_config_->api.rate_limiting;
    owned_rate_limiter_ = std::make_unique<RateLimiter>(rate.capacity, rate.refill_rate, rate.max_clients);
    rate_limiter_ = owned_rate_limiter_.get();
  }

  server_ = std::make_unique<AdmissionControlledHttpServer>(config_.max_connections, config_.max_connections_per_ip);
  const size_t worker_threads = std::max<size_t>(1, config_.worker_threads);
  const size_t max_queued_connections = std::max<size_t>(1, config_.max_queued_connections);
  server_->new_task_queue = [worker_threads, max_queued_connections] {
    return new httplib::ThreadPool(worker_threads, max_queued_connections);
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
          .Event("server_error")
          .Field("operation", "setsockopt")
          .Field("option", "SO_REUSEADDR")
          .Field("error", std::string(strerror(errno)))
          .Error();
    }
  });

  // Set timeouts
  server_->set_read_timeout(config_.read_timeout_sec, 0);
  server_->set_write_timeout(config_.write_timeout_sec, 0);

  // Bound the request body size. httplib defaults CPPHTTPLIB_PAYLOAD_MAX_LENGTH
  // to SIZE_MAX, so without this an unbounded body could exhaust memory.
  if (config_.max_payload_bytes > 0) {
    server_->set_payload_max_length(config_.max_payload_bytes);
  }

  // Setup network ACL before registering routes
  SetupAccessControl();

  // Setup routes
  SetupRoutes();

  // httplib answers unknown routes, unsupported methods and oversized bodies
  // itself; give those the {"error": ...} body every other failure carries.
  server_->set_error_handler([](const httplib::Request& /*req*/, httplib::Response& res) {
    if (!res.body.empty()) {
      return httplib::Server::HandlerResponse::Unhandled;
    }
    SendError(res, res.status, httplib::status_message(res.status));
    return httplib::Server::HandlerResponse::Handled;
  });

  // Setup CORS if enabled
  if (config_.enable_cors) {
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
  if (tcp_stats_ != nullptr) {
    return *tcp_stats_;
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
    case RouteMethod::kDelete:
      return "DELETE";
  }
  return "";
}

void HttpServer::RegisterHandler(RouteMethod method, const std::string& path, httplib::Server::Handler handler) {
  switch (method) {
    case RouteMethod::kGet:
      server_->Get(path, std::move(handler));
      return;
    case RouteMethod::kPost:
      server_->Post(path, std::move(handler));
      return;
    case RouteMethod::kDelete:
      server_->Delete(path, std::move(handler));
      return;
  }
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

void HttpServer::RegisterRoute(RouteMethod method, const std::string& path, CommandType command, RouteHandler handler) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, command, handler](const httplib::Request& req, httplib::Response& res) {
    // Accounted on every exit path, including the rejection below.
    CommandStatsScope stats_scope(EffectiveStats(), command);

    // Credentials are checked here rather than inside each handler, so a route
    // cannot serve a gated operation to an uncredentialed caller by omitting a
    // check of its own. The rejection happens before the handler reads any
    // state or assembles any body.
    if (GetCommandPrivilege(command) != CommandPrivilege::kRead && !IsAuthorized(req)) {
      SendError(res, kHttpUnauthorized, "Authentication required");
      return;
    }

    (this->*handler)(req, res);

    if (res.status >= kHttpOk && res.status < kHttpBadRequest) {
      stats_scope.MarkSucceeded();
    }
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::RegisterBatchRoute(RouteMethod method, const std::string& path, CommandType command,
                                    RouteHandler handler) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, command, handler](const httplib::Request& req, httplib::Response& res) {
    if (GetCommandPrivilege(command) != CommandPrivilege::kRead && !IsAuthorized(req)) {
      CountWholeRequestFailure(command);
      SendError(res, kHttpUnauthorized, "Authentication required");
      return;
    }
    (this->*handler)(req, res);
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::CountWholeRequestFailure(CommandType command) {
  CommandStatsScope failed_scope(EffectiveStats(), command);
}

void HttpServer::RegisterUncountedRoute(RouteMethod method, const std::string& path, RouteHandler handler) {
  RegisterHandler(method, path,
                  [this, handler](const httplib::Request& req, httplib::Response& res) { (this->*handler)(req, res); });
}

void HttpServer::RegisterMonitoringRoute(const std::string& path, RouteHandler handler) {
  RegisterUncountedRoute(RouteMethod::kGet, path, handler);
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
  RegisterRoute(RouteMethod::kDelete, "/vecset", CommandType::kVecdel, &HttpServer::HandleVecdel);
  RegisterRoute(RouteMethod::kPost, "/metaset", CommandType::kMetaset, &HttpServer::HandleMetaset);
  RegisterRoute(RouteMethod::kDelete, "/item", CommandType::kItemdel, &HttpServer::HandleItemdel);
  RegisterRoute(RouteMethod::kDelete, "/context", CommandType::kCtxdel, &HttpServer::HandleCtxdel);
  RegisterRoute(RouteMethod::kGet, "/context", CommandType::kCtxget, &HttpServer::HandleCtxget);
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
  RegisterRoute(RouteMethod::kPost, "/dump/verify", CommandType::kDumpVerify, &HttpServer::HandleDumpVerify);
  RegisterRoute(RouteMethod::kPost, "/dump/info", CommandType::kDumpInfo, &HttpServer::HandleDumpInfo);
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

  // Debug mode
  RegisterRoute(RouteMethod::kPost, "/debug/on", CommandType::kDebugOn, &HttpServer::HandleDebugOn);
  RegisterRoute(RouteMethod::kPost, "/debug/off", CommandType::kDebugOff, &HttpServer::HandleDebugOff);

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
    const std::string remote = req.remote_addr.empty() ? std::string("<unknown>") : req.remote_addr;
    // A refused request to a command route is one failed command of that
    // route's group, as a refused TCP line is; other paths are not commands.
    auto refuse = [&](int status, const std::string& message) {
      std::optional<CommandStatsScope> refused_scope;
      if (const auto command = RouteCommand(req)) {
        refused_scope.emplace(EffectiveStats(), *command);
      }
      SendError(res, status, message);
      return httplib::Server::HandlerResponse::Handled;
    };
    const bool allowed =
        utils::IsIPAllowed(req.remote_addr, parsed_allow_cidrs_) ||
        (IsMonitoringRoute(req) && utils::IsIPAllowed(req.remote_addr, parsed_monitoring_allow_cidrs_));
    if (!allowed) {
      nvecd::utils::StructuredLog rejection;
      rejection.Event("server_warning").Field("type", "http_request_rejected_acl").Field("remote_addr", remote);
      if (parsed_allow_cidrs_.empty()) {
        rejection.Field("reason", utils::kAclEmptyReason);
      }
      rejection.Warn();
      return refuse(kHttpForbidden, "Access denied by network.allow_cidrs");
    }

    if (rate_limiter_ != nullptr && !rate_limiter_->Allow(remote)) {
      nvecd::utils::StructuredLog()
          .Event("server_warning")
          .Field("type", "http_request_rate_limited")
          .Field("remote_addr", remote)
          .Warn();
      return refuse(kHttpTooManyRequests, "Rate limit exceeded");
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });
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
    res.set_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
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
        .Event("server_error")
        .Field("operation", "http_server_start")
        .Field("error", error.to_string())
        .Error();
    return MakeUnexpected(error);
  }

  spdlog::info("Starting HTTP server on {}:{}", config_.bind, config_.port);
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
    const int bind_errno = errno;
    const bool address_in_use = bind_errno == EADDRINUSE;
    const std::string target = config_.bind + ":" + std::to_string(config_.port);
    const std::string detail = address_in_use ? " (another server is listening on this address)"
                                              : (bind_errno != 0 ? " (" + std::string(strerror(bind_errno)) + ")" : "");
    auto error = MakeError(address_in_use ? ErrorCode::kNetworkAddressInUse : ErrorCode::kNetworkBindFailed,
                           "Failed to bind to " + target + detail);
    nvecd::utils::StructuredLog()
        .Event("server_error")
        .Field("operation", "http_server_bind")
        .Field("bind", config_.bind)
        .Field("port", static_cast<uint64_t>(config_.port))
        .Field("error", error.to_string())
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
          .Event("server_error")
          .Field("operation", "http_server_listen")
          .Field("bind", config_.bind)
          .Field("port", static_cast<uint64_t>(bound_port_.load(std::memory_order_acquire)))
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

  spdlog::info("HTTP server started successfully on {}:{}", config_.bind, bound_port);
  return {};
}

void HttpServer::Stop() {
  std::lock_guard lifecycle_lock(lifecycle_mutex_);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  const bool has_thread = server_thread_ && server_thread_->joinable();
  if (!was_running && !has_thread) {
    return;
  }

  spdlog::info("Stopping HTTP server...");

  if (server_) {
    server_->stop();
  }

  if (has_thread) {
    server_thread_->join();
  }

  // Nothing is bound any more, so stop reporting the port that was.
  bound_port_.store(config_.port, std::memory_order_release);

  spdlog::info("HTTP server stopped");
}

void HttpServer::SendJson(httplib::Response& res, int status_code, const nlohmann::json& body) {
  res.status = status_code;
  // Stored ids may predate UTF-8 validation; replace invalid bytes instead of throwing.
  res.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void HttpServer::SendError(httplib::Response& res, int status_code, const std::string& message) {
  json error_obj;
  error_obj["error"] = message;
  SendJson(res, status_code, error_obj);
}

bool HttpServer::IsAuthorized(const httplib::Request& req) const {
  // No password configured: every request is authorized (matches TCP behavior).
  if (config_.requirepass.empty()) {
    return true;
  }

  if (!req.has_header("Authorization")) {
    return false;
  }
  const std::string auth = req.get_header_value("Authorization");

  // "Bearer <password>"
  static constexpr std::string_view kBearerPrefix = "Bearer ";
  if (auth.size() > kBearerPrefix.size() && auth.compare(0, kBearerPrefix.size(), kBearerPrefix) == 0) {
    return utils::ConstantTimeEquals(auth.substr(kBearerPrefix.size()), config_.requirepass);
  }

  // "Basic base64(user:password)" - the username is ignored, only the password
  // is compared, mirroring TCP AUTH which validates the password alone.
  static constexpr std::string_view kBasicPrefix = "Basic ";
  if (auth.size() > kBasicPrefix.size() && auth.compare(0, kBasicPrefix.size(), kBasicPrefix) == 0) {
    auto decoded = Base64Decode(auth.substr(kBasicPrefix.size()));
    if (!decoded) {
      return false;
    }
    auto colon = decoded->find(':');
    const std::string password = (colon == std::string::npos) ? *decoded : decoded->substr(colon + 1);
    return utils::ConstantTimeEquals(password, config_.requirepass);
  }

  return false;
}

//
// Health check handlers (MygramDB-compatible, Kubernetes-ready)
// Reference: ../mygram-db/src/server/http_server.cpp (lines 974-1098)
// Reusability: 95%
//

void HttpServer::HandleHealth(const httplib::Request& /*req*/, httplib::Response& res) {
  json response;
  response["status"] = "ok";
  response["timestamp"] =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthLive(const httplib::Request& /*req*/, httplib::Response& res) {
  // Liveness probe: Always return 200 OK if the process is running
  // This is used by orchestrators (Kubernetes, Docker) to detect deadlocks
  json response;
  response["status"] = "alive";
  response["timestamp"] =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthReady(const httplib::Request& /*req*/, httplib::Response& res) {
  // Readiness probe: Return 200 OK if ready to accept traffic, 503 otherwise
  bool is_ready = (loading_ == nullptr || !loading_->load());

  json response;
  if (is_ready) {
    response["status"] = "ready";
    response["loading"] = false;
    response["timestamp"] =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    SendJson(res, kHttpOk, response);
  } else {
    response["status"] = "not_ready";
    response["loading"] = true;
    response["reason"] = "Server is loading";
    response["timestamp"] =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    SendJson(res, kHttpServiceUnavailable, response);
  }
}

void HttpServer::HandleHealthPrimary(const httplib::Request& /*req*/, httplib::Response& res) {
  // A memory limit or a lock-mode save keeps the node primary: the VIP must not lose its only writer.
  json response;
  std::string reason;
  if (handler_context_ == nullptr) {
    // Without a handler context there is no replication and nothing that stops writes.
  } else if (handler_context_->replica_role.load(std::memory_order_acquire)) {
    reason = "replica";
  } else if (handler_context_->role_change.load(std::memory_order_acquire)) {
    reason = "role change in progress";
  } else if (handler_context_->durability_failed.load(std::memory_order_acquire)) {
    reason = "durability failed";
  }
  response["status"] = reason.empty() ? "primary" : "not_primary";
  if (!reason.empty()) {
    response["reason"] = reason;
  }
  response["timestamp"] =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  SendJson(res, reason.empty() ? kHttpOk : kHttpServiceUnavailable, response);
}

void HttpServer::SendReplicationReply(httplib::Response& res,
                                      const std::function<handlers::ReplicationHttpReply()>& handle) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    const auto reply = handle();
    SendJson(res, reply.status, reply.body);
  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in a replication route: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleReplicationStatus(const httplib::Request& /*req*/, httplib::Response& res) {
  SendReplicationReply(res, [this] { return handlers::HandleReplicationStatusHttp(*handler_context_); });
}

void HttpServer::HandleReplicationFollow(const httplib::Request& req, httplib::Response& res) {
  SendReplicationReply(res, [&] { return handlers::HandleReplicationFollowHttp(*handler_context_, req.body); });
}

void HttpServer::HandleReplicationPromote(const httplib::Request& req, httplib::Response& res) {
  SendReplicationReply(res, [&] { return handlers::HandleReplicationPromoteHttp(*handler_context_, req.body); });
}

void HttpServer::HandleReplicationHandover(const httplib::Request& req, httplib::Response& res) {
  SendReplicationReply(res, [&] { return handlers::HandleReplicationHandoverHttp(*handler_context_, req.body); });
}

void HttpServer::HandleHealthDetail(const httplib::Request& /*req*/, httplib::Response& res) {
  // Detailed health: Return comprehensive component status
  json response;

  // Overall status
  bool is_loading = (loading_ != nullptr && loading_->load());
  response["status"] = is_loading ? "degraded" : "healthy";
  response["timestamp"] =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

  const ServerStats& effective_stats = EffectiveStats();
  response["uptime_seconds"] = effective_stats.GetUptimeSeconds();

  // Components status
  json components;

  // Server component
  json server_comp;
  server_comp["status"] = is_loading ? "loading" : "ready";
  server_comp["loading"] = is_loading;
  components["server"] = server_comp;

  // Event store component
  if (handler_context_ != nullptr && handler_context_->event_store) {
    json event_comp;
    event_comp["status"] = "ok";
    auto event_stats = handler_context_->event_store->GetStatistics();
    event_comp["contexts"] = event_stats.active_contexts;
    event_comp["total_events"] = event_stats.total_events;
    components["event_store"] = event_comp;
  }

  // Vector store component
  if (handler_context_ != nullptr && handler_context_->vector_store) {
    json vector_comp;
    vector_comp["status"] = "ok";
    auto vector_stats = handler_context_->vector_store->GetStatistics();
    vector_comp["vectors"] = vector_stats.vector_count;
    vector_comp["dimension"] = vector_stats.dimension;
    components["vector_store"] = vector_comp;
  }

  // Co-occurrence index component
  if (handler_context_ != nullptr && handler_context_->co_index) {
    json co_comp;
    co_comp["status"] = "ok";
    auto co_stats = handler_context_->co_index->GetStatistics();
    co_comp["tracked_ids"] = co_stats.tracked_ids;
    components["co_index"] = co_comp;
  }

  response["components"] = components;

  SendJson(res, kHttpOk, response);
}

//
// Info and Config handlers (MygramDB-compatible)
// Reference: ../mygram-db/src/server/http_server.cpp (lines 822-972)
// Reusability: 75% (adapted for nvecd stores)
//

void HttpServer::HandleInfo(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    json response;

    // Use TCP server's stats if available (includes all protocol stats), otherwise use HTTP-only stats
    const ServerStats& effective_stats = EffectiveStats();

    // Server info
    response["server"] = "nvecd";
    response["version"] = nvecd::Version::String();
    response["uptime_seconds"] = effective_stats.GetUptimeSeconds();

    // Statistics (direct field access from simple ServerStats)
    response["total_requests"] = effective_stats.total_commands.load();
    response["total_commands_processed"] = effective_stats.total_commands.load();
    response["failed_commands"] = effective_stats.failed_commands.load();
    response["wal_replay_records_skipped"] = effective_stats.wal_replay_records_skipped.load();

    // Same per-group figures as the TCP INFO Commandstats section.
    json commandstats = json::object();
    for (const auto& stat : effective_stats.CommandGroupStats()) {
      commandstats[std::string(CommandGroupName(stat.group))] = {{"calls", stat.calls}, {"failed", stat.failed}};
    }
    response["commandstats"] = commandstats;

    // Memory statistics, computed by the same routine TCP INFO uses.
    const auto memory_figures =
        handler_context_ != nullptr ? handlers::GatherMemoryFigures(*handler_context_) : handlers::MemoryFigures{};
    const size_t event_memory = memory_figures.events_bytes;
    const size_t vector_memory = memory_figures.vectors_bytes;
    const size_t co_memory = memory_figures.co_index_bytes;

    // Process memory information (retrieved early for peak memory fields)
    auto proc_info = utils::GetProcessMemoryInfo();

    json memory_obj;
    // Vector matrix only, as TCP INFO reports it; store totals follow separately.
    memory_obj["used_memory_bytes"] = memory_figures.vector_matrix_bytes;
    memory_obj["used_memory_human"] = utils::FormatBytes(memory_figures.vector_matrix_bytes);
    memory_obj["used_memory_stores_bytes"] = memory_figures.StoresTotal();
    memory_obj["peak_memory_bytes"] = proc_info ? proc_info->peak_rss_bytes : 0;
    memory_obj["peak_memory_human"] = utils::FormatBytes(proc_info ? proc_info->peak_rss_bytes : 0);
    memory_obj["used_memory_events"] = utils::FormatBytes(event_memory);
    memory_obj["used_memory_vectors"] = utils::FormatBytes(vector_memory);
    memory_obj["used_memory_co_occurrence"] = utils::FormatBytes(co_memory);
    memory_obj["ann_index_bytes"] = memory_figures.ann_index_bytes;
    memory_obj["ann_stash_bytes"] = memory_figures.ann_stash_bytes;
    memory_obj["memory_limit_bytes"] = memory_figures.memory_limit_bytes;
    memory_obj["memory_limited"] = memory_figures.memory_limited ? 1 : 0;

    // System memory information
    auto sys_info = utils::GetSystemMemoryInfo();
    if (sys_info) {
      memory_obj["total_system_memory"] = sys_info->total_physical_bytes;
      memory_obj["total_system_memory_human"] = utils::FormatBytes(sys_info->total_physical_bytes);
      memory_obj["available_system_memory"] = sys_info->available_physical_bytes;
      memory_obj["available_system_memory_human"] = utils::FormatBytes(sys_info->available_physical_bytes);
      if (sys_info->total_physical_bytes > 0) {
        double usage_ratio = 1.0 - static_cast<double>(sys_info->available_physical_bytes) /
                                       static_cast<double>(sys_info->total_physical_bytes);
        memory_obj["system_memory_usage_ratio"] = usage_ratio;
      }
    }

    // Process memory details
    if (proc_info) {
      memory_obj["process_rss"] = proc_info->rss_bytes;
      memory_obj["process_rss_human"] = utils::FormatBytes(proc_info->rss_bytes);
      memory_obj["process_rss_peak"] = proc_info->peak_rss_bytes;
      memory_obj["process_rss_peak_human"] = utils::FormatBytes(proc_info->peak_rss_bytes);
    }

    // Memory health status
    auto health = sys_info ? utils::GetMemoryHealthStatus(*sys_info) : utils::MemoryHealthStatus::UNKNOWN;
    memory_obj["memory_health"] = utils::MemoryHealthStatusToString(health);

    response["memory"] = memory_obj;

    // Store statistics
    json stores_obj;

    if (handler_context_ != nullptr && handler_context_->event_store) {
      auto event_stats = handler_context_->event_store->GetStatistics();
      json event_obj;
      event_obj["contexts"] = event_stats.active_contexts;
      event_obj["total_events"] = event_stats.total_events;
      event_obj["deleted_items"] = event_stats.deleted_items;
      event_obj["deleted_item_events_dropped"] = event_stats.deleted_item_events_dropped;
      stores_obj["event_store"] = event_obj;
    }

    if (handler_context_ != nullptr && handler_context_->vector_store) {
      auto vector_stats = handler_context_->vector_store->GetStatistics();
      json vector_obj;
      vector_obj["vectors"] = vector_stats.vector_count;
      vector_obj["dimension"] = vector_stats.dimension;
      stores_obj["vector_store"] = vector_obj;
    }

    if (handler_context_ != nullptr && handler_context_->co_index) {
      auto co_stats = handler_context_->co_index->GetStatistics();
      json co_obj;
      co_obj["tracked_ids"] = co_stats.tracked_ids;
      stores_obj["co_index"] = co_obj;
    }

    response["stores"] = stores_obj;

    // Same figures and names as the TCP INFO Maintenance section.
    const auto maintenance = handler_context_ != nullptr ? handlers::GatherMaintenanceFigures(*handler_context_)
                                                         : handlers::MaintenanceFigures{};
    json maintenance_obj;
    maintenance_obj["decay_runs"] = maintenance.decay_runs;
    maintenance_obj["decay_last_duration_ms"] = handlers::DecayLastDurationMs(maintenance);
    maintenance_obj["decay_last_time"] = maintenance.decay_last_time;
    maintenance_obj["co_pairs"] = maintenance.co_pairs;
    maintenance_obj["sweep_passes"] = maintenance.sweep_passes;
    maintenance_obj["sweep_removed"] = maintenance.sweep_removed;
    maintenance_obj["contexts_evicted"] = maintenance.contexts_evicted;
    maintenance_obj["context_states_evicted"] = maintenance.context_states_evicted;
    maintenance_obj["snapshot_last_size_bytes"] = maintenance.snapshot_last_size_bytes;
    maintenance_obj["snapshot_last_duration_ms"] = maintenance.snapshot_last_duration_ms;
    response["maintenance"] = maintenance_obj;

    // Cache statistics (matches the field names used by /cache/stats).
    const auto* info_cache = (handler_context_ != nullptr) ? handlers::ReportedCache(*handler_context_) : nullptr;
    json cache_obj;
    if (info_cache != nullptr) {
      auto cache_stats = info_cache->GetStatistics();
      cache_obj["enabled"] = info_cache->IsEnabled();
      cache_obj["total_queries"] = cache_stats.total_queries;
      cache_obj["cache_hits"] = cache_stats.cache_hits;
      cache_obj["cache_misses"] = cache_stats.cache_misses;
      cache_obj["hit_rate"] = cache_stats.HitRate();
      cache_obj["current_entries"] = cache_stats.current_entries;
      cache_obj["current_memory_bytes"] = cache_stats.current_memory_bytes;
      cache_obj["evictions"] = cache_stats.evictions;
      cache_obj["time_saved_ms"] = cache_stats.TotalTimeSaved();
    } else {
      cache_obj["enabled"] = false;
    }
    response["cache"] = cache_obj;

    // Same keys and values as the TCP INFO Replication section and GET /replication/status.
    response["replication"] = handlers::ReplicationStatusJson(handler_context_ != nullptr
                                                                  ? handlers::GatherReplicationStatus(*handler_context_)
                                                                  : replication::ReplicationStatus{});

    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleInfo: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleConfig(const httplib::Request& /*req*/, httplib::Response& res) {
  if (full_config_ == nullptr) {
    SendError(res, kHttpInternalServerError, "Configuration not available");
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    json response;

    // Network config summary (no bind/port exposure for security)
    json net_obj;
    net_obj["tcp_enabled"] = full_config_->api.tcp.enable;
    net_obj["http_enabled"] = full_config_->api.http.enable;
    net_obj["allow_cidrs_configured"] = !full_config_->network.allow_cidrs.empty();
    net_obj["monitoring_allow_cidrs_configured"] = !full_config_->network.monitoring_allow_cidrs.empty();
    response["network"] = net_obj;

    // Event store config
    json events_obj;
    events_obj["ctx_buffer_size"] = full_config_->events.ctx_buffer_size;
    events_obj["max_contexts"] = full_config_->events.max_contexts;
    events_obj["max_neighbors_per_item"] = full_config_->events.max_neighbors_per_item;
    events_obj["min_support"] = full_config_->events.min_support;
    events_obj["decay_interval_sec"] = full_config_->events.decay_interval_sec;
    events_obj["retract_on_evict"] = full_config_->events.retract_on_evict;
    events_obj["seed_recency_floor"] = full_config_->events.seed_recency_floor;
    response["events"] = events_obj;

    // Vector store config
    json vectors_obj;
    vectors_obj["default_dimension"] = full_config_->vectors.default_dimension;
    response["vectors"] = vectors_obj;

    // Similarity config
    json similarity_obj;
    similarity_obj["default_top_k"] = full_config_->similarity.default_top_k;
    similarity_obj["fusion_alpha"] = full_config_->similarity.fusion_alpha;
    response["similarity"] = similarity_obj;

    response["notes"] = "Sensitive configuration values are redacted. Use CONFIG SHOW over TCP for full details.";

    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleConfig: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

//
// nvecd-specific operation handlers
// These reuse the same stores, cache key components, and typed handlers as the
// TCP path so behavior stays consistent across surfaces.
//

void HttpServer::HandleEvent(const httplib::Request& req, httplib::Response& res) {
  // The event type is not known before parsing: refuse what refuses every event, then judge the parsed one.
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kDeleteWrite, &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    auto parsed_command = ParseEventObject(*body);
    if (!parsed_command) {
      SendError(res, kHttpBadRequest, parsed_command.error().message());
      return;
    }
    Command command = std::move(*parsed_command);

    // Taken after parsing so a slow or malformed body never holds up a snapshot.
    SnapshotCoordinator::AccessGuard snapshot_access;
    if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
      SetRefusalHeaders(res, refusal);
      SendError(res, refusal.http_status, refusal.message);
      return;
    }

    auto outcome = ApplyWrite(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleEvent: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleEvents(const httplib::Request& req, httplib::Response& res) {
  const auto refuse_whole = [&](int status, const std::string& message) {
    CountWholeRequestFailure(CommandType::kEvent);
    SendError(res, status, message);
  };

  // The event types are not known before parsing: refuse what refuses every event.
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kDeleteWrite, &refusal)) {
    CountWholeRequestFailure(CommandType::kEvent);
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      refuse_whole(kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"events"}); !fields) {
      refuse_whole(kHttpBadRequest, fields.error().message());
      return;
    }
    const auto events_field = body->find("events");
    if (events_field == body->end()) {
      refuse_whole(kHttpBadRequest, "Missing required field: events");
      return;
    }
    if (!events_field->is_array()) {
      refuse_whole(kHttpBadRequest, "Field 'events' must be an array");
      return;
    }
    if (events_field->size() > utils::kMaxEventBatch) {
      refuse_whole(kHttpBadRequest, "events accepts at most " + std::to_string(utils::kMaxEventBatch) + " items, got " +
                                        std::to_string(events_field->size()));
      return;
    }

    // One item is exactly one POST /event: its own state check, snapshot access and WAL record.
    const auto apply_item = [&](const json& item) -> std::optional<std::string> {
      try {
        WriteAdmission item_refusal;
        if (WriteRefused(handler_context_, CommandClass::kDeleteWrite, &item_refusal)) {
          return item_refusal.message;
        }
        auto command = ParseEventObject(item);
        if (!command) {
          return command.error().message();
        }
        SnapshotCoordinator::AccessGuard snapshot_access;
        if (!AdmitWrite(handler_context_, CommandClassOf(*command), &snapshot_access, &item_refusal)) {
          return item_refusal.message;
        }
        auto outcome = ApplyWrite(*handler_context_, *command);
        if (!outcome) {
          return outcome.error().message();
        }
        return std::nullopt;
      } catch (const std::exception& e) {
        spdlog::error("Unexpected exception in HandleEvents item: {}", e.what());
        return std::string("Internal server error");
      }
    };

    json results = json::array();
    size_t accepted = 0;
    for (const auto& item : *events_field) {
      CommandStatsScope item_scope(EffectiveStats(), CommandType::kEvent);
      const auto failure = apply_item(item);
      if (failure) {
        results.push_back(json::object({{"status", "error"}, {"error", *failure}}));
        continue;
      }
      item_scope.MarkSucceeded();
      ++accepted;
      results.push_back(json::object({{"status", "ok"}}));
    }

    json response;
    response["status"] = "ok";
    response["accepted"] = accepted;
    response["rejected"] = events_field->size() - accepted;
    response["results"] = std::move(results);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleEvents: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleVecset(const httplib::Request& req, httplib::Response& res) {
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kGrowthWrite, &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"id", "vector", "metadata"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto id = RequiredString(*body, "id");
    if (!id) {
      SendError(res, kHttpBadRequest, id.error().message());
      return;
    }
    const auto vector_field = body->find("vector");
    if (vector_field == body->end()) {
      SendError(res, kHttpBadRequest, "Missing required field: vector");
      return;
    }
    auto vector_result = ParseFiniteFloatVector(*vector_field);
    if (!vector_result) {
      SendError(res, kHttpBadRequest, vector_result.error().message());
      return;
    }
    Command command;
    command.type = CommandType::kVecset;
    command.id = std::move(*id);
    command.vector = std::move(vector_result.value());
    command.dimension = static_cast<int>(command.vector.size());

    if (const auto metadata_field = body->find("metadata"); metadata_field != body->end()) {
      auto metadata_result = ParseMetadataJson(*metadata_field);
      if (!metadata_result) {
        SendError(res, kHttpBadRequest, metadata_result.error().message());
        return;
      }
      command.metadata = std::move(*metadata_result);
    }

    // Taken after parsing so a slow or malformed body never holds up a snapshot.
    SnapshotCoordinator::AccessGuard snapshot_access;
    if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
      SetRefusalHeaders(res, refusal);
      SendError(res, refusal.http_status, refusal.message);
      return;
    }

    auto outcome = ApplyWrite(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["dimension"] = outcome->dimension;
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleVecset: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleIdOnlyWrite(const httplib::Request& req, httplib::Response& res, CommandType type,
                                   const char* field, IdentifierCheck validate, std::string Command::*target,
                                   const char* handler_name) {
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClassOf(type, events::EventType::ADD), &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto from_query = QueryIdentifier(req.target, field, /*field_required=*/false);
    if (!from_query) {
      SendError(res, kHttpBadRequest, from_query.error().message());
      return;
    }

    std::string identifier;
    if (from_query->has_value()) {
      if (!req.body.empty()) {
        SendError(res, kHttpBadRequest, std::string("Give ") + field + " in the query string or in the body, not both");
        return;
      }
      identifier = std::move(**from_query);
    } else {
      auto body = ParseObjectBody(req.body);
      if (!body) {
        SendError(res, kHttpBadRequest, body.error().message());
        return;
      }
      if (auto fields = CheckFields(*body, {field}); !fields) {
        SendError(res, kHttpBadRequest, fields.error().message());
        return;
      }
      auto from_body = RequiredString(*body, field);
      if (!from_body) {
        SendError(res, kHttpBadRequest, from_body.error().message());
        return;
      }
      identifier = std::move(*from_body);
    }

    if (auto identifier_check = validate(identifier); !identifier_check) {
      SendError(res, kHttpBadRequest, identifier_check.error().message());
      return;
    }

    Command command;
    command.type = type;
    command.*target = std::move(identifier);

    // Taken after parsing so a slow or malformed body never holds up a snapshot.
    SnapshotCoordinator::AccessGuard snapshot_access;
    if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
      SetRefusalHeaders(res, refusal);
      SendError(res, refusal.http_status, refusal.message);
      return;
    }

    auto outcome = ApplyWrite(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    SendJson(res, kHttpOk, response);
  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in {}: {}", handler_name, e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleVecdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kVecdel, "id", &ValidateItemId, &Command::id, "HandleVecdel");
}

void HttpServer::HandleItemdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kItemdel, "id", &ValidateItemId, &Command::id, "HandleItemdel");
}

void HttpServer::HandleCtxdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kCtxdel, "ctx", &ValidateContextId, &Command::ctx, "HandleCtxdel");
}

void HttpServer::HandleCtxget(const httplib::Request& req, httplib::Response& res) {
  // The states are a user's history; no intermediary may keep any answer of this route.
  res.set_header("Cache-Control", "no-store");

  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearch(handler_context_, &snapshot_access)) {
    SendError(res, kHttpServiceUnavailable, kServerLoadingMessage);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto ctx = QueryIdentifier(req.target, "ctx", /*field_required=*/true);
    if (!ctx) {
      SendError(res, kHttpBadRequest, ctx.error().message());
      return;
    }
    const std::string& context_id = **ctx;
    if (auto ctx_check = ValidateContextId(context_id); !ctx_check) {
      SendError(res, kHttpBadRequest, ctx_check.error().message());
      return;
    }

    auto states = ReadContextStates(*handler_context_, context_id);
    if (!states) {
      SendError(res, ErrorCodeToHttpStatus(states.error().code()), states.error().message());
      return;
    }

    json rows = json::array();
    for (const auto& state : *states) {
      json row;
      row["id"] = state.item_id;
      row["score"] = state.score;
      row["timestamp"] = state.timestamp;
      rows.push_back(std::move(row));
    }
    json response;
    response["status"] = "ok";
    response["ctx"] = context_id;
    response["count"] = states->size();
    response["states"] = std::move(rows);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleCtxget: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleMetaset(const httplib::Request& req, httplib::Response& res) {
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kGrowthWrite, &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"id", "metadata"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto id = RequiredString(*body, "id");
    if (!id) {
      SendError(res, kHttpBadRequest, id.error().message());
      return;
    }
    if (auto id_check = ValidateItemId(*id); !id_check) {
      SendError(res, kHttpBadRequest, id_check.error().message());
      return;
    }
    const auto metadata_field = body->find("metadata");
    if (metadata_field == body->end()) {
      SendError(res, kHttpBadRequest, "Missing required field: metadata");
      return;
    }
    auto metadata_result = ParseMetadataJson(*metadata_field);
    if (!metadata_result) {
      SendError(res, kHttpBadRequest, metadata_result.error().message());
      return;
    }

    Command command;
    command.type = CommandType::kMetaset;
    command.id = std::move(*id);
    command.metadata = std::move(*metadata_result);

    // Taken after parsing so a slow or malformed body never holds up a snapshot.
    SnapshotCoordinator::AccessGuard snapshot_access;
    if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
      SetRefusalHeaders(res, refusal);
      SendError(res, refusal.http_status, refusal.message);
      return;
    }

    auto outcome = ApplyWrite(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleMetaset: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

namespace {
/// Render one score breakdown with the shared score precision; a component the engine did not produce is omitted.
json ExplainJson(const similarity::ScoreBreakdown& breakdown) {
  json explain = json::object();
  ForEachExplainComponent(breakdown, [&explain](const char* name, float score) { explain[name] = RoundScore(score); });
  if (!breakdown.seeds.empty()) {
    explain["seeds"] = breakdown.seeds;
  }
  return explain;
}

/// Render search results with the shared score precision, so JSON scores match
/// the TCP surface. @p explain is empty or aligned with @p results; rows carry it when non-empty.
json SearchResultsJson(const std::vector<std::pair<std::string, float>>& results,
                       const std::vector<similarity::ScoreBreakdown>& explain) {
  assert(explain.empty() || explain.size() == results.size());
  json results_array = json::array();
  for (size_t i = 0; i < results.size(); ++i) {
    json item;
    item["id"] = results[i].first;
    item["score"] = RoundScore(results[i].second);
    if (!explain.empty()) {
      item["explain"] = ExplainJson(explain[i]);
    }
    results_array.push_back(item);
  }
  return results_array;
}

/// Response body of SIM, REC and TOP: status, count, mode and results.
json ModeSearchResponse(const SearchOutcome& outcome, std::string_view mode) {
  json response;
  response["status"] = "ok";
  response["count"] = outcome.results.size();
  response["mode"] = mode;
  response["results"] = SearchResultsJson(outcome.results, outcome.explain);
  return response;
}
}  // namespace

void HttpServer::HandleSim(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearch(handler_context_, &snapshot_access)) {
    SendError(res, kHttpServiceUnavailable, kServerLoadingMessage);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(
            *body, {"id", "top_k", "mode", "filter", "min_score", "adaptive", "exclude", "diversify", "explain"},
            "SIM");
        !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }

    Command command;
    command.type = CommandType::kSim;
    auto id = RequiredString(*body, "id");
    if (!id) {
      SendError(res, kHttpBadRequest, id.error().message());
      return;
    }
    if (auto id_check = ValidateItemId(*id); !id_check) {
      SendError(res, kHttpBadRequest, id_check.error().message());
      return;
    }
    command.id = std::move(*id);

    const auto& similarity_config = handler_context_->config->similarity;
    auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
    if (!top_k) {
      SendError(res, ErrorCodeToHttpStatus(top_k.error().code()), top_k.error().message());
      return;
    }
    command.top_k = *top_k;

    if (auto mode = ModeField(*body, command); !mode) {
      SendError(res, kHttpBadRequest, mode.error().message());
      return;
    }

    auto min_score = MinScoreField(*body);
    if (!min_score) {
      SendError(res, kHttpBadRequest, min_score.error().message());
      return;
    }
    command.min_score = *min_score;

    auto filter = FilterField(*body, command);
    if (!filter) {
      SendError(res, kHttpBadRequest, filter.error().message());
      return;
    }

    auto adaptive = OptionalBool(*body, "adaptive");
    if (!adaptive) {
      SendError(res, kHttpBadRequest, adaptive.error().message());
      return;
    }
    command.adaptive = *adaptive;

    if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
      SendError(res, kHttpBadRequest, shared.error().message());
      return;
    }

    auto outcome = ExecuteSearch(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response = ModeSearchResponse(*outcome, command.mode);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleSim: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleSimv(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearch(handler_context_, &snapshot_access)) {
    SendError(res, kHttpServiceUnavailable, kServerLoadingMessage);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"vector", "top_k", "filter", "min_score", "exclude", "diversify"}, "SIMV");
        !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }

    Command command;
    command.type = CommandType::kSimv;
    const auto vector_field = body->find("vector");
    if (vector_field == body->end()) {
      SendError(res, kHttpBadRequest, "Missing required field: vector");
      return;
    }

    const auto& similarity_config = handler_context_->config->similarity;
    auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
    if (!top_k) {
      SendError(res, ErrorCodeToHttpStatus(top_k.error().code()), top_k.error().message());
      return;
    }
    command.top_k = *top_k;

    auto min_score = MinScoreField(*body);
    if (!min_score) {
      SendError(res, kHttpBadRequest, min_score.error().message());
      return;
    }
    command.min_score = *min_score;

    auto vector_result = ParseFiniteFloatVector(*vector_field);
    if (!vector_result) {
      SendError(res, kHttpBadRequest, vector_result.error().message());
      return;
    }
    command.vector = std::move(vector_result.value());
    command.dimension = static_cast<int>(command.vector.size());

    auto filter = FilterField(*body, command);
    if (!filter) {
      SendError(res, kHttpBadRequest, filter.error().message());
      return;
    }

    if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
      SendError(res, kHttpBadRequest, shared.error().message());
      return;
    }

    auto outcome = ExecuteSearch(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["count"] = outcome->results.size();
    response["dimension"] = command.vector.size();
    response["results"] = SearchResultsJson(outcome->results, {});
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleSimv: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleRec(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearch(handler_context_, &snapshot_access)) {
    SendError(res, kHttpServiceUnavailable, kServerLoadingMessage);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body,
                                  {"ctx", "top_k", "mode", "adaptive", "filter", "min_score", "seeds", "exclude_seen",
                                   "exclude", "diversify", "explain"},
                                  "REC");
        !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }

    Command command;
    command.type = CommandType::kRec;
    auto ctx = RequiredString(*body, "ctx");
    if (!ctx) {
      SendError(res, kHttpBadRequest, ctx.error().message());
      return;
    }
    if (auto ctx_check = ValidateContextId(*ctx); !ctx_check) {
      SendError(res, kHttpBadRequest, ctx_check.error().message());
      return;
    }
    command.ctx = std::move(*ctx);

    const auto& similarity_config = handler_context_->config->similarity;
    auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
    if (!top_k) {
      SendError(res, ErrorCodeToHttpStatus(top_k.error().code()), top_k.error().message());
      return;
    }
    command.top_k = *top_k;

    if (auto mode = ModeField(*body, command); !mode) {
      SendError(res, kHttpBadRequest, mode.error().message());
      return;
    }

    auto min_score = MinScoreField(*body);
    if (!min_score) {
      SendError(res, kHttpBadRequest, min_score.error().message());
      return;
    }
    command.min_score = *min_score;

    if (auto filter = FilterField(*body, command); !filter) {
      SendError(res, kHttpBadRequest, filter.error().message());
      return;
    }

    auto adaptive = OptionalBool(*body, "adaptive");
    if (!adaptive) {
      SendError(res, kHttpBadRequest, adaptive.error().message());
      return;
    }
    command.adaptive = *adaptive;

    if (auto seeds = SeedsField(*body, command); !seeds) {
      SendError(res, kHttpBadRequest, seeds.error().message());
      return;
    }

    auto exclude_seen = OptionalBool(*body, "exclude_seen");
    if (!exclude_seen) {
      SendError(res, kHttpBadRequest, exclude_seen.error().message());
      return;
    }
    command.exclude_seen = exclude_seen->value_or(true);

    if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
      SendError(res, kHttpBadRequest, shared.error().message());
      return;
    }

    auto outcome = ExecuteSearch(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response = ModeSearchResponse(*outcome, command.mode);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleRec: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleTop(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearch(handler_context_, &snapshot_access)) {
    SendError(res, kHttpServiceUnavailable, kServerLoadingMessage);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"top_k", "filter", "exclude", "diversify"}, "TOP"); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }

    Command command;
    command.type = CommandType::kTop;
    const auto& similarity_config = handler_context_->config->similarity;
    auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
    if (!top_k) {
      SendError(res, ErrorCodeToHttpStatus(top_k.error().code()), top_k.error().message());
      return;
    }
    command.top_k = *top_k;

    if (auto filter = FilterField(*body, command); !filter) {
      SendError(res, kHttpBadRequest, filter.error().message());
      return;
    }

    if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
      SendError(res, kHttpBadRequest, shared.error().message());
      return;
    }

    auto outcome = ExecuteSearch(*handler_context_, command);
    if (!outcome) {
      SendError(res, ErrorCodeToHttpStatus(outcome.error().code()), outcome.error().message());
      return;
    }

    json response = ModeSearchResponse(*outcome, kSearchModePopularity);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleTop: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

//
// Snapshot management handlers
// Delegate to the same typed handlers used by the TCP path. Responses are
// built from the structured Expected<> result so that the HTTP status reflects
// the real outcome (no string-sniffing, no hardcoded success flags).
//

namespace {
/// Parse a handler's "key: value" text block into a JSON object of strings.
/// Lines without a ": " separator (status line, END) are skipped.
json KeyValueBlockToJson(const std::string& block) {
  json fields = json::object();
  std::istringstream iss(block);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto sep = line.find(": ");
    if (sep == std::string::npos) {
      continue;
    }
    fields[line.substr(0, sep)] = line.substr(sep + 2);
  }
  return fields;
}

/// Extract the resolved path the dump handlers append after their status
/// keyword ("OK <VERB> <path>\r\n"). The path is the rest of the line, so a
/// path containing whitespace is returned whole.
std::string ExtractDumpPath(const std::string& response, const std::string& fallback) {
  static constexpr std::string_view kOkPrefix = "OK ";
  if (response.compare(0, kOkPrefix.size(), kOkPrefix) != 0) {
    return fallback;
  }
  const size_t verb_end = response.find(' ', kOkPrefix.size());
  if (verb_end == std::string::npos) {
    return fallback;
  }
  // DUMP INFO appends detail lines after the path; only the first line names it.
  const size_t line_end = response.find_first_of("\r\n", verb_end + 1);
  std::string path =
      response.substr(verb_end + 1, line_end == std::string::npos ? std::string::npos : line_end - verb_end - 1);
  return path.empty() ? fallback : path;
}
}  // namespace

void HttpServer::HandleDumpSave(const httplib::Request& req, httplib::Response& res) {
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kDumpSave, &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    // The body and its filepath are optional.
    auto body = ParseObjectBody(req.body, /*allow_empty=*/true);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"filepath"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto filepath = OptionalString(*body, "filepath");
    if (!filepath) {
      SendError(res, kHttpBadRequest, filepath.error().message());
      return;
    }
    const std::string requested = filepath->value_or("");

    auto result = handlers::HandleDumpSave(*handler_context_, requested);
    if (!result) {
      SendError(res, ErrorCodeToHttpStatus(result.error().code()), result.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["filepath"] = ExtractDumpPath(*result, requested);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleDumpSave: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleDumpLoad(const httplib::Request& req, httplib::Response& res) {
  WriteAdmission refusal;
  if (WriteRefused(handler_context_, CommandClass::kDumpLoad, &refusal)) {
    SetRefusalHeaders(res, refusal);
    SendError(res, refusal.http_status, refusal.message);
    return;
  }

  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"filepath"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto filepath = RequiredString(*body, "filepath");
    if (!filepath) {
      SendError(res, kHttpBadRequest, filepath.error().message());
      return;
    }

    auto result = handlers::HandleDumpLoad(*handler_context_, *filepath);
    if (!result) {
      SendError(res, ErrorCodeToHttpStatus(result.error().code()), result.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["filepath"] = ExtractDumpPath(*result, *filepath);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleDumpLoad: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleDumpVerify(const httplib::Request& req, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"filepath"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto filepath = RequiredString(*body, "filepath");
    if (!filepath) {
      SendError(res, kHttpBadRequest, filepath.error().message());
      return;
    }

    auto result = handlers::HandleDumpVerify(handler_context_->dump_dir, *filepath);
    if (!result) {
      // Verification failed: report a concrete, non-success response.
      json response;
      response["status"] = "error";
      response["filepath"] = *filepath;
      response["valid"] = false;
      response["error"] = result.error().message();
      SendJson(res, ErrorCodeToHttpStatus(result.error().code()), response);
      return;
    }

    json response;
    response["status"] = "ok";
    response["filepath"] = ExtractDumpPath(*result, *filepath);
    response["valid"] = true;
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleDumpVerify: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleDumpInfo(const httplib::Request& req, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto body = ParseObjectBody(req.body);
    if (!body) {
      SendError(res, kHttpBadRequest, body.error().message());
      return;
    }
    if (auto fields = CheckFields(*body, {"filepath"}); !fields) {
      SendError(res, kHttpBadRequest, fields.error().message());
      return;
    }
    auto filepath = RequiredString(*body, "filepath");
    if (!filepath) {
      SendError(res, kHttpBadRequest, filepath.error().message());
      return;
    }

    auto result = handlers::HandleDumpInfo(handler_context_->dump_dir, *filepath);
    if (!result) {
      SendError(res, ErrorCodeToHttpStatus(result.error().code()), result.error().message());
      return;
    }

    // The structured handler returns a "key: value" block; surface the parsed
    // fields as JSON so callers get a typed shape rather than a raw text blob.
    const json info = KeyValueBlockToJson(*result);

    json response;
    response["status"] = "ok";
    response["filepath"] = ExtractDumpPath(*result, *filepath);
    response["info"] = info;
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleDumpInfo: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

//
// Debug mode handlers
// Note: HTTP debug mode is per-connection concept from TCP, but we provide endpoints for consistency
//

void HttpServer::HandleDebugOn(const httplib::Request& /*req*/, httplib::Response& res) {
  SendError(res, kHttpGone, "HTTP debug mode is not supported; use DEBUG ON on a persistent TCP connection");
}

void HttpServer::HandleDebugOff(const httplib::Request& /*req*/, httplib::Response& res) {
  SendError(res, kHttpGone, "HTTP debug mode is not supported; use DEBUG OFF on a persistent TCP connection");
}

//
// Metrics handler (Prometheus-compatible)
// Reference: ../mygram-db/src/server/http_server.cpp:HandleMetrics()
// Reusability: 70% (adapted for nvecd metrics)
//

void HttpServer::HandleMetrics(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    // Use TCP server's stats if available (includes all protocol stats), otherwise use HTTP-only stats
    const ServerStats& effective_stats = EffectiveStats();

    std::ostringstream metrics;

    // Server uptime
    metrics << "# HELP nvecd_uptime_seconds Server uptime in seconds\n";
    metrics << "# TYPE nvecd_uptime_seconds counter\n";
    metrics << "nvecd_uptime_seconds " << effective_stats.GetUptimeSeconds() << "\n\n";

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

    // Memory usage
    const size_t total_memory =
        handler_context_ != nullptr ? handlers::GatherMemoryFigures(*handler_context_).StoresTotal() : 0;

    metrics << "# HELP nvecd_memory_bytes Current memory usage in bytes\n";
    metrics << "# TYPE nvecd_memory_bytes gauge\n";
    metrics << "nvecd_memory_bytes " << total_memory << "\n\n";

    // Vector count
    if (handler_context_ != nullptr && handler_context_->vector_store) {
      auto vector_stats = handler_context_->vector_store->GetStatistics();
      metrics << "# HELP nvecd_vectors_total Total vectors stored\n";
      metrics << "# TYPE nvecd_vectors_total gauge\n";
      metrics << "nvecd_vectors_total " << vector_stats.vector_count << "\n\n";
    }

    // Event count
    if (handler_context_ != nullptr && handler_context_->event_store) {
      auto event_stats = handler_context_->event_store->GetStatistics();
      // Same counter as INFO event_count: events accepted since start, not events stored.
      metrics << "# HELP nvecd_events_total Events accepted since start\n";
      metrics << "# TYPE nvecd_events_total counter\n";
      metrics << "nvecd_events_total " << event_stats.total_events << "\n\n";

      metrics << "# HELP nvecd_contexts_total Total contexts stored\n";
      metrics << "# TYPE nvecd_contexts_total gauge\n";
      metrics << "nvecd_contexts_total " << event_stats.active_contexts << "\n\n";

      metrics << "# HELP nvecd_deleted_items Number of permanently deleted item ids\n";
      metrics << "# TYPE nvecd_deleted_items gauge\n";
      metrics << "nvecd_deleted_items " << event_stats.deleted_items << "\n\n";

      metrics << "# HELP nvecd_deleted_item_events_dropped_total Events dropped because their item was deleted\n";
      metrics << "# TYPE nvecd_deleted_item_events_dropped_total counter\n";
      metrics << "nvecd_deleted_item_events_dropped_total " << event_stats.deleted_item_events_dropped << "\n\n";
    }

    // Background maintenance
    const auto maintenance = handler_context_ != nullptr ? handlers::GatherMaintenanceFigures(*handler_context_)
                                                         : handlers::MaintenanceFigures{};
    metrics << "# HELP nvecd_decay_runs_total Decays applied with alpha below 1\n";
    metrics << "# TYPE nvecd_decay_runs_total counter\n";
    metrics << "nvecd_decay_runs_total " << maintenance.decay_runs << "\n\n";

    metrics << "# HELP nvecd_decay_last_duration_seconds Time the newest decay held the co-occurrence index\n";
    metrics << "# TYPE nvecd_decay_last_duration_seconds gauge\n";
    metrics << "nvecd_decay_last_duration_seconds "
            << utils::FormatShortestDouble(handlers::DecayLastDurationSeconds(maintenance)) << "\n\n";

    metrics << "# HELP nvecd_decay_last_timestamp_seconds Unix time of the newest decay (0 = none)\n";
    metrics << "# TYPE nvecd_decay_last_timestamp_seconds gauge\n";
    metrics << "nvecd_decay_last_timestamp_seconds " << maintenance.decay_last_time << "\n\n";

    metrics << "# HELP nvecd_cooccurrence_pairs Stored directed co-occurrence edges\n";
    metrics << "# TYPE nvecd_cooccurrence_pairs gauge\n";
    metrics << "nvecd_cooccurrence_pairs " << maintenance.co_pairs << "\n\n";

    metrics << "# HELP nvecd_cooccurrence_sweep_passes_total Full passes the background sweep completed\n";
    metrics << "# TYPE nvecd_cooccurrence_sweep_passes_total counter\n";
    metrics << "nvecd_cooccurrence_sweep_passes_total " << maintenance.sweep_passes << "\n\n";

    metrics << "# HELP nvecd_cooccurrence_sweep_removed_total Directed edges the background sweep removed\n";
    metrics << "# TYPE nvecd_cooccurrence_sweep_removed_total counter\n";
    metrics << "nvecd_cooccurrence_sweep_removed_total " << maintenance.sweep_removed << "\n\n";

    metrics << "# HELP nvecd_contexts_evicted_total Contexts evicted by events.max_contexts\n";
    metrics << "# TYPE nvecd_contexts_evicted_total counter\n";
    metrics << "nvecd_contexts_evicted_total " << maintenance.contexts_evicted << "\n\n";

    metrics << "# HELP nvecd_context_states_evicted_total Item states dropped by events.ctx_buffer_size\n";
    metrics << "# TYPE nvecd_context_states_evicted_total counter\n";
    metrics << "nvecd_context_states_evicted_total " << maintenance.context_states_evicted << "\n\n";

    metrics << "# HELP nvecd_snapshot_last_size_bytes Size of the newest successful snapshot\n";
    metrics << "# TYPE nvecd_snapshot_last_size_bytes gauge\n";
    metrics << "nvecd_snapshot_last_size_bytes " << maintenance.snapshot_last_size_bytes << "\n\n";

    metrics << "# HELP nvecd_snapshot_last_duration_seconds Time the newest successful snapshot took\n";
    metrics << "# TYPE nvecd_snapshot_last_duration_seconds gauge\n";
    metrics << "nvecd_snapshot_last_duration_seconds "
            << utils::FormatShortestDouble(static_cast<double>(maintenance.snapshot_last_duration_ms) / 1000.0)
            << "\n\n";

    // Memory limit and ANN footprint, as INFO's Memory section reports them.
    const auto memory_figures =
        handler_context_ != nullptr ? handlers::GatherMemoryFigures(*handler_context_) : handlers::MemoryFigures{};
    metrics << "# HELP nvecd_memory_limit_bytes Runtime memory limit in bytes (0 = none)\n";
    metrics << "# TYPE nvecd_memory_limit_bytes gauge\n";
    metrics << "nvecd_memory_limit_bytes " << memory_figures.memory_limit_bytes << "\n\n";

    metrics << "# HELP nvecd_memory_limited Growing writes are refused at the memory limit (1 = yes)\n";
    metrics << "# TYPE nvecd_memory_limited gauge\n";
    metrics << "nvecd_memory_limited " << (memory_figures.memory_limited ? 1 : 0) << "\n\n";

    metrics << "# HELP nvecd_ann_index_bytes Memory held by the ANN index structure\n";
    metrics << "# TYPE nvecd_ann_index_bytes gauge\n";
    metrics << "nvecd_ann_index_bytes " << memory_figures.ann_index_bytes << "\n\n";

    metrics << "# HELP nvecd_ann_stash_bytes Memory held by ANN rows kept for replaced vectors\n";
    metrics << "# TYPE nvecd_ann_stash_bytes gauge\n";
    metrics << "nvecd_ann_stash_bytes " << memory_figures.ann_stash_bytes << "\n\n";

    // Replication, from the same status as INFO's Replication section.
    const auto replication = handler_context_ != nullptr ? handlers::GatherReplicationStatus(*handler_context_)
                                                         : replication::ReplicationStatus{};
    metrics << "# HELP nvecd_replication_role Replication role (1 = primary, 0 = replica)\n";
    metrics << "# TYPE nvecd_replication_role gauge\n";
    metrics << "nvecd_replication_role " << (replication.role == "replica" ? 0 : 1) << "\n\n";

    metrics << "# HELP nvecd_wal_sequence Last sequence written to the WAL\n";
    metrics << "# TYPE nvecd_wal_sequence gauge\n";
    metrics << "nvecd_wal_sequence " << replication.wal_sequence << "\n\n";

    metrics << "# HELP nvecd_wal_durable_sequence Last WAL sequence known to be on disk\n";
    metrics << "# TYPE nvecd_wal_durable_sequence gauge\n";
    metrics << "nvecd_wal_durable_sequence " << replication.wal_durable_sequence << "\n\n";

    metrics << "# HELP nvecd_replication_applied_sequence Last primary sequence this replica applied\n";
    metrics << "# TYPE nvecd_replication_applied_sequence gauge\n";
    metrics << "nvecd_replication_applied_sequence " << replication.replication_applied_sequence << "\n\n";

    metrics << "# HELP nvecd_replication_lag_records Records this replica is behind the primary\n";
    metrics << "# TYPE nvecd_replication_lag_records gauge\n";
    metrics << "nvecd_replication_lag_records " << replication.replication_lag_records << "\n\n";

    metrics << "# HELP nvecd_replication_lag_ms Milliseconds since this replica was last caught up\n";
    metrics << "# TYPE nvecd_replication_lag_ms gauge\n";
    metrics << "nvecd_replication_lag_ms " << replication.replication_lag_ms << "\n\n";

    metrics << "# HELP nvecd_replication_replicas Replicas connected to this primary\n";
    metrics << "# TYPE nvecd_replication_replicas gauge\n";
    metrics << "nvecd_replication_replicas " << replication.replication_replicas << "\n\n";

    metrics << "# HELP nvecd_replication_link_up Link to the primary is streaming (1 = yes)\n";
    metrics << "# TYPE nvecd_replication_link_up gauge\n";
    metrics << "nvecd_replication_link_up " << (replication.replication_link_state == "streaming" ? 1 : 0) << "\n\n";

    metrics << "# HELP nvecd_replication_config_mismatch A replica reports a different events configuration\n";
    metrics << "# TYPE nvecd_replication_config_mismatch gauge\n";
    metrics << "nvecd_replication_config_mismatch " << replication.replication_config_mismatch << "\n\n";

    metrics << "# HELP nvecd_replication_records_skipped_total Replicated records skipped for the same reasons startup "
               "replay skips them\n";
    metrics << "# TYPE nvecd_replication_records_skipped_total counter\n";
    metrics << "nvecd_replication_records_skipped_total " << replication.replication_records_skipped << "\n\n";

    metrics << "# HELP nvecd_replication_full_syncs_total Full syncs loaded or served since start\n";
    metrics << "# TYPE nvecd_replication_full_syncs_total counter\n";
    metrics << "nvecd_replication_full_syncs_total " << replication.replication_full_syncs << "\n\n";

    metrics << "# HELP nvecd_replication_handover_unresolved A handover never got the target's answer (1 = yes)\n";
    metrics << "# TYPE nvecd_replication_handover_unresolved gauge\n";
    metrics << "nvecd_replication_handover_unresolved "
            << (replication.replication_handover_state == "unresolved" ? 1 : 0) << "\n\n";

    // Cache metrics
    const auto* metrics_cache = (handler_context_ != nullptr) ? handlers::ReportedCache(*handler_context_) : nullptr;
    if (metrics_cache != nullptr) {
      auto cache_stats = metrics_cache->GetStatistics();

      metrics << "# HELP nvecd_cache_queries_total Total cache queries\n";
      metrics << "# TYPE nvecd_cache_queries_total counter\n";
      metrics << "nvecd_cache_queries_total " << cache_stats.total_queries << "\n\n";

      metrics << "# HELP nvecd_cache_hits_total Total cache hits\n";
      metrics << "# TYPE nvecd_cache_hits_total counter\n";
      metrics << "nvecd_cache_hits_total " << cache_stats.cache_hits << "\n\n";

      metrics << "# HELP nvecd_cache_misses_total Total cache misses\n";
      metrics << "# TYPE nvecd_cache_misses_total counter\n";
      metrics << "nvecd_cache_misses_total " << cache_stats.cache_misses << "\n\n";

      metrics << "# HELP nvecd_cache_hit_rate Cache hit rate\n";
      metrics << "# TYPE nvecd_cache_hit_rate gauge\n";
      metrics << "nvecd_cache_hit_rate " << cache_stats.HitRate() << "\n\n";

      metrics << "# HELP nvecd_cache_entries Current cache entries\n";
      metrics << "# TYPE nvecd_cache_entries gauge\n";
      metrics << "nvecd_cache_entries " << cache_stats.current_entries << "\n\n";

      metrics << "# HELP nvecd_cache_memory_bytes Current cache memory usage\n";
      metrics << "# TYPE nvecd_cache_memory_bytes gauge\n";
      metrics << "nvecd_cache_memory_bytes " << cache_stats.current_memory_bytes << "\n\n";
    }

    res.status = kHttpOk;
    res.set_content(metrics.str(), "text/plain; version=0.0.4; charset=utf-8");

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleMetrics: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

//
// Cache management handlers
//

void HttpServer::HandleCacheStats(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto* controller = (handler_context_ != nullptr) ? handler_context_->cache_controller : nullptr;
    if (controller == nullptr) {
      SendError(res, kHttpInternalServerError, "Cache controller not initialized");
      return;
    }

    auto stats = controller->Cache().GetStatistics();

    json response;
    response["enabled"] = controller->IsEnabled();
    response["total_queries"] = stats.total_queries;
    response["cache_hits"] = stats.cache_hits;
    response["cache_misses"] = stats.cache_misses;
    response["cache_misses_invalidated"] = stats.cache_misses_invalidated;
    response["cache_misses_not_found"] = stats.cache_misses_not_found;
    response["hit_rate"] = stats.HitRate();
    response["current_entries"] = stats.current_entries;
    response["current_memory_bytes"] = stats.current_memory_bytes;
    response["current_memory_mb"] = static_cast<double>(stats.current_memory_bytes) / (1024.0 * 1024.0);
    response["min_query_cost_ms"] = controller->Cache().GetMinQueryCost();
    response["ttl_seconds"] = controller->Cache().GetTtl();
    response["compression_enabled"] = controller->Cache().CompressionEnabled();
    response["eviction_batch_size"] = controller->Cache().EvictionBatchSize();
    response["evictions"] = stats.evictions;
    response["ttl_expirations"] = stats.ttl_expirations;
    response["avg_hit_latency_ms"] = stats.AverageCacheHitLatency();
    response["avg_miss_latency_ms"] = stats.AverageCacheMissLatency();
    response["time_saved_ms"] = stats.TotalTimeSaved();

    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleCacheStats: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleCacheClear(const httplib::Request& req, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto* controller = (handler_context_ != nullptr) ? handler_context_->cache_controller : nullptr;
    if (controller == nullptr) {
      SendError(res, kHttpInternalServerError, "Cache controller not initialized");
      return;
    }

    // Parse optional scope parameter (non-throwing)
    std::string scope = "all";
    if (!req.body.empty()) {
      auto body = json::parse(req.body, nullptr, false);
      if (body.is_discarded() || !body.is_object()) {
        SendError(res, kHttpBadRequest, "Request body must be a valid JSON object");
        return;
      }
      if (body.contains("scope")) {
        if (!body["scope"].is_string()) {
          SendError(res, kHttpBadRequest, "scope must be a string");
          return;
        }
        scope = body["scope"].get<std::string>();
      }
    }

    // Get stats before clearing
    auto stats_before = controller->Cache().GetStatistics();
    uint64_t entries_before = stats_before.current_entries;

    // Clear cache (currently only supports clearing all)
    if (scope != "all") {
      SendError(res, kHttpBadRequest, "Invalid scope. Only 'all' is supported currently.");
      return;
    }
    auto clear_result = handlers::HandleCacheClear(*handler_context_);
    if (!clear_result) {
      SendError(res, ErrorCodeToHttpStatus(clear_result.error().code()), clear_result.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["scope"] = scope;
    response["entries_removed"] = entries_before;

    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleCacheClear: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleCacheEnable(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto enable_result = handlers::HandleCacheEnable(*handler_context_);
    if (!enable_result) {
      SendError(res, ErrorCodeToHttpStatus(enable_result.error().code()), enable_result.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["message"] = "Cache enabled";
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleCacheEnable: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleCacheDisable(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto disable_result = handlers::HandleCacheDisable(*handler_context_);
    if (!disable_result) {
      SendError(res, ErrorCodeToHttpStatus(disable_result.error().code()), disable_result.error().message());
      return;
    }

    json response;
    response["status"] = "ok";
    response["message"] = "Cache disabled";
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleCacheDisable: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

void HttpServer::HandleDumpStatus(const httplib::Request& /*req*/, httplib::Response& res) {
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    auto result = handlers::HandleDumpStatus(*handler_context_);
    if (!result) {
      SendError(res, ErrorCodeToHttpStatus(result.error().code()), result.error().message());
      return;
    }

    // Same fields and spelling as the TCP DUMP STATUS block.
    json response;
    response["status"] = "ok";
    response["snapshot"] = KeyValueBlockToJson(*result);
    SendJson(res, kHttpOk, response);

  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in HandleDumpStatus: {}", e.what());
    SendError(res, kHttpInternalServerError, "Internal server error");
  }
}

}  // namespace nvecd::server
