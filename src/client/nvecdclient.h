/**
 * @file nvecdclient.h
 * @brief C++ Client library for nvecd
 *
 * Adapted for: nvecd vector search operations (EVENT, VECSET, SIM, SIMV, REC, TOP, ITEMDEL, CTXDEL, CTXGET)
 *
 * This library provides a high-level C++ interface for connecting to and
 * querying nvecd servers. It supports all nvecd protocol commands including
 * EVENT, VECSET, SIM, SIMV, REC, TOP, ITEMDEL, CTXDEL, CTXGET, INFO, DUMP, and DEBUG.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::client {

namespace detail {

/**
 * @brief Determine whether a received response is complete (framing).
 *
 * The nvecd wire protocol uses line-delimited text responses. Most responses
 * are a single line terminated by a newline. Search commands, however, send a
 * multi-line response framed by a header:
 *
 * @code
 *   OK RESULTS <count>\r\n
 *   <id1> <score1>\r\n
 *   ...
 *   <idN> <scoreN>\r\n
 * @endcode
 *
 * A single recv() may return only part of a response or several responses at
 * once. The shared parser understands result counts, RESP bulk lengths and
 * arrays, END-terminated administrative responses, and DEBUG result blocks.
 * It returns the exact byte length of the first complete response so trailing
 * bytes remain available for the next command.
 *
 * @param buffer Accumulated bytes received so far.
 * @return true if @p buffer contains at least one complete response.
 */
bool IsResponseComplete(const std::string& buffer);

/**
 * @brief Return the byte length of the first complete response in @p buffer.
 *
 * A receive can contain a complete response followed by bytes from the next
 * response. Callers use this length to preserve trailing bytes for the next
 * command instead of letting them contaminate the current response.
 */
std::optional<size_t> CompleteResponseLength(const std::string& buffer);

}  // namespace detail

/**
 * @brief Similarity search result item
 */
struct SimResultItem {
  std::string id;     ///< Document/vector ID
  float score{0.0F};  ///< Similarity score

  SimResultItem() = default;
  SimResultItem(std::string id_value, float score_value) : id(std::move(id_value)), score(score_value) {}
};

/**
 * @brief Similarity search response
 */
struct SimResponse {
  std::vector<SimResultItem> results;   ///< Search results (sorted by score descending)
  std::string mode;                     ///< Search mode used (events/vectors/fusion/popularity)
  std::vector<std::string> explain;     ///< Raw explanation lines in result order, empty when absent
  std::vector<SimResultItem> explored;  ///< REC exploration rows (# EXPLORE block), empty when absent

  SimResponse() = default;
};

/**
 * @brief One item state of a context (CTXGET row)
 */
struct ContextState {
  std::string id;         ///< Item ID
  int score{0};           ///< State score, 0-100
  uint64_t timestamp{0};  ///< Time of the last change, seconds
};

/**
 * @brief Optional search parameters for similarity and feed searches.
 *
 * These map directly to search command options:
 * @code
 *   SIM  <id>   <top_k> [mode=<mode>] [filter=<expr>] [min_score=<f>] [adaptive=on|off]
 *       [exclude=<id>|...] [diversify=<field>:<n>] [explain=on]
 *       [events_norm=none|popularity] [fusion_method=linear|rrf]
 *   SIMV <top_k> [filter=<expr>] [min_score=<f>] [exclude=<id>|...]
 *        [diversify=<field>:<n>] <f1> <f2> ...
 *   REC  <ctx> <top_k> [mode=<mode>] [adaptive=on|off] [filter=<expr>]
 *        [min_score=<f>] [max_seeds=<n>] [exclude_seen=on|off] [exclude=<id>|...]
 *        [diversify=<field>:<n>] [explain=on] [events_norm=none|popularity]
 *        [fusion_method=linear|rrf] [explore=<ratio>:<max_popularity>]
 *   TOP  <top_k> [filter=<expr>] [exclude=<id>|...] [diversify=<field>:<n>]
 * @endcode
 * Empty/unset fields are omitted from the command, preserving server defaults.
 * Every set field is sent; the server is the only validator. @c adaptive takes
 * effect only for fusion-mode SIM and REC, and SIMV and TOP reject it; the
 * same holds for @c events_norm and @c fusion.
 */
