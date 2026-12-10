/**
 * @file nvecdclient_c.h
 * @brief C API for the nvecd client library
 *
 * A C-compatible interface over the C++ client, suitable for FFI bindings
 * (node-gyp, ctypes, cffi, etc.).
 *
 * Every function that sends a command returns 0 on success and -1 on failure;
 * nvecdclient_get_last_error_code() then gives an NVECDCLIENT_ERR_* code and
 * nvecdclient_get_last_error() its message. Both describe the calling thread's
 * last call on that handle, and the code is NVECDCLIENT_OK after a success.
 *
 * Versioned structs: every struct passed by pointer starts with
 * @c struct_size, which its *_init function sets. Fields are only ever
 * appended. The library reads a caller's struct only up to its struct_size and
 * gives the fields beyond it their defaults; a struct_size of 0, or smaller
 * than the first published layout, is refused with
 * NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT. Element structs of arrays
 * (result rows, metadata pairs) carry no struct_size: their layout is fixed.
 *
 * Concurrency: a handle may be used from several threads at once. Commands on
 * one handle are serialized internally (they do not run in parallel). Handle
 * creation and destruction are not synchronized: no call may be in flight when
 * nvecdclient_destroy() runs.
 *
 * Note: This is a C API header, so typedef is used instead of using declarations
 * for C compatibility. The modernize-use-using check is disabled for this file.
 */

#pragma once

// NOLINTBEGIN(modernize-use-using,cppcoreguidelines-macro-usage) - C API: typedef and #define constants

#include "client/export.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/*
 * Error codes: the same numbers as nvecd::client::ErrorCode.
 */
#define NVECDCLIENT_OK 0
#define NVECDCLIENT_ERR_NOT_CONNECTED 7000
#define NVECDCLIENT_ERR_CONNECTION_FAILED 7001
#define NVECDCLIENT_ERR_SEND_FAILED 7002
#define NVECDCLIENT_ERR_RECEIVE_FAILED 7003
#define NVECDCLIENT_ERR_TIMEOUT 7005
#define NVECDCLIENT_ERR_ALREADY_CONNECTED 7006
#define NVECDCLIENT_ERR_CONNECTION_CLOSED 7008
#define NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT 7009
#define NVECDCLIENT_ERR_PROTOCOL_ERROR 7011
#define NVECDCLIENT_ERR_ARG 7100
#define NVECDCLIENT_ERR_SYNTAX 7101
#define NVECDCLIENT_ERR_NOT_FOUND 7102
#define NVECDCLIENT_ERR_GONE 7103
#define NVECDCLIENT_ERR_NO_AUTH 7104
#define NVECDCLIENT_ERR_WRONG_PASS 7105
#define NVECDCLIENT_ERR_NO_PERM 7106
#define NVECDCLIENT_ERR_CONFLICT 7107
#define NVECDCLIENT_ERR_SNAPSHOT_BUSY 7108
#define NVECDCLIENT_ERR_CORRUPT 7109
#define NVECDCLIENT_ERR_TOO_LARGE 7110
#define NVECDCLIENT_ERR_RATE_LIMIT 7111
#define NVECDCLIENT_ERR_LOADING 7112
#define NVECDCLIENT_ERR_READ_ONLY 7113
#define NVECDCLIENT_ERR_PERSISTENCE 7114
#define NVECDCLIENT_ERR_NO_MEMORY 7115
#define NVECDCLIENT_ERR_SERVER_BUSY 7116
#define NVECDCLIENT_ERR_SHUTDOWN 7117
#define NVECDCLIENT_ERR_INTERNAL 7118
#define NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR 7199

/**
 * @brief Opaque handle to nvecd client
 */
typedef struct NvecdClient_C NvecdClient_C;

/// Ranking source of a SIM or REC search (mode=).
typedef enum NvecdSearchMode_C {
  NVECDCLIENT_MODE_EVENTS = 0,
  NVECDCLIENT_MODE_VECTORS = 1,
  NVECDCLIENT_MODE_FUSION = 2,
} NvecdSearchMode_C;

