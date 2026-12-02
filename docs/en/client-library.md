# Client library

`libnvecdclient` is a shared library that speaks the [TCP protocol](./protocol.md) over a managed connection. It ships two entry points from one binary: a C++ class returning `Expected<T, Error>`, and a C API with integer return codes suitable for FFI bindings.

## What is installed

`make install` places the library and its headers under the install prefix:

```text
<prefix>/lib/libnvecdclient.so         (libnvecdclient.dylib on macOS)
<prefix>/include/nvecd/nvecdclient.h
<prefix>/include/nvecd/nvecdclient_c.h
<prefix>/include/nvecd/utils/error.h
<prefix>/include/nvecd/utils/expected.h
<prefix>/lib/cmake/nvecd/nvecdConfig.cmake
<prefix>/lib/cmake/nvecd/nvecdTargets.cmake
```

The shared library's ABI version (`SOVERSION`) is 2: the linker records `libnvecdclient.so.2` (`libnvecdclient.2.dylib` on macOS) as the dependency. The version changes when a public C struct changes layout, and a program built against an older header has to be recompiled.

`nvecdclient.h` includes `utils/error.h` relative to itself, so the include directory to add is `<prefix>/include/nvecd`, and the header is included by its bare name.

## Building against it

With CMake, the exported target does both:

```cmake
find_package(nvecd CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE nvecd::client)
```

`nvecd::client` is an alias for the `nvecdclient` target, and it carries the include directory, so no `target_include_directories` is needed.

By hand:

```bash
c++ -std=c++17 -I /usr/local/include/nvecd main.cpp -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

For a C program, only the C header is needed and no C++ standard library flag:

```bash
cc -I /usr/local/include/nvecd main.c -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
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
config.recv_buffer_size = 65536;
```

| Field | Type | Default | Meaning |
|---|---|---|---|
| `host` | `std::string` | `"127.0.0.1"` | server hostname or IPv4 address |
| `port` | `uint16_t` | `11017` | server port |
| `timeout_ms` | `uint32_t` | `5000` | send and receive timeout |
| `recv_buffer_size` | `uint32_t` | `65536` | receive buffer size |
| `unix_socket_path` | `std::string` | `""` | Unix domain socket path |
| `readonly_retry_ms` | `uint32_t` | `0` | how long a write refused with `READONLY` (a replica, a role change or a lock-mode snapshot) is retried; 0 returns the refusal at once |

A zero `timeout_ms` or `recv_buffer_size` means "unset" and is replaced by the default, in the C++ client and the C API alike.

`timeout_ms` is the deadline for every command except `Save`, `Load` and `Verify`. A snapshot of a large store can take far longer than a query to write or read, so those three wait for their reply for at least one hour, or for `timeout_ms` when it is longer. `nvecd-cli` applies the same one-hour wait to `DUMP SAVE`, `DUMP LOAD` and `DUMP VERIFY`.

Setting `unix_socket_path` switches the transport: the client connects to that socket and ignores `host` and `port`.

```cpp
nvecd::client::ClientConfig config;
config.unix_socket_path = "/var/run/nvecd.sock";
```

`NvecdClientConfig_C` has no `unix_socket_path` field, so the C API connects over TCP only. A caller that needs a Unix socket uses the C++ API.

When the server sets `security.requirepass`, call `Auth` (or `nvecdclient_auth`) once after connecting and before the first write or admin command. Authentication belongs to the connection, so a reconnect has to repeat it.

`readonly_retry_ms` covers a primary that moves, as described in [Replication](./replication.md#clients-during-a-role-change). A command refused with the `READONLY` class (`Replica; writes go to the primary`, `Role change in progress` or `Snapshot in progress`) makes the client close the connection, wait (50 ms, doubling up to 500 ms), reconnect, repeat the last successful `Auth` and `DEBUG ON` if it was on, and resend. The refusal comes before anything is applied, so the resend cannot apply a write twice. Past the deadline the command fails with `kClientReadOnly`, and the client stays disconnected. The message ends with `(retried for <n> ms)`, `<n>` being the elapsed whole milliseconds:

```text
Still refused at the read-only retry deadline: <last failure> (retried for <n> ms)
```

Every other refusal, `LOADING` and `PERSISTENCE` included, is returned at once. Over a Unix socket the reconnect reaches the same node, so the retry only helps while that node is changing role. `SetReadOnlyRetryMs` (or `nvecdclient_set_readonly_retry_ms`) changes the value from the next command on.

## C++ API

`nvecd::client::NvecdClient` is move-constructible and move-assignable, not copyable. A moved-from instance stays valid and destructible: `IsConnected()` reports false, `Disconnect()` does nothing, and every command returns `ErrorCode::kClientNotConnected` rather than dereferencing the implementation it gave away.

### Lifecycle

| Signature | Returns |
|---|---|
| `explicit NvecdClient(ClientConfig config)` | — |
| `Expected<void, Error> Connect()` | success, or a connection error |
| `void Disconnect()` | — |
| `bool IsConnected() const` | whether a socket is open |
| `void SetReadOnlyRetryMs(uint32_t ms)` | — |

The destructor disconnects.

### Data commands

| Signature | Returns |
|---|---|
| `Expected<void, Error> Event(const std::string& ctx, const std::string& type, const std::string& id, int score = 0) const` | success or error |
| `Expected<void, Error> Vecset(const std::string& id, const std::vector<float>& vector) const` | success or error |
| `Expected<void, Error> Vecdel(const std::string& id) const` | success or error |
| `Expected<void, Error> Metaset(const std::string& id, const std::string& metadata) const` | success or error |
| `Expected<void, Error> Itemdel(const std::string& id) const` | success or error |
| `Expected<void, Error> Ctxdel(const std::string& ctx) const` | success or error |
| `Expected<std::vector<ContextState>, Error> Ctxget(const std::string& ctx) const` | the context's item states, oldest change first |

`Itemdel` sends `ITEMDEL`, which permanently deletes the item from every store; afterwards the server refuses `Vecset` and `Metaset` for that ID and drops its events. [protocol.md](./protocol.md) describes the command.

`Ctxdel` sends `CTXDEL`, which removes the context's per-item state and subtracts its contribution from co-occurrence and popularity. It succeeds whether or not the server knew the context.

`Ctxget` sends `CTXGET` and returns one `ContextState` per item the context holds, oldest change first. An unknown context yields an empty vector.

```cpp
struct ContextState {
  std::string id;         // item ID
  int score;              // state score, 0-100
  uint64_t timestamp;     // time of the last change, seconds
};
```

`type` must be exactly `"ADD"`, `"SET"` or `"DEL"`, upper case; the client rejects anything else locally with `kClientInvalidArgument` rather than sending it. For `ADD` and `SET` the score must lie in 0–100, also checked locally. `DEL` ignores `score` and omits it from the wire command.

`Metaset` takes a **string expression**, not a structured map:

```cpp
client.Metaset("item1", "category:books,active:true");
```

This is the shape TCP `METASET` accepts, and it is not the shape the HTTP `/metaset` route accepts — that route takes a JSON object under a `metadata` key. Code ported from the HTTP surface has to convert its map into `key:value,key:value` before calling this method. The expression must contain no whitespace, and an empty expression is rejected locally.

Every string argument is checked for bytes the line protocol cannot carry — NUL, CR and LF — plus whitespace where the command is whitespace-delimited. Context, item and vector IDs follow the server's identifier rule: they must be non-empty and free of whitespace and control characters, so an empty ID is rejected locally instead of silently shifting the arguments after it. Nothing else is filtered. The whitespace check rejects every whitespace byte, so a tab inside a metadata value or filter, which raw TCP carries as part of the token, is rejected locally.

### Search

```cpp
struct SearchOptions {
  std::string filter;                // metadata filter expression
  std::optional<float> min_score;    // minimum score threshold
  std::optional<bool> adaptive;      // adaptive fusion toggle; SIM and REC fusion only
  std::vector<std::string> exclude;  // item IDs to leave out of the results
  std::string diversify;             // per-value cap in "<field>:<n>" form
  bool explain = false;              // request the score breakdown (SIM and REC)
  std::string events_norm;           // "none" or "popularity" (SIM and REC)
  std::string fusion;                // "linear" or "rrf" (SIM and REC)
};