struct SearchOptions {
  std::string filter;                ///< Metadata filter expression, e.g. "category:books"
  std::optional<float> min_score;    ///< Minimum score threshold (min_score=)
  std::optional<bool> adaptive;      ///< Adaptive fusion toggle (SIM/REC fusion only)
  std::vector<std::string> exclude;  ///< Item IDs to exclude from results
  std::string diversify;             ///< Field cap in "<field>:<n>" form
  bool explain = false;              ///< Request raw score explanation lines
  std::string events_norm;           ///< Event score normalization: "none" or "popularity" (SIM/REC)
  std::string fusion;                ///< Fusion method (fusion_method=): "linear" or "rrf" (SIM/REC)
};

/**
 * @brief Optional parameters for a REC context search.
 */
struct RecOptions {
  SearchOptions search;              ///< Search filters and result controls
  std::optional<uint32_t> seeds;     ///< Maximum number of context seeds (max_seeds=)
  std::optional<bool> exclude_seen;  ///< Exclude items already seen in the context
  std::string explore;               ///< Exploration slots in "<ratio>:<max_popularity>" form
};

/**
 * @brief Outcome of a DUMP SAVE request
 *
 * The server answers DUMP SAVE differently depending on @c snapshot.mode, and
 * the two answers carry different durability guarantees:
 *
 * - lock mode replies @c "OK DUMP_SAVED <path>": the snapshot is written and
 *   the file at @c filepath is complete and loadable when Save() returns.
 * - fork mode (the default) replies @c "OK DUMP_SAVE_STARTED <path>": a child
 *   process has been started and @c filepath does not exist yet, or still
 *   holds the previous snapshot. It only becomes loadable once the writer
 *   finishes; poll DumpStatus() before reading or copying it.
 */
struct SaveResult {
  std::string filepath;   ///< Snapshot path reported by the server
  bool completed{false};  ///< true if the snapshot is already complete and loadable
};

/**
 * @brief Server information
 *
 * Field names mirror the keys emitted by the server's INFO command
 * (see src/server/handlers/info_handler.cpp).
 */
struct ServerInfo {
  std::string version;
  uint64_t uptime_seconds = 0;
  uint64_t total_commands_processed = 0;  ///< INFO key: total_commands_processed
  uint64_t failed_commands = 0;           ///< INFO key: failed_commands
  uint64_t total_connections = 0;         ///< INFO key: total_connections_received
  uint64_t active_connections = 0;        ///< INFO key: active_connections
  uint64_t event_count = 0;               ///< Total events stored (INFO key: event_count)
  uint64_t vector_count = 0;              ///< Total vectors stored (INFO key: vector_count)
  uint64_t id_count = 0;                  ///< Distinct co-occurrence IDs (INFO key: id_count)
  uint64_t ctx_count = 0;                 ///< Distinct event contexts (INFO key: ctx_count)
  uint64_t deleted_items = 0;             ///< IDs on the deleted list (INFO key: deleted_items)
  uint64_t deleted_item_events_dropped =
      0;  ///< Events dropped for deleted items (INFO key: deleted_item_events_dropped)
};

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) - Default nvecd client
// settings
inline constexpr std::string_view kDefaultHost = "127.0.0.1";  ///< Default server address
inline constexpr uint16_t kDefaultPort = 11017;                ///< Default port for nvecd protocol

/// Search mode labels as the server spells them.
inline constexpr std::string_view kModeFusion = "fusion";
inline constexpr std::string_view kModeVectors = "vectors";
inline constexpr std::string_view kModePopularity = "popularity";

/**
 * @brief Client configuration
 */