/// EVENT type.
typedef enum NvecdEventType_C {
  NVECDCLIENT_EVENT_ADD = 0,
  NVECDCLIENT_EVENT_SET = 1,
  NVECDCLIENT_EVENT_DEL = 2,
} NvecdEventType_C;

/// fusion_method= value.
typedef enum NvecdFusionMethod_C {
  NVECDCLIENT_FUSION_LINEAR = 0,
  NVECDCLIENT_FUSION_RRF = 1,
} NvecdFusionMethod_C;

/// events_norm= value.
typedef enum NvecdEventsNorm_C {
  NVECDCLIENT_EVENTS_NORM_NONE = 0,
  NVECDCLIENT_EVENTS_NORM_POPULARITY = 1,
} NvecdEventsNorm_C;

/// DUMP STATUS status: value.
typedef enum NvecdDumpState_C {
  NVECDCLIENT_DUMP_IDLE = 0,
  NVECDCLIENT_DUMP_IN_PROGRESS = 1,
  NVECDCLIENT_DUMP_COMPLETED = 2,
  NVECDCLIENT_DUMP_FAILED = 3,
} NvecdDumpState_C;

/// INFO role: value.
typedef enum NvecdReplicationRole_C {
  NVECDCLIENT_ROLE_PRIMARY = 0,
  NVECDCLIENT_ROLE_REPLICA = 1,
} NvecdReplicationRole_C;

/// INFO replication_handover_state: value.
typedef enum NvecdHandoverState_C {
  NVECDCLIENT_HANDOVER_NONE = 0,
  NVECDCLIENT_HANDOVER_IN_PROGRESS = 1,
  NVECDCLIENT_HANDOVER_UNRESOLVED = 2,
} NvecdHandoverState_C;

/// INFO memory_health: value.
typedef enum NvecdMemoryHealth_C {
  NVECDCLIENT_MEMORY_HEALTHY = 0,
  NVECDCLIENT_MEMORY_WARNING = 1,
  NVECDCLIENT_MEMORY_CRITICAL = 2,
  NVECDCLIENT_MEMORY_UNKNOWN = 3,
} NvecdMemoryHealth_C;

/**
 * @brief Client configuration; initialize with nvecdclient_config_init()
 */
typedef struct NvecdClientConfig_C {
  size_t struct_size;  ///< Set by nvecdclient_config_init()
  const char* host;    ///< Server hostname or IPv4 address (default "127.0.0.1")
  uint16_t port;       ///< Server port (default 11017)
  /// Send and receive deadline of each command in milliseconds; 0 = default (5000). DUMP SAVE, DUMP LOAD, DUMP VERIFY
  /// and every REPLICATION subcommand except STATUS wait for their reply for one hour, or for timeout_ms when it is
  /// longer.
  uint32_t timeout_ms;
  uint32_t recv_buffer_bytes;    ///< Receive buffer size in bytes; 0 = default (65536)
  const char* unix_socket_path;  ///< Unix socket path; NULL or "" = use TCP
  uint32_t readonly_retry_ms;    ///< How long READONLY refusals are retried; 0 = not retried
} NvecdClientConfig_C;

/// One result row.
typedef struct NvecdSearchResultItem_C {
  char* id;     ///< Item ID
  float score;  ///< Score as the server rounded it
} NvecdSearchResultItem_C;

/// Score breakdown of one result row; a component is valid only when its has_* is non-zero.
typedef struct NvecdExplain_C {
  char* id;                         ///< Item ID of the row
  float event_score;                ///< event_score
  int has_event_score;              ///< Non-zero when event_score is present
  float event_score_normalized;     ///< event_score_normalized
  int has_event_score_normalized;   ///< Non-zero when event_score_normalized is present
  float vector_score;               ///< vector_score
  int has_vector_score;             ///< Non-zero when vector_score is present
  float vector_score_normalized;    ///< vector_score_normalized
  int has_vector_score_normalized;  ///< Non-zero when vector_score_normalized is present
  float event_weight;               ///< event_weight
  float vector_weight;              ///< vector_weight
  char** seeds;                     ///< REC seeds, NULL when seed_count is 0
  size_t seed_count;                ///< Number of seeds
} NvecdExplain_C;