struct RecOptions {
  SearchOptions search;              // search filters and result controls
  std::optional<uint32_t> seeds;     // maximum number of seeds
  std::optional<bool> exclude_seen;  // leave the context's own items out
  std::string explore;               // exploration slots in "<ratio>:<max_popularity>" form
};
```

| Signature |
|---|
| `Expected<SimResponse, Error> Sim(const std::string& id, uint32_t top_k = 10, const std::string& mode = "fusion", const SearchOptions& options = {}) const` |
| `Expected<SimResponse, Error> Simv(const std::vector<float>& vector, uint32_t top_k = 10, const std::string& mode = "vectors", const SearchOptions& options = {}) const` |
| `Expected<SimResponse, Error> Rec(const std::string& ctx, uint32_t top_k = 10, const std::string& mode = "fusion", const RecOptions& options = {}) const` |
| `Expected<SimResponse, Error> Top(uint32_t top_k = 10, const SearchOptions& options = {}) const` |

```cpp
struct SimResultItem { std::string id; float score; };
struct SimResponse {
  std::vector<SimResultItem> results;
  std::string mode;
  std::vector<std::string> explain;  // one raw line per result, empty unless requested
  std::vector<SimResultItem> explored;  // exploration rows from REC, empty unless requested
};
```

An unset `SearchOptions` field is omitted from the command, which leaves the server's default in force. `filter` uses the grammar documented in [protocol.md](./protocol.md).

`Sim` sends `mode=<mode>` when `mode` is non-empty, and `adaptive=on|off` when `options.adaptive` is set. `Simv` sends no mode, because the wire command has none and a vector search is the only search it can run. It sends `adaptive=on|off` when set, and the server refuses it with `kClientServerError`. Its `mode` must be empty or `"vectors"`; any other value, such as `"events"` or `"fusion"`, is rejected with `kClientInvalidArgument` before anything is sent, and `SimResponse::mode` is always `"vectors"`.

An empty query vector is rejected locally with `kClientInvalidArgument`.

`exclude` is sent as one `exclude=` list joined with `|`, and `diversify` as the `diversify=` token unchanged. With `explain` set, the reply's `# EXPLAIN` lines are stored in `SimResponse::explain` as received, one per result in result order; the client does not parse them. `Simv` and `Top` forward `explain` too, and the server refuses it with `kClientServerError`.

`events_norm` and `fusion` are sent as `events_norm=` and `fusion_method=` tokens when non-empty, with the value unchanged; the client does not check it against the allowed values. `Simv` and `Top` forward them too, and the server refuses them with `kClientServerError`. [Fusion](./fusion.md) and [events and co-occurrence](./events-and-co-occurrence.md) describe what the values do. A value containing whitespace or a control character is rejected with `kClientInvalidArgument` before anything is sent, as for `filter` and `diversify`.

`Rec` sends `REC` for the context `ctx`, with `mode=<mode>` when `mode` is non-empty and `max_seeds=` and `exclude_seen=on|off` only when those fields are set. A non-empty `explore` is sent as the `explore=` token unchanged, and the reply's `# EXPLORE` rows land in `SimResponse::explored` in the order received; `results` holds the main rows only. `explored` is empty when `explore` was not sent and when the server found nothing to explore. A context with no history is an empty `results`, not an error. `Top` sends `TOP`, and its `SimResponse::mode` is always `"popularity"`. `TOP` takes neither `min_score` nor `adaptive`; the client sends them when set and the server answers `kClientServerError`, so leave them unset.

### Administration

| Signature | Returns |
|---|---|
| `Expected<void, Error> Auth(const std::string& password) const` | success, or an error on a wrong password; a password over 4096 bytes is rejected before anything is sent |
| `Expected<ServerInfo, Error> Info() const` | parsed `INFO` counters |
| `Expected<std::string, Error> GetConfig() const` | the raw `CONFIG SHOW` block |
| `Expected<SaveResult, Error> Save(const std::string& filepath = "") const` | snapshot path and completion state |
| `Expected<std::string, Error> Load(const std::string& filepath) const` | the loaded path |
| `Expected<std::string, Error> Verify(const std::string& filepath) const` | the verification response |
| `Expected<std::string, Error> DumpInfo(const std::string& filepath) const` | the raw `DUMP INFO` block |
| `Expected<std::string, Error> DumpStatus() const` | the raw `DUMP STATUS` block |
| `Expected<std::string, Error> CacheStats() const` | the raw `CACHE STATS` block |
| `Expected<void, Error> CacheClear() const` | success or error |
| `Expected<void, Error> CacheEnable() const` | success or error |
| `Expected<void, Error> CacheDisable() const` | success or error |
| `Expected<void, Error> EnableDebug() const` | success or error |
| `Expected<void, Error> DisableDebug() const` | success or error |
| `Expected<std::string, Error> SendCommand(const std::string& command) const` | the raw response line or block |