struct ClientConfig {
  std::string host{kDefaultHost};     ///< Server hostname or IPv4 address
  uint16_t port = kDefaultPort;       ///< Server port
  uint32_t timeout_ms = 5000;         ///< Default timeout in milliseconds
  uint32_t recv_buffer_size = 65536;  ///< Default buffer size (64KB)
  std::string unix_socket_path;       ///< Unix socket path (empty = use TCP)
  /**
   * How long a command refused with the `READONLY` class (replica, role change,
   * lock-mode snapshot) keeps being retried, in milliseconds; 0 = return the
   * refusal at once.
   *
   * On such a refusal the client closes the connection, waits (50 ms doubling
   * up to 500 ms), reconnects, repeats the last successful Auth() and DEBUG ON
   * if it was on, and resends the command. A refusal precedes any apply, so
   * the resend cannot apply a write twice. Past the deadline the command fails
   * with kClientReadOnly, whose message ends with the time spent retrying, and
   * the client is left disconnected. Every other class (`LOADING`,
   * `PERSISTENCE`, ...) and a transport failure after the resend are returned
   * as they are.
   */
  uint32_t readonly_retry_ms = 0;
};
// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

/**
 * @brief nvecd client
 *
 * Each instance maintains a single connection to the server.
 *
 * Concurrency: concurrent calls on one instance are safe. Every command is a
 * request/response round trip and the instance serializes them internally, so
 * sharing one connected instance between threads is supported and does not
 * require one connection per thread. Concurrent calls do not run in parallel:
 * a slow command delays the others queued behind it.
 *
 * Moved-from state: a moved-from instance stays valid and destructible.
 * IsConnected() reports false on it, Disconnect() is a no-op, and every
 * command returns ErrorCode::kClientNotConnected instead of dereferencing the
 * implementation it gave away.
 *
 * Example usage:
 * @code
 *   ClientConfig config;
 *   config.host = "localhost";
 *   config.port = 11017;
 *
 *   NvecdClient client(config);
 *   auto conn_result = client.Connect();
 *   if (!conn_result) {
 *     std::cerr << "Connection failed: " << conn_result.error().message() << std::endl;
 *     return;
 *   }
 *
 *   // Register event
 *   client.Event("ctx123", "ADD", "vec456", 95);
 *
 *   // Register vector
 *   std::vector<float> vec = {0.1f, 0.2f, 0.3f};
 *   client.Vecset("vec456", vec);
 *
 *   // Search by ID
 *   auto result = client.Sim("vec456", 10, "fusion");
 *   if (!result) {
 *     std::cerr << "Search failed: " << result.error().message() << std::endl;
 *   } else {
 *     auto& resp = *result;
 *     for (const auto& item : resp.results) {
 *       std::cout << item.id << " " << item.score << "\n";
 *     }
 *   }
 * @endcode
 */
class NvecdClient {
 public:
  /**
   * @brief Construct client with configuration
   * @param config Client configuration
   */
  explicit NvecdClient(ClientConfig config);

  /**
   * @brief Destructor - automatically disconnects
   */
  ~NvecdClient();

  // Non-copyable
  NvecdClient(const NvecdClient&) = delete;
  NvecdClient& operator=(const NvecdClient&) = delete;

  // Movable
  NvecdClient(NvecdClient&&) noexcept;
  NvecdClient& operator=(NvecdClient&&) noexcept;

  /**
   * @brief Connect to nvecd server
   * @return Expected<void, Error> - success or error
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Connect();

  /**
   * @brief Disconnect from server
   */
  void Disconnect();

  /**
   * @brief Check if connected to server
   * @return true if connected
   */
  [[nodiscard]] bool IsConnected() const;

  /**
   * @brief Change ClientConfig::readonly_retry_ms; takes effect from the next command
   */
  void SetReadOnlyRetryMs(uint32_t ms);

  //
  // nvecd-specific commands
  //

