/**
 * @file nvecdclient_c.h
 * @brief C API wrapper for nvecd client library
 *
 * Adapted for: nvecd-specific commands (EVENT, VECSET, SIM, SIMV)
 *
 * This header provides a C-compatible interface for the nvecd client library,
 * suitable for use with FFI bindings (node-gyp, ctypes, cffi, etc.).
 *
 * All functions return 0 on success and a negative value on error, except
 * nvecdclient_save(), which also reports an asynchronous save with a positive
 * value. Use nvecdclient_get_last_error() to retrieve error messages.
 *
 * Concurrency: a handle may be used from several threads at once. Commands on
 * one handle are serialized internally (they do not run in parallel), and the
 * handle's error slot is synchronized, so no call can observe a torn or freed
 * error message. Sharing one handle avoids paying for one server connection
 * per thread. Handle creation and destruction are not synchronized: no call
 * may be in flight when nvecdclient_destroy() runs.
 *
 * Note: This is a C API header, so typedef is used instead of using declarations
 * for C compatibility. The modernize-use-using check is disabled for this file.
 */

#pragma once

// NOLINTBEGIN(modernize-use-using) - C API requires typedef for C compatibility

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/**
 * @brief Opaque handle to nvecd client
 */
typedef struct NvecdClient_C NvecdClient_C;

/**
 * @brief Client configuration
 */
typedef struct {
  const char* host;           ///< Server hostname or IPv4 address (default: "127.0.0.1")
  uint16_t port;              ///< Server port (default: 11017)
  uint32_t timeout_ms;        ///< Send and receive timeout in milliseconds (default: 5000)
  uint32_t recv_buffer_size;  ///< Receive buffer size (default: 65536)
} NvecdClientConfig_C;

/**
 * @brief Similarity search result item
 */
typedef struct {
  char* id;     ///< Document/vector ID
  float score;  ///< Similarity score
} NvecdSimResultItem_C;

/**
 * @brief Similarity search response
 */
typedef struct {
  NvecdSimResultItem_C* results;   ///< Array of result items
  size_t count;                    ///< Number of results
  char* mode;                      ///< Search mode used (events/vectors/fusion/popularity)
  char** explain;                  ///< Raw explanation lines, one per result, or NULL when absent
  NvecdSimResultItem_C* explored;  ///< REC exploration rows, or NULL when absent
  size_t explored_count;           ///< Number of exploration rows
} NvecdSimResponse_C;

/**
 * @brief One item state of a context
 */
typedef struct {
  char* id;            ///< Item ID
  int score;           ///< State score, 0-100
  uint64_t timestamp;  ///< Time of the last change, seconds
} NvecdContextState_C;

/**
 * @brief States of one context, oldest change first
 */
typedef struct {
  NvecdContextState_C* states;  ///< Array of states, NULL when count is 0
  size_t count;                 ///< Number of states
} NvecdContextStates_C;

/**
 * @brief Server information
 *
 * Field names mirror the keys emitted by the server's INFO command.
 */
typedef struct {
  char* version;                        ///< Caller frees via nvecdclient_free_server_info
  uint64_t uptime_seconds;              ///< INFO key: uptime_seconds
  uint64_t total_commands_processed;    ///< INFO key: total_commands_processed
  uint64_t failed_commands;             ///< INFO key: failed_commands
  uint64_t total_connections_received;  ///< INFO key: total_connections_received
  uint64_t active_connections;          ///< INFO key: active_connections
  /// Events that changed a context's state since start, deduplicated and no-op events excluded (INFO key: total_events)
  uint64_t total_events;
  uint64_t vectors;                      ///< INFO key: vectors
  uint64_t tracked_ids;                  ///< INFO key: tracked_ids
  uint64_t contexts;                     ///< INFO key: contexts
  uint64_t deleted_items;                ///< INFO key: deleted_items
  uint64_t deleted_item_events_dropped;  ///< INFO key: deleted_item_events_dropped
} NvecdServerInfo_C;