`ServerInfo` members carry the `INFO` key names:

```cpp
struct ServerInfo {
  std::string version;
  uint64_t uptime_seconds;
  uint64_t total_commands_processed;
  uint64_t failed_commands;
  uint64_t total_connections_received;
  uint64_t active_connections;
  uint64_t total_events;   // events that changed a context's state, not deduplicated or no-op ones
  uint64_t vectors;        // vectors stored
  uint64_t tracked_ids;    // IDs known to the co-occurrence index
  uint64_t contexts;       // contexts holding at least one state
  uint64_t deleted_items;                 // number of IDs on the deleted list
  uint64_t deleted_item_events_dropped;   // number of events dropped because their item was on the deleted list
};
```

`SaveResult` distinguishes the two success replies, which are two different durability guarantees:

```cpp
struct SaveResult {
  std::string filepath;   // path the server reported
  bool completed;         // true when the file is already complete and loadable
};
```

Under the default `snapshot.mode: fork`, `completed` is false and `filepath` is not readable yet — it may be missing or still hold the previous snapshot. Poll `DumpStatus()` until the writer finishes before copying or loading it. Under `snapshot.mode: lock`, `completed` is true and the file is ready when `Save` returns.

`SendCommand` is the escape hatch for commands the class does not wrap, such as `SET`, `GET` and `SHOW VARIABLES`. It returns the response with the trailing CRLF stripped and does not classify it, so a caller checks for an `ERROR` prefix itself. A command containing NUL, CR or LF is rejected locally with `kClientInvalidArgument` before any byte is sent, so one call always puts exactly one command line on the wire.

`EnableDebug` and `DisableDebug` toggle the connection's debug mode, which adds a `# DEBUG` block to every subsequent successful `SIM`, `SIMV`, `REC` and `TOP` response, after any `# EXPLAIN` and `# EXPLORE` block and before the closing `END`. The typed search methods return the results and the EXPLAIN lines and discard the DEBUG block; read its fields through `SendCommand`.

### Error handling

Every method returns `nvecd::utils::Expected<T, nvecd::utils::Error>`. It is contextually convertible to `bool`, `*result` and `result->` reach the value, and `result.error()` reaches the error.

```cpp
auto result = client.Sim("item1", 10, "fusion");
if (!result) {
  std::cerr << result.error().message() << '\n';        // human-readable text
  std::cerr << static_cast<int>(result.error().code()); // numeric ErrorCode
  return;
}
for (const auto& item : result->results) {
  std::cout << item.id << ' ' << item.score << '\n';
}
```

`Error::to_string()` renders both together, in the form `[Connection failed (7001)] Connection failed: Connection refused`.

Five error sources are distinguishable by code:

| Range | Source |
|---|---|
| `kClientInvalidArgument` (7009), `kClientAlreadyConnected` (7006) | the client rejected the call without sending anything; 7006 is `Connect` on a handle that is already connected |
| `kClientNotConnected` (7000), `kClientConnectionFailed` (7001), `kClientSendFailed` (7002), `kClientReceiveFailed` (7003), `kClientTimeout` (7005), `kClientConnectionClosed` (7008) | transport |
| `kClientServerError` (7010) | the server answered `ERROR`; the message is the server's text |
| `kClientProtocolError` (7011) | the response did not have the expected shape |
| `kClientReadOnly` (7012) | the server kept refusing the command as a replica, during a role change or during a lock-mode snapshot until `readonly_retry_ms` ran out; the client is disconnected |

A server-side error keeps the connection usable; a transport error does not, and the client disconnects itself. A protocol error found while a reply is still arriving — the server closing before the reply is complete, or a reply over the 64 MiB limit — also disconnects, because the stream position of the next reply is lost.