/**
 * @brief Reply to SIM, SIMV, REC and TOP; free with nvecdclient_free_search_response()
 */
typedef struct NvecdSearchResponse_C {
  size_t struct_size;                 ///< Size of this struct as the library built it
  NvecdSearchResultItem_C* results;   ///< Rows, best first; NULL when count is 0
  size_t count;                       ///< Number of rows
  NvecdExplain_C* explain;            ///< One per row when explain was requested, else NULL
  size_t explain_count;               ///< Number of explain rows
  NvecdSearchResultItem_C* explored;  ///< REC exploration rows, else NULL
  size_t explored_count;              ///< Number of exploration rows
  int has_debug;                      ///< Non-zero when the debug_* fields are set (debug mode on)
  char* debug_mode;                   ///< DEBUG mode:, NULL without debug
  uint64_t debug_query_time_us;       ///< DEBUG query_time_us:
  uint64_t debug_candidates;          ///< DEBUG candidates:
  uint64_t debug_results;             ///< DEBUG results:
} NvecdSearchResponse_C;

/// One item state of a context (CTXGET row).
typedef struct NvecdContextState_C {
  char* id;            ///< Item ID
  int score;           ///< State score, 0-100; 0 is an item seen without a signal, as a DEL leaves it
  uint64_t timestamp;  ///< Time of the last change, seconds
} NvecdContextState_C;

/**
 * @brief Reply to CTXGET; free with nvecdclient_free_context_states()
 */
typedef struct NvecdContextStates_C {
  size_t struct_size;           ///< Size of this struct as the library built it
  NvecdContextState_C* states;  ///< States, oldest change first; NULL when count is 0
  size_t count;                 ///< Number of states
} NvecdContextStates_C;