/**
 * @brief Optional SIM/SIMV/REC/TOP search parameters.
 *
 * Pass NULL to use server defaults. When non-NULL:
 * - @c filter: NULL or empty string means no metadata filter.
 * - @c has_min_score: set non-zero to apply @c min_score.
 * - @c has_adaptive: set non-zero to send @c adaptive (effective for SIM and
 *   REC fusion; SIMV and TOP reject it).
 * - @c exclude: NULL or empty string means no exclusion; otherwise a
 *   pipe-delimited list of item IDs.
 * - @c diversify: NULL or empty means no diversification.
 * - @c explain: non-zero requests explanation lines where supported.
 * - @c events_norm, @c fusion: NULL or empty means the server default (SIM
 *   and REC; SIMV and TOP reject them).
 */
typedef struct {
  const char* filter;       ///< Metadata filter expression (NULL/"" = none)
  float min_score;          ///< Minimum score threshold (used when has_min_score != 0)
  int has_min_score;        ///< Non-zero to apply min_score
  int adaptive;             ///< Non-zero = adaptive on, zero = off (used when has_adaptive != 0)
  int has_adaptive;         ///< Non-zero to apply adaptive
  const char* exclude;      ///< Pipe-delimited item IDs (NULL/"" = none)
  const char* diversify;    ///< Diversification field and per-value limit (NULL/"" = none)
  int explain;              ///< Non-zero requests explanation lines when supported
  const char* events_norm;  ///< Event score normalization, "none" or "popularity" (NULL/"" = default)
  const char* fusion;       ///< Fusion method, "linear" or "rrf" (NULL/"" = default)
} NvecdSearchOptions_C;

/**
 * @brief Optional REC parameters
 *
 * @c search supplies search and ranking options. The @c has_seeds and
 * @c has_exclude_seen flags control whether their paired fields are sent;
 * @c explore is sent when non-NULL and non-empty.
 */
typedef struct {
  NvecdSearchOptions_C search;  ///< Search filters and ranking options
  uint32_t seeds;               ///< Maximum seed count (used when has_seeds != 0)
  int has_seeds;                ///< Non-zero to apply seeds
  int exclude_seen;             ///< Non-zero excludes context items, used when has_exclude_seen != 0
  int has_exclude_seen;         ///< Non-zero to apply exclude_seen
  const char* explore;          ///< Exploration slots as "<ratio>:<max_popularity>" (NULL/"" = none)
} NvecdRecOptions_C;

/**
 * @brief Create a new nvecd client
 *
 * @param config Client configuration
 * @return Client handle, or NULL on error
 */
NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);

/**
 * @brief Destroy a nvecd client and free resources
 *
 * @param client Client handle
 */
void nvecdclient_destroy(NvecdClient_C* client);

/**
 * @brief Connect to nvecd server
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_connect(NvecdClient_C* client);

/**
 * @brief Disconnect from server
 *
 * @param client Client handle
 */
void nvecdclient_disconnect(NvecdClient_C* client);

/**
 * @brief Check if connected to server
 *
 * @param client Client handle
 * @return 1 if connected, 0 otherwise
 */
int nvecdclient_is_connected(const NvecdClient_C* client);

/**
 * @brief Set how long writes refused by a role change are retried
 *
 * Same as ClientConfig::readonly_retry_ms in the C++ client (0 = no retry,
 * the default). Takes effect from the next command.
 *
 * @param client Client handle
 * @param ms Retry deadline in milliseconds
 * @return 0 on success, -1 on error
 */
int nvecdclient_set_readonly_retry_ms(NvecdClient_C* client, uint32_t ms);

//
// nvecd-specific commands
//

/**
 * @brief Register event (EVENT command)
 *
 * @param client Client handle
 * @param ctx Context ID
 * @param type Event type ("ADD", "SET", or "DEL")
 * @param id Document/vector ID
 * @param score Event score (0-100) - ignored for DEL type
 * @return 0 on success, -1 on error
 */
int nvecdclient_event(NvecdClient_C* client, const char* ctx, const char* type, const char* id, int score);

/**
 * @brief Register vector (VECSET command)
 *
 * @param client Client handle
 * @param id Vector ID
 * @param vector Vector data array
 * @param dimension Vector dimension
 * @return 0 on success, -1 on error
 */