### A complete example

```cpp
#include <iostream>
#include <vector>

#include <nvecdclient.h>

int main() {
  nvecd::client::ClientConfig config;
  config.host = "127.0.0.1";
  config.port = 11017;

  nvecd::client::NvecdClient client(config);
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
  client.Metaset("item1", "category:books,active:true");
  client.Event("user_alice", "ADD", "item1", 90);

  nvecd::client::SearchOptions options;
  options.filter = "category:books";
  options.min_score = 0.5F;
  auto results = client.Sim("item1", 5, "vectors", options);
  if (!results) {
    std::cerr << results.error().message() << '\n';
    return 1;
  }
  for (const auto& item : results->results) {
    std::cout << item.id << ' ' << item.score << '\n';
  }
  return 0;
}
```

## C API

`nvecdclient_c.h` wraps the same implementation behind an opaque `NvecdClient_C*`. It is the surface FFI bindings use.

Every function returns `0` on success and `-1` on failure, except `nvecdclient_save`, which also returns `1`, and the query and free functions noted below. No function throws across the boundary: an unexpected exception is caught at the wrapper and turned into the same failure code.

### Lifecycle

```c
NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);
void           nvecdclient_destroy(NvecdClient_C* client);
int            nvecdclient_connect(NvecdClient_C* client);
void           nvecdclient_disconnect(NvecdClient_C* client);
int            nvecdclient_is_connected(const NvecdClient_C* client);
int            nvecdclient_set_readonly_retry_ms(NvecdClient_C* client, uint32_t ms);
```

```c
typedef struct {
  const char* host;
  uint16_t    port;
  uint32_t    timeout_ms;
  uint32_t    recv_buffer_size;
} NvecdClientConfig_C;
```

`nvecdclient_create` returns `NULL` when `config` is `NULL` or allocation fails. Each field falls back to its default when it is `NULL` or zero: `"127.0.0.1"`, `11017`, `5000`, `65536`. The struct is copied, so the caller may free it immediately. `nvecdclient_is_connected` returns `1` or `0`.

The handle owns the connection; `nvecdclient_destroy` disconnects and frees it. Passing `NULL` to any function returns the failure code rather than crashing, and `nvecdclient_destroy(NULL)` is a no-op.

### Data commands

```c
int nvecdclient_event(NvecdClient_C* client, const char* ctx, const char* type,
                      const char* id, int score);
int nvecdclient_vecset(NvecdClient_C* client, const char* id,
                       const float* vector, size_t dimension);
int nvecdclient_vecdel(NvecdClient_C* client, const char* id);
int nvecdclient_metaset(NvecdClient_C* client, const char* id, const char* metadata);
int nvecdclient_itemdel(NvecdClient_C* client, const char* id);
int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);
int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);
```

`type` is `"ADD"`, `"SET"` or `"DEL"`; `score` is ignored for `"DEL"`. `vector` points at `dimension` floats and is copied before the call returns.

`metadata` is the same string expression the C++ `Metaset` takes — `"category:books,active:true"` — not JSON. A binding that mirrors the HTTP `/metaset` route's object argument has to flatten it first.

`nvecdclient_itemdel` sends `ITEMDEL` and returns `0` whether or not the server knew the ID.

`nvecdclient_ctxdel` sends `CTXDEL` and returns `0` whether or not the server knew the context.

`nvecdclient_ctxget` sends `CTXGET` and fills `*result` with the context's states, oldest change first. An unknown context gives `count == 0` and `states == NULL`. Free the result with `nvecdclient_free_context_states`, which frees each `id`, the `states` array and the struct itself.

```c
typedef struct {
  char* id;            /* item ID */
  int score;           /* state score, 0-100 */
  uint64_t timestamp;  /* time of the last change, seconds */
} NvecdContextState_C;

typedef struct {
  NvecdContextState_C* states;  /* NULL when count is 0 */
  size_t count;
} NvecdContextStates_C;
```

### Search

