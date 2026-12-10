# Client library

`libnvecdclient` is a shared library that speaks the [TCP protocol](./protocol.md) over a managed connection. It ships two entry points from one binary: a C++ class returning `Expected<T>`, and a C API with integer return codes suitable for FFI bindings.

## What is installed

`make install` places the library and its headers under the install prefix:

```text
<prefix>/lib/libnvecdclient.so         (libnvecdclient.dylib on macOS)
<prefix>/include/nvecd/nvecdclient.h
<prefix>/include/nvecd/nvecdclient_c.h
<prefix>/include/nvecd/client/error.h
<prefix>/include/nvecd/client/export.h
<prefix>/include/nvecd/utils/expected.h
<prefix>/lib/cmake/nvecd/nvecdConfig.cmake
<prefix>/lib/cmake/nvecd/nvecdTargets.cmake
<prefix>/lib/pkgconfig/nvecdclient.pc
```

The shared library's ABI version (`SOVERSION`) is 3: the linker records `libnvecdclient.so.3` (`libnvecdclient.3.dylib` on macOS) as the dependency. `SOVERSION` is raised whenever a public C struct or a C++ type in `nvecdclient.h` changes shape, or a declared function's signature changes, and a program built against an older header has to be recompiled.

The headers include each other relative to `<prefix>/include/nvecd`, so the only directory to add is `<prefix>/include`, and a program includes `<nvecd/nvecdclient.h>` or `<nvecd/nvecdclient_c.h>`.

The library is built with hidden symbol visibility: only the declared API is exported, namely the C functions, `nvecd::client::NvecdClient` and the headers' inline types. The macros `NVECDCLIENT_VERSION_NUMBER` (`0xMMmmpp`, so `0x000901` is 0.9.1) and `NVECDCLIENT_VERSION_STRING` come from `nvecd/client/export.h`; `nvecdclient_version()` returns the version text of the loaded library, so a program can compare it with the header it was compiled against.

## Building against it

With CMake, the exported target does both:

```cmake
find_package(nvecd 0.8 CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE nvecd::client)
```

`nvecd::client` is an alias for the `nvecdclient` target, and it carries the include directory, so no `target_include_directories` is needed. The package version file accepts the same minor version only (`SameMinorVersion`), so `0.8` matches any 0.8.x.

With pkg-config:

```bash
c++ -std=c++17 main.cpp $(pkg-config --cflags --libs nvecdclient) -Wl,-rpath,/usr/local/lib -o app
```

Point `PKG_CONFIG_PATH` at `<prefix>/lib/pkgconfig` when the prefix is not one pkg-config already searches.

By hand:

```bash
c++ -std=c++17 -I /usr/local/include main.cpp -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

For a C program, only the C header is needed and no C++ standard library flag:

```bash
cc -I /usr/local/include main.c -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

The library requires C++17 to build; a consumer of the C API links it as an ordinary shared library and does not.

`-Wl,-rpath,/usr/local/lib` lets the program find the library at run time: its install name is `@rpath`-relative on macOS. On Linux, running `sudo ldconfig` after installing does the same.

## Connecting

Both APIs open one connection per handle and keep it open until the handle is disconnected or destroyed.

```cpp
nvecd::client::ClientConfig config;
config.host = "127.0.0.1";
config.port = 11017;
config.timeout_ms = 5000;
config.recv_buffer_bytes = 65536;
```

| Field | Type | Default | Meaning |
|---|---|---|---|
| `host` | `std::string` | `"127.0.0.1"` | server hostname or IPv4 address |
| `port` | `uint16_t` | `11017` | server port |
| `timeout_ms` | `uint32_t` | `5000` | send and receive timeout |
| `recv_buffer_bytes` | `uint32_t` | `65536` | receive buffer size in bytes |
| `unix_socket_path` | `std::string` | `""` | Unix domain socket path |
| `readonly_retry_ms` | `uint32_t` | `0` | how long a command refused with `READONLY` (a replica, a role change or a lock-mode snapshot) is retried; 0 returns the refusal at once |

A zero `timeout_ms` or `recv_buffer_bytes` means "unset" and is replaced by the default, in the C++ client and the C API alike.

`timeout_ms` is the deadline for every command except the long-running ones. `DUMP SAVE`, `DUMP LOAD`, `DUMP VERIFY` and every `REPLICATION` subcommand except `STATUS` wait for their reply for one hour, or for `timeout_ms` when it is longer, because a snapshot of a large store or a role change can take far longer than a query. The wait is the same whether the command goes through a typed method (`Save`, `Load`, `DumpVerify`), through `SendCommand` or `nvecdclient_send_command`, or through `nvecd-cli`.

Setting `unix_socket_path` switches the transport: the client connects to that socket and ignores `host` and `port`.

```cpp
nvecd::client::ClientConfig config;
config.unix_socket_path = "/var/run/nvecd.sock";
```

`NvecdClientConfig_C` has a `unix_socket_path` field as well; `NULL` or an empty string means TCP.

When the server sets `security.requirepass`, call `Auth` (or `nvecdclient_auth()`) once after connecting and before the first write or admin command. Authentication belongs to the connection, so a reconnect has to repeat it.