/**
 * @brief Reply to INFO; members are the INFO keys; free with nvecdclient_free_server_info()
 *
 * Members are in the order of the C++ ServerInfo. The four *_human members of
 * the process and system rows are NULL when the reply did not carry them; every
 * other text member is never NULL, and "" when empty or missing. A number that
 * can be missing is followed by has_<name>, 0 when it was missing.
 */
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding) ABI: members are appended, never reordered
typedef struct NvecdServerInfo_C {
  size_t struct_size;                    ///< Size of this struct as the library built it
  char* version;                         ///< Server version
  uint64_t uptime_seconds;               ///< Seconds since the server started
  uint64_t total_commands_processed;     ///< Commands processed since start, refused ones included
  uint64_t failed_commands;              ///< Commands answered with ERROR since start
  uint64_t total_connections_received;   ///< TCP and Unix-socket connections accepted since start
  uint64_t active_connections;           ///< TCP and Unix-socket connections open now
  uint64_t total_events;                 ///< Events that changed a context's state since start
  uint64_t vectors;                      ///< Vectors stored
  uint64_t tracked_ids;                  ///< Distinct co-occurrence IDs
  uint64_t contexts;                     ///< Distinct event contexts
  uint64_t deleted_items;                ///< IDs on the deleted list
  uint64_t deleted_item_events_dropped;  ///< Events dropped for deleted items
  uint64_t http_connections_received;    ///< HTTP connections accepted since start
  uint64_t http_active_connections;      ///< HTTP connections open now
  /// TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
  uint64_t connections_refused_limit;
  /// TCP and HTTP connections refused at accept by network.allow_cidrs (or, on HTTP, network.monitoring_allow_cidrs)
  uint64_t connections_refused_acl;
  /// TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
  uint64_t connections_refused_per_ip;
  uint64_t busy_workers;                   ///< Worker threads serving a TCP or Unix-socket connection
  uint64_t queued_connections;             ///< TCP and Unix-socket connections with requests waiting for a worker
  uint64_t http_busy_workers;              ///< HTTP worker threads serving a request
  uint64_t event_commands;                 ///< EVENT commands since start
  uint64_t sim_commands;                   ///< SIM and SIMV commands since start
  uint64_t vecset_commands;                ///< VECSET commands since start
  uint64_t wal_replay_records_skipped;     ///< WAL records startup replay skipped as an intended gap
  uint64_t dimension;                      ///< Dimension of the stored vectors
  uint64_t used_memory_bytes;              ///< Memory held by the event, vector, co-occurrence and metadata stores
  char* used_memory_human;                 ///< used_memory_bytes as text, e.g. 1.63KB
  uint64_t vector_matrix_bytes;            ///< Vector matrix only: vectors x dimension x 4 bytes
  uint64_t events_bytes;                   ///< Event store
  uint64_t vectors_bytes;                  ///< Vector store
  uint64_t cooccurrence_bytes;             ///< Co-occurrence index
  uint64_t ann_index_bytes;                ///< ANN index structure
  uint64_t ann_stash_bytes;                ///< ANN rows kept for replaced vectors
  uint64_t memory_limit_bytes;             ///< Runtime memory limit (0 = none)
  int memory_limited;                      ///< Non-zero when growing writes are refused at the memory limit
  NvecdMemoryHealth_C memory_health;       ///< memory_health
  uint64_t process_rss_bytes;              ///< Resident set size of the server process
  int has_process_rss_bytes;               ///< 0 when the process figures could not be read
  char* process_rss_human;                 ///< process_rss_bytes as text
  uint64_t process_rss_peak_bytes;         ///< Peak resident set size
  int has_process_rss_peak_bytes;          ///< 0 when the process figures could not be read
  char* process_rss_peak_human;            ///< process_rss_peak_bytes as text
  uint64_t total_system_memory_bytes;      ///< Physical memory of the host or cgroup
  int has_total_system_memory_bytes;       ///< 0 when the system figures could not be read
  char* total_system_memory_human;         ///< total_system_memory_bytes as text
  uint64_t available_system_memory_bytes;  ///< Physical memory available
  int has_available_system_memory_bytes;   ///< 0 when the system figures could not be read
  char* available_system_memory_human;     ///< available_system_memory_bytes as text
  double system_memory_usage_ratio;        ///< 1 - available / total, four decimals
  int has_system_memory_usage_ratio;       ///< 0 when the system figures could not be read
  uint64_t decay_runs;                     ///< Decays applied with events.decay_factor below 1
  double decay_last_duration_ms;           ///< Time the newest decay held the co-occurrence index
  uint64_t decay_last_timestamp;           ///< Unix time of the newest decay (0 = none)
  uint64_t cooccurrence_pairs;             ///< Stored directed co-occurrence edges
  uint64_t cooccurrence_sweep_passes;      ///< Full passes the background sweep completed
  uint64_t cooccurrence_sweep_removed;     ///< Directed edges the background sweep removed
  uint64_t contexts_evicted;               ///< Contexts evicted by events.max_contexts
  uint64_t context_states_evicted;         ///< Item states dropped by events.context_buffer_size
  uint64_t snapshot_last_size_bytes;       ///< Size of the newest successful snapshot
  uint64_t snapshot_last_duration_ms;      ///< Time the newest successful snapshot took
  NvecdReplicationRole_C role;             ///< role
  char* replication_history_id;            ///< History ID, "" without persistent replication state
  uint64_t wal_sequence;                   ///< Last sequence written to the WAL
  uint64_t wal_durable_sequence;           ///< Last WAL sequence known to be on disk
  char* replication_source;                ///< host:port of the primary, "" when none
  char* replication_link_state;            ///< Link to the primary, e.g. streaming or refused_<code>
  uint64_t replication_applied_sequence;   ///< Last primary sequence this replica applied
  uint64_t replication_lag_records;        ///< Records this replica is behind the primary
  uint64_t replication_lag_ms;             ///< Time since this replica was last caught up
  uint64_t replication_replicas;           ///< Replicas connected to this primary
  int replication_config_mismatch;         ///< Non-zero when a peer reports a different events configuration
  uint64_t replication_records_skipped;    ///< Replicated records skipped as startup replay skips them
  uint64_t replication_full_syncs;         ///< Full syncs loaded or served since start
  /// Replication-listener connections refused at accept because its 16 connection slots were taken
  uint64_t replication_connections_refused_limit;
  /// Replication-listener connections refused at accept because network.allow_cidrs does not admit the address
  uint64_t replication_connections_refused_acl;
  uint64_t replication_handshakes_refused;  ///< Handshakes the replication listener answered with a refuse frame
  NvecdHandoverState_C replication_handover_state;  ///< replication_handover_state
  char* replication_last_handover_result;           ///< Outcome of the last handover, "" until one ran
  /// TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or
  /// performance.reactor_max_total_buffered_bytes
  uint64_t connections_closed_response_buffer_limit;
  /// HTTP requests refused because the allow-list of their route does not admit the address
  uint64_t requests_refused_acl;
  /// TCP and HTTP requests that found their rate-limit bucket empty
  uint64_t requests_refused_rate_limit;
  /// TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request
  /// target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_buffer_limit;
  /// TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
  uint64_t requests_refused_busy;
  /// TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password
  /// or a wrong one
  uint64_t requests_refused_auth;
  uint64_t metadata_bytes;  ///< Metadata store; part of used_memory_bytes
  uint64_t metadata_items;  ///< Items with a metadata map stored, an emptied one included
} NvecdServerInfo_C;