int nvecdclient_vecset(NvecdClient_C* client, const char* id, const float* vector, size_t dimension);

/**
 * @brief Delete a vector (VECDEL command)
 *
 * @param client Client handle
 * @param id Vector ID
 * @return 0 on success, -1 on error
 */
int nvecdclient_vecdel(NvecdClient_C* client, const char* id);

/**
 * @brief Permanently delete an item and its associated state (ITEMDEL command)
 *
 * @param client Client handle
 * @param id Item ID
 * @return 0 on success, -1 on error
 */
int nvecdclient_itemdel(NvecdClient_C* client, const char* id);

/**
 * @brief Delete a context and retract its contribution (CTXDEL command)
 *
 * Succeeds whether or not the server knew the context.
 *
 * @param client Client handle
 * @param ctx Context ID
 * @return 0 on success, -1 on error
 */
int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);

/**
 * @brief Read a context's item states (CTXGET command)
 *
 * An unknown context yields a result with count 0.
 *
 * @param client Client handle
 * @param ctx Context ID
 * @param result Output states (caller must free with nvecdclient_free_context_states)
 * @return 0 on success, -1 on error
 */
int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);

/**
 * @brief Replace an item's metadata map (METASET command)
 *
 * The item needs no vector. Stored metadata enables filtered searches.
 *
 * @param client Client handle
 * @param id Item ID
 * @param metadata Metadata expression, e.g. "category:books,active:true"
 * @return 0 on success, -1 on error
 */
int nvecdclient_metaset(NvecdClient_C* client, const char* id, const char* metadata);

/**
 * @brief Similarity search by ID (SIM command)
 *
 * @param client Client handle
 * @param id Document/vector ID
 * @param top_k Number of results to return
 * @param mode Search mode ("events", "vectors", or "fusion"; NULL for default "fusion")
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k, const char* mode,
                    NvecdSimResponse_C** result);

/**
 * @brief Similarity search by ID with filter/min_score/adaptive options (SIM command)
 *
 * @param client Client handle
 * @param id Document/vector ID
 * @param top_k Number of results to return
 * @param mode Search mode ("events", "vectors", or "fusion"; NULL for default "fusion")
 * @param options Optional search parameters (NULL for none)
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_sim_ex(NvecdClient_C* client, const char* id, uint32_t top_k, const char* mode,
                       const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);

/**
 * @brief Similarity search by vector (SIMV command)
 *
 * @param client Client handle
 * @param vector Query vector array
 * @param dimension Vector dimension
 * @param top_k Number of results to return
 * @param mode Search mode ("vectors" only; NULL for default "vectors")
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                     NvecdSimResponse_C** result);

/**
 * @brief Similarity search by vector with filter/min_score options (SIMV command)
 *
 * @param client Client handle
 * @param vector Query vector array
 * @param dimension Vector dimension
 * @param top_k Number of results to return
 * @param mode Search mode ("vectors" only; NULL for default "vectors")
 * @param options Optional search parameters (NULL for none; the server rejects adaptive)
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_simv_ex(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                        const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);

/**
 * @brief Recommend items for a context (REC command)
 *
 * @param client Client handle
 * @param ctx Context ID
 * @param top_k Number of results to return
 * @param mode Search mode ("events", "vectors", or "fusion"; NULL for default "fusion")
 * @param options Optional recommendation and search parameters (NULL for defaults)
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, const char* mode,
                    const NvecdRecOptions_C* options, NvecdSimResponse_C** result);

/**
 * @brief List popular items (TOP command)
 *
 * @param client Client handle
 * @param top_k Number of results to return
 * @param options Optional search parameters (NULL for none)
 * @param result Output search results (caller must free with nvecdclient_free_sim_response)
 * @return 0 on success, -1 on error
 */
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k, const NvecdSearchOptions_C* options,
                    NvecdSimResponse_C** result);

//
// MygramDB-compatible commands
//

