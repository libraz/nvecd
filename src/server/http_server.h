/**
 * @file http_server.h
 * @brief HTTP server for JSON API
 */

#pragma once

// Fix for httplib missing NI_MAXHOST on some platforms
#ifndef NI_MAXHOST
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define NI_MAXHOST 1025
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config/config.h"
#include "server/command_parser.h"
#include "server/command_types.h"
#include "server/connection_budget.h"
#include "server/http_dump_reply.h"
#include "server/httplib_compat.h"
#include "server/rate_limiter.h"
#include "server/refusal_log.h"
#include "server/server_types.h"
#include "utils/error.h"
#include "utils/error_class.h"
#include "utils/expected.h"
#include "utils/network_utils.h"

namespace nvecd::server {

struct WriteAdmission;
enum class CommandClass : uint8_t;

/// Longest request target (path and query) httplib reads; a longer one is the too-large refusal.
inline constexpr size_t kMaxRequestTargetBytes = 8192;

/**
 * @brief HTTP server configuration
 */
struct HttpServerConfig {
  std::string bind = "0.0.0.0";
  int port = 8081;
  int read_timeout_sec = 5;
  int write_timeout_sec = 5;
  bool cors_enabled = false;
  std::string cors_allow_origin;
  std::vector<std::string> allow_cidrs;
  std::vector<std::string> monitoring_allow_cidrs;  ///< Admitted to the monitoring routes only
  std::string requirepass;                          ///< Required password for write/admin endpoints (empty = no auth)
  /// Maximum accepted HTTP request body size in bytes. Requests with a larger
  /// payload are rejected by httplib before reaching a handler. Defaults to 8MB.
  size_t max_payload_bytes = 8UL * 1024UL * 1024UL;
  size_t worker_threads = 8;
  size_t max_worker_threads = 256;   ///< Thread ceiling; below worker_threads it is worker_threads.
  int keep_alive_timeout_sec = 300;  ///< An idle keep-alive connection closes after this long.
  /// Connection budget of a server built without a shared one; 0 refuses every connection.
  size_t max_connections = config::defaults::kMaxConnections;
  size_t max_connections_per_ip = config::defaults::kMaxConnectionsPerIp;  ///< 0 means unlimited.
};

/**
 * @brief HTTP server for JSON API
 *
 * A command's path is its TCP name in lower case, subcommands separated by '/'. A read whose arguments are
 * all scalars is a GET taking them from the query string; every other command is a POST with a JSON body.
 * The health probes and /metrics are GET routes without a TCP counterpart. A known path asked with a
 * method it was not registered under is answered 405 with an Allow header built from the route table.
 */
class HttpServer {
 public:
  /**
   * @brief Construct HTTP server
   * @param config Server configuration
   * @param handler_context Shared context with the stores, configuration, loading flag and statistics; null for
   *        a server that answers only the health probes
   * @param rate_limiter Limiter shared with the TCP listener; when null and the configuration enables rate
   *        limiting, the server builds its own
   * @param connection_budget Connection slots shared with the TCP and Unix-socket listeners; when null the
   *        server builds its own from max_connections and max_connections_per_ip
   */
  HttpServer(HttpServerConfig config, HandlerContext* handler_context, RateLimiter* rate_limiter = nullptr,
             std::shared_ptr<ConnectionBudget> connection_budget = nullptr);

  ~HttpServer();

  // Non-copyable and non-movable (manages server thread)
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;
  HttpServer(HttpServer&&) = delete;
  HttpServer& operator=(HttpServer&&) = delete;

  /**
   * @brief Start server (non-blocking)
   * @return Expected<void, Error> - Success or error details
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Start();

  /**
   * @brief Stop server
   */
  void Stop();

  /**
   * @brief Check if server is running
   */
  bool IsRunning() const { return running_; }