  /**
   * @brief Register event (EVENT command)
   *
   * @param ctx Context ID
   * @param type Event type ("ADD", "SET", or "DEL")
   * @param id Document/vector ID
   * @param score Event score (0-100) - ignored for DEL type
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Event(const std::string& ctx, const std::string& type,
                                                          const std::string& id, int score = 0) const;

  /**
   * @brief Register vector (VECSET command)
   *
   * @param id Vector ID
   * @param vector Vector data (dimension must match server config)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Vecset(const std::string& id,
                                                           const std::vector<float>& vector) const;

  /**
   * @brief Delete a vector (VECDEL command)
   *
   * @param id Vector ID
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Vecdel(const std::string& id) const;

  /**
   * @brief Permanently delete an item and its associated server state (ITEMDEL command).
   *
   * The server refuses later VECSET/METASET writes to the id and drops its events.
   *
   * @param id Item ID
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Itemdel(const std::string& id) const;

  /**
   * @brief Delete a context and retract its contribution (CTXDEL command).
   *
   * The server removes the context's per-item state and subtracts what it added to
   * co-occurrence and popularity. Idempotent: an unknown context also succeeds.
   *
   * @param ctx Context ID
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Ctxdel(const std::string& ctx) const;

  /**
   * @brief Read a context's item states (CTXGET command).
   *
   * @param ctx Context ID
   * @return States, oldest change first; empty for an unknown context
   */
  nvecd::utils::Expected<std::vector<ContextState>, nvecd::utils::Error> Ctxget(const std::string& ctx) const;

  /**
   * @brief Replace an item's metadata map (METASET command)
   *
   * Sends @c "METASET <id> <key:value[,key:value...]>". The item needs no
   * vector. Stored metadata enables filtered searches.
   *
   * @param id Item ID
   * @param metadata Metadata expression, e.g. "category:books,active:true"
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Metaset(const std::string& id, const std::string& metadata) const;

  /**
   * @brief Similarity search by ID (SIM command)
   *
   * @param id Document/vector ID
   * @param top_k Number of results to return (default: 10)
   * @param mode Search mode: "events", "vectors", or "fusion" (default: "fusion")
   * @param options Optional filter/min_score/adaptive parameters
   * @return Expected<SimResponse, Error>
   */
  nvecd::utils::Expected<SimResponse, nvecd::utils::Error> Sim(
      const std::string& id,
      uint32_t top_k = 10,  // NOLINT(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
                            // - Default result limit
      const std::string& mode = std::string(kModeFusion), const SearchOptions& options = {}) const;

  /**
   * @brief Similarity search by vector (SIMV command)
   *
   * @param vector Query vector
   * @param top_k Number of results to return (default: 10)
   * @param mode Search mode: "vectors" only (default: "vectors")
   * @param options Optional search parameters (the server rejects adaptive for SIMV)
   * @return Expected<SimResponse, Error>
   */
  nvecd::utils::Expected<SimResponse, nvecd::utils::Error> Simv(
      const std::vector<float>& vector,
      uint32_t top_k = 10,  // NOLINT(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
                            // - Default result limit
      const std::string& mode = std::string(kModeVectors), const SearchOptions& options = {}) const;

  /**
   * @brief Recommend items from a context's event history (REC command).
   *
   * @param ctx Context ID
   * @param top_k Number of results to return (default: 10)
   * @param mode Search mode: "events", "vectors", or "fusion"
   * @param options Optional seed and search parameters
   * @return Expected<SimResponse, Error>
   */
  nvecd::utils::Expected<SimResponse, nvecd::utils::Error> Rec(
      const std::string& ctx,
      uint32_t top_k = 10,  // NOLINT(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
                            // - Default result limit
      const std::string& mode = std::string(kModeFusion), const RecOptions& options = {}) const;

  /**
   * @brief Search items by popularity (TOP command).
   *
   * @param top_k Number of results to return (default: 10)
   * @param options Optional search parameters
   * @return Expected<SimResponse, Error>
   */
  nvecd::utils::Expected<SimResponse, nvecd::utils::Error> Top(
      uint32_t top_k = 10,  // NOLINT(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
                            // - Default result limit
      const SearchOptions& options = {}) const;