/**
 * @brief Authenticate the connection (AUTH command)
 *
 * Required when the server has security.requirepass set. Call after connect and
 * before write/admin commands.
 *
 * @param client Client handle
 * @param password Server password
 * @return 0 on success, -1 on error
 */
int nvecdclient_auth(NvecdClient_C* client, const char* password);

/**
 * @brief Get server information (INFO command)
 *
 * @param client Client handle
 * @param info Output server info (caller must free with nvecdclient_free_server_info)
 * @return 0 on success, -1 on error
 */
int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);

/**
 * @brief Get server configuration (CONFIG SHOW command)
 *
 * @param client Client handle
 * @param config_str Output configuration string (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_get_config(NvecdClient_C* client, char** config_str);

/**
 * @brief Save snapshot to disk (DUMP SAVE command)
 *
 * Under the default snapshot mode "fork" the server writes the snapshot in a
 * child process and answers as soon as that child exists, so the file named by
 * @p saved_path is not readable yet: it may be missing, or still hold the
 * previous snapshot. Poll nvecdclient_dump_status() until the writer finishes
 * before loading, copying or uploading it.
 *
 * @param client Client handle
 * @param filepath Optional filepath (NULL for default)
 * @param saved_path Output snapshot filepath (caller must free with nvecdclient_free_string).
 *                   Written for both success codes.
 * @return 0 when the snapshot is complete and loadable, 1 when a background
 *         writer was started and the file is not ready yet, -1 on error
 */
int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path);

/**
 * @brief Load snapshot from disk (DUMP LOAD command)
 *
 * @param client Client handle
 * @param filepath Snapshot filepath
 * @param loaded_path Output loaded filepath (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);

/**
 * @brief Verify snapshot integrity (DUMP VERIFY command)
 *
 * @param client Client handle
 * @param filepath Snapshot filepath
 * @param result_str Output verification result (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_verify(NvecdClient_C* client, const char* filepath, char** result_str);

/**
 * @brief Get snapshot metadata (DUMP INFO command)
 *
 * @param client Client handle
 * @param filepath Snapshot filepath
 * @param info_str Output snapshot metadata (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);

/**
 * @brief Query background snapshot status (DUMP STATUS command)
 *
 * @param client Client handle
 * @param status_str Output status block (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);

/**
 * @brief Get cache statistics (CACHE STATS command)
 *
 * @param client Client handle
 * @param stats_str Output stats block (caller must free with nvecdclient_free_string)
 * @return 0 on success, -1 on error
 */
int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);

/**
 * @brief Clear all cache entries (CACHE CLEAR command)
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_cache_clear(NvecdClient_C* client);

/**
 * @brief Enable the query result cache (CACHE ENABLE command)
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_cache_enable(NvecdClient_C* client);

/**
 * @brief Disable the query result cache (CACHE DISABLE command)
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_cache_disable(NvecdClient_C* client);

/**
 * @brief Enable debug mode (DEBUG ON command)
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_debug_on(NvecdClient_C* client);

/**
 * @brief Disable debug mode (DEBUG OFF command)
 *
 * @param client Client handle
 * @return 0 on success, -1 on error
 */
int nvecdclient_debug_off(NvecdClient_C* client);

/**
 * @brief Get last error message
 *
 * The returned buffer belongs to the calling thread and stays valid until that
 * thread calls this function again; copy it if it has to outlive that. Other
 * threads using the same handle never invalidate it.
 *
 * @param client Client handle
 * @return Error message string (do not free)
 */
const char* nvecdclient_get_last_error(const NvecdClient_C* client);

/**
 * @brief Free similarity search response
 *
 * @param result Search response to free
 */
void nvecdclient_free_sim_response(NvecdSimResponse_C* result);

/**
 * @brief Free context states
 *
 * @param result States to free
 */
void nvecdclient_free_context_states(NvecdContextStates_C* result);

/**
 * @brief Free server info
 *
 * @param info Server info to free
 */
void nvecdclient_free_server_info(NvecdServerInfo_C* info);

/**
 * @brief Free string
 *
 * @param str String to free
 */
void nvecdclient_free_string(char* str);

#ifdef __cplusplus
}
#endif

// NOLINTEND(modernize-use-using)