/**
 * @brief Reply to DUMP STATUS; free with nvecdclient_free_dump_status()
 *
 * Members are the reply's keys; a key the state does not report is 0 or NULL.
 */
typedef struct NvecdDumpStatus_C {
  size_t struct_size;       ///< Size of this struct as the library built it
  NvecdDumpState_C status;  ///< status
  char* filepath;           ///< filepath, NULL when the state does not report it
  uint64_t pid;             ///< pid (in_progress)
  uint64_t start_time;      ///< start_time
  uint64_t end_time;        ///< end_time (completed, failed)
  uint64_t file_size;       ///< file_size (completed)
  char* error;              ///< error (failed), NULL when the state does not report it
} NvecdDumpStatus_C;

/**
 * @brief Reply to CACHE STATS; members are the reply's keys; free with nvecdclient_free_cache_statistics()
 */
typedef struct NvecdCacheStatistics_C {
  size_t struct_size;  ///< Size of this struct as the library built it
  int cache_enabled;
  uint64_t cache_entries;
  uint64_t cache_memory_bytes;
  double cache_memory_mb;
  double min_query_cost_ms;
  uint64_t ttl_sec;
  int compression_enabled;
  uint64_t eviction_batch_size;
  uint64_t max_memory_mb;
  uint64_t total_queries;
  uint64_t cache_hits;
  uint64_t cache_misses;
  uint64_t cache_misses_invalidated;
  uint64_t cache_misses_not_found;
  double cache_hit_rate;
  uint64_t evictions;
  uint64_t ttl_expirations;
  double avg_hit_latency_ms;
  double avg_miss_latency_ms;
  double total_time_saved_ms;
} NvecdCacheStatistics_C;

/**
 * @brief TOP options; initialize with nvecdclient_filter_options_init()
 *
 * @c filter is sent as written. Each @c exclude element is quoted when it needs quoting.
 */
typedef struct NvecdFilterOptions_C {
  size_t struct_size;           ///< Set by the *_init function
  const char* filter;           ///< Metadata filter expression; NULL or "" = none
  const char* const* exclude;   ///< Item IDs left out of the results
  size_t exclude_count;         ///< Number of exclude elements
  const char* diversify_field;  ///< diversify field (used when has_diversify != 0)
  uint32_t diversify_limit;     ///< Results kept per value of the field
  int has_diversify;            ///< Non-zero to send diversify=
} NvecdFilterOptions_C;

