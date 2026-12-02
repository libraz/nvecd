/**
 * @file http_server.cpp
 * @brief HTTP server implementation
 */

#include "server/http_server.h"

#include <spdlog/spdlog.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_map>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/replication_handler.h"
#include "server/http_body_parser.h"
#include "server/http_status.h"
#include "server/refusals.h"
#include "server/replication/replica_link.h"
#include "server/request_dispatcher.h"
#include "server/score_format.h"
#include "server/send_once.h"
#include "server/write_admission.h"
#include "similarity/similarity_result.h"
#include "utils/memory_utils.h"
#include "utils/network_utils.h"
#include "utils/number_format.h"
#include "utils/path_utils.h"
#include "utils/response_words.h"
#include "utils/string_utils.h"
#include "utils/structured_log.h"
#include "utils/wire_limits.h"
#include "vectors/vector_store.h"
#include "version.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {

/// Challenge sent with every 401, so a client learns the scheme the server expects.
constexpr char kWwwAuthenticate[] = "Bearer realm=\"nvecd\"";

class AdmissionControlledHttpServer final : public httplib::Server {
 public:
  AdmissionControlledHttpServer(size_t max_connections, size_t max_connections_per_ip)
      : max_connections_(max_connections), max_connections_per_ip_(max_connections_per_ip) {}

 private:
  /// Take a connection slot for @p peer; the refusal when a limit is reached.
  std::optional<utils::Error> Acquire(const std::string& peer) {
    std::lock_guard<std::mutex> lock(admission_mutex_);
    if (max_connections_ != 0 && active_connections_ >= max_connections_) {
      return refusal::TooManyConnections();
    }
    const auto current = active_by_ip_.find(peer);
    const size_t peer_count = current == active_by_ip_.end() ? 0 : current->second;
    if (max_connections_per_ip_ != 0 && peer_count >= max_connections_per_ip_) {
      return refusal::TooManyConnectionsFromAddress();
    }
    ++active_connections_;
    ++active_by_ip_[peer];
    return std::nullopt;
  }