`readonly_retry_ms` covers a primary that moves, as described in [Replication](./replication.md#clients-during-a-role-change). It is set only in `ClientConfig` or `NvecdClientConfig_C`, before the client is created, and a running client keeps its value. A command refused with the `READONLY` class (`Replica; writes go to the primary`, `Role change in progress` or `Snapshot in progress`) makes the client close the connection, wait (50 ms, doubling up to 500 ms), reconnect, repeat the last successful `Auth` and `DEBUG ON` if it was on, and resend. The refusal comes before anything is applied, so the resend cannot apply a write twice. Past the deadline the command fails with `ErrorCode::kReadOnly`, and the client stays disconnected. The message is the server's text followed by ` (retried for <n> ms)`, `<n>` being the elapsed whole milliseconds:

```text
Replica; writes go to the primary (retried for 2000 ms)
```

Only `READONLY` is retried. Every other refusal, `LOADING` and `PERSISTENCE` included, is returned at once. Over a Unix socket the reconnect reaches the same node, so the retry only helps while that node is changing role.

## C++ API

`nvecd::client::NvecdClient` is move-constructible and move-assignable, not copyable. A moved-from instance stays valid and destructible: `IsConnected()` reports false, `Disconnect()` does nothing, and every command returns `ErrorCode::kNotConnected` rather than dereferencing the implementation it gave away.

Every command returns `Expected<T>`, an alias for `nvecd::utils::Expected<T, Error>` declared in `client/error.h`. `Expected<void>` is a result with no value.

### Lifecycle

| Signature | Returns |
|---|---|
| `explicit NvecdClient(ClientConfig config)` | — |
| `Expected<void> Connect()` | success, or a connection error |
| `void Disconnect()` | — |
| `bool IsConnected() const` | whether a socket is open |

The destructor disconnects.

`Disconnect()` and `nvecdclient_disconnect()` are serialized like a command: they wait for the call in flight to finish, up to one hour for the long-running commands above and up to `readonly_retry_ms` during a read-only retry, and cannot abort it.

### Events and metadata

| Signature | Returns |
|---|---|
| `Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, int score, const EventOptions& options = {}) const` | success or error |
| `Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, const EventOptions& options = {}) const` | success or error |
| `Expected<void> Vecset(const std::string& id, const std::vector<float>& vector) const` | success or error |
| `Expected<void> Vecdel(const std::string& id) const` | success or error |
| `Expected<void> Metaset(const std::string& id, const Metadata& metadata) const` | success or error |
| `Expected<void> Itemdel(const std::string& id) const` | success or error |
| `Expected<void> Ctxdel(const std::string& ctx) const` | success or error |
| `Expected<std::vector<ContextState>> Ctxget(const std::string& ctx) const` | the context's item states, oldest change first |

`EventType` is `kAdd`, `kSet` or `kDel`. `kAdd` and `kSet` take the overload with a score, which must lie in 0–100. `kDel` takes the three-argument overload, which has no score. Using the wrong overload for a type is refused locally with `ErrorCode::kInvalidClientArgument` and the server's arity text (`EVENT ADD requires 4-5 arguments: ...`, `EVENT DEL requires 3-4 arguments: ...`). `EventOptions::timestamp` sets the event time in seconds; when unset or `0`, the server stamps the event, and a `SET` or `DEL` is never stamped older than the item's state.

```cpp
client.Event("user_alice", EventType::kAdd, "item1", 90);
client.Event("user_alice", EventType::kDel, "item1");
EventOptions event_options;
event_options.timestamp = 1700000000;
client.Event("user_alice", EventType::kSet, "item2", 40, event_options);
```

`Metaset` replaces the item's whole metadata map. `Metadata` is `std::map<std::string, MetadataValue>`, and `MetadataValue` holds a `std::string`, `int64_t`, `double` or `bool`, chosen by the argument's type: text (including a string literal) is a string, `bool` is a boolean, an integral type that fits `int64_t` is an integer (a 64-bit unsigned value does not compile), and a floating type is a double. `value()` returns the held `std::variant`. The client quotes string values, sends integers and doubles bare (a double at round-trip precision), and sends booleans bare as `true` or `false`. A string such as `"007"` stays a string and keeps its leading zeros. An empty map is the clearing form: it sends `METASET <id>`, which removes the item's metadata, and is not an error. The item needs no vector.

```cpp
nvecd::client::Metadata metadata;
metadata["category"] = "books";
metadata["year"] = 2024;
metadata["rating"] = 4.5;
metadata["active"] = true;
client.Metaset("item1", metadata);
client.Metaset("item1", {});  // clear
```

The map is the shape of TCP `METASET` and of the HTTP `/metaset` route's `metadata` object.

`Vecdel` sends `VECDEL`, which removes the vector and its ANN entry. The item's metadata and events stay, and an item without a vector also succeeds.

`Itemdel` sends `ITEMDEL`, which permanently deletes the item from every store; afterwards the server refuses `Vecset` and `Metaset` for that ID and drops its events. [protocol.md](./protocol.md) describes the command.

`Ctxdel` sends `CTXDEL`, which removes the context's per-item state and subtracts its contribution from co-occurrence and popularity. It succeeds whether or not the server knew the context. Its cost grows with the square of the context's state count.

`Ctxget` sends `CTXGET` and returns one `ContextState` per item the context holds, oldest change first. An unknown context yields an empty vector.

```cpp
struct ContextState {
  std::string id;         // item ID
  int score;              // state score, 0-100; 0 = seen without a signal, as a DEL leaves it
  uint64_t timestamp;     // time of the last change, seconds
};
```

Context, item and vector IDs follow the server's identifier rule: they must be non-empty and free of whitespace and control characters, so an invalid ID is refused locally with `kInvalidClientArgument` instead of silently shifting the arguments after it. Every string argument is also checked for bytes the line protocol cannot carry: NUL, CR and LF.

### Search

| Signature | Returns |
|---|---|
| `Expected<SearchResponse> Sim(const std::string& id, uint32_t top_k, SearchMode mode, const SimOptions& options = {}) const` | rows like the item `id` |
| `Expected<SearchResponse> Simv(const std::vector<float>& vector, uint32_t top_k, const SimvOptions& options = {}) const` | rows like the query vector |
| `Expected<SearchResponse> Rec(const std::string& ctx, uint32_t top_k, SearchMode mode, const RecOptions& options = {}) const` | recommendations from the context's history |
| `Expected<SearchResponse> Top(uint32_t top_k, const FilterOptions& options = {}) const` | the most popular items |

`top_k` is required on every search; there is no default. `Sim` and `Rec` take a `SearchMode` (`kEvents`, `kVectors` or `kFusion`) and always send `mode=`. `Simv` and `Top` take none: a vector search and a popularity search have one ranking each. An empty query vector is refused locally with `kInvalidClientArgument`.

The option types extend one another, so a field exists only on the commands the server accepts it for:

| Type | Adds | Used by |
|---|---|---|
| `FilterOptions` | `filter`, `exclude`, `diversify` | `Top`, and everything below |
| `SimvOptions` (extends `FilterOptions`) | `min_score` | `Simv`, and everything below |
| `SimOptions` (extends `SimvOptions`) | `adaptive`, `explain`, `events_norm`, `fusion_method` | `Sim`, and everything below |
| `RecOptions` (extends `SimOptions`) | `max_seeds`, `exclude_seen`, `explore` | `Rec` |

`filter` is a metadata filter expression, sent as written, so quote values inside it yourself; its grammar is in [protocol.md](./protocol.md). Each `exclude` element is an item ID, and the client quotes it when it needs quoting. `diversify` is `Diversify{field, limit}` and caps the results kept per value of `field`. `min_score` drops rows scoring below it. `explain` requests the per-row score breakdown. `events_norm` takes `EventsNorm::kNone` or `kPopularity`, and `fusion_method` takes `FusionMethod::kLinear` or `kRrf`; [Fusion](./fusion.md) and [events and co-occurrence](./events-and-co-occurrence.md) describe what the values do. `explore` is `Explore{ratio, max_popularity}`. An unset optional field is omitted from the command, which leaves the server's default in force. `max_seeds` keeps that many seeds, the context's items with a positive score taken newest first; unset uses all of them. `exclude_seen` leaves out every item the context holds, score 0 included, and is on when unset.

`adaptive` and `fusion_method` take effect only with `SearchMode::kFusion`, and `events_norm` only with `kEvents` or `kFusion`. Any other combination is refused locally with `kInvalidClientArgument` and the server's text: `adaptive= applies only to mode=fusion`, `events_norm= applies only to mode=events or mode=fusion`, `fusion_method= applies only to mode=fusion`.

```cpp
SimOptions options;
options.filter = "category:books";
options.exclude = {"item9", "item12"};
options.min_score = 0.5F;
options.explain = true;
auto found = client.Sim("item1", 10, SearchMode::kFusion, options);
```

Every search returns a `SearchResponse`:

| Member | Content |
|---|---|
| `results` | `SearchResultItem` rows (`id`, `score`), best first. A context with no history is an empty `results`, not an error |
| `explain` | one `Explain` per row when `explain` was requested, else empty |
| `explored` | `SearchResultItem` rows of the `# EXPLORE` block when `explore` was requested and the server found something to explore, else empty. `results` holds the main rows only |
| `debug` | `std::optional<DebugInfo>`, set while debug mode is on |

An `Explain` carries the row's `id`, the optional components `event_score`, `event_score_normalized`, `vector_score` and `vector_score_normalized` (unset when the row has no such component), `event_weight`, `vector_weight` and the `seeds` that led to the row. A `DebugInfo` carries `mode`, `query_time_us`, `candidates` and `results`.

`EnableDebug` and `DisableDebug` toggle the connection's debug mode, which adds a `# DEBUG` block to every subsequent successful `SIM`, `SIMV`, `REC` and `TOP` response, after any `# EXPLAIN` and `# EXPLORE` block and before the closing `END`. The client parses it into `SearchResponse::debug`.

### Administration

| Signature | Returns |
|---|---|
| `Expected<void> Auth(const std::string& password) const` | success, or an error on a wrong password; a password over 4096 bytes is refused before anything is sent |
| `Expected<ServerInfo> Info() const` | parsed `INFO` rows |
| `Expected<std::string> GetConfig() const` | the raw `CONFIG SHOW` block |
| `Expected<SaveResult> Save(const std::string& filepath = "") const` | snapshot path and completion state |
| `Expected<std::string> Load(const std::string& filepath) const` | the loaded path |
| `Expected<void> DumpVerify(const std::string& filepath) const` | success, or `kCorrupt` when the file is unusable |
| `Expected<std::string> DumpInfo(const std::string& filepath) const` | the raw `DUMP INFO` block |
| `Expected<std::string> DumpStatus() const` | the raw `DUMP STATUS` block |
| `Expected<nvecd::client::DumpStatus> GetDumpStatus() const` | the `DUMP STATUS` reply, parsed |
| `Expected<std::string> CacheStats() const` | the raw `CACHE STATS` block |
| `Expected<CacheStatistics> GetCacheStatistics() const` | the `CACHE STATS` reply, parsed |
| `Expected<void> CacheClear() const` | success or error |
| `Expected<void> CacheEnable() const` | success or error |
| `Expected<void> CacheDisable() const` | success or error |
| `Expected<void> EnableDebug() const` | success or error |
| `Expected<void> DisableDebug() const` | success or error |
| `Expected<std::string> SendCommand(const std::string& command) const` | the raw response line or block |

`ServerInfo` has one member per `INFO` row outside the `# Cache` section, named after the key (`GetCacheStatistics()` reads the cache rows):

```cpp
struct ServerInfo {
  std::string version;
  uint64_t uptime_seconds;
  uint64_t total_commands_processed;
  uint64_t failed_commands;
  uint64_t total_connections_received;   // TCP and Unix-socket connections accepted since start
  uint64_t active_connections;           // TCP and Unix-socket connections open now
  uint64_t total_events;   // events that changed a context's state, not deduplicated or no-op ones
  uint64_t vectors;        // vectors stored
  uint64_t tracked_ids;    // distinct co-occurrence IDs
  uint64_t contexts;       // distinct event contexts
  uint64_t deleted_items;                 // number of IDs on the deleted list
  uint64_t deleted_item_events_dropped;   // number of events dropped because their item was on the deleted list
  uint64_t http_connections_received;     // HTTP connections accepted since start
  uint64_t http_active_connections;       // HTTP connections open now
  uint64_t connections_refused_limit;     // TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
  uint64_t connections_refused_acl;       // TCP and HTTP connections refused at accept by network.allow_cidrs (or, on HTTP, network.monitoring_allow_cidrs)
  uint64_t connections_refused_per_ip;    // TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
  uint64_t busy_workers;                  // worker threads serving a TCP or Unix-socket connection
  uint64_t queued_connections;            // TCP and Unix-socket connections with requests waiting for a worker
  uint64_t http_busy_workers;             // HTTP worker threads serving a request
  uint64_t event_commands;                // EVENT commands since start
  uint64_t sim_commands;                  // SIM and SIMV commands since start
  uint64_t vecset_commands;               // VECSET commands since start
  uint64_t wal_replay_records_skipped;    // WAL records startup replay skipped as an intended gap
  uint64_t dimension;                     // dimension of the stored vectors

  // # Memory
  uint64_t used_memory_bytes;             // event, vector, co-occurrence and metadata stores
  std::string used_memory_human;          // used_memory_bytes as text, e.g. 1.63KB
  uint64_t vector_matrix_bytes;
  uint64_t events_bytes;
  uint64_t vectors_bytes;
  uint64_t cooccurrence_bytes;
  uint64_t ann_index_bytes;
  uint64_t ann_stash_bytes;
  uint64_t memory_limit_bytes;            // 0 = no limit
  bool memory_limited;                    // growing writes are refused at the limit
  MemoryHealth memory_health;
  std::optional<uint64_t> process_rss_bytes;
  std::optional<std::string> process_rss_human;
  std::optional<uint64_t> process_rss_peak_bytes;
  std::optional<std::string> process_rss_peak_human;
  std::optional<uint64_t> total_system_memory_bytes;
  std::optional<std::string> total_system_memory_human;
  std::optional<uint64_t> available_system_memory_bytes;
  std::optional<std::string> available_system_memory_human;
  std::optional<double> system_memory_usage_ratio;

  // # Maintenance
  uint64_t decay_runs;
  double decay_last_duration_ms;
  uint64_t decay_last_timestamp;          // 0 = no decay yet
  uint64_t cooccurrence_pairs;
  uint64_t cooccurrence_sweep_passes;
  uint64_t cooccurrence_sweep_removed;
  uint64_t contexts_evicted;
  uint64_t context_states_evicted;
  uint64_t snapshot_last_size_bytes;
  uint64_t snapshot_last_duration_ms;

  // # Replication
  ReplicationRole role;
  std::string replication_history_id;     // empty without persistent replication state
  uint64_t wal_sequence;
  uint64_t wal_durable_sequence;
  std::string replication_source;         // host:port of the primary, empty when none
  std::string replication_link_state;     // e.g. streaming, refused_<code>
  uint64_t replication_applied_sequence;
  uint64_t replication_lag_records;
  uint64_t replication_lag_ms;
  uint64_t replication_replicas;
  bool replication_config_mismatch;
  uint64_t replication_records_skipped;
  uint64_t replication_full_syncs;
  uint64_t replication_connections_refused_limit;
  uint64_t replication_connections_refused_acl;
  uint64_t replication_handshakes_refused;
  HandoverState replication_handover_state;
  std::string replication_last_handover_result;  // empty until a handover ran
  uint64_t connections_closed_response_buffer_limit;  // TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_acl;  // HTTP requests refused because the allow-list of their route does not admit the address
  uint64_t requests_refused_rate_limit;  // TCP and HTTP requests that found their rate-limit bucket empty
  uint64_t requests_refused_buffer_limit;  // TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_busy;  // TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
  uint64_t requests_refused_auth;  // TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password or a wrong one
  uint64_t metadata_bytes;  // metadata store; part of used_memory_bytes
  uint64_t metadata_items;  // items with a metadata map stored, an emptied one included
};
```

`NvecdServerInfo_C` has the same members in the same order after `struct_size`; `bool` members are `int`, the three typed rows use the C enums below, and each number that can be missing is followed by `has_<name>`. The connections still free are `performance.max_connections` minus `active_connections` and `http_active_connections`; The limit is `performance.max_connections` in the text `GetConfig()` returns.

Nine rows can be missing from `INFO`: the four `process_*` rows when the server cannot read its own process figures, and the five `*system_memory*` rows when it cannot read the system's; `system_memory_usage_ratio` is also missing when the total reads as 0. In C++ those members are `std::optional` and stay `std::nullopt`. In C, each of the five numbers is followed by an `int has_<name>` that is `0` when the row was missing, and each of the four texts is `NULL`. Every other text member in C is a copy of the value, `""` when the server sent an empty one (`replication_source` on a primary, for example), so `NULL` always means a missing row.

Three rows have a closed set of values and are typed. `role` is a `ReplicationRole` (`kPrimary`, `kReplica`), `replication_handover_state` a `HandoverState` (`kNone`, `kInProgress`, `kUnresolved`) and `memory_health` a `MemoryHealth` (`kHealthy`, `kWarning`, `kCritical`, `kUnknown`). In C they are `NvecdReplicationRole_C` (`NVECDCLIENT_ROLE_PRIMARY`, `NVECDCLIENT_ROLE_REPLICA`), `NvecdHandoverState_C` (`NVECDCLIENT_HANDOVER_NONE`, `NVECDCLIENT_HANDOVER_IN_PROGRESS`, `NVECDCLIENT_HANDOVER_UNRESOLVED`) and `NvecdMemoryHealth_C` (`NVECDCLIENT_MEMORY_HEALTHY`, `NVECDCLIENT_MEMORY_WARNING`, `NVECDCLIENT_MEMORY_CRITICAL`, `NVECDCLIENT_MEMORY_UNKNOWN`). `replication_link_state` and `replication_last_handover_result` stay text, because their values carry detail such as `refused_<code>` or `failed: <message>`.

`Info()` fails with `kProtocolError` when a value does not read as its member's type: a number that is not a number, a flag other than `0` or `1`, or a word outside its set. Comment lines and keys the client does not know are skipped, so rows a newer server adds do not break an older client.

`DumpStatus` and `CacheStats` return the reply text as received. `GetDumpStatus` returns a `DumpStatus` whose `status` is a `DumpState` (`kIdle`, `kInProgress`, `kCompleted` or `kFailed`) and whose other members (`filepath`, `pid`, `start_time`, `end_time`, `file_size`, `error`) are the reply's keys. `filepath` and `error` are `std::optional<std::string>`, unset when the state does not report them; the numbers stay `0`. `GetCacheStatistics` returns a `CacheStatistics` whose members are the `CACHE STATS` keys (`cache_enabled`, `cache_hits`, `cache_hit_rate`, ...), with the 0/1 values as `bool`.

`SaveResult` distinguishes the two success replies, which are two different durability guarantees:

```cpp
struct SaveResult {
  std::string filepath;   // path the server reported
  bool completed;         // true when the file is already complete and loadable
};
```

Under the default `snapshot.mode: fork`, `completed` is false and `filepath` is not readable yet — it may be missing or still hold the previous snapshot. Poll `GetDumpStatus()` until `status` is `DumpState::kCompleted` before copying or loading it. Under `snapshot.mode: lock`, `completed` is true and the file is ready when `Save` returns.

`SendCommand` is the escape hatch for commands the class does not wrap, such as `SET`, `GET` and `SHOW VARIABLES`. It returns the response with the trailing CRLF stripped, and an `ERROR` reply comes back as an `Error` like any other. A command containing NUL, CR or LF is refused locally with `kInvalidClientArgument` before any byte is sent, so one call always puts exactly one command line on the wire.

### Error handling

Every method returns `nvecd::client::Expected<T>`. It is contextually convertible to `bool`, `*result` and `result->` reach the value, and `result.error()` reaches the `Error`. An `Error` has `code()`, an `nvecd::client::ErrorCode`, `message()` and `context()`.

```cpp
auto result = client.Sim("item1", 10, SearchMode::kFusion);
if (!result) {
  std::cerr << result.error().message() << '\n';  // human-readable text
  if (result.error().code() == nvecd::client::ErrorCode::kNotFound) {
    // the item is unknown
  }
  return;
}
for (const auto& item : result->results) {
  std::cout << item.id << ' ' << item.score << '\n';
}
```

Branch on `code()`, never on the message text. The client-side codes come first:

| Code | Value | Meaning |
|---|---|---|
| `kNotConnected` | 7000 | no connection is open |
| `kConnectionFailed` | 7001 | the connection could not be established |
| `kSendFailed` | 7002 | sending the command failed |
| `kReceiveFailed` | 7003 | receiving the reply failed |
| `kTimeout` | 7005 | no reply within `timeout_ms` |
| `kAlreadyConnected` | 7006 | `Connect` on an open connection |
| `kConnectionClosed` | 7008 | the server closed the connection |
| `kInvalidClientArgument` | 7009 | refused locally before anything was sent |
| `kProtocolError` | 7011 | the reply did not have the expected shape |

Codes 7000–7099 are raised by the client itself. Codes 7100–7118 are the server's error classes, one per token of an `ERROR <TOKEN> <text>` line, and `message()` is the text after the token:

| Code | Value | Server token |
|---|---|---|
| `kArg` | 7100 | `ARG` |
| `kSyntax` | 7101 | `SYNTAX` |
| `kNotFound` | 7102 | `NOTFOUND` |
| `kGone` | 7103 | `GONE` |
| `kNoAuth` | 7104 | `NOAUTH` |
| `kWrongPass` | 7105 | `WRONGPASS` |
| `kNoPerm` | 7106 | `NOPERM` |
| `kConflict` | 7107 | `CONFLICT` |
| `kSnapshotBusy` | 7108 | `SNAPSHOT_BUSY` |
| `kCorrupt` | 7109 | `CORRUPT` |
| `kTooLarge` | 7110 | `TOOLARGE` |
| `kRateLimit` | 7111 | `RATELIMIT` |
| `kLoading` | 7112 | `LOADING` |
| `kReadOnly` | 7113 | `READONLY` |
| `kPersistence` | 7114 | `PERSISTENCE` |
| `kNoMemory` | 7115 | `NOMEMORY` |
| `kServerBusy` | 7116 | `SERVER_BUSY` |
| `kShutdown` | 7117 | `SHUTDOWN` |
| `kInternal` | 7118 | `INTERNAL` |

Code 7199, `kUnknownServerError`, is a token this client version does not know. Its `message()` keeps the token as its first word, and `context()` holds the token alone, so a newer server's class is still identifiable. [Protocol](./protocol.md) lists what each token means.

A server-side error keeps the connection usable; a transport error does not, and the client disconnects itself. A protocol error found while a reply is still arriving — the server closing before the reply is complete, or a reply over the 64 MiB limit — also disconnects, because the stream position of the next reply is lost.

### A complete example

```cpp
#include <iostream>
#include <vector>

#include <nvecd/nvecdclient.h>

int main() {
  using namespace nvecd::client;

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient client(config);
  auto connected = client.Connect();
  if (!connected) {
    std::cerr << connected.error().message() << '\n';
    return 1;
  }
  if (auto authed = client.Auth("s3cret"); !authed) {
    std::cerr << authed.error().message() << '\n';
    return 1;
  }

  const std::vector<float> vector = {0.1F, 0.2F, 0.3F, 0.4F};
  if (auto stored = client.Vecset("item1", vector); !stored) {
    std::cerr << stored.error().message() << '\n';
    return 1;
  }
  Metadata metadata;
  metadata["category"] = "books";
  metadata["active"] = true;
  if (auto tagged = client.Metaset("item1", metadata); !tagged) {
    std::cerr << tagged.error().message() << '\n';
  }
  if (auto event = client.Event("user_alice", EventType::kAdd, "item1", 90); !event) {
    std::cerr << event.error().message() << '\n';
  }

  SimOptions options;
  options.filter = "category:books";
  options.min_score = 0.5F;
  auto results = client.Sim("item1", 5, SearchMode::kVectors, options);
  if (!results) {
    std::cerr << results.error().message() << '\n';
    return 1;
  }
  for (const auto& item : results->results) {
    std::cout << item.id << ' ' << item.score << '\n';
  }

  auto info = client.Info();
  if (info) {
    std::cout << info->total_commands_processed << " commands processed\n";
  }
  return 0;
}
```

## C API

`nvecdclient_c.h` wraps the same implementation behind an opaque `NvecdClient_C*`. It is the surface FFI bindings use.

Every function that sends a command returns `0` on success and `-1` on failure. No function throws across the boundary: an unexpected exception is caught at the wrapper and turned into the same failure code.

### Lifecycle and configuration

```c
void           nvecdclient_config_init(NvecdClientConfig_C* config);
NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);
void           nvecdclient_destroy(NvecdClient_C* client);
int            nvecdclient_connect(NvecdClient_C* client);
void           nvecdclient_disconnect(NvecdClient_C* client);
int            nvecdclient_is_connected(const NvecdClient_C* client);
```

```c
typedef struct NvecdClientConfig_C {
  size_t      struct_size;
  const char* host;
  uint16_t    port;
  uint32_t    timeout_ms;
  uint32_t    recv_buffer_bytes;
  const char* unix_socket_path;
  uint32_t    readonly_retry_ms;
} NvecdClientConfig_C;
```

Always start from `nvecdclient_config_init()`, which sets `struct_size` and every default (`"127.0.0.1"`, `11017`, `5000`, `65536`, no Unix socket, no read-only retry), and then assign the fields to change. `nvecdclient_create()` returns `NULL` when `config` is `NULL`, when its `struct_size` is `0` or smaller than the first published layout, or when allocation fails. The struct is copied, so the caller may free it immediately. `nvecdclient_is_connected()` returns `1` or `0`.

The handle owns the connection; `nvecdclient_destroy()` disconnects and frees it, together with the error slots of every thread. Passing `NULL` to any function returns the failure code rather than crashing, and `nvecdclient_destroy(NULL)` is a no-op.

### Versioned structs

Every struct the caller passes in (the configuration and the option structs) starts with `struct_size`, which its `*_init` function sets. Fields are only ever appended to the end. The library reads a caller's struct only up to its `struct_size` and gives the fields beyond it their defaults, so a program built against an older header keeps working with a newer library. A `struct_size` of `0` or smaller than the first published layout is refused: `NULL` from `nvecdclient_create()`, `-1` with `NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT` elsewhere. A larger one is accepted and the excess ignored. Structs the library allocates (`NvecdSearchResponse_C`, `NvecdContextStates_C`, `NvecdServerInfo_C`, `NvecdDumpStatus_C`, `NvecdCacheStatistics_C`) carry the size of the layout the library built. The element structs of arrays (result rows, explain rows, metadata pairs) carry no `struct_size`; their layout is fixed.

### Data commands

```c
int nvecdclient_event(NvecdClient_C* client, const char* ctx, NvecdEventType_C type,
                      const char* id, int score, const NvecdEventOptions_C* options);
int nvecdclient_vecset(NvecdClient_C* client, const char* id,
                       const float* vector, size_t dimension);
int nvecdclient_vecdel(NvecdClient_C* client, const char* id);
int nvecdclient_metaset(NvecdClient_C* client, const char* id,
                        const NvecdMetadataPair_C* pairs, size_t count);
int nvecdclient_itemdel(NvecdClient_C* client, const char* id);
int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);
int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);
```

`type` is `NVECDCLIENT_EVENT_ADD`, `NVECDCLIENT_EVENT_SET` or `NVECDCLIENT_EVENT_DEL`. `DEL` takes no score, and a non-zero `score` with it is refused with the server's arity text. `options` may be `NULL`; otherwise initialize it with `nvecdclient_event_options_init()`, then set `timestamp` (seconds) and `has_timestamp`. `vector` points at `dimension` floats and is copied before the call returns.

`nvecdclient_metaset()` takes an array of `NvecdMetadataPair_C`, each a `key`, a `value` and `is_string`. A non-zero `is_string` sends the value quoted, as a string; zero sends it bare, and the server types it from its spelling (`42`, `4.5`, `true`). A bare value that is empty or contains a space or a double quote is refused locally with `NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT`. `NULL` `pairs` with `count` `0` clears the item's metadata.

`nvecdclient_itemdel()` sends `ITEMDEL` and returns `0` whether or not the server knew the ID. `nvecdclient_ctxdel()` sends `CTXDEL` and returns `0` whether or not the server knew the context.

`nvecdclient_ctxget()` fills `*result` with the context's states, oldest change first. An unknown context gives `count == 0` and `states == NULL`. Free the result with `nvecdclient_free_context_states()`, which frees each `id`, the `states` array and the struct itself.

```c
typedef struct NvecdContextState_C {
  char* id;            /* item ID */
  int score;           /* state score, 0-100; 0 = seen without a signal, as a DEL leaves it */
  uint64_t timestamp;  /* time of the last change, seconds */
} NvecdContextState_C;

typedef struct NvecdContextStates_C {
  size_t struct_size;
  NvecdContextState_C* states;  /* NULL when count is 0 */
  size_t count;
} NvecdContextStates_C;
```

### Search

```c
int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k, NvecdSearchMode_C mode,
                    const NvecdSimOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k,
                     const NvecdSimvOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, NvecdSearchMode_C mode,
                    const NvecdRecOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k,
                    const NvecdFilterOptions_C* options, NvecdSearchResponse_C** result);
```

There is one function per command. `top_k` is required. `mode` is `NVECDCLIENT_MODE_EVENTS`, `NVECDCLIENT_MODE_VECTORS` or `NVECDCLIENT_MODE_FUSION`, and only `nvecdclient_sim()` and `nvecdclient_rec()` take it. `options` may be `NULL` for the server defaults.

The option structs mirror the C++ types and are initialized by their own function: `nvecdclient_filter_options_init()` (`NvecdFilterOptions_C`, for `nvecdclient_top()`), `nvecdclient_simv_options_init()` (`NvecdSimvOptions_C`), `nvecdclient_sim_options_init()` (`NvecdSimOptions_C`) and `nvecdclient_rec_options_init()` (`NvecdRecOptions_C`). Each struct repeats the fields of the one before it, in the same order, and adds its own, so the C++ rules carry over: the same fields exist on the same commands, and the same combinations are refused with `NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT` and the server's text.

An optional field is sent only when its `has_` companion is non-zero: `has_diversify`, `has_min_score`, `has_adaptive`, `has_events_norm`, `has_fusion_method`, `has_max_seeds`, `has_exclude_seen`, `has_explore` (and `has_timestamp` in the event options). `explain` is a plain flag. `filter` is `NULL` or `""` for none and is sent as written. `exclude` is an array of `exclude_count` item IDs, each quoted by the client when it needs quoting. `diversify_field` and `diversify_limit` belong to `has_diversify`, and `explore_ratio` and `explore_max_popularity` to `has_explore`. `events_norm` takes `NVECDCLIENT_EVENTS_NORM_NONE` or `NVECDCLIENT_EVENTS_NORM_POPULARITY`, and `fusion_method` takes `NVECDCLIENT_FUSION_LINEAR` or `NVECDCLIENT_FUSION_RRF`.

On success `*result` receives a heap-allocated `NvecdSearchResponse_C` the caller owns:

| Field | Content |
|---|---|
| `results`, `count` | `NvecdSearchResultItem_C` rows (`id`, `score`), best first; `NULL` when `count` is 0 |
| `explain`, `explain_count` | `NvecdExplain_C` rows when `explain` was requested, else `NULL` |
| `explored`, `explored_count` | the `# EXPLORE` rows, else `NULL` |
| `has_debug`, `debug_mode`, `debug_query_time_us`, `debug_candidates`, `debug_results` | the `# DEBUG` block; the `debug_*` fields are valid only when `has_debug` is non-zero |

An `NvecdExplain_C` holds `id`, `event_weight`, `vector_weight`, the `seeds` array with `seed_count`, and the four optional components `event_score`, `event_score_normalized`, `vector_score` and `vector_score_normalized`; a component is valid only when its `has_` field is non-zero.

Free the response with `nvecdclient_free_search_response()`, which frees every nested array and string and the response itself in one call; freeing any member individually is a double free. On failure `*result` is set to `NULL`.

### Administration

```c
int nvecdclient_auth(NvecdClient_C* client, const char* password);
int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);
int nvecdclient_get_config(NvecdClient_C* client, char** config_str);
int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path, int* completed);
int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);
int nvecdclient_dump_verify(NvecdClient_C* client, const char* filepath);
int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);
int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);
int nvecdclient_get_dump_status(NvecdClient_C* client, NvecdDumpStatus_C** status);
int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);
int nvecdclient_get_cache_statistics(NvecdClient_C* client, NvecdCacheStatistics_C** statistics);
int nvecdclient_cache_clear(NvecdClient_C* client);
int nvecdclient_cache_enable(NvecdClient_C* client);
int nvecdclient_cache_disable(NvecdClient_C* client);
int nvecdclient_debug_on(NvecdClient_C* client);
int nvecdclient_debug_off(NvecdClient_C* client);
int nvecdclient_send_command(NvecdClient_C* client, const char* command, char** reply);
```

Every one of these returns `0` or `-1`. `nvecdclient_save()` reports whether the snapshot is usable through `*completed`: `1` means the file is complete and loadable (lock mode), `0` means a writer process is still running (fork mode) and the caller polls `nvecdclient_get_dump_status()` until `status` is `NVECDCLIENT_DUMP_COMPLETED` before touching the file. `*saved_path` is written on both outcomes. `filepath` may be `NULL` or `""` for `nvecdclient_save()`, which uses the server's configured default name; it is required for `load`, `dump_verify` and `dump_info`. `nvecdclient_dump_verify()` fails with `NVECDCLIENT_ERR_CORRUPT` when the file is unusable. `nvecdclient_info()` fails with `NVECDCLIENT_ERR_PROTOCOL_ERROR` when a value does not read as its member's type.

`nvecdclient_dump_status()` and `nvecdclient_cache_stats()` return the reply text; `nvecdclient_get_dump_status()` and `nvecdclient_get_cache_statistics()` return the parsed `NvecdDumpStatus_C` and `NvecdCacheStatistics_C`, whose members are the reply's keys. In `NvecdDumpStatus_C`, `status` is an `NvecdDumpState_C` (`NVECDCLIENT_DUMP_IDLE`, `NVECDCLIENT_DUMP_IN_PROGRESS`, `NVECDCLIENT_DUMP_COMPLETED` or `NVECDCLIENT_DUMP_FAILED`), and a key the state does not report is `0`, or `NULL` for `filepath` and `error`; a reported empty `error` is `""`. `nvecdclient_send_command()` sends one raw command line; an `ERROR` reply fails like any other command.

Out-parameters (`*result`, `*info`, `*saved_path` and the other pointer outputs) are set to `NULL` on every failure.

### Ownership

| Producer | Free with |
|---|---|
| `nvecdclient_create` | `nvecdclient_destroy` |
| `nvecdclient_sim`, `nvecdclient_simv`, `nvecdclient_rec`, `nvecdclient_top` | `nvecdclient_free_search_response` |
| `nvecdclient_ctxget` | `nvecdclient_free_context_states` |
| `nvecdclient_info` | `nvecdclient_free_server_info` |
| `nvecdclient_get_dump_status` | `nvecdclient_free_dump_status` |
| `nvecdclient_get_cache_statistics` | `nvecdclient_free_cache_statistics` |
| `nvecdclient_get_config`, `nvecdclient_save`, `nvecdclient_load`, `nvecdclient_dump_info`, `nvecdclient_dump_status`, `nvecdclient_cache_stats`, `nvecdclient_send_command` | `nvecdclient_free_string` |
| `nvecdclient_get_last_error` | do not free |

All the free functions accept `NULL` and do nothing with it.

### Error handling

```c
int         nvecdclient_get_last_error_code(const NvecdClient_C* client);
const char* nvecdclient_get_last_error(const NvecdClient_C* client);
```

After a `-1`, `nvecdclient_get_last_error_code()` returns an `NVECDCLIENT_ERR_*` constant and `nvecdclient_get_last_error()` its message. The constants carry the numbers of `nvecd::client::ErrorCode` (`NVECDCLIENT_ERR_NOT_CONNECTED` is 7000, `NVECDCLIENT_ERR_READ_ONLY` is 7113, `NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR` is 7199, and so on, one per code in the C++ table), and the code is `NVECDCLIENT_OK` (0) after a success, with an empty message.

The error slot is kept per handle and per calling thread: a failure on one thread never overwrites what another thread reads. Both functions take the client handle; calling them with no argument, or without declaring their signatures to an FFI layer, is the most common way to read the wrong memory. The message buffer belongs to the calling thread and stays valid until that thread's next call on the handle. Do not free it, and copy it if it has to outlive the next call. Read the code and the message immediately after a `-1`.

### A complete example

```c
#include <stdio.h>
#include <nvecd/nvecdclient_c.h>

int main(void) {
  NvecdClientConfig_C config;
  nvecdclient_config_init(&config);
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient_C* client = nvecdclient_create(&config);
  if (client == NULL) {
    fprintf(stderr, "client creation failed\n");
    return 1;
  }

  if (nvecdclient_connect(client) != 0) {
    fprintf(stderr, "%d %s\n", nvecdclient_get_last_error_code(client),
            nvecdclient_get_last_error(client));
    nvecdclient_destroy(client);
    return 1;
  }

  const float vector[4] = {0.1f, 0.2f, 0.3f, 0.4f};
  if (nvecdclient_vecset(client, "item1", vector, 4) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  const NvecdMetadataPair_C pairs[] = {
      {"category", "books", 1},
      {"active", "true", 0},
  };
  nvecdclient_metaset(client, "item1", pairs, 2);

  NvecdSimOptions_C options;
  nvecdclient_sim_options_init(&options);
  options.filter = "category:books";
  options.min_score = 0.5f;
  options.has_min_score = 1;

  NvecdSearchResponse_C* result = NULL;
  if (nvecdclient_sim(client, "item1", 5, NVECDCLIENT_MODE_VECTORS, &options, &result) == 0) {
    for (size_t i = 0; i < result->count; ++i) {
      printf("%s %f\n", result->results[i].id, result->results[i].score);
    }
    nvecdclient_free_search_response(result);
  } else {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
  return 0;
}
```

## Thread safety

One handle may be used from several threads at once, on both APIs. Commands on a handle are serialized internally, and the C handle keeps one error slot per calling thread, so no call observes a torn or freed error message.

Serialized is not parallel: a slow command delays the ones queued behind it. Throughput across threads comes from several handles, each with its own connection, not from sharing one.

Handle creation and destruction are not synchronized. No call may be in flight when `nvecdclient_destroy` runs, and on the C++ side no call may be in flight while the object is moved from or destroyed.

## Connection reuse

Connecting costs a TCP handshake and, when `security.requirepass` is set, an `AUTH` round trip. A handle held open across requests pays neither again, so a long-lived handle — or a small pool of them — is the shape to build on, rather than connect-per-request.

`IsConnected()` reports the local socket state, not reachability: a server that has gone away since the last command is discovered by the next command failing with a transport error. Reconnecting means `Connect()` again on the same handle, followed by `Auth` if the server requires it.

A transport failure disconnects the handle, so a retry loop calls `Connect()` before retrying the command. A server-side `ERROR` leaves the connection usable and needs no reconnect.

## Python binding with ctypes

The C API is callable from `ctypes` directly. Declaring `argtypes` and `restype` for every function used is not optional on 64-bit platforms: without them `ctypes` assumes `int` returns and truncates pointers.

The `Structure` definitions below repeat the C structs field for field, in the same order, and nothing checks them against the library. Load the library by its versioned name, as the example does: when only a library with a different ABI version is installed, loading then fails instead of the old definitions calling into it. When upgrading the library to a new `SOVERSION`, update the `Structure` definitions and the name together. Build the configuration with `nvecdclient_config_init()` rather than by hand, so `struct_size` is always right.

```python
import ctypes

lib = ctypes.CDLL("/usr/local/lib/libnvecdclient.so.3")  # libnvecdclient.3.dylib on macOS

NVECDCLIENT_MODE_VECTORS = 1


class NvecdClientConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_size_t),
        ("host", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("timeout_ms", ctypes.c_uint32),
        ("recv_buffer_bytes", ctypes.c_uint32),
        ("unix_socket_path", ctypes.c_char_p),
        ("readonly_retry_ms", ctypes.c_uint32),
    ]


class NvecdSearchResultItem(ctypes.Structure):
    _fields_ = [("id", ctypes.c_char_p), ("score", ctypes.c_float)]


class NvecdSearchResponse(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_size_t),
        ("results", ctypes.POINTER(NvecdSearchResultItem)),
        ("count", ctypes.c_size_t),
        ("explain", ctypes.c_void_p),
        ("explain_count", ctypes.c_size_t),
        ("explored", ctypes.POINTER(NvecdSearchResultItem)),
        ("explored_count", ctypes.c_size_t),
        ("has_debug", ctypes.c_int),
        ("debug_mode", ctypes.c_char_p),
        ("debug_query_time_us", ctypes.c_uint64),
        ("debug_candidates", ctypes.c_uint64),
        ("debug_results", ctypes.c_uint64),
    ]


class NvecdMetadataPair(ctypes.Structure):
    _fields_ = [
        ("key", ctypes.c_char_p),
        ("value", ctypes.c_char_p),
        ("is_string", ctypes.c_int),
    ]


lib.nvecdclient_config_init.argtypes = [ctypes.POINTER(NvecdClientConfig)]
lib.nvecdclient_config_init.restype = None
lib.nvecdclient_create.restype = ctypes.c_void_p
lib.nvecdclient_create.argtypes = [ctypes.POINTER(NvecdClientConfig)]
lib.nvecdclient_destroy.argtypes = [ctypes.c_void_p]
lib.nvecdclient_destroy.restype = None
lib.nvecdclient_connect.argtypes = [ctypes.c_void_p]
lib.nvecdclient_disconnect.argtypes = [ctypes.c_void_p]
lib.nvecdclient_disconnect.restype = None
lib.nvecdclient_auth.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
lib.nvecdclient_vecset.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_float), ctypes.c_size_t
]
lib.nvecdclient_metaset.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(NvecdMetadataPair), ctypes.c_size_t
]
lib.nvecdclient_sim.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_int,
    ctypes.c_void_p,  # NULL: no options
    ctypes.POINTER(ctypes.POINTER(NvecdSearchResponse)),
]
lib.nvecdclient_free_search_response.argtypes = [ctypes.POINTER(NvecdSearchResponse)]
lib.nvecdclient_free_search_response.restype = None
lib.nvecdclient_get_last_error.argtypes = [ctypes.c_void_p]
lib.nvecdclient_get_last_error.restype = ctypes.c_char_p
lib.nvecdclient_get_last_error_code.argtypes = [ctypes.c_void_p]

config = NvecdClientConfig()
lib.nvecdclient_config_init(ctypes.byref(config))
config.host = b"127.0.0.1"
config.port = 11017
client = lib.nvecdclient_create(ctypes.byref(config))
if not client:
    raise SystemExit("client creation failed")


def fail():
    code = lib.nvecdclient_get_last_error_code(client)
    raise SystemExit(f"{code} {lib.nvecdclient_get_last_error(client).decode()}")


if lib.nvecdclient_connect(client) != 0:
    fail()
if lib.nvecdclient_auth(client, b"s3cret") != 0:
    fail()

vector = (ctypes.c_float * 4)(0.1, 0.2, 0.3, 0.4)
if lib.nvecdclient_vecset(client, b"item1", vector, 4) != 0:
    fail()
pairs = (NvecdMetadataPair * 2)(
    NvecdMetadataPair(b"category", b"books", 1),
    NvecdMetadataPair(b"active", b"true", 0),
)
if lib.nvecdclient_metaset(client, b"item1", pairs, 2) != 0:
    fail()

response = ctypes.POINTER(NvecdSearchResponse)()
if lib.nvecdclient_sim(client, b"item1", 5, NVECDCLIENT_MODE_VECTORS, None, ctypes.byref(response)) != 0:
    fail()
results = response.contents.results
for i in range(response.contents.count):
    print(results[i].id.decode(), results[i].score)
lib.nvecdclient_free_search_response(response)

lib.nvecdclient_disconnect(client)
lib.nvecdclient_destroy(client)
```

`nvecdclient_get_last_error` takes the handle, and its `restype` must be `c_char_p`; both are easy to omit and both produce a wrong answer rather than an error. A metadata value passed with `is_string` set to `0` is sent bare, so it must not be empty or contain a space or a double quote.

Other FFI layers follow the same rules: declare every signature, honour the ownership table, and read `nvecdclient_get_last_error_code(handle)` and `nvecdclient_get_last_error(handle)` immediately after a failure. The header is the reference for what a binding has to declare.