  /**
   * @brief Get the port the listening socket is bound to
   *
   * When the configuration requests port 0 the operating system picks an
   * ephemeral port, so the configured value cannot answer this question. The
   * reported value comes from the listening socket itself (getsockname), and
   * is therefore only meaningful while the server is bound; before Start()
   * succeeds and after Stop() it falls back to the configured value.
   */
  int GetPort() const { return bound_port_.load(std::memory_order_acquire); }

 private:
  /// Statistics of a standalone server; unused when wired to a HandlerContext. First, as its cache-line
  /// alignment would otherwise pad the members before it.
  ServerStats stats_;

  HttpServerConfig config_;
  HandlerContext* handler_context_;

  std::atomic<bool> running_{false};

  /// Port reported by the listening socket; equals config_.port while unbound.
  std::atomic<int> bound_port_;

  /// Refusals at accept and before routing; declared before server_, whose accept handler logs through it.
  RefusalLog refusal_log_;

  std::unique_ptr<httplib::Server> server_;
  std::unique_ptr<std::thread> server_thread_;
  std::mutex lifecycle_mutex_;

  std::vector<utils::CIDR> parsed_allow_cidrs_;
  std::vector<utils::CIDR> parsed_monitoring_allow_cidrs_;
  /// Shared with TCP when constructed by NvecdServer; owned fallback supports
  /// standalone HTTP use while preserving the configured limiter semantics.
  std::unique_ptr<RateLimiter> owned_rate_limiter_;
  RateLimiter* rate_limiter_ = nullptr;

  /// HTTP verb a route is registered under.
  enum class RouteMethod : uint8_t { kGet, kPost };

  /// Member handler invoked once a route has been admitted.
  using RouteHandler = void (HttpServer::*)(const httplib::Request&, httplib::Response&);

  /// Command each RegisterRoute() route mirrors, keyed by RouteKey(); filled before Start().
  std::unordered_map<std::string, CommandType> route_commands_;

  static std::string_view RouteMethodName(RouteMethod method);
  static std::string RouteKey(std::string_view method, std::string_view path);

  /// RouteKey() of each route reachable from network.monitoring_allow_cidrs; filled before Start().
  std::unordered_set<std::string> monitoring_routes_;

  /// Methods each registered path answers; filled by RegisterHandler() before Start().
  std::unordered_map<std::string, std::vector<RouteMethod>> route_methods_;

  /// Allow header value for a known path asked with a method it does not answer, or nullopt.
  std::optional<std::string> MethodNotAllowed(const httplib::Request& req) const;

  /// Refuse a command request's input before its handler runs: a non-JSON body (415) or any query argument on a
  /// POST route (400). @return true when @p res holds the refusal
  static bool RefuseRequestShape(RouteMethod method, const httplib::Request& req, httplib::Response& res);

  /// True when the request targets a monitoring route (HEAD is matched as GET, as httplib routes it).
  bool IsMonitoringRoute(const httplib::Request& req) const;

  /// Command the request's route mirrors, or nullopt for an uncounted or unknown path.
  std::optional<CommandType> RouteCommand(const httplib::Request& req) const;

  /// Answer @p req with 403 or 429 when the address check or the rate limit refuses it, counted and logged;
  /// otherwise mark @p res as admitted and return false.
  bool RefuseBeforeRouting(const httplib::Request& req, httplib::Response& res);

  /// Count a request the HTTP layer refused as one failed command of its route, when it names one.
  void CountTransportFailure(const httplib::Request& req);

  /// Send the error body of a status the HTTP layer answers itself, classed by TransportErrorClass.
  static void SendTransportError(httplib::Response& res, int status_code);

  /**
   * @brief Setup routes
   */
  void SetupRoutes();