```c
typedef struct {
  const char* filter;      /* NULL or "" = no filter */
  float       min_score;
  int         has_min_score;
  int         adaptive;
  int         has_adaptive;
  const char* exclude;     /* NULL or "" = none; otherwise IDs joined with '|' */
  const char* diversify;   /* NULL or "" = none; otherwise "<field>:<n>" */
  int         explain;     /* non-zero requests the score breakdown */
  const char* events_norm; /* NULL or "" = server default; "none" or "popularity" */
  const char* fusion;      /* NULL or "" = server default; "linear" or "rrf" */
} NvecdSearchOptions_C;

typedef struct {
  NvecdSearchOptions_C search;
  uint32_t             seeds;
  int                  has_seeds;
  int                  exclude_seen;
  int                  has_exclude_seen;
  const char*          explore;  /* NULL or "" = none; otherwise "<ratio>:<max_popularity>" */
} NvecdRecOptions_C;

typedef struct { char* id; float score; } NvecdSimResultItem_C;

typedef struct {
  NvecdSimResultItem_C* results;
  size_t                count;
  char*                 mode;
  char**                explain;  /* count raw lines, or NULL when not requested */
  NvecdSimResultItem_C* explored;        /* exploration rows, or NULL when there are none */
  size_t                explored_count;
} NvecdSimResponse_C;

int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k,
                    const char* mode, NvecdSimResponse_C** result);
int nvecdclient_sim_ex(NvecdClient_C* client, const char* id, uint32_t top_k,
                       const char* mode, const NvecdSearchOptions_C* options,
                       NvecdSimResponse_C** result);
int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension,
                     uint32_t top_k, const char* mode, NvecdSimResponse_C** result);
int nvecdclient_simv_ex(NvecdClient_C* client, const float* vector, size_t dimension,
                        uint32_t top_k, const char* mode,
                        const NvecdSearchOptions_C* options,
                        NvecdSimResponse_C** result);
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k,
                    const char* mode, const NvecdRecOptions_C* options,
                    NvecdSimResponse_C** result);
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k,
                    const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);
```

A `NULL` `mode` means `"fusion"` for the two `sim` functions and `"vectors"` for the two `simv` functions. The `_ex` variants add filtering; `options` may be `NULL`, and `min_score` and `adaptive` are read only when their `has_` companion is non-zero. `adaptive` reaches the wire from every function whenever `has_adaptive` is set; it takes effect for `sim_ex` and `nvecdclient_rec`, and `SIMV` and `TOP` refuse it with `kClientServerError`.

`nvecdclient_rec` treats a `NULL` `mode` as `"fusion"` and a `NULL` `options` as the server defaults; `seeds` and `exclude_seen` are read only when their `has_` companion is non-zero. `nvecdclient_top` takes the same options struct as the search functions and reports `mode` as `"popularity"`. When `explain` was requested, `explain` holds one string per result; otherwise it is `NULL`.

`events_norm`, `fusion` and `explore` are sent only when non-`NULL` and non-empty, so a zero-initialized options struct produces the same command as before these fields existed. They follow the C++ rules above: the values are not checked locally, and `SIMV` and `TOP` refuse `events_norm` and `fusion`. `explored` holds `explored_count` rows from the `# EXPLORE` block, and is `NULL` with `explored_count == 0` when the block is absent or empty.

`NvecdRecOptions_C` embeds `NvecdSearchOptions_C` by value as its first member, so the two fields added to the search struct move `seeds` and every field after it. This is why the library's `SOVERSION` is 2: a program compiled against the earlier header passes a struct the library reads at the wrong offsets.

On success `*result` receives a heap-allocated response the caller owns. Free it with `nvecdclient_free_sim_response`, which frees each `id`, the `results` array, `mode` and the response itself in one call; freeing any member individually is a double free. It frees the `explain` lines and the `explored` rows as well. On failure `*result` is set to `NULL`.

### Administration

```c
int nvecdclient_auth(NvecdClient_C* client, const char* password);
int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);
int nvecdclient_get_config(NvecdClient_C* client, char** config_str);
int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path);
int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);
int nvecdclient_verify(NvecdClient_C* client, const char* filepath, char** result_str);
int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);
int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);
int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);
int nvecdclient_cache_clear(NvecdClient_C* client);
int nvecdclient_cache_enable(NvecdClient_C* client);
int nvecdclient_cache_disable(NvecdClient_C* client);
int nvecdclient_debug_on(NvecdClient_C* client);
int nvecdclient_debug_off(NvecdClient_C* client);
```