/**
 * @brief SIMV options; initialize with nvecdclient_simv_options_init()
 */
typedef struct NvecdSimvOptions_C {
  size_t struct_size;
  const char* filter;
  const char* const* exclude;
  size_t exclude_count;
  const char* diversify_field;
  uint32_t diversify_limit;
  int has_diversify;
  float min_score;    ///< Results scoring below this are dropped (used when has_min_score != 0)
  int has_min_score;  ///< Non-zero to send min_score=
} NvecdSimvOptions_C;

/**
 * @brief SIM options; initialize with nvecdclient_sim_options_init()
 *
 * adaptive and fusion_method take effect only with NVECDCLIENT_MODE_FUSION,
 * events_norm only with EVENTS or FUSION; any other combination is refused
 * locally with NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT and the server's text.
 */
typedef struct NvecdSimOptions_C {
  size_t struct_size;
  const char* filter;
  const char* const* exclude;
  size_t exclude_count;
  const char* diversify_field;
  uint32_t diversify_limit;
  int has_diversify;
  float min_score;
  int has_min_score;
  int adaptive;                       ///< Non-zero = on (used when has_adaptive != 0)
  int has_adaptive;                   ///< Non-zero to send adaptive=
  int explain;                        ///< Non-zero requests the per-row score breakdown
  NvecdEventsNorm_C events_norm;      ///< used when has_events_norm != 0
  int has_events_norm;                ///< Non-zero to send events_norm=
  NvecdFusionMethod_C fusion_method;  ///< used when has_fusion_method != 0
  int has_fusion_method;              ///< Non-zero to send fusion_method=
} NvecdSimOptions_C;

/**
 * @brief REC options; initialize with nvecdclient_rec_options_init()
 */
typedef struct NvecdRecOptions_C {
  size_t struct_size;
  const char* filter;
  const char* const* exclude;
  size_t exclude_count;
  const char* diversify_field;
  uint32_t diversify_limit;
  int has_diversify;
  float min_score;
  int has_min_score;
  int adaptive;
  int has_adaptive;
  int explain;
  NvecdEventsNorm_C events_norm;
  int has_events_norm;
  NvecdFusionMethod_C fusion_method;
  int has_fusion_method;
  /// Seeds: at most this many context items with a positive score, newest first (used when has_max_seeds != 0)
  uint32_t max_seeds;
  int has_max_seeds;  ///< Non-zero to send max_seeds=; zero uses every such item (server default)
  /// Non-zero leaves out every item the context holds, score 0 included (used when has_exclude_seen != 0)
  int exclude_seen;
  int has_exclude_seen;          ///< Non-zero to send exclude_seen=; zero leaves the server default, on
  float explore_ratio;           ///< Share of results given to exploration, 0 to 1
  float explore_max_popularity;  ///< Items above this popularity are not explored
  int has_explore;               ///< Non-zero to send explore=
} NvecdRecOptions_C;

/**
 * @brief EVENT options; initialize with nvecdclient_event_options_init()
 */
typedef struct NvecdEventOptions_C {
  size_t struct_size;
  /// Event time in seconds, sent when has_timestamp != 0; unset or 0 = the server stamps it, and a SET or DEL never
  /// older than the item's state
  uint64_t timestamp;
  int has_timestamp;  ///< Non-zero to send timestamp=
} NvecdEventOptions_C;

/**
 * @brief One METASET pair
 *
 * is_string non-zero sends the value quoted, as a string. Zero sends it bare
 * and the server types it from its spelling; a bare value containing a space
 * or a quote is refused locally with NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT.
 */
typedef struct NvecdMetadataPair_C {
  const char* key;
  const char* value;
  int is_string;
} NvecdMetadataPair_C;

/// Version text of the loaded library, in the form of NVECDCLIENT_VERSION_STRING.
NVECDCLIENT_API const char* nvecdclient_version(void);

/// Fill @p config with struct_size and the defaults.
NVECDCLIENT_API void nvecdclient_config_init(NvecdClientConfig_C* config);