  /**
   * @brief Register a route that mirrors a TCP command
   *
   * Authorization and statistics are the wrapper's responsibility, not the
   * handler's. The required privilege is derived from GetCommandPrivilege(),
   * so both surfaces read the same authority and a route cannot be opened by
   * forgetting a gate line: registering it without naming a command type does
   * not compile. The request is accounted through CommandStatsScope on every
   * exit path, including the 401.
   *
   * @param method HTTP verb
   * @param path Route path
   * @param command TCP command this route is the HTTP form of
   * @param handler Member handler to invoke once admitted
   */
  void RegisterRoute(RouteMethod method, const std::string& path, CommandType command, RouteHandler handler);

  /**
   * @brief Register a route whose handler accounts its own statistics
   *
   * Same route table entry and authorization gate as RegisterRoute(), but no
   * CommandStatsScope is opened: the handler counts the command once per item it
   * applies, and once for a request it refuses as a whole, via CountWholeRequestFailure().
   */
  void RegisterBatchRoute(RouteMethod method, const std::string& path, CommandType command, RouteHandler handler);

  /// Run the checks both route wrappers share: the privilege gate, then the request's shape. @return false when
  /// @p res holds the refusal
  bool AdmitRouteRequest(RouteMethod method, CommandType command, const httplib::Request& req, httplib::Response& res);

  /// Run @p handler; an exception it throws is logged and answered with a 500.
  void InvokeHandler(RouteHandler handler, const httplib::Request& req, httplib::Response& res);

  /// Count one failed @p command, for a request refused before any item was applied.
  void CountWholeRequestFailure(CommandType command);

  /**
   * @brief Register a GET endpoint that has no TCP command counterpart and that
   *        network.monitoring_allow_cidrs may reach
   *
   * Used for the health probes and the Prometheus scrape endpoint: they are
   * not protocol commands, so they are deliberately neither gated nor counted
   * in the command statistics. Access is decided by monitoring_routes_.
   */
  void RegisterMonitoringRoute(const std::string& path, RouteHandler handler);

  /// Bind an already-wrapped handler to @p path under @p method.
  void RegisterHandler(RouteMethod method, const std::string& path, httplib::Server::Handler handler);

  /**
   * @brief Statistics instance both surfaces share when wired together
   */
  ServerStats& EffectiveStats();
  const ServerStats& EffectiveStats() const;

  /**
   * @brief Setup CIDR-based access control
   */
  void SetupAccessControl();

  /**
   * @brief Setup CORS middleware
   */
  void SetupCors();

  //
  // Request handlers: nvecd-specific operations
  //