`nvecdclient_save` is the one function with three outcomes:

| Return | Meaning |
|---|---|
| `0` | the snapshot is complete and loadable |
| `1` | a background writer was started; the file is not ready yet |
| `-1` | the save failed |

`*saved_path` is written for both success codes. A `1` means the caller polls `nvecdclient_dump_status` before touching the file. Treating `!= 0` as failure loses a successful fork-mode save; treating `>= 0` as "file ready" hands a backup script a path that does not exist yet.

`filepath` may be `NULL` for `nvecdclient_save`, which uses the server's configured default name. It is required for `load`, `verify` and `dump_info`.

Every `-1` return from a call with a non-`NULL` handle leaves a message describing that call in `nvecdclient_get_last_error`, argument-validation failures included. Out-parameters (`*result`, `*info`, `*saved_path` and the other string outputs) are set to `NULL` on every failure.

### Ownership

| Producer | Free with |
|---|---|
| `nvecdclient_create` | `nvecdclient_destroy` |
| `nvecdclient_sim`, `nvecdclient_sim_ex`, `nvecdclient_simv`, `nvecdclient_simv_ex`, `nvecdclient_rec`, `nvecdclient_top` | `nvecdclient_free_sim_response` |
| `nvecdclient_ctxget` | `nvecdclient_free_context_states` |
| `nvecdclient_info` | `nvecdclient_free_server_info` |
| `nvecdclient_get_config`, `nvecdclient_save`, `nvecdclient_load`, `nvecdclient_verify`, `nvecdclient_dump_info`, `nvecdclient_dump_status`, `nvecdclient_cache_stats` | `nvecdclient_free_string` |
| `nvecdclient_get_last_error` | do not free |

```c
void nvecdclient_free_sim_response(NvecdSimResponse_C* result);
void nvecdclient_free_context_states(NvecdContextStates_C* result);
void nvecdclient_free_server_info(NvecdServerInfo_C* info);
void nvecdclient_free_string(char* str);
```

All four accept `NULL` and do nothing with it. `nvecdclient_free_server_info` frees the `version` string and the struct.

### Error handling

```c
const char* nvecdclient_get_last_error(const NvecdClient_C* client);
```

The function takes the client handle. Calling it with no argument, or without declaring its signature to an FFI layer, is the most common way to read the wrong memory.

The returned buffer belongs to the calling thread and stays valid until that thread calls the function again; other threads using the same handle never invalidate it. Do not free it, and copy it if it has to outlive the next call. With a `NULL` handle it returns `"Invalid client handle"`. The message is the `Error::to_string()` rendering, so it carries the code:

```text
[Connection failed (7001)] Connection failed: Connection refused
```

A message is recorded only on failure, so read it immediately after a `-1`.

### A complete example

```c
#include <stdio.h>
#include <nvecdclient_c.h>

int main(void) {
  NvecdClientConfig_C config = {0};
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient_C* client = nvecdclient_create(&config);
  if (client == NULL) {
    fprintf(stderr, "client creation failed\n");
    return 1;
  }

  if (nvecdclient_connect(client) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
    nvecdclient_destroy(client);
    return 1;
  }

  const float vector[4] = {0.1f, 0.2f, 0.3f, 0.4f};
  if (nvecdclient_vecset(client, "item1", vector, 4) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }
  nvecdclient_metaset(client, "item1", "category:books,active:true");

  NvecdSearchOptions_C options = {0};
  options.filter = "category:books";
  options.min_score = 0.5f;
  options.has_min_score = 1;

  NvecdSimResponse_C* result = NULL;
  if (nvecdclient_sim_ex(client, "item1", 5, "vectors", &options, &result) == 0) {
    for (size_t i = 0; i < result->count; ++i) {
      printf("%s %f\n", result->results[i].id, result->results[i].score);
    }
    nvecdclient_free_sim_response(result);
  } else {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
  return 0;
}
```

## Thread safety

One handle may be used from several threads at once, on both APIs. Commands on a handle are serialized internally, and the C handle's error slot is synchronized, so no call observes a torn or freed error message.

Serialized is not parallel: a slow command delays the ones queued behind it. Throughput across threads comes from several handles, each with its own connection, not from sharing one.