/**
 * @brief Create a client handle (not yet connected)
 * @return Handle, or NULL when @p config is NULL or its struct_size is invalid
 */
NVECDCLIENT_API NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);

/// Destroy a handle, closing its connection and freeing every thread's error slot; NULL is a no-op.
NVECDCLIENT_API void nvecdclient_destroy(NvecdClient_C* client);

NVECDCLIENT_API int nvecdclient_connect(NvecdClient_C* client);

/**
 * @brief Close the connection
 *
 * Serialized like a command: it waits for the call in flight to finish (up to
 * one hour for DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except STATUS, up to
 * readonly_retry_ms during a read-only retry) and cannot abort it. NULL is a no-op.
 */
NVECDCLIENT_API void nvecdclient_disconnect(NvecdClient_C* client);

/// @return 1 when connected, 0 otherwise
NVECDCLIENT_API int nvecdclient_is_connected(const NvecdClient_C* client);

//
// Option initializers: struct_size and every field unset.
//

NVECDCLIENT_API void nvecdclient_event_options_init(NvecdEventOptions_C* options);
NVECDCLIENT_API void nvecdclient_filter_options_init(NvecdFilterOptions_C* options);
NVECDCLIENT_API void nvecdclient_simv_options_init(NvecdSimvOptions_C* options);
NVECDCLIENT_API void nvecdclient_sim_options_init(NvecdSimOptions_C* options);
NVECDCLIENT_API void nvecdclient_rec_options_init(NvecdRecOptions_C* options);

//
// nvecd-specific commands
//

/**
 * @brief Record an event (EVENT command)
 *
 * @param type ADD and SET send @p score; DEL takes no score and @p score must be 0
 * @param options Optional event time; NULL for none
 */
NVECDCLIENT_API int nvecdclient_event(NvecdClient_C* client, const char* ctx, NvecdEventType_C type, const char* id,
                                      int score, const NvecdEventOptions_C* options);

NVECDCLIENT_API int nvecdclient_vecset(NvecdClient_C* client, const char* id, const float* vector, size_t dimension);

/// VECDEL: removes the vector and its ANN entry; the item's metadata and events stay. Idempotent.
NVECDCLIENT_API int nvecdclient_vecdel(NvecdClient_C* client, const char* id);
NVECDCLIENT_API int nvecdclient_itemdel(NvecdClient_C* client, const char* id);

/// CTXDEL: removes the context and retracts its contribution; the cost grows with the square of its state count.
NVECDCLIENT_API int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);

/// @param result Output states; free with nvecdclient_free_context_states()
NVECDCLIENT_API int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);

/**
 * @brief Replace an item's metadata map (METASET command)
 *
 * NULL @p pairs with @p count 0 clears the item's metadata.
 */
NVECDCLIENT_API int nvecdclient_metaset(NvecdClient_C* client, const char* id, const NvecdMetadataPair_C* pairs,
                                        size_t count);

/// SIM; @p options may be NULL; free @p result with nvecdclient_free_search_response().
NVECDCLIENT_API int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k, NvecdSearchMode_C mode,
                                    const NvecdSimOptions_C* options, NvecdSearchResponse_C** result);

/// SIMV; @p options may be NULL; free @p result with nvecdclient_free_search_response().
NVECDCLIENT_API int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k,
                                     const NvecdSimvOptions_C* options, NvecdSearchResponse_C** result);

/// REC; @p options may be NULL; free @p result with nvecdclient_free_search_response().
NVECDCLIENT_API int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, NvecdSearchMode_C mode,
                                    const NvecdRecOptions_C* options, NvecdSearchResponse_C** result);

/// TOP; @p options may be NULL; free @p result with nvecdclient_free_search_response().
NVECDCLIENT_API int nvecdclient_top(NvecdClient_C* client, uint32_t top_k, const NvecdFilterOptions_C* options,
                                    NvecdSearchResponse_C** result);

//
// MygramDB-compatible commands
//

NVECDCLIENT_API int nvecdclient_auth(NvecdClient_C* client, const char* password);