  //
  // MygramDB-compatible commands
  //

  /**
   * @brief Authenticate the connection (AUTH command)
   *
   * Required when the server is configured with @c security.requirepass. Must be
   * called after Connect() and before issuing write/admin commands. Read
   * commands work without authentication. The client keeps the password of
   * the last successful call so a read-only retry can authenticate its new
   * connection; Connect() and Disconnect() forget it.
   *
   * @param password Server password
   * @return Expected<void, Error> - success, or an error on invalid password
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> Auth(const std::string& password) const;

  /**
   * @brief Get server information (INFO command)
   * @return Expected<ServerInfo, Error>
   */
  nvecd::utils::Expected<ServerInfo, nvecd::utils::Error> Info() const;

  /**
   * @brief Get server configuration (CONFIG SHOW command)
   * @return Expected<std::string, Error>
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> GetConfig() const;

  /**
   * @brief Save snapshot to disk (DUMP SAVE command)
   *
   * Under the default @c snapshot.mode: "fork" the server writes the snapshot
   * in a child process and answers as soon as that child exists, so a
   * successful return does not mean the file is readable. Inspect
   * SaveResult::completed and poll DumpStatus() until the writer finishes
   * before loading, copying or uploading the file.
   *
   * @param filepath Optional filepath (empty for default)
   * @return Expected<SaveResult, Error> - snapshot path with its completion
   *         state, or error
   */
  nvecd::utils::Expected<SaveResult, nvecd::utils::Error> Save(const std::string& filepath = "") const;

  /**
   * @brief Load snapshot from disk (DUMP LOAD command)
   * @param filepath Snapshot filepath
   * @return Expected<std::string, Error> - loaded filepath or error
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> Load(const std::string& filepath) const;

  /**
   * @brief Verify snapshot integrity (DUMP VERIFY command)
   * @param filepath Snapshot filepath
   * @return Expected<std::string, Error> - verification result or error
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> Verify(const std::string& filepath) const;

  /**
   * @brief Get snapshot metadata (DUMP INFO command)
   * @param filepath Snapshot filepath
   * @return Expected<std::string, Error> - snapshot metadata or error
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> DumpInfo(const std::string& filepath) const;

  /**
   * @brief Query background snapshot status (DUMP STATUS command)
   * @return Expected<std::string, Error> - raw status block or error
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> DumpStatus() const;

  /**
   * @brief Get cache statistics (CACHE STATS command)
   * @return Expected<std::string, Error> - raw stats block or error
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> CacheStats() const;

  /**
   * @brief Clear all cache entries (CACHE CLEAR command)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> CacheClear() const;

  /**
   * @brief Enable the query result cache (CACHE ENABLE command)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> CacheEnable() const;

  /**
   * @brief Disable the query result cache (CACHE DISABLE command)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> CacheDisable() const;

  /**
   * @brief Enable debug mode for this connection (DEBUG ON command)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> EnableDebug() const;

  /**
   * @brief Disable debug mode for this connection (DEBUG OFF command)
   * @return Expected<void, Error>
   */
  nvecd::utils::Expected<void, nvecd::utils::Error> DisableDebug() const;

  /**
   * @brief Send raw command to server
   *
   * This is a low-level interface for sending custom commands.
   * Most users should use the higher-level methods instead.
   *
   * @param command Command string (without \r\n terminator)
   * @return Expected<std::string, Error>
   */
  nvecd::utils::Expected<std::string, nvecd::utils::Error> SendCommand(const std::string& command) const;

 private:
  class Impl;  // Forward declaration for PIMPL
  // Null only after this object has been moved from. Every public method has
  // to tolerate that state; see the moved-from contract above.
  mutable std::unique_ptr<Impl> impl_;
};

}  // namespace nvecd::client