  /**
   * @brief Handle POST /event
   */
  void HandleEvent(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /events
   *
   * Every item goes through the same procedure as POST /event; the response
   * reports each item's outcome.
   */
  void HandleEvents(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /vecset
   */
  void HandleVecset(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /vecdel
   */
  void HandleVecdel(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /itemdel
   */
  void HandleItemdel(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /ctxdel
   */
  void HandleCtxdel(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /ctxget
   *
   * Reads `ctx` from the query string; the response is never cached by intermediaries.
   */
  void HandleCtxget(const httplib::Request& req, httplib::Response& res);

  /// Identifier rule applied to the one field an id-only delete route takes.
  using IdentifierCheck = utils::Expected<void, utils::Error> (*)(const std::string&);

  /**
   * @brief Shared body of the delete routes that take one identifier in a JSON body
   *
   * @param field JSON field holding the identifier
   * @param validate Rule the identifier must pass
   * @param target Command member the identifier is stored in
   */
  void HandleIdOnlyWrite(const httplib::Request& req, httplib::Response& res, CommandType type, const char* field,
                         IdentifierCheck validate, std::string Command::*target);

  /**
   * @brief Handle POST /metaset
   */
  void HandleMetaset(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /sim
   */
  void HandleSim(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /simv
   */
  void HandleSimv(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /rec
   */
  void HandleRec(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /top
   */
  void HandleTop(const httplib::Request& req, httplib::Response& res);

  //
  // Request handlers: MygramDB-compatible operations
  //

  /**
   * @brief Handle GET /info
   */
  void HandleInfo(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /health (legacy endpoint)
   */
  void HandleHealth(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /health/live (liveness probe)
   */
  void HandleHealthLive(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /health/ready (readiness probe)
   */
  void HandleHealthReady(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /health/detail (detailed health status)
   */
  void HandleHealthDetail(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /health/primary: 200 only on a primary that accepts writes
   */
  void HandleHealthPrimary(const httplib::Request& req, httplib::Response& res);

  /// @brief Handle GET /replication/status
  void HandleReplicationStatus(const httplib::Request& req, httplib::Response& res);

  /// @brief Handle POST /replication/follow
  void HandleReplicationFollow(const httplib::Request& req, httplib::Response& res);

  /// @brief Handle POST /replication/promote
  void HandleReplicationPromote(const httplib::Request& req, httplib::Response& res);

  /// @brief Handle POST /replication/handover
  void HandleReplicationHandover(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /config
   */
  void HandleConfig(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /metrics (Prometheus metrics)
   */
  void HandleMetrics(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /dump/save
   */
  void HandleDumpSave(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /dump/load
   */
  void HandleDumpLoad(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /dump/verify
   *
   * A corrupt snapshot is a 422 that also carries the resolved filepath and "valid": false.
   */
  void HandleDumpVerify(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /dump/info
   */
  void HandleDumpInfo(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /cache/stats
   */
  void HandleCacheStats(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /cache/clear
   */
  void HandleCacheClear(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /cache/enable
   */
  void HandleCacheEnable(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle POST /cache/disable
   */
  void HandleCacheDisable(const httplib::Request& req, httplib::Response& res);

  /**
   * @brief Handle GET /dump/status
   */
  void HandleDumpStatus(const httplib::Request& req, httplib::Response& res);

  //
  // Utility methods
  //

  /**
   * @brief Send JSON response
   */
  static void SendJson(httplib::Response& res, int status_code, const nlohmann::json& body);

  /// Send the error body {"code": token of @p error_class, "error": message} with @p status_code, plus
  /// `Retry-After: 1` for a class that clears by waiting and `WWW-Authenticate` on a credential refusal.
  static void SendError(httplib::Response& res, int status_code, utils::ErrorClass error_class,
                        std::string_view message);

  /// Send @p error with the HTTP status its error code maps to.
  static void SendFailure(httplib::Response& res, const utils::Error& error);

  /// Send a write refusal as its error, closing the connection when the refusal asks for it.
  static void SendRefusal(httplib::Response& res, const WriteAdmission& refusal);

  /// Send the refusal for @p command when write admission denies it; true when the request was refused.
  bool RefuseWrite(httplib::Response& res, CommandClass command);

  /// Take search access, or answer that the server is loading; true when admitted with @p access held.
  bool AdmitSearchOrReply(httplib::Response& res, SnapshotCoordinator::AccessGuard* access);

  /**
   * @brief Admit and apply a parsed store write, then answer {"status": "ok"}
   *
   * The snapshot access is taken here, after parsing, and held until the reply is sent.
   *
   * @param report_dimension Add the stored vector's dimension to the reply (VECSET)
   */
  void ApplyStoreWrite(httplib::Response& res, const Command& command, bool report_dimension = false);

  /**
   * @brief Refusal for a request that lacks the configured credential
   *
   * When no password is configured (requirepass empty) every request is
   * authorized. Otherwise the Authorization header must carry the password as
   * "Bearer <password>" or "Basic base64(user:<password>)" (the username is
   * ignored, mirroring TCP AUTH which only compares the password).
   *
   * Called only from the route wrapper: handler bodies must not gate
   * themselves, because a gate that lives in a handler body can be omitted.
   *
   * @param req Incoming request
   * @return std::nullopt when authorized; the NOAUTH refusal without an
   *         Authorization header, the WRONGPASS refusal for any other header
   */
  std::optional<utils::Error> Unauthorized(const httplib::Request& req) const;
};

}  // namespace nvecd::server