Handle creation and destruction are not synchronized. No call may be in flight when `nvecdclient_destroy` runs, and on the C++ side no call may be in flight while the object is moved from or destroyed.

## Connection reuse

Connecting costs a TCP handshake and, when `security.requirepass` is set, an `AUTH` round trip. A handle held open across requests pays neither again, so a long-lived handle — or a small pool of them — is the shape to build on, rather than connect-per-request.

`IsConnected()` reports the local socket state, not reachability: a server that has gone away since the last command is discovered by the next command failing with a transport error. Reconnecting means `Connect()` again on the same handle, followed by `Auth` if the server requires it.

A transport failure disconnects the handle, so a retry loop calls `Connect()` before retrying the command. A server-side `ERROR` leaves the connection usable and needs no reconnect.

## Python binding with ctypes

The C API is callable from `ctypes` directly. Declaring `argtypes` and `restype` for every function used is not optional on 64-bit platforms: without them `ctypes` assumes `int` returns and truncates pointers.

The `Structure` definitions below repeat the C structs field for field, in the same order, and nothing checks them against the library. Load the library by its versioned name, as the example does: when only a library with a different ABI version is installed, loading then fails instead of the old definitions calling into it. When upgrading the library to a new `SOVERSION`, update the `Structure` definitions and the name together.

```python
import ctypes

lib = ctypes.CDLL("/usr/local/lib/libnvecdclient.so.2")  # libnvecdclient.2.dylib on macOS


class NvecdClientConfig(ctypes.Structure):
    _fields_ = [
        ("host", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("timeout_ms", ctypes.c_uint32),
        ("recv_buffer_size", ctypes.c_uint32),
    ]


class NvecdSimResultItem(ctypes.Structure):
    _fields_ = [("id", ctypes.c_char_p), ("score", ctypes.c_float)]


class NvecdSimResponse(ctypes.Structure):
    _fields_ = [
        ("results", ctypes.POINTER(NvecdSimResultItem)),
        ("count", ctypes.c_size_t),
        ("mode", ctypes.c_char_p),
        ("explain", ctypes.POINTER(ctypes.c_char_p)),
        ("explored", ctypes.POINTER(NvecdSimResultItem)),
        ("explored_count", ctypes.c_size_t),
    ]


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
lib.nvecdclient_metaset.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
lib.nvecdclient_sim.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_char_p,
    ctypes.POINTER(ctypes.POINTER(NvecdSimResponse)),
]
lib.nvecdclient_free_sim_response.argtypes = [ctypes.POINTER(NvecdSimResponse)]
lib.nvecdclient_free_sim_response.restype = None
lib.nvecdclient_get_last_error.argtypes = [ctypes.c_void_p]
lib.nvecdclient_get_last_error.restype = ctypes.c_char_p

config = NvecdClientConfig(
    host=b"127.0.0.1", port=11017, timeout_ms=5000, recv_buffer_size=65536
)
client = lib.nvecdclient_create(ctypes.byref(config))
if not client:
    raise SystemExit("client creation failed")

if lib.nvecdclient_connect(client) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
if lib.nvecdclient_auth(client, b"s3cret") != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())

vector = (ctypes.c_float * 4)(0.1, 0.2, 0.3, 0.4)
if lib.nvecdclient_vecset(client, b"item1", vector, 4) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
lib.nvecdclient_metaset(client, b"item1", b"category:books,active:true")

response = ctypes.POINTER(NvecdSimResponse)()
if lib.nvecdclient_sim(client, b"item1", 5, b"vectors", ctypes.byref(response)) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
for i in range(response.contents.count):
    item = response.contents.results[i]
    print(item.id.decode(), item.score)
lib.nvecdclient_free_sim_response(response)

lib.nvecdclient_disconnect(client)
lib.nvecdclient_destroy(client)
```

`nvecdclient_get_last_error` takes the handle, and its `restype` must be `c_char_p`; both are easy to omit and both produce a wrong answer rather than an error. The metadata argument is the flat `key:value,key:value` byte string, not a `dict`.

Other FFI layers follow the same rules: declare every signature, honour the ownership table, and read `nvecdclient_get_last_error(handle)` immediately after a failure. The header is the reference for what a binding has to declare.