/**
 * @brief INFO; -1 with NVECDCLIENT_ERR_PROTOCOL_ERROR when a value does not read as its member's type
 *
 * @param info Output; free with nvecdclient_free_server_info()
 */
NVECDCLIENT_API int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);

/// CONFIG SHOW as the raw reply body; free @p config_str with nvecdclient_free_string().
NVECDCLIENT_API int nvecdclient_get_config(NvecdClient_C* client, char** config_str);

/**
 * @brief DUMP SAVE
 *
 * @param filepath NULL or "" for the server's default path
 * @param saved_path Output path; free with nvecdclient_free_string()
 * @param completed Output: 1 when the file is complete and loadable (lock mode),
 *        0 when a writer process is still running (fork mode)
 */
NVECDCLIENT_API int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path, int* completed);

/// DUMP LOAD; free @p loaded_path with nvecdclient_free_string().
NVECDCLIENT_API int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);

/// DUMP VERIFY; -1 with NVECDCLIENT_ERR_CORRUPT when the file is unusable.
NVECDCLIENT_API int nvecdclient_dump_verify(NvecdClient_C* client, const char* filepath);

/// DUMP INFO as the raw reply body; free @p info_str with nvecdclient_free_string().
NVECDCLIENT_API int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);

/// DUMP STATUS as the raw reply body; nvecdclient_get_dump_status() parses it.
NVECDCLIENT_API int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);

/// DUMP STATUS; free @p status with nvecdclient_free_dump_status().
NVECDCLIENT_API int nvecdclient_get_dump_status(NvecdClient_C* client, NvecdDumpStatus_C** status);

/// CACHE STATS as the raw reply body; nvecdclient_get_cache_statistics() parses it.
NVECDCLIENT_API int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);

/// CACHE STATS; free @p statistics with nvecdclient_free_cache_statistics().
NVECDCLIENT_API int nvecdclient_get_cache_statistics(NvecdClient_C* client, NvecdCacheStatistics_C** statistics);

NVECDCLIENT_API int nvecdclient_cache_clear(NvecdClient_C* client);
NVECDCLIENT_API int nvecdclient_cache_enable(NvecdClient_C* client);
NVECDCLIENT_API int nvecdclient_cache_disable(NvecdClient_C* client);
NVECDCLIENT_API int nvecdclient_debug_on(NvecdClient_C* client);
NVECDCLIENT_API int nvecdclient_debug_off(NvecdClient_C* client);

/**
 * @brief Send a raw command
 *
 * An ERROR reply fails like any other command. Free @p reply with nvecdclient_free_string().
 * DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except STATUS wait for their reply for one hour,
 * or for timeout_ms when it is longer.
 */
NVECDCLIENT_API int nvecdclient_send_command(NvecdClient_C* client, const char* command, char** reply);

//
// Errors
//

/// Message of the calling thread's last call on @p client; "" after a success. Valid until that thread's next call.
NVECDCLIENT_API const char* nvecdclient_get_last_error(const NvecdClient_C* client);

/// Code of the calling thread's last call on @p client: NVECDCLIENT_OK or an NVECDCLIENT_ERR_* value.
NVECDCLIENT_API int nvecdclient_get_last_error_code(const NvecdClient_C* client);

//
// Freeing results (each accepts NULL)
//

NVECDCLIENT_API void nvecdclient_free_search_response(NvecdSearchResponse_C* result);
NVECDCLIENT_API void nvecdclient_free_context_states(NvecdContextStates_C* result);
NVECDCLIENT_API void nvecdclient_free_server_info(NvecdServerInfo_C* info);
NVECDCLIENT_API void nvecdclient_free_dump_status(NvecdDumpStatus_C* status);
NVECDCLIENT_API void nvecdclient_free_cache_statistics(NvecdCacheStatistics_C* statistics);
NVECDCLIENT_API void nvecdclient_free_string(char* str);

#ifdef __cplusplus
}
#endif

// NOLINTEND(modernize-use-using,cppcoreguidelines-macro-usage)