  /// The whole response to a connection refused before its request is read.
  static std::string RefusalResponse(const utils::Error& refusal) {
    const utils::ErrorClass error_class = utils::ClassifyErrorCode(refusal.code());
    const int status = ErrorClassHttpStatus(error_class);
    const std::string body = json{{"error", refusal.message()}, {"code", utils::ErrorClassToken(error_class)}}.dump();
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

    if (const auto refused = Acquire(remote_addr)) {
      // The refusal goes out in one non-blocking send without reading the
      // request, and the socket is closed outright rather than drained:
      // draining would hold the slot the limit just declined to grant.
      SendOnce(socket, RefusalResponse(*refused));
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

/// HTTP status of a domain error, taken from the error's class.
int ErrorCodeToHttpStatus(utils::ErrorCode code) {
  return ErrorClassHttpStatus(utils::ClassifyErrorCode(code));
}

/// Class of an error httplib answers itself, before any route runs.
utils::ErrorClass TransportErrorClass(int status) {
  switch (status) {
    case kHttpNotFound:
      return utils::ErrorClass::kNotFound;
    case kHttpPayloadTooLarge:
    case kHttpUriTooLong:
      return utils::ErrorClass::kTooLarge;
    case kHttpBadRequest:
    case kHttpMethodNotAllowed:
    case kHttpUnsupportedMediaType:
      return utils::ErrorClass::kSyntax;
    default:
      return utils::ErrorClass::kInternal;
  }
}

/// One failed item of a POST /events batch.
struct ItemFailure {
  utils::ErrorClass error_class = utils::ErrorClass::kInternal;
  std::string message;
};

ItemFailure ErrorFailure(const utils::Error& error) {
  return {utils::ClassifyErrorCode(error.code()), error.message()};
}

ItemFailure RefusalFailure(const WriteAdmission& refusal) {
  return ErrorFailure(refusal.error);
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
  if (ChangesStore(command) && handler_context->loading.load(std::memory_order_acquire)) {
    refusal->admitted = false;
    refusal->error = refusal::Loading();
    refusal->close_connection = false;
    return true;
  }
  *refusal = EvaluateWriteAdmission(command, WriteOrigin::kClient, ReadAdmissionState(*handler_context));
  return !refusal->admitted;
}

int64_t NowUnixSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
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

/// Figures /health/detail and /info both report for the event store.
json EventStoreJson(const events::EventStoreStatistics& stats) {
  json obj;
  obj["contexts"] = stats.active_contexts;
  obj["total_events"] = stats.total_events;
  return obj;
}

/// Figures /health/detail and /info both report for the vector store.
json VectorStoreJson(const vectors::VectorStoreStatistics& stats) {
  json obj;
  obj["vectors"] = stats.vector_count;
  obj["dimension"] = stats.dimension;
  return obj;
}

/// Figures /health/detail and /info both report for the co-occurrence index.
json CoIndexJson(const events::CoOccurrenceIndexStatistics& stats) {
  json obj;
  obj["tracked_ids"] = stats.tracked_ids;
  return obj;
}

/// Parse the body as a JSON object that carries only the @p allowed fields.
utils::Expected<json, utils::Error> ReadBody(const httplib::Request& req,
                                             std::initializer_list<std::string_view> allowed,
                                             bool allow_empty = false) {
  auto body = ParseObjectBody(req.body, allow_empty);
  if (!body) {
    return body;
  }
  if (auto fields = CheckFields(*body, allowed); !fields) {
    return utils::MakeUnexpected(fields.error());
  }
  return body;
}

/// Read the `filepath` of a query string that carries nothing else; an empty one counts as missing, as on TCP.
utils::Expected<std::string, utils::Error> ReadFilepathQuery(const httplib::Request& req) {
  auto query = ReadQuery(req.target, {"filepath"});
  if (!query) {
    return utils::MakeUnexpected(query.error());
  }
  return RequiredQueryParameter(*query, "filepath");
}

/// Read the `filepath` of a body that carries nothing else; an empty one counts as missing, as on TCP.
utils::Expected<std::string, utils::Error> ReadFilepathBody(const httplib::Request& req) {
  auto body = ReadBody(req, {"filepath"});
  if (!body) {
    return utils::MakeUnexpected(body.error());
  }
  auto filepath = RequiredString(*body, "filepath");
  if (filepath && filepath->empty()) {
    return utils::MakeUnexpected(MissingFieldError("filepath"));
  }
  return filepath;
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
  // httplib has no 405: a known path it could not route under the request's
  // method comes back as 404 (or 400 for a method it keeps no table for).
  server_->set_error_handler([this](const httplib::Request& req, httplib::Response& res) {
    if (!res.body.empty()) {
      return httplib::Server::HandlerResponse::Unhandled;
    }
    if (res.status == kHttpNotFound || res.status == kHttpBadRequest) {
      if (auto allow = MethodNotAllowed(req)) {
        res.status = kHttpMethodNotAllowed;
        res.set_header("Allow", *allow);
      }
    }
    SendError(res, res.status, TransportErrorClass(res.status), httplib::status_message(res.status));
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
  if (config_.enable_cors) {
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

void HttpServer::InvokeHandler(RouteHandler handler, const char* guard_name, const httplib::Request& req,
                               httplib::Response& res) {
  if (guard_name == nullptr) {
    (this->*handler)(req, res);
    return;
  }
  // Safety net at httplib library boundary - catches unexpected exceptions only
  try {
    (this->*handler)(req, res);
  } catch (const std::exception& e) {
    spdlog::error("Unexpected exception in {}: {}", guard_name, e.what());
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Internal server error");
  }
}

void HttpServer::RegisterRoute(RouteMethod method, const std::string& path, CommandType command, RouteHandler handler,
                               const char* guard_name) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, method, command, handler, guard_name](const httplib::Request& req, httplib::Response& res) {
    // Accounted on every exit path, including the rejections below.
    CommandStatsScope stats_scope(EffectiveStats(), command);

    // Credentials are checked here rather than inside each handler, so a route
    // cannot serve a gated operation to an uncredentialed caller by omitting a
    // check of its own. The rejection happens before the handler reads any
    // state or assembles any body.
    if (GetCommandPrivilege(command) != CommandPrivilege::kRead) {
      if (auto refused = Unauthorized(req)) {
        SendFailure(res, *refused);
        return;
      }
    }
    if (RefuseRequestShape(method, req, res)) {
      return;
    }

    InvokeHandler(handler, guard_name, req, res);

    if (res.status >= kHttpOk && res.status < kHttpBadRequest) {
      stats_scope.MarkSucceeded();
    }
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::RegisterBatchRoute(RouteMethod method, const std::string& path, CommandType command,
                                    RouteHandler handler, const char* guard_name) {
  route_commands_.emplace(RouteKey(RouteMethodName(method), path), command);
  auto invoke = [this, method, command, handler, guard_name](const httplib::Request& req, httplib::Response& res) {
    if (GetCommandPrivilege(command) != CommandPrivilege::kRead) {
      if (auto refused = Unauthorized(req)) {
        CountWholeRequestFailure(command);
        SendFailure(res, *refused);
        return;
      }
    }
    if (RefuseRequestShape(method, req, res)) {
      CountWholeRequestFailure(command);
      return;
    }
    InvokeHandler(handler, guard_name, req, res);
  };
  RegisterHandler(method, path, std::move(invoke));
}

void HttpServer::CountWholeRequestFailure(CommandType command) {
  CommandStatsScope failed_scope(EffectiveStats(), command);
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
  RegisterRoute(RouteMethod::kPost, "/event", CommandType::kEvent, &HttpServer::HandleEvent, "HandleEvent");
  RegisterBatchRoute(RouteMethod::kPost, "/events", CommandType::kEvent, &HttpServer::HandleEvents, "HandleEvents");
  RegisterRoute(RouteMethod::kPost, "/vecset", CommandType::kVecset, &HttpServer::HandleVecset, "HandleVecset");
  RegisterRoute(RouteMethod::kPost, "/vecdel", CommandType::kVecdel, &HttpServer::HandleVecdel, "HandleVecdel");
  RegisterRoute(RouteMethod::kPost, "/metaset", CommandType::kMetaset, &HttpServer::HandleMetaset, "HandleMetaset");
  RegisterRoute(RouteMethod::kPost, "/itemdel", CommandType::kItemdel, &HttpServer::HandleItemdel, "HandleItemdel");
  RegisterRoute(RouteMethod::kPost, "/ctxdel", CommandType::kCtxdel, &HttpServer::HandleCtxdel, "HandleCtxdel");
  RegisterRoute(RouteMethod::kGet, "/ctxget", CommandType::kCtxget, &HttpServer::HandleCtxget, "HandleCtxget");
  RegisterRoute(RouteMethod::kPost, "/sim", CommandType::kSim, &HttpServer::HandleSim, "HandleSim");
  RegisterRoute(RouteMethod::kPost, "/simv", CommandType::kSimv, &HttpServer::HandleSimv, "HandleSimv");
  RegisterRoute(RouteMethod::kPost, "/rec", CommandType::kRec, &HttpServer::HandleRec, "HandleRec");
  RegisterRoute(RouteMethod::kPost, "/top", CommandType::kTop, &HttpServer::HandleTop, "HandleTop");

  // MygramDB-compatible operations
  RegisterRoute(RouteMethod::kGet, "/info", CommandType::kInfo, &HttpServer::HandleInfo, "HandleInfo");
  RegisterRoute(RouteMethod::kGet, "/config", CommandType::kConfigShow, &HttpServer::HandleConfig, "HandleConfig");

  // Cache management
  RegisterRoute(RouteMethod::kGet, "/cache/stats", CommandType::kCacheStats, &HttpServer::HandleCacheStats,
                "HandleCacheStats");
  RegisterRoute(RouteMethod::kPost, "/cache/clear", CommandType::kCacheClear, &HttpServer::HandleCacheClear,
                "HandleCacheClear");
  RegisterRoute(RouteMethod::kPost, "/cache/enable", CommandType::kCacheEnable, &HttpServer::HandleCacheEnable,
                "HandleCacheEnable");
  RegisterRoute(RouteMethod::kPost, "/cache/disable", CommandType::kCacheDisable, &HttpServer::HandleCacheDisable,
                "HandleCacheDisable");

  // Snapshot management
  RegisterRoute(RouteMethod::kPost, "/dump/save", CommandType::kDumpSave, &HttpServer::HandleDumpSave,
                "HandleDumpSave");
  RegisterRoute(RouteMethod::kPost, "/dump/load", CommandType::kDumpLoad, &HttpServer::HandleDumpLoad,
                "HandleDumpLoad");
  RegisterRoute(RouteMethod::kGet, "/dump/verify", CommandType::kDumpVerify, &HttpServer::HandleDumpVerify,
                "HandleDumpVerify");
  RegisterRoute(RouteMethod::kGet, "/dump/info", CommandType::kDumpInfo, &HttpServer::HandleDumpInfo, "HandleDumpInfo");
  RegisterRoute(RouteMethod::kGet, "/dump/status", CommandType::kDumpStatus, &HttpServer::HandleDumpStatus,
                "HandleDumpStatus");

  // Replication
  RegisterRoute(RouteMethod::kGet, "/replication/status", CommandType::kReplicationStatus,
                &HttpServer::HandleReplicationStatus, "a replication route");
  RegisterRoute(RouteMethod::kPost, "/replication/follow", CommandType::kReplicationFollow,
                &HttpServer::HandleReplicationFollow, "a replication route");
  RegisterRoute(RouteMethod::kPost, "/replication/promote", CommandType::kReplicationPromote,
                &HttpServer::HandleReplicationPromote, "a replication route");
  RegisterRoute(RouteMethod::kPost, "/replication/handover", CommandType::kReplicationHandover,
                &HttpServer::HandleReplicationHandover, "a replication route");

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
    auto refuse = [&](const utils::Error& error) {
      std::optional<CommandStatsScope> refused_scope;
      if (const auto command = RouteCommand(req)) {
        refused_scope.emplace(EffectiveStats(), *command);
      }
      SendFailure(res, error);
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
      return refuse(refusal::AccessDenied());
    }

    if (rate_limiter_ != nullptr && !rate_limiter_->Allow(remote)) {
      nvecd::utils::StructuredLog()
          .Event("server_warning")
          .Field("type", "http_request_rate_limited")
          .Field("remote_addr", remote)
          .Warn();
      return refuse(refusal::RateLimited());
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

void HttpServer::SendError(httplib::Response& res, int status_code, utils::ErrorClass error_class,
                           std::string_view message) {
  if (ErrorClassRetryAfter(error_class)) {
    res.set_header("Retry-After", "1");
  }
  if (error_class == utils::ErrorClass::kNoAuth || error_class == utils::ErrorClass::kWrongPass) {
    res.set_header("WWW-Authenticate", kWwwAuthenticate);
  }
  SendJson(res, status_code, json{{"error", message}, {"code", utils::ErrorClassToken(error_class)}});
}

void HttpServer::SendFailure(httplib::Response& res, const utils::Error& error) {
  SendError(res, ErrorCodeToHttpStatus(error.code()), utils::ClassifyErrorCode(error.code()), error.message());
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
  response["status"] = "ok";
  response["timestamp"] = NowUnixSeconds();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthLive(const httplib::Request& /*req*/, httplib::Response& res) {
  // Liveness probe: Always return 200 OK if the process is running
  // This is used by orchestrators (Kubernetes, Docker) to detect deadlocks
  json response;
  response["status"] = "alive";
  response["timestamp"] = NowUnixSeconds();

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleHealthReady(const httplib::Request& /*req*/, httplib::Response& res) {
  // Readiness probe: Return 200 OK if ready to accept traffic, 503 otherwise
  bool is_ready = (loading_ == nullptr || !loading_->load());

  json response;
  if (is_ready) {
    response["status"] = "ready";
    response["loading"] = false;
  } else {
    response["status"] = "not_ready";
    response["loading"] = true;
    response["reason"] = "Server is loading";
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
  response["timestamp"] = NowUnixSeconds();
  SendJson(res, reason.empty() ? kHttpOk : kHttpServiceUnavailable, response);
}

void HttpServer::SendReplicationReply(httplib::Response& res,
                                      const std::function<handlers::ReplicationHttpReply()>& handle) {
  const auto reply = handle();
  SendJson(res, reply.status, reply.body);
}

void HttpServer::HandleReplicationStatus(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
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
  response["timestamp"] = NowUnixSeconds();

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
    json event_comp = EventStoreJson(handler_context_->event_store->GetStatistics());
    event_comp["status"] = "ok";
    components["event_store"] = event_comp;
  }

  // Vector store component
  if (handler_context_ != nullptr && handler_context_->vector_store) {
    json vector_comp = VectorStoreJson(handler_context_->vector_store->GetStatistics());
    vector_comp["status"] = "ok";
    components["vector_store"] = vector_comp;
  }

  // Co-occurrence index component
  if (handler_context_ != nullptr && handler_context_->co_index) {
    json co_comp = CoIndexJson(handler_context_->co_index->GetStatistics());
    co_comp["status"] = "ok";
    components["co_index"] = co_comp;
  }

  response["components"] = components;

  SendJson(res, kHttpOk, response);
}

//
// Info and Config handlers (MygramDB-compatible)
//

void HttpServer::HandleInfo(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }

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
    const auto event_stats = handler_context_->event_store->GetStatistics();
    json event_obj = EventStoreJson(event_stats);
    event_obj["deleted_items"] = event_stats.deleted_items;
    event_obj["deleted_item_events_dropped"] = event_stats.deleted_item_events_dropped;
    stores_obj["event_store"] = event_obj;
  }

  if (handler_context_ != nullptr && handler_context_->vector_store) {
    stores_obj["vector_store"] = VectorStoreJson(handler_context_->vector_store->GetStatistics());
  }

  if (handler_context_ != nullptr && handler_context_->co_index) {
    stores_obj["co_index"] = CoIndexJson(handler_context_->co_index->GetStatistics());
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
  response["replication"] =
      handlers::ReplicationStatusJson(handler_context_ != nullptr ? handlers::GatherReplicationStatus(*handler_context_)
                                                                  : replication::ReplicationStatus{});

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleConfig(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  if (full_config_ == nullptr) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Configuration not available");
    return;
  }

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
}

//
// nvecd-specific operation handlers
// These reuse the same stores, cache key components, and typed handlers as the
// TCP path so behavior stays consistent across surfaces.
//

void HttpServer::ApplyStoreWrite(httplib::Response& res, const Command& command, bool report_dimension) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  WriteAdmission refusal;
  if (!AdmitWrite(handler_context_, CommandClassOf(command), &snapshot_access, &refusal)) {
    SendRefusal(res, refusal);
    return;
  }

  auto outcome = ApplyWrite(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response;
  response["status"] = "ok";
  if (report_dimension) {
    response["dimension"] = outcome->dimension;
  }
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleEvent(const httplib::Request& req, httplib::Response& res) {
  // The event type is not known before parsing: refuse what refuses every event, then judge the parsed one.
  if (RefuseWrite(res, CommandClass::kDeleteWrite)) {
    return;
  }

  auto body = ParseObjectBody(req.body);
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto parsed_command = ParseEventObject(*body);
  if (!parsed_command) {
    SendFailure(res, parsed_command.error());
    return;
  }
  Command command = std::move(*parsed_command);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
}

void HttpServer::HandleEvents(const httplib::Request& req, httplib::Response& res) {
  const auto refuse_whole = [&](utils::ErrorClass error_class, const std::string& message) {
    CountWholeRequestFailure(CommandType::kEvent);
    SendError(res, kHttpBadRequest, error_class, message);
  };

  // The event types are not known before parsing: refuse what refuses every event.
  if (RefuseWrite(res, CommandClass::kDeleteWrite)) {
    CountWholeRequestFailure(CommandType::kEvent);
    return;
  }

  auto body = ParseObjectBody(req.body);
  if (!body) {
    refuse_whole(utils::ClassifyErrorCode(body.error().code()), body.error().message());
    return;
  }
  if (auto fields = CheckFields(*body, {"events"}); !fields) {
    refuse_whole(utils::ClassifyErrorCode(fields.error().code()), fields.error().message());
    return;
  }
  const auto events_required = RequiredField(*body, "events");
  if (!events_required) {
    refuse_whole(utils::ClassifyErrorCode(events_required.error().code()), events_required.error().message());
    return;
  }
  const json* const events_field = *events_required;
  if (!events_field->is_array()) {
    refuse_whole(utils::ErrorClass::kArg, "Field 'events' must be an array");
    return;
  }
  if (events_field->size() > utils::kMaxEventBatch) {
    refuse_whole(utils::ErrorClass::kArg, "events accepts at most " + std::to_string(utils::kMaxEventBatch) +
                                              " items, got " + std::to_string(events_field->size()));
    return;
  }

  // One item is exactly one POST /event: its own state check, snapshot access and WAL record.
  const auto apply_item = [&](const json& item) -> std::optional<ItemFailure> {
    try {
      WriteAdmission item_refusal;
      if (WriteRefused(handler_context_, CommandClass::kDeleteWrite, &item_refusal)) {
        return RefusalFailure(item_refusal);
      }
      auto command = ParseEventObject(item);
      if (!command) {
        return ErrorFailure(command.error());
      }
      SnapshotCoordinator::AccessGuard snapshot_access;
      if (!AdmitWrite(handler_context_, CommandClassOf(*command), &snapshot_access, &item_refusal)) {
        return RefusalFailure(item_refusal);
      }
      auto outcome = ApplyWrite(*handler_context_, *command);
      if (!outcome) {
        return ErrorFailure(outcome.error());
      }
      return std::nullopt;
    } catch (const std::exception& e) {
      spdlog::error("Unexpected exception in HandleEvents item: {}", e.what());
      return ItemFailure{utils::ErrorClass::kInternal, "Internal server error"};
    }
  };

  json results = json::array();
  size_t accepted = 0;
  for (const auto& item : *events_field) {
    CommandStatsScope item_scope(EffectiveStats(), CommandType::kEvent);
    const auto failure = apply_item(item);
    if (failure) {
      results.push_back(json::object(
          {{"status", "error"}, {"error", failure->message}, {"code", utils::ErrorClassToken(failure->error_class)}}));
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
}

void HttpServer::HandleVecset(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kGrowthWrite)) {
    return;
  }

  auto body = ReadBody(req, {"id", "vector", "metadata"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  const auto vector_field = RequiredField(*body, "vector");
  if (!vector_field) {
    SendFailure(res, vector_field.error());
    return;
  }
  auto vector_result = ParseFiniteFloatVector(**vector_field);
  if (!vector_result) {
    SendFailure(res, vector_result.error());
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
      SendFailure(res, metadata_result.error());
      return;
    }
    command.metadata = std::move(*metadata_result);
  }

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command, /*report_dimension=*/true);
}

void HttpServer::HandleIdOnlyWrite(const httplib::Request& req, httplib::Response& res, CommandType type,
                                   const char* field, IdentifierCheck validate, std::string Command::*target) {
  if (RefuseWrite(res, CommandClassOf(type, events::EventType::ADD))) {
    return;
  }

  auto body = ReadBody(req, {field});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto from_body = RequiredString(*body, field);
  if (!from_body) {
    SendFailure(res, from_body.error());
    return;
  }
  std::string identifier = std::move(*from_body);

  if (auto identifier_check = validate(identifier); !identifier_check) {
    SendFailure(res, identifier_check.error());
    return;
  }

  Command command;
  command.type = type;
  command.*target = std::move(identifier);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
}

void HttpServer::HandleVecdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kVecdel, "id", &ValidateItemId, &Command::id);
}

void HttpServer::HandleItemdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kItemdel, "id", &ValidateItemId, &Command::id);
}

void HttpServer::HandleCtxdel(const httplib::Request& req, httplib::Response& res) {
  HandleIdOnlyWrite(req, res, CommandType::kCtxdel, "ctx", &ValidateContextId, &Command::ctx);
}

void HttpServer::HandleCtxget(const httplib::Request& req, httplib::Response& res) {
  // The states are a user's history; no intermediary may keep any answer of this route.
  res.set_header("Cache-Control", "no-store");

  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto query = ReadQuery(req.target, {"ctx"});
  if (!query) {
    SendFailure(res, query.error());
    return;
  }
  auto ctx = RequiredQueryParameter(*query, "ctx");
  if (!ctx) {
    SendFailure(res, ctx.error());
    return;
  }
  const std::string& context_id = *ctx;
  if (auto ctx_check = ValidateContextId(context_id); !ctx_check) {
    SendFailure(res, ctx_check.error());
    return;
  }

  auto states = ReadContextStates(*handler_context_, context_id);
  if (!states) {
    SendFailure(res, states.error());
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
}

void HttpServer::HandleMetaset(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kGrowthWrite)) {
    return;
  }

  auto body = ReadBody(req, {"id", "metadata"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  if (auto id_check = ValidateItemId(*id); !id_check) {
    SendFailure(res, id_check.error());
    return;
  }
  const auto metadata_field = RequiredField(*body, "metadata");
  if (!metadata_field) {
    SendFailure(res, metadata_field.error());
    return;
  }
  auto metadata_result = ParseMetadataJson(**metadata_field);
  if (!metadata_result) {
    SendFailure(res, metadata_result.error());
    return;
  }

  Command command;
  command.type = CommandType::kMetaset;
  command.id = std::move(*id);
  command.metadata = std::move(*metadata_result);

  // Taken after parsing so a slow or malformed body never holds up a snapshot.
  ApplyStoreWrite(res, command);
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
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, {"id", "top_k", "mode", "filter", "min_score", "adaptive", "exclude", "diversify",
                             "explain", "events_norm", "fusion_method"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kSim;
  auto id = RequiredString(*body, "id");
  if (!id) {
    SendFailure(res, id.error());
    return;
  }
  if (auto id_check = ValidateItemId(*id); !id_check) {
    SendFailure(res, id_check.error());
    return;
  }
  command.id = std::move(*id);

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto mode = ModeField(*body, command); !mode) {
    SendFailure(res, mode.error());
    return;
  }

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  auto filter = FilterField(*body, command);
  if (!filter) {
    SendFailure(res, filter.error());
    return;
  }

  auto adaptive = OptionalBool(*body, "adaptive");
  if (!adaptive) {
    SendFailure(res, adaptive.error());
    return;
  }
  command.adaptive = *adaptive;

  if (auto ranking = RankingFields(*body, command); !ranking) {
    SendFailure(res, ranking.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  if (auto effect = OptionEffectFields(*body, command); !effect) {
    SendFailure(res, effect.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, command.mode);
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleSimv(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, {"vector", "top_k", "filter", "min_score", "exclude", "diversify"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kSimv;
  const auto vector_field = RequiredField(*body, "vector");
  if (!vector_field) {
    SendFailure(res, vector_field.error());
    return;
  }

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  auto vector_result = ParseFiniteFloatVector(**vector_field);
  if (!vector_result) {
    SendFailure(res, vector_result.error());
    return;
  }
  command.vector = std::move(vector_result.value());
  command.dimension = static_cast<int>(command.vector.size());

  auto filter = FilterField(*body, command);
  if (!filter) {
    SendFailure(res, filter.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["count"] = outcome->results.size();
  response["dimension"] = command.vector.size();
  response["mode"] = kSearchModeVectors;
  response["results"] = SearchResultsJson(outcome->results, {});
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleRec(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, {"ctx", "top_k", "mode", "adaptive", "filter", "min_score", "max_seeds", "exclude_seen",
                             "exclude", "diversify", "explain", "events_norm", "fusion_method", "explore"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kRec;
  auto ctx = RequiredString(*body, "ctx");
  if (!ctx) {
    SendFailure(res, ctx.error());
    return;
  }
  if (auto ctx_check = ValidateContextId(*ctx); !ctx_check) {
    SendFailure(res, ctx_check.error());
    return;
  }
  command.ctx = std::move(*ctx);

  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto mode = ModeField(*body, command); !mode) {
    SendFailure(res, mode.error());
    return;
  }

  auto min_score = MinScoreField(*body);
  if (!min_score) {
    SendFailure(res, min_score.error());
    return;
  }
  command.min_score = *min_score;

  if (auto filter = FilterField(*body, command); !filter) {
    SendFailure(res, filter.error());
    return;
  }

  auto adaptive = OptionalBool(*body, "adaptive");
  if (!adaptive) {
    SendFailure(res, adaptive.error());
    return;
  }
  command.adaptive = *adaptive;

  if (auto seeds = SeedsField(*body, command); !seeds) {
    SendFailure(res, seeds.error());
    return;
  }

  auto exclude_seen = OptionalBool(*body, "exclude_seen");
  if (!exclude_seen) {
    SendFailure(res, exclude_seen.error());
    return;
  }
  command.exclude_seen = exclude_seen->value_or(true);

  if (auto ranking = RankingFields(*body, command); !ranking) {
    SendFailure(res, ranking.error());
    return;
  }

  if (auto explore = ExploreField(*body, command); !explore) {
    SendFailure(res, explore.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  if (auto effect = OptionEffectFields(*body, command); !effect) {
    SendFailure(res, effect.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, command.mode);
  // The key follows the request, not the rows: an explore with no explored row still answers [].
  if (command.explore.has_value()) {
    response["explored"] = SearchResultsJson(outcome->explored, {});
  }
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleTop(const httplib::Request& req, httplib::Response& res) {
  SnapshotCoordinator::AccessGuard snapshot_access;
  if (!AdmitSearchOrReply(res, &snapshot_access)) {
    return;
  }

  auto body = ReadBody(req, {"top_k", "filter", "exclude", "diversify"});
  if (!body) {
    SendFailure(res, body.error());
    return;
  }

  Command command;
  command.type = CommandType::kTop;
  const auto& similarity_config = handler_context_->config->similarity;
  auto top_k = TopKField(*body, similarity_config.default_top_k, similarity_config.max_top_k);
  if (!top_k) {
    SendFailure(res, top_k.error());
    return;
  }
  command.top_k = *top_k;

  if (auto filter = FilterField(*body, command); !filter) {
    SendFailure(res, filter.error());
    return;
  }

  if (auto shared = SharedSearchFields(*body, command, similarity_config.max_top_k); !shared) {
    SendFailure(res, shared.error());
    return;
  }

  auto outcome = ExecuteSearch(*handler_context_, command);
  if (!outcome) {
    SendFailure(res, outcome.error());
    return;
  }

  json response = ModeSearchResponse(*outcome, kSearchModePopularity);
  SendJson(res, kHttpOk, response);
}

//
// Snapshot management handlers
// Delegate to the same typed handlers used by the TCP path. Responses are
// built from the structured Expected<> result so that the HTTP status reflects
// the real outcome (no string-sniffing, no hardcoded success flags).
//

namespace {
enum class DumpFieldType : uint8_t { kString, kUnsigned, kBoolean };

/// Type of a DUMP INFO / DUMP STATUS field; a key not listed here is a string.
DumpFieldType DumpFieldTypeOf(std::string_view key) {
  static constexpr std::array<std::string_view, 8> kUnsignedKeys = {"version",   "stores", "flags",      "file_size",
                                                                    "timestamp", "pid",    "start_time", "end_time"};
  if (key == "has_statistics") {
    return DumpFieldType::kBoolean;
  }
  return std::find(kUnsignedKeys.begin(), kUnsignedKeys.end(), key) != kUnsignedKeys.end() ? DumpFieldType::kUnsigned
                                                                                           : DumpFieldType::kString;
}

/// The value typed by its key; one that does not read as its type stays the handler's text.
json DumpFieldValue(std::string_view key, const std::string& text) {
  switch (DumpFieldTypeOf(key)) {
    case DumpFieldType::kUnsigned: {
      uint64_t value = 0;
      const auto* last = text.data() + text.size();
      const auto [ptr, ec] = std::from_chars(text.data(), last, value);
      if (ec == std::errc() && ptr == last && !text.empty()) {
        return value;
      }
      assert(false && "a DUMP numeric field the handler wrote does not parse");
      return text;
    }
    case DumpFieldType::kBoolean:
      if (text == "true" || text == "false") {
        return text == "true";
      }
      assert(false && "a DUMP boolean field the handler wrote does not parse");
      return text;
    case DumpFieldType::kString:
      break;
  }
  return text;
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

json DumpBlockToJson(const std::string& block) {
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
    const std::string key = line.substr(0, sep);
    fields[key] = DumpFieldValue(key, line.substr(sep + 2));
  }
  return fields;
}

utils::Expected<DumpReply, utils::Error> ReadDumpReply(const std::string& reply, const std::string& fallback) {
  const std::string_view word = utils::ReplyWord(std::string_view(reply).substr(0, reply.find_first_of("\r\n")));
  if (word != utils::kReplyDumpSaved && word != utils::kReplyDumpSaveStarted) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "DUMP SAVE returned an unrecognized reply"));
  }
  return DumpReply{ExtractDumpPath(reply, fallback), word == utils::kReplyDumpSaved};
}

void HttpServer::HandleDumpSave(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kDumpSave)) {
    return;
  }

  // The body and its filepath are optional.
  auto body = ReadBody(req, {"filepath"}, /*allow_empty=*/true);
  if (!body) {
    SendFailure(res, body.error());
    return;
  }
  auto filepath = OptionalString(*body, "filepath");
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }
  const std::string requested = filepath->value_or("");

  auto result = handlers::HandleDumpSave(*handler_context_, requested);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  auto reply = ReadDumpReply(*result, requested);
  if (!reply) {
    SendFailure(res, reply.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = reply->path;
  response["completed"] = reply->completed;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpLoad(const httplib::Request& req, httplib::Response& res) {
  if (RefuseWrite(res, CommandClass::kDumpLoad)) {
    return;
  }

  auto filepath = ReadFilepathBody(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }

  auto result = handlers::HandleDumpLoad(*handler_context_, *filepath);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *filepath);
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpVerify(const httplib::Request& req, httplib::Response& res) {
  auto filepath = ReadFilepathQuery(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }
  // Resolved here as well so a corrupt snapshot is reported under the path that was checked.
  auto resolved = utils::ValidateDumpPath(*filepath, handler_context_->dump_dir);
  if (!resolved) {
    SendFailure(res, resolved.error());
    return;
  }

  auto result = handlers::HandleDumpVerify(handler_context_->dump_dir, *filepath);
  if (!result) {
    const utils::ErrorClass error_class = utils::ClassifyErrorCode(result.error().code());
    if (error_class != utils::ErrorClass::kCorrupt) {
      SendFailure(res, result.error());
      return;
    }
    json response;
    response["error"] = result.error().message();
    response["code"] = utils::ErrorClassToken(error_class);
    response["filepath"] = *resolved;
    response["valid"] = false;
    SendJson(res, ErrorCodeToHttpStatus(result.error().code()), response);
    return;
  }

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *resolved);
  response["valid"] = true;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpInfo(const httplib::Request& req, httplib::Response& res) {
  auto filepath = ReadFilepathQuery(req);
  if (!filepath) {
    SendFailure(res, filepath.error());
    return;
  }

  auto result = handlers::HandleDumpInfo(handler_context_->dump_dir, *filepath);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  // The structured handler returns a "key: value" block; surface the parsed
  // fields as JSON so callers get a typed shape rather than a raw text blob.
  const json info = DumpBlockToJson(*result);

  json response;
  response["status"] = "ok";
  response["filepath"] = ExtractDumpPath(*result, *filepath);
  response["info"] = info;
  SendJson(res, kHttpOk, response);
}

//
// Metrics handler (Prometheus-compatible)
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
    metrics << "nvecd_replication_role " << (replication.role == replication::kRoleReplica ? 0 : 1) << "\n\n";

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
    metrics << "nvecd_replication_link_up "
            << (replication.replication_link_state == replication::kLinkStateStreaming ? 1 : 0) << "\n\n";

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
            << (replication.replication_handover_state == replication::kHandoverUnresolved ? 1 : 0) << "\n\n";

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
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Internal server error");
  }
}

//
// Cache management handlers
//

void HttpServer::HandleCacheStats(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  auto* controller = (handler_context_ != nullptr) ? handler_context_->cache_controller : nullptr;
  if (controller == nullptr) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Cache controller not initialized");
    return;
  }

  auto stats = controller->Cache().GetStatistics();

  json response;
  response["status"] = "ok";
  response["enabled"] = controller->IsEnabled();
  response["total_queries"] = stats.total_queries;
  response["cache_hits"] = stats.cache_hits;
  response["cache_misses"] = stats.cache_misses;
  response["cache_misses_invalidated"] = stats.cache_misses_invalidated;
  response["cache_misses_not_found"] = stats.cache_misses_not_found;
  response["hit_rate"] = stats.HitRate();
  response["current_entries"] = stats.current_entries;
  response["current_memory_bytes"] = stats.current_memory_bytes;
  response["current_memory_mb"] = static_cast<double>(stats.current_memory_bytes) / config::defaults::kBytesPerMBDouble;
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
}

void HttpServer::HandleCacheClear(const httplib::Request& req, httplib::Response& res) {
  auto* controller = (handler_context_ != nullptr) ? handler_context_->cache_controller : nullptr;
  if (controller == nullptr) {
    SendError(res, kHttpInternalServerError, utils::ErrorClass::kInternal, "Cache controller not initialized");
    return;
  }

  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  // Get stats before clearing
  auto stats_before = controller->Cache().GetStatistics();
  uint64_t entries_before = stats_before.current_entries;
  auto clear_result = handlers::HandleCacheClear(*handler_context_);
  if (!clear_result) {
    SendFailure(res, clear_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["entries_removed"] = entries_before;

  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleCacheEnable(const httplib::Request& req, httplib::Response& res) {
  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  auto enable_result = handlers::HandleCacheEnable(*handler_context_);
  if (!enable_result) {
    SendFailure(res, enable_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["enabled"] = true;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleCacheDisable(const httplib::Request& req, httplib::Response& res) {
  // The route takes no arguments; an empty object body is accepted.
  if (auto body = ReadBody(req, {}, /*allow_empty=*/true); !body) {
    SendFailure(res, body.error());
    return;
  }

  auto disable_result = handlers::HandleCacheDisable(*handler_context_);
  if (!disable_result) {
    SendFailure(res, disable_result.error());
    return;
  }

  json response;
  response["status"] = "ok";
  response["enabled"] = false;
  SendJson(res, kHttpOk, response);
}

void HttpServer::HandleDumpStatus(const httplib::Request& req, httplib::Response& res) {
  if (auto query = ReadQuery(req.target, {}); !query) {
    SendFailure(res, query.error());
    return;
  }
  auto result = handlers::HandleDumpStatus(*handler_context_);
  if (!result) {
    SendFailure(res, result.error());
    return;
  }

  // Same fields as the TCP DUMP STATUS block, typed by DumpBlockToJson.
  json response;
  response["status"] = "ok";
  response["snapshot"] = DumpBlockToJson(*result);
  SendJson(res, kHttpOk, response);
}

}  // namespace nvecd::server
