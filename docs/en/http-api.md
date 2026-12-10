# HTTP API

The HTTP server exposes the data, search, cache and snapshot commands of the [TCP protocol](./protocol.md) as JSON routes, plus health probes and a Prometheus scrape endpoint. `AUTH`, the runtime-variable commands (`SET`, `GET`, `SHOW VARIABLES`), `CONFIG HELP` and `CONFIG VERIFY` have no HTTP route. It is disabled by default and is enabled with `api.http.enabled`.

## Enabling the server

```yaml
api:
  http:
    enabled: true
    bind: "127.0.0.1"
    port: 8080
    timeout_sec: 5
network:
  allow_cidrs:
    - "127.0.0.1/32"
```

The listener checks the source address when it accepts a connection: an address in neither `network.allow_cidrs` nor `network.monitoring_allow_cidrs` is answered `403` before any request is read, and disconnected. An address only in `network.monitoring_allow_cidrs` is checked per route and answered `403` on every route outside the six it admits. An empty `allow_cidrs` denies every address outside `monitoring_allow_cidrs`; the server logs the warning `network_acl_empty` once at startup and tags the refusal lines it logs with the reason `allow_cidrs_empty` (see [Performance](./performance.md#info) for how often a refusal is logged). Request bodies are capped at `performance.max_query_bytes`, concurrent connections at `performance.max_connections` and `performance.max_connections_per_ip`, and, when `api.rate_limiting.enabled` is set, requests are token-bucketed per client address.

A connection counts against both connection limits from the moment it is accepted until it closes, including while it waits idle between requests. HTTP connections draw on the same budget as TCP and Unix-socket connections, and an address's TCP and HTTP connections share its per-address count. `/health/*` and `/metrics` draw on that budget too, so a caller that leaves connections open on either port can make them answer `503`; size `performance.max_connections` with the monitoring connections included. A connection carries any number of requests. An idle keep-alive connection holds no worker thread and is closed after `performance.connection_timeout_sec`. The server does not close a connection that keeps sending reads, so a caller that has to move its reads to another node, behind a layer-4 load balancer or after a role change, opens a new connection itself.

All request bodies are JSON, and a `POST` that carries a body must declare `Content-Type: application/json` (see [Content type](#content-type)). Every JSON response is served as `application/json` except `/metrics`.

A request that times out on the client side may still be applied. The server handles a request once it has read it and does not undo a write because the client gave up or the connection dropped before the reply arrived, so a timeout means the outcome is unknown. `POST /event` with `SET` or `DEL` can be sent again with the same `timestamp`. An `ADD` sent again is counted twice unless the first copy is still inside `events.dedup_window_sec`; read the context with `GET /ctxget` before deciding. The same applies to the TCP protocol, described in [protocol.md](./protocol.md).

## Route table

| Method | Path | TCP counterpart | Privilege |
|---|---|---|---|
| `POST` | `/event` | `EVENT` | write |
| `POST` | `/events` | `EVENT`, once per item | write |
| `POST` | `/vecset` | `VECSET` | write |
| `POST` | `/vecdel` | `VECDEL` | write |
| `POST` | `/metaset` | `METASET` | write |
| `POST` | `/itemdel` | `ITEMDEL` | write |
| `POST` | `/ctxdel` | `CTXDEL` | write |
| `GET` | `/ctxget` | `CTXGET` | read |
| `POST` | `/sim` | `SIM` | read |
| `POST` | `/simv` | `SIMV` | read |
| `POST` | `/rec` | `REC` | read |
| `POST` | `/top` | `TOP` | read |
| `GET` | `/info` | `INFO` | read |
| `GET` | `/config` | `CONFIG SHOW` | read |
| `GET` | `/cache/stats` | `CACHE STATS` | read |
| `POST` | `/cache/clear` | `CACHE CLEAR` | write |
| `POST` | `/cache/enable` | `CACHE ENABLE` | write |
| `POST` | `/cache/disable` | `CACHE DISABLE` | write |
| `POST` | `/dump/save` | `DUMP SAVE` | admin |
| `POST` | `/dump/load` | `DUMP LOAD` | admin |
| `GET` | `/dump/verify` | `DUMP VERIFY` | admin |
| `GET` | `/dump/info` | `DUMP INFO` | admin |
| `GET` | `/dump/status` | `DUMP STATUS` | admin |
| `GET` | `/replication/status` | `REPLICATION STATUS` | read |
| `POST` | `/replication/follow` | `REPLICATION FOLLOW` | admin |
| `POST` | `/replication/promote` | `REPLICATION PROMOTE` | admin |
| `POST` | `/replication/handover` | `REPLICATION HANDOVER` | admin |
| `GET` | `/health` | — | none |
| `GET` | `/health/live` | — | none |
| `GET` | `/health/ready` | — | none |
| `GET` | `/health/detail` | — | none |
| `GET` | `/health/primary` | — | none |
| `GET` | `/metrics` | — | none |

A path that is not in this table is answered `404`. A path in the table reached with another method is answered `405`; see [Methods](#methods). `DEBUG ON` and `DEBUG OFF` are properties of one connection and exist on TCP only.

The replication routes, their request bodies and their reply objects are described in the [HTTP section of replication.md](./replication.md#http).

Each route declares the TCP command it is the HTTP form of, and that single declaration decides both its privilege and which per-command counter the request lands in, so the two surfaces cannot drift apart on either. A request to a command route that is refused with `403` or `429` before routing still counts as one failed command of that route's group. Every request refused with `403` or `429` there, on a command route or not, also counts in `requests_refused_acl` or `requests_refused_rate_limit`. A connection refused when it is accepted, by a connection limit or because its address is in neither `network.allow_cidrs` nor `network.monitoring_allow_cidrs`, has sent no request and is not counted, as on TCP. A path outside the table, and the health and metrics endpoints, are not commands and are not counted in `failed_commands` or the per-command counters.

## Authentication

When `security.requirepass` is empty, every route is open. When it is set, the write and admin routes require credentials on each request; the read routes and the probe endpoints stay open, matching the TCP privilege split.

`GET /ctxget` is a read route and is served without credentials, like `POST /rec`, whose `explain` names the seed items drawn from the same states.

These routes are gated: `POST /event`, `POST /events`, `POST /vecset`, `POST /vecdel`, `POST /metaset`, `POST /itemdel`, `POST /ctxdel`, `POST /cache/clear`, `POST /cache/enable`, `POST /cache/disable`, `POST /dump/save`, `POST /dump/load`, `GET /dump/verify`, `GET /dump/info`, `GET /dump/status`, `POST /replication/follow`, `POST /replication/promote`, `POST /replication/handover`.

Two credential forms are accepted:

```bash
curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Authorization: Bearer s3cret' \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4]}'

curl -X POST http://127.0.0.1:8080/vecset \
  -u ignored:s3cret \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4]}'
```

With `Basic`, the username is ignored and only the password is compared, mirroring TCP `AUTH`, which validates the password alone. Both comparisons are constant-time. A request without an `Authorization` header is answered `NOAUTH`; any other header that is not the right Bearer or Basic credential, a wrong scheme included, is answered `WRONGPASS`:

```json
{"code":"NOAUTH","error":"Authentication required"}
```

```json
{"code":"WRONGPASS","error":"Invalid password"}
```

Both carry status `401` and the header `WWW-Authenticate: Bearer realm="nvecd"`. The check runs before the handler reads any state or assembles any body. These refusals are logged as `request_rejected_auth` with their token in `code` (see [Performance](./performance.md#info) for how often a refusal is logged).

## Request conventions

### Methods

`GET` routes also answer `HEAD`, with the status and headers of the `GET` and an empty body. Any other method on a path in the route table is answered `405` with an `Allow` header and the body below. This covers PUT, PATCH, DELETE, TRACE and CONNECT, `HEAD` on a `POST` route, `POST` on a `GET` route and `GET` on a `POST` route, and `OPTIONS` when CORS is disabled:

```json
{"code":"SYNTAX","error":"Method Not Allowed"}
```

| Routes | `Allow` |
|---|---|
| `GET` routes, including the health probes and `/metrics` | `GET, HEAD` |
| `POST` routes | `POST` |

When `api.http.cors_enabled` is true, `, OPTIONS` is appended to both values. A path outside the table is `404` with `{"code":"NOTFOUND","error":"Not Found"}` whatever the method.

The address check runs first: an address in neither allow-list gets `403` when it connects, and an address only in `network.monitoring_allow_cidrs` gets `403` for a wrong method on a route it is not admitted to. A `405` is answered without an authentication check and is not counted as a command.

### Content type

A `POST` command route with a non-empty body requires a `Content-Type` whose media type is `application/json`. The comparison is case-insensitive and parameters are allowed, so `application/json; charset=utf-8` and `Application/JSON` both pass. Anything else, including a missing header, is `415`:

```json
{"code":"SYNTAX","error":"Content-Type must be application/json"}
```

The check runs after authentication and before the handler, and a `415` counts as one failed command. An empty body needs no header: the body-optional routes (`/cache/clear`, `/cache/enable`, `/cache/disable`, `/dump/save`, `/replication/promote`) then run as with an empty object, and a route that requires a body is `400` with `Invalid JSON body`. `GET` routes ignore the body and the `Content-Type` entirely.

A request with a `Content-Encoding` header is also `415`, whatever the value, with or without a body and on `GET` routes too: the server decodes no content coding. It is answered `{"code":"SYNTAX","error":"Unsupported Media Type"}` after the address check and the rate limit, before authentication, and on a command route counted as one failed command.

### Query strings

Arguments of a `GET` command route travel in the query string; a `POST` route takes its arguments in the JSON body only.

- A `POST` command route refuses any query string with `400` and `Unknown field: <key>`, naming the first key in request order. The check runs after the `415` check.
- A `GET` command route accepts only the keys it declares: `ctx` on `/ctxget`, `filepath` on `/dump/info` and `/dump/verify`. `/info`, `/config`, `/cache/stats`, `/dump/status` and `/replication/status` take none and refuse every key.
- Keys are checked in request order. A key the route does not declare is `Unknown field: <key>`, a key given twice, even with the same value, is `Field given more than once: <key>`, and a required parameter that is absent or empty is `Missing query parameter: <name>`. All three are class `SYNTAX`.
- Keys and values are percent-decoded. A `%` not followed by two hexadecimal digits is `Invalid percent-encoding in query string`. A `+` stays a `+` and is not turned into a space.
- The monitoring routes (`/health`, `/health/live`, `/health/ready`, `/health/detail`, `/health/primary` and `/metrics`) ignore the query string.

`ctx` and `filepath` therefore appear in the request line, which access logs and every proxy on the way record. Do not put a secret in either.

## Status codes

| Status | Condition |
|---|---|
| `200` | success |
| `204` | CORS preflight (`OPTIONS`) |
| `400` | malformed JSON, a body that is not a JSON object, an unknown field, missing or mistyped field, an unknown, repeated or missing query parameter, a malformed query string, `top_k` outside 1–`similarity.max_top_k` (however large), `min_score` or a vector component beyond the float range, dimension mismatch, invalid filter, invalid event score, an item or context ID that is empty or carries whitespace or a control character, snapshot path traversal, an `events` batch longer than 1000 items, an `exclude`, `diversify`, `max_seeds`, `explain`, `events_norm`, `fusion_method` or `explore` value the matching TCP option rejects; a message the HTTP layer cannot read (a malformed request line or header, an invalid `Content-Length`, a `Transfer-Encoding` alongside a non-zero `Content-Length` or whose last coding is not `chunked`, a missing, repeated or invalid `Host`, an unparsable `Accept`, a body that ends early or whose chunked framing does not parse), answered `{"code":"SYNTAX","error":"Bad Request"}` after the address check and the rate limit, before authentication, and on a command route counted as one failed command |
| `401` | credentials missing (`NOAUTH`) or wrong (`WRONGPASS`) on a gated route, with `WWW-Authenticate: Bearer realm="nvecd"` |
| `403` | source address outside `network.allow_cidrs` and `network.monitoring_allow_cidrs` (answered on connect), source address only in `network.monitoring_allow_cidrs` on a route other than `GET /health`, `/health/live`, `/health/ready`, `/health/detail`, `/health/primary` and `/metrics`, or a permission-denied error from a handler |
| `404` | unknown route; a snapshot or configuration file not found. A search for an unknown item or context answers `200` with no results |
| `409` | a snapshot save or load while another snapshot operation is running; `/dump/load` on a replica; a refused replication command (`follow refused`, `handover rejected`, a role change already running, an invalid state, `replication is not enabled`, for follow, promote and handover only) |
| `410` | a `VECSET` or `METASET` on an item ID that `ITEMDEL` deleted |
| `405` | a known path reached with a method it does not take (see [Methods](#methods)) |
| `413` | request body larger than `performance.max_query_bytes` or request target longer than 8192 bytes, answered `{"code":"TOOLARGE","error":"Request too large"}` |
| `415` | a `POST` body without `Content-Type: application/json` (see [Content type](#content-type)), or a request with a `Content-Encoding` header (see [Content type](#content-type)) |
| `416` | a request with a `Range` header, whatever its value: no route serves byte ranges. Answered `{"code":"SYNTAX","error":"Range Not Satisfiable"}` after the address check and the rate limit, before authentication, and on a command route counted as one failed command |
| `422` | a snapshot file that exists but cannot be loaded, verified or inspected (unreadable, corrupt or an unsupported version) |
| `429` | rate limit exceeded, with `Retry-After: 1` |
| `500` | any other handler error |
| `501` | a `Transfer-Encoding` that ends in `chunked` but lists another coding before it (`gzip, chunked`) or comes in more than one header line, answered `{"code":"SYNTAX","error":"Not Implemented"}` after the address check and the rate limit, before authentication, and on a command route counted as one failed command |
| `502` | `/replication/follow` could not reach the primary (`cannot connect`) |
| `503` | a refusal of class `LOADING`, `READONLY`, `PERSISTENCE`, `SERVER_BUSY` or `SHUTDOWN` (see [Refusals by server state](#refusals-by-server-state)); `Retry-After: 1` is set on `LOADING`, `READONLY` and `SERVER_BUSY` only |
| `504` | `/replication/handover` timed out or ended unresolved |
| `507` | a write that grows the data while the node is at `memory.limit_mb` (`NOMEMORY`) |

Handler errors are mapped from the typed error code rather than sniffed from a message, so the same failure produces the same status on every route. Domain errors map as follows: item and file not-found conditions to `404`; argument, parsing, dimension, `top_k` and event-score errors to `400`; permission-denied to `403`; a concurrent snapshot operation to `409`; a registration write to an item `ITEMDEL` deleted to `410`; an unusable snapshot file to `422`; WAL write, rotation and not-open errors and a snapshot operation refused during shutdown to `503`; everything else to `500`.

A body that is not valid JSON is `Invalid JSON body`, and one that is valid JSON but not an object is `Request body must be a JSON object`. A body field the route does not take is rejected with `400` rather than ignored, on every route, search routes included: `Unknown field: <name>`. A nested object names a member with a dotted path, such as `Unknown field: diversify.x`. A member that appears twice in one object is `Field given more than once: <name>`, again with the dotted path of the repeated member (`top_k`, `diversify.limit`, `filter.price.gt`, `metadata.zip`) and the first duplicate in document order; inside an element of `events` the name is the member alone, such as `score`. A required field that is absent is `Missing field: <name>`, with a dotted path for a nested one: `Missing field: diversify.limit`, `Missing field: explore.ratio`. These shape errors are class `SYNTAX`; a field of the right shape with an invalid value is class `ARG`.

Enum values are case-sensitive on HTTP: `"mode":"Vectors"` is refused as an unknown mode, where the TCP option `mode=Vectors` is accepted. `type` on `POST /event` is the one exception and is read case-insensitively. Booleans are JSON booleans, never the strings the TCP surface spells as `on`, `yes` or `1`.

The refusal of `"mode":"Vectors"` reads:

```json
{"code":"ARG","error":"Invalid mode value: Vectors (must be events, vectors or fusion)"}
```

A search field the effective mode ignores is `400` with the TCP rule worded for a field: `adaptive applies only to mode fusion`, `fusion_method applies only to mode fusion` and `events_norm applies only to mode events or mode fusion`. The effective mode is `fusion` when `mode` is omitted.

Every error body is an object with two fields, `error` and `code`:

```json
{"code":"ARG","error":"Invalid mode value: zz (must be events, vectors or fusion)"}
```

`error` is the human-readable text and never repeats the token. `code` is one of the tokens below, and a client branches on it rather than on the text. `GET /dump/verify` and `GET /health/ready` are the exceptions: a corrupt snapshot returns `422` with a body that also carries `filepath` and `valid`, and a not-ready probe answers `503` with its readiness object (see below).

### Error codes

The set of tokens is closed. The same tokens lead the `ERROR <TOKEN> <text>` line on TCP (see [Error responses](./protocol.md#error-responses)).

| `code` | Status | Meaning |
|---|---|---|
| `ARG` | `400` | a value is invalid |
| `SYNTAX` | `400` | the request's shape is invalid: an unknown command, option or field, a wrong argument count or a missing required part, a duplicate, an option with no effect, an empty list element or bad quoting. On HTTP, a method (`405`), a media type or content coding (`415`), a byte range (`416`) or a transfer coding (`501`) the server does not take is also `SYNTAX`, answered with that status |
| `NOTFOUND` | `404` | the named thing does not exist |
| `GONE` | `410` | a write to a permanently deleted id |
| `NOAUTH` | `401` | authentication required |
| `WRONGPASS` | `401` | wrong password |
| `NOPERM` | `403` | not permitted: a network ACL, or a path the server must not use |
| `CONFLICT` | `409` | conflicts with the node's current replication role |
| `SNAPSHOT_BUSY` | `409` | a snapshot operation is already running |
| `CORRUPT` | `422` | the named file (snapshot, configuration) is unusable |
| `TOOLARGE` | `413` | the request exceeds a size limit |
| `RATELIMIT` | `429` | rate limited |
| `LOADING` | `503` | a snapshot is loading |
| `READONLY` | `503` | writes are refused for now: a replica, a role change or a lock-mode snapshot |
| `PERSISTENCE` | `503` | persistence failed; writes are refused until restart |
| `NOMEMORY` | `507` | memory limit reached |
| `SERVER_BUSY` | `503` | connection or worker capacity exhausted |
| `SHUTDOWN` | `503` | the server is shutting down |
| `INTERNAL` | `500` | anything else |

A request to an unknown route is `NOTFOUND`, a malformed request or a method the route does not take is `SYNTAX`, and an exception raised inside a handler is `INTERNAL`.

### Refusals by server state

Each state is refused with one `code` and one `error` text, the same as the TCP line in [Refusals by server state](./protocol.md#refusals-by-server-state). The status and the `Retry-After` header follow from the `code`. Every refusal is an error status, and the server closes the connection after it, so each one carries `Connection: close`.

| State | Status | `code` | `error` | Headers |
|---|---|---|---|---|
| Role change in progress | `503` | `READONLY` | `Role change in progress` | `Retry-After: 1`, `Connection: close` |
| Replica | `503` | `READONLY` | `Replica; writes go to the primary` | `Retry-After: 1`, `Connection: close` |
| Lock-mode snapshot | `503` | `READONLY` | `Snapshot in progress` | `Retry-After: 1`, `Connection: close` |
| Persistence failure | `503` | `PERSISTENCE` | `Writes are refused until restart` | `Connection: close` |
| Memory limit | `507` | `NOMEMORY` | `Memory limit reached; delete data or raise memory.limit_mb` | `Connection: close` |
| Snapshot load publishing | `503` | `LOADING` | `Snapshot load in progress` | `Retry-After: 1`, `Connection: close` |
| Shutdown | `503` | `SHUTDOWN` | `Server is shutting down` | `Connection: close` |
| `/dump/load` on a replica | `409` | `CONFLICT` | `DUMP LOAD is not allowed on a replica` | `Connection: close` |
| No `Authorization` header | `401` | `NOAUTH` | `Authentication required` | `WWW-Authenticate: Bearer realm="nvecd"`, `Connection: close` |
| Wrong credential | `401` | `WRONGPASS` | `Invalid password` | `WWW-Authenticate: Bearer realm="nvecd"`, `Connection: close` |
| Address in neither allow-list, on connect | `403` | `NOPERM` | `Access denied by network.allow_cidrs` | `Connection: close` |
| Address only in `network.monitoring_allow_cidrs`, per route | `403` | `NOPERM` | `Access denied by network.allow_cidrs` | `Connection: close` |
| Connection limit | `503` | `SERVER_BUSY` | `Too many connections (performance.max_connections)` | `Retry-After: 1`, `Connection: close` |
| Per-address connection limit | `503` | `SERVER_BUSY` | `Too many connections from this address (performance.max_connections_per_ip)` | `Retry-After: 1`, `Connection: close` |
| Rate limit | `429` | `RATELIMIT` | `Rate limit exceeded` | `Retry-After: 1`, `Connection: close` |
| Snapshot operation already running | `409` | `SNAPSHOT_BUSY` | `Another snapshot is already in progress` | `Connection: close` |

The two `403` rows differ in when the answer is sent. An address in neither `network.allow_cidrs` nor `network.monitoring_allow_cidrs` is answered when it connects, before any request is read, and is not counted as a command. An address only in `network.monitoring_allow_cidrs` is answered after its request, on every route other than the six it admits, and the request counts as a failed command of that route.

`Retry-After: 1` is set on the classes `READONLY`, `LOADING`, `SERVER_BUSY` and `RATELIMIT`, and on nothing else. A `503` without `Retry-After` (`PERSISTENCE`, `SHUTDOWN`) is not to be retried: `PERSISTENCE` needs a restart, and `SHUTDOWN` means this node is going away, so send the request to another node. A client decides on the `code` field, not on the status, because `503` covers both kinds.

A connection refused by a connection limit, or because its address is in neither `network.allow_cidrs` nor `network.monitoring_allow_cidrs`, is answered when it is accepted, before the request is read, with one fixed response written once without waiting, and then closed. The `403` carries no `Retry-After`:

```text
HTTP/1.1 503 Service Unavailable
Content-Type: application/json
Content-Length: <n>
Retry-After: 1
Connection: close

{"code":"SERVER_BUSY","error":"Too many connections (performance.max_connections)"}
```

The response can be lost if the peer is not reading.

## Write routes

### `POST /event`

```json
{"ctx": "user_alice", "id": "item1", "type": "ADD", "score": 100, "timestamp": 1730000000}
```

| Field | Type | Required | Notes |
|---|---|---|---|
| `ctx` | string | yes | context ID |
| `id` | string | yes | item ID |
| `type` | string | yes | `ADD`, `SET` or `DEL`, case-insensitive |
| `score` | integer | for `ADD` and `SET` | must be an integer, not a float; range 0–100 |
| `timestamp` | unsigned integer | no | epoch seconds; when omitted or `0`, the server's clock, or for `SET` and `DEL` the state's timestamp when that is later |

```json
{"status":"ok"}
```

A float `score` is rejected rather than truncated, so the integer contract matches TCP.

### `POST /events`

```json
{"events": [
  {"ctx": "user_alice", "id": "item1", "type": "ADD", "score": 100},
  {"ctx": "user_alice", "id": "item2", "type": "ADD", "score": 101},
  {"ctx": "user_alice", "id": "item2", "type": "SET", "score": 0, "timestamp": 1730000100}
]}
```

Sends several events in one request. Each element of `events` takes the fields of `POST /event`; an element that is not an object is `Request body must be a JSON object` in its entry of `results`. The body takes no other top-level field.

```json
{"accepted":2,"rejected":1,"results":[{"status":"ok"},{"code":"ARG","error":"Score must be in range [0, 100], got 101","status":"error"},{"status":"ok"}],"status":"ok"}
```

The envelope is checked before any element is applied. A body that is not a JSON object, carries a top-level field other than `events`, or whose `events` is missing, not an array or longer than 1000 elements is `400`, and no event is applied: `Missing field: events`, `Field 'events' must be an array` or `events accepts at most 1000 items, got <n>`. An empty array is a valid batch: the answer is `200` with `accepted` and `rejected` at 0 and an empty `results`, so a sender does not need a branch for "nothing to send". A server that is loading, in a lock-mode save or latched after a persistence failure answers `503` before reading the body, with nothing applied either.

Past those checks, the elements are applied one at a time, in order, and the response is `200` whatever the elements did. Each element is exactly one `POST /event`: it gets its own state check and snapshot access, and an element that changes the event store is logged as its own WAL record. `results` holds one entry per element in the same order: `{"status":"ok"}`, or `{"code":"<TOKEN>","error":"<message>","status":"error"}` with the message and token `POST /event` would have returned. A lock-mode save or a persistence latch that starts partway through the batch therefore fails the remaining elements one by one, each with that refusal's message and token in its entry (`READONLY` for the save, `PERSISTENCE` for the latch), while the elements before it stay applied. An event the deduplication window drops, an event that changes no state and an event for a deleted item all count as `ok`. A failed element does not stop the ones after it, and the batch is not atomic: a concurrent search can see part of it applied.

The rate limiter counts the request once. Statistics count each element as one `EVENT`, so the `event` entry of `commandstats` grows by the batch size; a request refused as a whole, including one without credentials, counts as one failed `EVENT`.

### `POST /vecset`

```json
{"id": "item1", "vector": [0.1, 0.2, 0.3, 0.4], "metadata": {"category": "books", "price": 19, "active": true}}
```

| Field | Type | Required | Notes |
|---|---|---|---|
| `id` | string | yes | item ID |
| `vector` | array of numbers | yes | every element must be finite and within float range |
| `metadata` | object | no | values may be string, integer, float or boolean; keys must not be empty; an integer beyond the signed 64-bit range is stored as a double, as TCP stores the same spelling. Omitted, it leaves the item's metadata unchanged; `{}` clears it; a non-empty object replaces it |

```json
{"dimension":4,"status":"ok"}
```

`dimension` echoes the length of the stored vector. Unlike TCP `VECSET`, this route can attach metadata in the same request.

### `POST /vecdel`

```json
{"id": "item1"}
```

```json
{"status":"ok"}
```

The ID is read from the JSON body only. A missing `id`, or one that is empty or carries whitespace or a control character, is `400`; an unknown ID answers `200` with `{"status":"ok"}` and writes nothing to the WAL, so the delete is idempotent. The item's metadata stays; `POST /itemdel` removes everything.

### `POST /metaset`

```json
{"id": "item1", "metadata": {"category": "books", "price": 19, "active": true}}
```

```json
{"status":"ok"}
```

`metadata` is a structured JSON object here, not the `key:value,key:value` string that TCP `METASET` and the client library take. `{"id":"item1","metadata":{}}` clears the item's metadata, as `METASET <id>` does over TCP. A value that is not a string, number or boolean is `Field 'metadata.<key>' must be a string, number or boolean`, and a number that is not finite is `Field 'metadata.<key>' must be a finite number`. JSON types are kept, so `"007"` is stored as a string. An `id` that is empty or carries whitespace or a control character is `400`. The item needs no vector. An `id` that `ITEMDEL` deleted is `410` with `Item is deleted: <id>`.

### `POST /itemdel`

```json
{"id": "flange"}
```

```json
{"status":"ok"}
```

Permanently deletes the item from every store, as TCP `ITEMDEL` does; [protocol.md](./protocol.md) lists what is removed and how each command treats the ID afterwards. The response is the same for an ID nvecd never knew and for one already deleted. As on `POST /vecdel`, the ID is read from the JSON body only. A missing `id`, or one that is empty or carries whitespace or a control character, is `400`.

### `POST /ctxdel`

```json
{"ctx": "user_alice"}
```

```json
{"status":"ok"}
```

Forgets a context, as TCP `CTXDEL` does: it subtracts what the context's states contributed to co-occurrence and popularity, then removes them. The response is the same for a context nvecd never knew and for one already removed, and an unknown context is not written to the WAL, so repeating the call is safe. A known context is logged to the WAL first. [events-and-co-occurrence.md](./events-and-co-occurrence.md#retraction) states what the subtraction covers and what it cannot reach; the cost grows with the square of the number of states in the context. As on `POST /itemdel`, the value is read from the JSON body only. A missing `ctx`, or one that is empty or carries whitespace or a control character, is `400`.

## Read routes

### `GET /ctxget`

```bash
curl 'http://127.0.0.1:8080/ctxget?ctx=user_alice'
```

```json
{"count":2,"ctx":"user_alice","states":[{"id":"item1","score":100,"timestamp":1730000000},{"id":"item2","score":0,"timestamp":1730000100}],"status":"ok"}
```

The HTTP form of `CTXGET`. The context is taken from the `ctx` query parameter; the route has no body. A context the server does not know answers `200` with `"count":0` and `"states":[]`. `states` is ordered by the time of the last change, oldest first, and lists states at score 0. The response carries `Cache-Control: no-store`, so no cache between the server and the caller keeps a user's history. A missing `ctx` is `400` with `Missing query parameter: ctx`, and the other query rules are in [Query strings](#query-strings). The context travels in the request line, so it appears in access and proxy logs. While a snapshot load is publishing the route answers `503`.

## Search routes

### `POST /sim`

```json
{"id": "item1", "top_k": 3, "mode": "vectors", "filter": "category:books", "min_score": 0.1,
 "exclude": ["item9"], "diversify": {"field": "author", "limit": 2}, "explain": false}
```

| Field | Type | Required | Default |
|---|---|---|---|
| `id` | string | yes | — |
| `top_k` | integer | no | `similarity.default_top_k` |
| `mode` | string | no | `fusion`; one of `events`, `vectors`, `fusion` |
| `filter` | string or object | no | no filter |
| `min_score` | finite number | no | no cut |
| `adaptive` | boolean | no | the server's `similarity.adaptive_fusion`; mode `fusion` only |
| `exclude` | array of strings | no | nothing excluded |
| `diversify` | object `{"field": string, "limit": integer}` | no | no cap |
| `explain` | boolean | no | `false` |
| `events_norm` | string | no | `none`; one of `none`, `popularity`; mode `events` or `fusion` only |
| `fusion_method` | string | no | `linear`; one of `linear`, `rrf`; mode `fusion` only |

```json
{"count":1,"mode":"vectors","results":[{"id":"item3","score":0.9333}],"status":"ok"}
```

`count` is the number of entries in `results` after `min_score` has been applied. Scores are rounded to four decimal places, the same precision the TCP surface renders.

With `"explain": true`, each result carries an `explain` object holding the components the TCP `# EXPLAIN` block prints for that row. A component its source did not supply is absent, and every numeric component is rounded to four decimal places, as `score` is:

```json
{"id": "item1", "top_k": 1, "mode": "fusion", "explain": true}
```

```json
{"count":1,"mode":"fusion","results":[{"explain":{"event_score":10000.0,"event_score_normalized":1.0,"event_weight":0.4,"vector_score":0.994,"vector_score_normalized":1.0,"vector_weight":0.6},"id":"item7","score":1.0}],"status":"ok"}
```

`top_k` must be positive and must not exceed `similarity.max_top_k`; both violations are `400` with the message TCP gives for the same value, and a value outside the integer range is rejected rather than wrapped. A `min_score` beyond the float range is `400`. Without `min_score` no row is cut and rows with a negative score are returned; `"min_score":0.0` keeps rows with a score of 0 or more. A `filter` string uses the same grammar and the same [quoting](./protocol.md#quoting) as the TCP `filter=` option — `=`, `:`, `!=`, `>`, `<`, `>=`, `<=`, `in(a|b|c)` and `nin(a|b|c)` — documented in [protocol.md](./protocol.md), and keeps any whitespace as part of the field or value; `filter` can also be an object, described under [Typed filter](#typed-filter). `exclude`, `diversify`, `explain`, `events_norm` and `fusion_method` follow the TCP options of the same names. `explore` belongs to `POST /rec` and is `400` here as `Unknown field: explore`. `exclude` is an array, so an ID containing `|` can be excluded here, and an empty array excludes nothing, as an empty TCP list does; the list holds at most 10000 entries. `diversify` takes no other key than `field` and `limit`; another key is `Unknown field: diversify.<key>`. A field of the wrong JSON type is `400` with a message naming it: `Field 'exclude' must be an array of strings`, `Field 'diversify' must be an object`, `Field 'diversify.field' must be a string`, `Missing field: diversify.limit`, `Field 'diversify.limit' must be an integer`, `Field 'explain' must be a boolean`, `Field 'events_norm' must be a string` or `Field 'fusion_method' must be a string`. A value of the right type that the TCP option rejects gets the TCP message, such as `diversify limit <n> is out of range (1 to <m>)` or `Invalid fusion_method value: <v> (must be linear or rrf)`. An `id` that is empty or carries whitespace or a control character is `400`. An `id` that nvecd has never seen, or has deleted, answers `200` with `"count":0`, in every mode. A deployment without vectors sets `"mode": "events"` on every `/sim` and `/rec` request.

#### Typed filter

`filter` is a string or an object. The object form carries typed values, so a number or boolean needs no spelling rules and a string that looks like a number stays a string:

For example, `{"code":"007","price":{"gt":10,"lt":20},"category":{"in":["books","a,b"]}}` matches the items whose `code` is the string `007`, whose `price` is above 10 and below 20 and whose `category` is `books` or `a,b`.

- A member is a metadata key. A direct value, a string, number or boolean, means equality. An object value holds operators, which all must match: `ne`, `gt`, `ge`, `lt`, `le`, `in` and `nin`. `in` and `nin` take a non-empty array of strings, numbers or booleans.
- JSON types are kept: `"007"` is the string `007` and `7` is the integer 7. A key is validated by the metadata key rule.
- Members combine as a conjunction, and several operators on one key are a conjunction too.
- `"filter":""` and `"filter":{}` both mean no filter.

| Error | Cause |
|---|---|
| `Field 'filter' must be a string or an object` | `filter` is a number, boolean, array or null |
| `Field 'filter.<key>' has an unknown operator: <op>` | an operator name outside the list above |
| `Field 'filter.<key>' has no operators` | `{"price":{}}` |
| `Field 'filter.<key>.<op>' must be a non-empty array` | `in` or `nin` that is not an array, or is empty |
| `Field 'filter.<key>' must be a string, number or boolean` | a direct value that is null or an array |
| `Field 'filter.<key>.<op>' must be a string, number or boolean` | an operand, or an `in`/`nin` element, that is null, an array or an object |
| `Field 'filter.<key>' must be a finite number` / `Field 'filter.<key>.<op>' must be a finite number` | a number that is not finite |

All of these are `400` with the code `ARG`.

### `POST /simv`

```json
{"vector": [0.1, 0.2, 0.3, 0.4], "top_k": 3, "filter": "active:true", "min_score": 0.1}
```

| Field | Type | Required | Default |
|---|---|---|---|
| `vector` | array of numbers | yes | — |
| `top_k` | integer | no | `similarity.default_top_k` |
| `filter` | string or object | no | no filter |
| `min_score` | finite number | no | no cut |
| `exclude` | array of strings | no | nothing excluded |
| `diversify` | object `{"field": string, "limit": integer}` | no | no cap |

```json
{"count":2,"dimension":4,"mode":"vectors","results":[{"id":"item1","score":1.0},{"id":"item3","score":0.9333}],"status":"ok"}
```

`dimension` echoes the query vector's length. The response carries `"mode":"vectors"`; the request takes no `mode`, no `adaptive` and no `explain`: this route always searches vectors and has no score breakdown to report. `events_norm`, `fusion_method` and `explore` are `400` as `Unknown field: <name>`.

### `POST /rec`

```json
{"ctx": "carol", "top_k": 10, "mode": "events"}
```

| Field | Type | Required | Default |
|---|---|---|---|
| `ctx` | string | yes | — |
| `top_k` | integer | no | `similarity.default_top_k` |
| `mode` | string | no | `fusion`; one of `events`, `vectors`, `fusion` |
| `adaptive` | boolean | no | the server's `similarity.adaptive_fusion`; mode `fusion` only |
| `filter` | string or object | no | no filter |
| `min_score` | finite number | no | no cut |
| `max_seeds` | integer | no | every seed; 1 to 10000 |
| `exclude_seen` | boolean | no | `true` |
| `exclude` | array of strings | no | nothing excluded |
| `diversify` | object `{"field": string, "limit": integer}` | no | no cap |
| `explain` | boolean | no | `false` |
| `events_norm` | string | no | `none`; one of `none`, `popularity`; mode `events` or `fusion` only |
| `fusion_method` | string | no | `linear`; one of `linear`, `rrf`; mode `fusion` only |
| `explore` | object `{"ratio": number, "max_popularity": number}` | no | no exploration rows |

```json
{"count":1,"mode":"events","results":[{"id":"flange","score":4750.0}],"status":"ok"}
```

The HTTP form of `REC`; [protocol.md](./protocol.md) describes how seeds are chosen and weighted. An unknown context, a context with no seeds, and a search with no candidates all answer `200` with `"count":0`, never an error. With `"explain": true`, a result's `explain` object also carries `seeds`, an array of the seeds that contributed to its events score; a row with no events contribution omits it. `exclude_seen` that is not a boolean is `Field 'exclude_seen' must be a boolean`. A `max_seeds` that is not a number is `Field 'max_seeds' must be an integer`, and a number outside 1–10000 or with a fraction is `Invalid max_seeds value: <v> (must be between 1 and 10000)`. The other fields are read as on `POST /sim`. A `ctx` that is empty or carries whitespace or a control character is `400`.

With `explore`, the response adds `explored`, the exploration rows the TCP `# EXPLORE` block carries, with the same `id` and `score` form as `results`:

```json
{"ctx": "carol", "top_k": 4, "mode": "events", "explore": {"ratio": 0.5, "max_popularity": 0}}
```

```json
{"count":1,"explored":[{"id":"cold1","score":0.61},{"id":"cold2","score":0.58}],"mode":"events","results":[{"id":"flange","score":4750.0}],"status":"ok"}
```

`explored` is present whenever the request had `explore`, as `[]` when no slot was filled, and absent otherwise. The slots are filled from items that have a vector, by similarity to the context's query vector, which is built from the seeds' vectors, so a deployment without vectors always gets `[]`, as does a context none of whose seeds has a vector. `count` stays the number of entries in `results`, and `min_score` does not apply to `explored`. [protocol.md](./protocol.md) describes how the slots are counted and filled. `explore` takes exactly the keys `ratio` and `max_popularity`, both required: a value that is not an object is `Field 'explore' must be an object`, a missing key is `Missing field: explore.ratio` or `Missing field: explore.max_popularity`, another key is `Unknown field: explore.<key>`, and a value that is not a number is `Field 'explore.ratio' must be a finite number` or `Field 'explore.max_popularity' must be a finite number`. A number beyond the double range makes the body unreadable and is `Invalid JSON body`, as for every numeric field. A number out of range gets the TCP message with the number as the request spelled it, such as `explore ratio 1.5 is out of range (0 to 1)`.

### `POST /top`

```json
{"top_k": 2, "filter": "in_stock:true", "exclude": ["widget"]}
```

| Field | Type | Required | Default |
|---|---|---|---|
| `top_k` | integer | no | `similarity.default_top_k` |
| `filter` | string or object | no | no filter |
| `exclude` | array of strings | no | nothing excluded |
| `diversify` | object `{"field": string, "limit": integer}` | no | no cap |

```json
{"count":1,"mode":"popularity","results":[{"id":"gasket","score":180.0}],"status":"ok"}
```

The HTTP form of `TOP`. Results are ordered by score descending, a tie going to the lower item ID, so the same data gives the same order every time. `mode` is always `"popularity"`. `mode`, `adaptive`, `min_score`, `events_norm`, `fusion_method`, `explore` and `explain` are not fields of this route and are `400` as `Unknown field: <name>`.

## Introspection routes

### `GET /info`

```json
{
  "cache": {
    "cache_enabled": true,
    "cache_entries": 0,
    "cache_hit_rate": 0.0,
    "cache_hits": 0,
    "cache_memory_bytes": 0,
    "cache_misses": 0,
    "evictions": 0,
    "total_queries": 0,
    "total_time_saved_ms": 0.0
  },
  "commandstats": {
    "cache": {"calls": 0, "failed": 0},
    "config": {"calls": 0, "failed": 0},
    "ctxdel": {"calls": 0, "failed": 0},
    "ctxget": {"calls": 0, "failed": 0},
    "dump": {"calls": 0, "failed": 0},
    "event": {"calls": 0, "failed": 0},
    "info": {"calls": 1, "failed": 0},
    "itemdel": {"calls": 0, "failed": 0},
    "metaset": {"calls": 0, "failed": 0},
    "other": {"calls": 0, "failed": 0},
    "rec": {"calls": 0, "failed": 0},
    "replication": {"calls": 0, "failed": 0},
    "sim": {"calls": 0, "failed": 0},
    "top": {"calls": 0, "failed": 0},
    "vecdel": {"calls": 0, "failed": 0},
    "vecset": {"calls": 0, "failed": 0}
  },
  "data": {
    "contexts": 0,
    "deleted_item_events_dropped": 0,
    "deleted_items": 0,
    "dimension": 0,
    "metadata_items": 0,
    "total_events": 0,
    "tracked_ids": 0,
    "vectors": 0
  },
  "maintenance": {
    "context_states_evicted": 0,
    "contexts_evicted": 0,
    "cooccurrence_pairs": 0,
    "cooccurrence_sweep_passes": 0,
    "cooccurrence_sweep_removed": 0,
    "decay_last_duration_ms": 0.0,
    "decay_last_timestamp": 0,
    "decay_runs": 0,
    "snapshot_last_duration_ms": 0,
    "snapshot_last_size_bytes": 0
  },
  "memory": {
    "ann_index_bytes": 0,
    "ann_stash_bytes": 0,
    "available_system_memory_bytes": 76718260224,
    "available_system_memory_human": "71.4GB",
    "cooccurrence_bytes": 296,
    "events_bytes": 960,
    "memory_health": "healthy",
    "memory_limit_bytes": 0,
    "memory_limited": false,
    "metadata_bytes": 208,
    "process_rss_bytes": 12189696,
    "process_rss_human": "11.6MB",
    "process_rss_peak_bytes": 12189696,
    "process_rss_peak_human": "11.6MB",
    "system_memory_usage_ratio": 0.4418,
    "total_system_memory_bytes": 137438953472,
    "total_system_memory_human": "128GB",
    "used_memory_bytes": 1880,
    "used_memory_human": "1.84KB",
    "vector_matrix_bytes": 0,
    "vectors_bytes": 416
  },
  "replication": {
    "replicas": [],
    "replication_applied_sequence": 0,
    "replication_config_mismatch": false,
    "replication_connections_refused_acl": 0,
    "replication_connections_refused_limit": 0,
    "replication_full_syncs": 0,
    "replication_handover_state": "none",
    "replication_handshakes_refused": 0,
    "replication_history_id": "",
    "replication_lag_ms": 0,
    "replication_lag_records": 0,
    "replication_last_handover_result": "",
    "replication_link_state": "none",
    "replication_records_skipped": 0,
    "replication_replicas": 0,
    "replication_source": "",
    "role": "primary",
    "wal_durable_sequence": 0,
    "wal_sequence": 0
  },
  "server": {
    "uptime_seconds": 0,
    "version": "0.9.1"
  },
  "stats": {
    "active_connections": 0,
    "busy_workers": 0,
    "connections_closed_response_buffer_limit": 0,
    "connections_refused_acl": 0,
    "connections_refused_limit": 0,
    "connections_refused_per_ip": 0,
    "event_commands": 0,
    "failed_commands": 0,
    "http_active_connections": 1,
    "http_busy_workers": 1,
    "http_connections_received": 1,
    "queued_connections": 0,
    "requests_refused_acl": 0,
    "requests_refused_auth": 0,
    "requests_refused_buffer_limit": 0,
    "requests_refused_busy": 0,
    "requests_refused_rate_limit": 0,
    "sim_commands": 0,
    "total_commands_processed": 1,
    "total_connections_received": 0,
    "vecset_commands": 0,
    "wal_replay_records_skipped": 0
  }
}
```

`server` carries `version` and `uptime_seconds`, `stats` the counters of the `# Stats` section, and `commandstats` the same per-group calls and failures as the `# Commandstats` section of TCP `INFO`. `memory`, `cache`, `data`, `maintenance` and `replication` carry the rows of the sections of the same names under the TCP key names, explained in [protocol.md](./protocol.md); flags are JSON booleans, and counts, sizes and ratios are numbers. `memory.used_memory_bytes` is the memory held by the four stores, the sum of `events_bytes`, `vectors_bytes`, `cooccurrence_bytes` and `metadata_bytes`, and `vector_matrix_bytes` is the vector matrix alone. The `process_rss*` rows appear only when process memory information is readable, and the `*_system_memory*` rows and `system_memory_usage_ratio` only when system memory information is. `memory.ann_index_bytes`, `ann_stash_bytes`, `memory_limit_bytes` and `memory_limited` are the TCP `INFO` rows of the same names. `cache` always has its rows; with no cache attached they are all zero and `cache_enabled` is `false`. `data` holds the store figures: `total_events` counts the events that changed a state, `tracked_ids` the items known to the co-occurrence index, `metadata_items` the items with a metadata map stored, and `deleted_items` and `deleted_item_events_dropped` carry the TCP `INFO` rows of the same names. In `maintenance`, `decay_last_duration_ms` is the time the newest decay held the co-occurrence index exclusively, `cooccurrence_pairs` counts directed edges, and `snapshot_last_size_bytes` and `snapshot_last_duration_ms` describe the newest successful snapshot (0 before the first). `replication` is the body of `GET /replication/status` without its `status` member: the keys of the `# Replication` section, with the per-replica lines as the `replicas` array; see [Replication](./replication.md#monitoring). `GET /info` has no `status` member.

### `GET /config`

```json
{
  "cache": {"enabled": true, "max_memory_mb": 32, "ttl_sec": 3600},
  "network": {"allow_cidrs": ["127.0.0.1/32"], "monitoring_allow_cidrs": []},
  "replication": {"initial_role": "primary", "password": "***"},
  "security": {"auth_enabled": true, "requirepass": "***"},
  "similarity": {"default_top_k": 100, "sample_size": 0}
}
```

The body is the running configuration as one JSON object, the tree `CONFIG SHOW` prints as YAML, with one member per section and no `status` envelope; the sample is abridged to a few sections. `security.requirepass` and `replication.password` are shown as `***`, and `security.auth_enabled` reports whether a password is set.

### `GET /cache/stats`

```json
{
  "avg_hit_latency_ms": 0.0,
  "avg_miss_latency_ms": 8.329999999999999e-05,
  "cache_enabled": true,
  "cache_entries": 0,
  "cache_hit_rate": 0.0,
  "cache_hits": 0,
  "cache_memory_bytes": 0,
  "cache_memory_mb": 0.0,
  "cache_misses": 10,
  "cache_misses_invalidated": 0,
  "cache_misses_not_found": 10,
  "compression_enabled": true,
  "eviction_batch_size": 10,
  "evictions": 0,
  "max_memory_mb": 32,
  "min_query_cost_ms": 10.0,
  "status": "ok",
  "total_queries": 10,
  "total_time_saved_ms": 0.0,
  "ttl_expirations": 0,
  "ttl_sec": 600
}
```

`ttl_sec` and `min_query_cost_ms` reflect the live values, which the `cache.ttl_sec` and `cache.min_query_cost_ms` runtime variables can change. When no cache controller is wired the route answers `500`.

The keys are those of TCP `CACHE STATS`, in the same order after `status`: `cache_enabled` and `compression_enabled` are JSON booleans (`0` and `1` over TCP) and the rest are numbers.

## Cache management

### `POST /cache/clear`

The request takes no fields: send an empty body or `{}`. Any field is `Unknown field: <name>`, and a body that is not a JSON object is `Request body must be a JSON object`.

```json
{"entries_removed":0,"status":"ok"}
```

`entries_removed` is the entry count taken before the clear.

### `POST /cache/enable` and `POST /cache/disable`

Neither takes a field: send an empty body or `{}`. Any field is `Unknown field: <name>`.

```json
{"enabled":true,"status":"ok"}
```

```json
{"enabled":false,"status":"ok"}
```

`enable` replies `"enabled":true` and `disable` replies `"enabled":false`. Both set the `cache.enabled` runtime variable, so the change survives until it is set again or the server restarts.

## Snapshot management

### `POST /dump/save`

```json
{"filepath": "nvecd.nvec"}
```

`filepath` is optional; an empty body or an omitted field uses `snapshot.default_filename`. A body that is not a JSON object, or a `filepath` that is not a string, is `400`. The path is resolved inside `snapshot.dir` and one that escapes it is `400`.

```json
{"completed":false,"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}
```

`filepath` is the resolved absolute path the server used. `completed` says whether the file is ready. It is `false` under the default `snapshot.mode: fork`, where the response arrives as soon as the writer child exists and the file is not readable yet, and `true` under `snapshot.mode: lock`, where the response arrives after the file is written. TCP `DUMP SAVE` reports the same fact as `DUMP_SAVE_STARTED` or `DUMP_SAVED`.

When `completed` is `false`, call `GET /dump/status` until `snapshot.status` is `completed` and `snapshot.filepath` is the path returned here, or `failed`, whose `error` says why. Then read `snapshot.file_size` for the size of the published file. Copy or load the file only after that. When `completed` is `true` there is nothing to poll: `/dump/status` reports background saves only, and a lock-mode save never appears there.

### `POST /dump/load`

```json
{"filepath": "nvecd.nvec"}
```

`filepath` is required and must be a non-empty string: an empty `"filepath":""` is `Missing field: filepath`. `/dump/verify` and `/dump/info` take it as a query parameter instead.

```json
{"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}
```

A missing file is `404`, with the underlying open failure in the message. A path that escapes `snapshot.dir` is `400`.

### `GET /dump/verify`

```bash
curl 'http://127.0.0.1:8080/dump/verify?filepath=nvecd.nvec' -H 'Authorization: Bearer s3cret'
```

`filepath` is required and non-empty, as on `/dump/load`; an absent or empty value is `Missing query parameter: filepath`. The path travels in the query string, so it appears in access and proxy logs.

```json
{"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok","valid":true}
```

A snapshot that exists but is corrupt or unreadable answers `422`, with the resolved path and `valid` false next to the usual error fields:

```json
{
  "code": "CORRUPT",
  "error": "Snapshot verification failed for /var/lib/nvecd/snapshots/bad.nvec: ...",
  "filepath": "/var/lib/nvecd/snapshots/bad.nvec",
  "valid": false
}
```

Every other failure (a missing file, a path outside `snapshot.dir`, a missing parameter) is a plain `{"code","error"}` object with the mapped status, such as `404` with `NOTFOUND`.

### `GET /dump/info`

```bash
curl 'http://127.0.0.1:8080/dump/info?filepath=nvecd.nvec' -H 'Authorization: Bearer s3cret'
```

`filepath` is required and non-empty, as on `/dump/verify`.

```json
{
  "filepath": "/var/lib/nvecd/snapshots/nvecd.nvec",
  "info": {
    "file_size": 465,
    "flags": 16,
    "has_statistics": false,
    "stores": 6,
    "timestamp": 1795872917,
    "version": 3
  },
  "status": "ok"
}
```

`version`, `stores`, `flags`, `file_size` and `timestamp` are numbers, and `has_statistics` is a boolean. `version` is the snapshot file format version, not the server version, and `timestamp` is the time the snapshot was written, in Unix seconds. `filepath` is the resolved absolute path the handler read, as on `/dump/save`, `/dump/load` and `/dump/verify`.

### `GET /dump/status`

Takes no body. `snapshot` carries the fields of the TCP `DUMP STATUS` block, with the same names and the same lower-case state in `snapshot.status`. `pid`, `start_time`, `end_time` and `file_size` are numbers; `start_time` and `end_time` are Unix seconds, and `file_size` is in bytes.

| `snapshot.status` | Extra fields |
|---|---|
| `idle` | none |
| `in_progress` | `filepath`, `pid`, `start_time` |
| `completed` | `filepath`, `start_time`, `end_time`, `file_size` |
| `failed` | `filepath`, `start_time`, `end_time`, `error` |

```json
{"snapshot":{"end_time":1788427643,"file_size":465,"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","start_time":1788427643,"status":"completed"},"status":"ok"}
```

```json
{"snapshot":{"status":"idle"},"status":"ok"}
```

The size of the last completed snapshot is also `snapshot_last_size_bytes` in `GET /info` and `nvecd_snapshot_last_size_bytes` in `/metrics`. `snapshot` describes the background writer only, which every fork snapshot goes through: a `/dump/save` under `snapshot.mode: fork`, the snapshot scheduler's and the decay maintenance snapshot. A lock-mode save runs in the request thread and never appears here, but with `snapshot.mode: lock` the scheduler and maintenance snapshots still do, so the status is not always `idle`. The top-level `status` is `ok` whenever the request itself succeeded.

## Health probes

Five probes, none gated by credentials and none counted as commands. The probes and `/metrics` are the six routes that `network.monitoring_allow_cidrs` admits; the address check described under [Metrics](#metrics) applies to them first.

`GET /health` — a plain liveness answer, `200` for every address the listener admits. A source address outside `network.allow_cidrs` and outside `network.monitoring_allow_cidrs` is answered `403` when it connects, before any request is read, so it reaches none of the probes or `/metrics`:

```json
{"status":"ok","timestamp":1788427653}
```

`GET /health/live` — the orchestrator liveness probe, always `200` while the process runs:

```json
{"status":"alive","timestamp":1788427653}
```

`GET /health/ready` — the readiness probe. `200` when the server is not loading a snapshot:

```json
{"loading":false,"status":"ready","timestamp":1788427653}
```

and `503` while it is:

```json
{"loading":true,"reason":"loading","status":"not_ready","timestamp":1788427653}
```

`GET /health/detail` — per-component status, always `200`. This is not the same shape as `/info`:

```json
{
  "components": {
    "cooccurrence_index": {"status": "ok", "tracked_ids": 2},
    "event_store": {"contexts": 1, "status": "ok", "total_events": 4},
    "metadata_store": {"metadata_items": 1, "status": "ok"},
    "server": {"loading": false, "status": "ready"},
    "vector_store": {"dimension": 4, "status": "ok", "vectors": 1}
  },
  "status": "healthy",
  "timestamp": 1788427653,
  "uptime_seconds": 44
}
```

The top-level `status` is `degraded` while a snapshot is loading and `healthy` otherwise; `components.server.status` is `loading` or `ready` for the same condition. A component whose store is not wired is omitted from `components`. Each component carries the `INFO` keys of its store under the same names: `event_store` has `contexts` and `total_events`, `vector_store` has `vectors` and `dimension`, `cooccurrence_index` has `tracked_ids`, and `metadata_store` has `metadata_items`.

`GET /health/primary` — the write-routing probe. `200` on the node that takes writes:

```json
{"status":"primary","timestamp":1788427653}
```

and `503` elsewhere, with `reason` `replica`, `role_change_in_progress` or `durability_failed`:

```json
{"reason":"replica","status":"not_primary","timestamp":1788427653}
```

A node at its memory limit or in a lock-mode save stays `200`, because it is still the only node that can take the writes. Point a virtual IP or a load balancer for writes at this probe; see [Replication](./replication.md#monitoring).

## Metrics

`GET /metrics` serves the Prometheus text exposition format with content type `text/plain; version=0.0.4; charset=utf-8`.

A request is admitted when its source address is in `network.allow_cidrs`. For `GET /health`, `/health/live`, `/health/ready`, `/health/detail`, `/health/primary` and `/metrics` an address in `network.monitoring_allow_cidrs` is admitted as well, so a monitoring host can scrape without being allowed to search or read. The list is empty by default, which leaves only `allow_cidrs`. An address in neither list is answered `403` when it connects, before any request is read. `POST /metrics`, a path with a trailing slash and `OPTIONS` are not among the six routes, so a source that is only in `monitoring_allow_cidrs` gets `403` there, as it does on every search, write and introspection route. The list does not apply to the TCP port or the Unix socket. A broad range in it exposes the probe and metric values to every address in the range.

```yaml
network:
  allow_cidrs:
    - "10.0.1.0/24"
  monitoring_allow_cidrs:
    - "10.0.9.5/32"
```

```text
# HELP nvecd_commands_total Total commands processed
# TYPE nvecd_commands_total counter
nvecd_commands_total{command="event"} 0
nvecd_commands_total{command="sim"} 0
nvecd_commands_total{command="vecset"} 0
nvecd_commands_total{command="vecdel"} 0
nvecd_commands_total{command="metaset"} 0
nvecd_commands_total{command="itemdel"} 0
nvecd_commands_total{command="ctxdel"} 0
nvecd_commands_total{command="ctxget"} 0
nvecd_commands_total{command="rec"} 0
nvecd_commands_total{command="top"} 0
nvecd_commands_total{command="info"} 0
nvecd_commands_total{command="config"} 0
nvecd_commands_total{command="dump"} 0
nvecd_commands_total{command="cache"} 0
nvecd_commands_total{command="replication"} 0
nvecd_commands_total{command="other"} 0

# HELP nvecd_commands_failed_total Commands that did not succeed
# TYPE nvecd_commands_failed_total counter
nvecd_commands_failed_total{command="event"} 0
nvecd_commands_failed_total{command="sim"} 0
nvecd_commands_failed_total{command="vecset"} 0
nvecd_commands_failed_total{command="vecdel"} 0
nvecd_commands_failed_total{command="metaset"} 0
nvecd_commands_failed_total{command="itemdel"} 0
nvecd_commands_failed_total{command="ctxdel"} 0
nvecd_commands_failed_total{command="ctxget"} 0
nvecd_commands_failed_total{command="rec"} 0
nvecd_commands_failed_total{command="top"} 0
nvecd_commands_failed_total{command="info"} 0
nvecd_commands_failed_total{command="config"} 0
nvecd_commands_failed_total{command="dump"} 0
nvecd_commands_failed_total{command="cache"} 0
nvecd_commands_failed_total{command="replication"} 0
nvecd_commands_failed_total{command="other"} 0

# HELP nvecd_start_time_seconds Unix time the server started
# TYPE nvecd_start_time_seconds gauge
nvecd_start_time_seconds 1788427609

# HELP nvecd_connections_received_total TCP and Unix-socket connections accepted since start
# TYPE nvecd_connections_received_total counter
nvecd_connections_received_total 0

# HELP nvecd_active_connections TCP and Unix-socket connections currently open
# TYPE nvecd_active_connections gauge
nvecd_active_connections 0

# HELP nvecd_http_connections_received_total HTTP connections accepted since start
# TYPE nvecd_http_connections_received_total counter
nvecd_http_connections_received_total 1

# HELP nvecd_http_active_connections HTTP connections currently open
# TYPE nvecd_http_active_connections gauge
nvecd_http_active_connections 1

# HELP nvecd_connections_refused_limit_total TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
# TYPE nvecd_connections_refused_limit_total counter
nvecd_connections_refused_limit_total 0

# HELP nvecd_connections_refused_acl_total TCP and HTTP connections refused at accept because neither network.allow_cidrs nor, on HTTP, network.monitoring_allow_cidrs admits the address
# TYPE nvecd_connections_refused_acl_total counter
nvecd_connections_refused_acl_total 0

# HELP nvecd_connections_refused_per_ip_total TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
# TYPE nvecd_connections_refused_per_ip_total counter
nvecd_connections_refused_per_ip_total 0
# HELP nvecd_connections_closed_response_buffer_limit_total TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or performance.reactor_max_total_buffered_bytes
# TYPE nvecd_connections_closed_response_buffer_limit_total counter
nvecd_connections_closed_response_buffer_limit_total 0
# HELP nvecd_requests_refused_acl_total HTTP requests refused because the allow-list of their route does not admit the address
# TYPE nvecd_requests_refused_acl_total counter
nvecd_requests_refused_acl_total 0
# HELP nvecd_requests_refused_rate_limit_total TCP and HTTP requests that found their rate-limit bucket empty
# TYPE nvecd_requests_refused_rate_limit_total counter
nvecd_requests_refused_rate_limit_total 0
# HELP nvecd_requests_refused_buffer_limit_total TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
# TYPE nvecd_requests_refused_buffer_limit_total counter
nvecd_requests_refused_buffer_limit_total 0
# HELP nvecd_requests_refused_busy_total TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
# TYPE nvecd_requests_refused_busy_total counter
nvecd_requests_refused_busy_total 0
# HELP nvecd_requests_refused_auth_total TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password or a wrong one
# TYPE nvecd_requests_refused_auth_total counter
nvecd_requests_refused_auth_total 0

# HELP nvecd_busy_workers Worker threads serving a TCP or Unix-socket connection
# TYPE nvecd_busy_workers gauge
nvecd_busy_workers 0

# HELP nvecd_queued_connections TCP and Unix-socket connections with requests waiting for a worker thread
# TYPE nvecd_queued_connections gauge
nvecd_queued_connections 0

# HELP nvecd_http_busy_workers HTTP worker threads serving a request
# TYPE nvecd_http_busy_workers gauge
nvecd_http_busy_workers 1

# HELP nvecd_wal_replay_records_skipped_total WAL records startup replay skipped as an intended gap
# TYPE nvecd_wal_replay_records_skipped_total counter
nvecd_wal_replay_records_skipped_total 0

# HELP nvecd_memory_bytes Memory held by the event, vector, co-occurrence and metadata stores in bytes
# TYPE nvecd_memory_bytes gauge
nvecd_memory_bytes 1880

# HELP nvecd_ann_index_bytes Memory held by the ANN index structure
# TYPE nvecd_ann_index_bytes gauge
nvecd_ann_index_bytes 0

# HELP nvecd_ann_stash_bytes Memory held by ANN rows kept for replaced vectors
# TYPE nvecd_ann_stash_bytes gauge
nvecd_ann_stash_bytes 0

# HELP nvecd_memory_limit_bytes Runtime memory limit in bytes (0 = none)
# TYPE nvecd_memory_limit_bytes gauge
nvecd_memory_limit_bytes 0

# HELP nvecd_memory_limited Growing writes are refused at the memory limit (1 = yes)
# TYPE nvecd_memory_limited gauge
nvecd_memory_limited 0

# HELP nvecd_cache_entries Current cache entries
# TYPE nvecd_cache_entries gauge
nvecd_cache_entries 0

# HELP nvecd_cache_memory_bytes Current cache memory usage
# TYPE nvecd_cache_memory_bytes gauge
nvecd_cache_memory_bytes 0

# HELP nvecd_cache_queries_total Total cache queries
# TYPE nvecd_cache_queries_total counter
nvecd_cache_queries_total 0

# HELP nvecd_cache_hits_total Total cache hits
# TYPE nvecd_cache_hits_total counter
nvecd_cache_hits_total 0

# HELP nvecd_cache_misses_total Total cache misses
# TYPE nvecd_cache_misses_total counter
nvecd_cache_misses_total 0

# HELP nvecd_cache_hit_ratio Cache hit ratio (0 to 1)
# TYPE nvecd_cache_hit_ratio gauge
nvecd_cache_hit_ratio 0

# HELP nvecd_contexts Contexts stored
# TYPE nvecd_contexts gauge
nvecd_contexts 0

# HELP nvecd_vectors Vectors stored
# TYPE nvecd_vectors gauge
nvecd_vectors 0

# HELP nvecd_metadata_items Items with a metadata map stored, an emptied one included
# TYPE nvecd_metadata_items gauge
nvecd_metadata_items 0

# HELP nvecd_events_total Events that changed a context's state since start (deduplicated and no-op events excluded)
# TYPE nvecd_events_total counter
nvecd_events_total 0

# HELP nvecd_deleted_items Number of permanently deleted item ids
# TYPE nvecd_deleted_items gauge
nvecd_deleted_items 0

# HELP nvecd_deleted_item_events_dropped_total Events dropped because their item was deleted
# TYPE nvecd_deleted_item_events_dropped_total counter
nvecd_deleted_item_events_dropped_total 0

# HELP nvecd_decay_runs_total Decays applied with events.decay_factor below 1
# TYPE nvecd_decay_runs_total counter
nvecd_decay_runs_total 0

# HELP nvecd_decay_last_duration_seconds Time the newest decay held the co-occurrence index
# TYPE nvecd_decay_last_duration_seconds gauge
nvecd_decay_last_duration_seconds 0

# HELP nvecd_decay_last_timestamp_seconds Unix time of the newest decay (0 = none)
# TYPE nvecd_decay_last_timestamp_seconds gauge
nvecd_decay_last_timestamp_seconds 0

# HELP nvecd_cooccurrence_pairs Stored directed co-occurrence edges
# TYPE nvecd_cooccurrence_pairs gauge
nvecd_cooccurrence_pairs 0

# HELP nvecd_cooccurrence_sweep_passes_total Full passes the background sweep completed
# TYPE nvecd_cooccurrence_sweep_passes_total counter
nvecd_cooccurrence_sweep_passes_total 0

# HELP nvecd_cooccurrence_sweep_removed_total Directed edges the background sweep removed
# TYPE nvecd_cooccurrence_sweep_removed_total counter
nvecd_cooccurrence_sweep_removed_total 0

# HELP nvecd_contexts_evicted_total Contexts evicted by events.max_contexts
# TYPE nvecd_contexts_evicted_total counter
nvecd_contexts_evicted_total 0

# HELP nvecd_context_states_evicted_total Item states dropped by events.context_buffer_size
# TYPE nvecd_context_states_evicted_total counter
nvecd_context_states_evicted_total 0

# HELP nvecd_snapshot_last_size_bytes Size of the newest successful snapshot
# TYPE nvecd_snapshot_last_size_bytes gauge
nvecd_snapshot_last_size_bytes 0

# HELP nvecd_snapshot_last_duration_seconds Time the newest successful snapshot took
# TYPE nvecd_snapshot_last_duration_seconds gauge
nvecd_snapshot_last_duration_seconds 0

# HELP nvecd_replication_role Replication role (1 = primary, 0 = replica)
# TYPE nvecd_replication_role gauge
nvecd_replication_role 1

# HELP nvecd_wal_sequence Last sequence written to the WAL
# TYPE nvecd_wal_sequence gauge
nvecd_wal_sequence 0

# HELP nvecd_wal_durable_sequence Last WAL sequence known to be on disk
# TYPE nvecd_wal_durable_sequence gauge
nvecd_wal_durable_sequence 0

# HELP nvecd_replication_link_up Link to the primary is streaming (1 = yes)
# TYPE nvecd_replication_link_up gauge
nvecd_replication_link_up 0

# HELP nvecd_replication_applied_sequence Last primary sequence this replica applied
# TYPE nvecd_replication_applied_sequence gauge
nvecd_replication_applied_sequence 0

# HELP nvecd_replication_lag_records Records this replica is behind the primary
# TYPE nvecd_replication_lag_records gauge
nvecd_replication_lag_records 0

# HELP nvecd_replication_lag_seconds Seconds since this replica was last caught up
# TYPE nvecd_replication_lag_seconds gauge
nvecd_replication_lag_seconds 0

# HELP nvecd_replication_replicas Replicas connected to this primary
# TYPE nvecd_replication_replicas gauge
nvecd_replication_replicas 0

# HELP nvecd_replication_config_mismatch A replica reports a different events configuration
# TYPE nvecd_replication_config_mismatch gauge
nvecd_replication_config_mismatch 0

# HELP nvecd_replication_records_skipped_total Replicated records skipped for the same reasons startup replay skips them
# TYPE nvecd_replication_records_skipped_total counter
nvecd_replication_records_skipped_total 0

# HELP nvecd_replication_full_syncs_total Full syncs loaded or served since start
# TYPE nvecd_replication_full_syncs_total counter
nvecd_replication_full_syncs_total 0
# HELP nvecd_replication_connections_refused_limit_total Replication-listener connections refused at accept because its 16 connection slots were taken
# TYPE nvecd_replication_connections_refused_limit_total counter
nvecd_replication_connections_refused_limit_total 0
# HELP nvecd_replication_connections_refused_acl_total Replication-listener connections refused at accept because network.allow_cidrs does not admit the address
# TYPE nvecd_replication_connections_refused_acl_total counter
nvecd_replication_connections_refused_acl_total 0
# HELP nvecd_replication_handshakes_refused_total Replication handshakes this node's replication listener answered with a refuse frame
# TYPE nvecd_replication_handshakes_refused_total counter
nvecd_replication_handshakes_refused_total 0

# HELP nvecd_replication_handover_unresolved A handover never got the target's answer (1 = yes)
# TYPE nvecd_replication_handover_unresolved gauge
nvecd_replication_handover_unresolved 0
```

A metric is `nvecd_` plus its INFO key. A counter ends in `_total`, and a leading `total_` in the key moves to that end. A key ending in `_ms` ends in `_seconds` instead, with the value in seconds, and a key ending in `_timestamp` gains `_seconds`. Seven names are exceptions: `used_memory_bytes` is `nvecd_memory_bytes`, `total_queries` is `nvecd_cache_queries_total`, `cache_hit_rate` is `nvecd_cache_hit_ratio`, `uptime_seconds` is `nvecd_start_time_seconds` (the Unix time of the start, not the uptime), `role` is `nvecd_replication_role` (1 on a primary), `replication_link_state` is `nvecd_replication_link_up` (1 while `streaming`) and `replication_handover_state` is `nvecd_replication_handover_unresolved` (1 while `unresolved`). `nvecd_commands_total` and `nvecd_commands_failed_total` correspond to the `# Commandstats` section of `INFO` and have no INFO key.

| Metric | Type | INFO key | Meaning |
|---|---|---|---|
| `nvecd_commands_total` | counter | — | commands processed, one series per command group (`event`, `sim`, `vecset`, `vecdel`, `metaset`, `itemdel`, `ctxdel`, `ctxget`, `rec`, `top`, `info`, `config`, `dump`, `cache`, `replication`, `other`); the series sum to the total |
| `nvecd_commands_failed_total` | counter | — | commands that did not succeed, with the same `command` labels |
| `nvecd_start_time_seconds` | gauge | `uptime_seconds` | the Unix time the server started, in seconds |
| `nvecd_connections_received_total` | counter | `total_connections_received` | TCP and Unix-socket connections accepted since start |
| `nvecd_active_connections` | gauge | `active_connections` | TCP and Unix-socket connections currently open; with `http_active_connections`, it takes slots from `performance.max_connections` |
| `nvecd_http_connections_received_total` | counter | `http_connections_received` | HTTP connections accepted since start |
| `nvecd_http_active_connections` | gauge | `http_active_connections` | HTTP connections currently open, idle keep-alive connections included; they take slots from the same `performance.max_connections` as TCP and Unix-socket connections |
| `nvecd_connections_refused_limit_total` | counter | `connections_refused_limit` | TCP, Unix-socket and HTTP connections refused at accept because `performance.max_connections` was reached |
| `nvecd_connections_refused_acl_total` | counter | `connections_refused_acl` | TCP and HTTP connections refused at accept because neither `network.allow_cidrs` nor, on HTTP, `network.monitoring_allow_cidrs` admits the address |
| `nvecd_connections_refused_per_ip_total` | counter | `connections_refused_per_ip` | TCP and HTTP connections refused at accept because `performance.max_connections_per_ip` was reached |
| `nvecd_connections_closed_response_buffer_limit_total` | counter | `connections_closed_response_buffer_limit` | TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or `performance.reactor_max_total_buffered_bytes` |
| `nvecd_requests_refused_acl_total` | counter | `requests_refused_acl` | HTTP requests refused because the allow-list of their route does not admit the address |
| `nvecd_requests_refused_rate_limit_total` | counter | `requests_refused_rate_limit` | TCP and HTTP requests that found their rate-limit bucket empty |
| `nvecd_requests_refused_buffer_limit_total` | counter | `requests_refused_buffer_limit` | TCP, Unix-socket and HTTP requests refused as too large: longer than `performance.max_query_bytes`, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past `performance.reactor_max_total_buffered_bytes` |
| `nvecd_requests_refused_busy_total` | counter | `requests_refused_busy` | TCP and Unix-socket requests refused with `SERVER_BUSY` because the worker pool did not accept them |
| `nvecd_requests_refused_auth_total` | counter | `requests_refused_auth` | TCP, Unix-socket and HTTP requests refused because `security.requirepass` is set and the request carried no password or a wrong one |
| `nvecd_busy_workers` | gauge | `busy_workers` | worker threads serving a TCP or Unix-socket connection |
| `nvecd_queued_connections` | gauge | `queued_connections` | TCP and Unix-socket connections with requests waiting for a worker thread |
| `nvecd_http_busy_workers` | gauge | `http_busy_workers` | HTTP worker threads serving a request, the one reading `/metrics` included; HTTP requests do not wait in a queue, so this is the figure that shows HTTP saturation |
| `nvecd_wal_replay_records_skipped_total` | counter | `wal_replay_records_skipped` | WAL records that startup replay skipped as an intended gap |
| `nvecd_memory_bytes` | gauge | `used_memory_bytes` | event store, vector store, co-occurrence index and metadata store combined, the same figure as `used_memory_bytes`; the cache and the ANN index are not in it |
| `nvecd_ann_index_bytes` | gauge | `ann_index_bytes` | memory of the ANN index, 0 without one |
| `nvecd_ann_stash_bytes` | gauge | `ann_stash_bytes` | the part of it holding old rows of replaced vectors until the next rebuild |
| `nvecd_memory_limit_bytes` | gauge | `memory_limit_bytes` | `memory.limit_mb` in bytes, 0 without a limit |
| `nvecd_memory_limited` | gauge | `memory_limited` | 1 while writes that grow the data are refused at the memory limit |
| `nvecd_cache_entries` | gauge | `cache_entries` | entries currently held |
| `nvecd_cache_memory_bytes` | gauge | `cache_memory_bytes` | cache memory in use |
| `nvecd_cache_queries_total` | counter | `total_queries` | cache lookups |
| `nvecd_cache_hits_total` | counter | `cache_hits` | cache hits |
| `nvecd_cache_misses_total` | counter | `cache_misses` | cache misses |
| `nvecd_cache_hit_ratio` | gauge | `cache_hit_rate` | hit ratio, from 0 to 1 |
| `nvecd_contexts` | gauge | `contexts` | contexts holding at least one state |
| `nvecd_vectors` | gauge | `vectors` | vectors stored |
| `nvecd_metadata_items` | gauge | `metadata_items` | items with a metadata map stored, an emptied one included |
| `nvecd_events_total` | counter | `total_events` | events that changed a context's state since start; a deduplicated event and a no-op one are not counted |
| `nvecd_deleted_items` | gauge | `deleted_items` | item IDs permanently deleted by `ITEMDEL` |
| `nvecd_deleted_item_events_dropped_total` | counter | `deleted_item_events_dropped` | events dropped because their item was deleted |
| `nvecd_decay_runs_total` | counter | `decay_runs` | decays applied with `events.decay_factor` below 1 since start, a catch-up after downtime counted once and WAL replay included |
| `nvecd_decay_last_duration_seconds` | gauge | `decay_last_duration_ms` | how long the newest decay held the co-occurrence index exclusively, the longest a reader waited on it, in seconds |
| `nvecd_decay_last_timestamp_seconds` | gauge | `decay_last_timestamp` | Unix time of the newest decay, 0 when none was applied |
| `nvecd_cooccurrence_pairs` | gauge | `cooccurrence_pairs` | directed co-occurrence edges stored, including those below the threshold the sweep has not yet removed |
| `nvecd_cooccurrence_sweep_passes_total` | counter | `cooccurrence_sweep_passes` | full passes of the background sweep over the index |
| `nvecd_cooccurrence_sweep_removed_total` | counter | `cooccurrence_sweep_removed` | edges the background sweep removed |
| `nvecd_contexts_evicted_total` | counter | `contexts_evicted` | contexts evicted by `events.max_contexts` |
| `nvecd_context_states_evicted_total` | counter | `context_states_evicted` | item states dropped by `events.context_buffer_size` |
| `nvecd_snapshot_last_size_bytes` | gauge | `snapshot_last_size_bytes` | size of the newest successful snapshot, 0 before the first |
| `nvecd_snapshot_last_duration_seconds` | gauge | `snapshot_last_duration_ms` | time that snapshot took, in seconds |
| `nvecd_replication_role` | gauge | `role` | 1 on a primary, 0 on a replica |
| `nvecd_wal_sequence` | gauge | `wal_sequence` | last sequence written to the WAL, 0 without a WAL |
| `nvecd_wal_durable_sequence` | gauge | `wal_durable_sequence` | last WAL sequence known to be on disk |
| `nvecd_replication_link_up` | gauge | `replication_link_state` | 1 while the replica's link is `streaming` |
| `nvecd_replication_applied_sequence` | gauge | `replication_applied_sequence` | last record a replica applied |
| `nvecd_replication_lag_records` | gauge | `replication_lag_records` | records the primary has made durable that this replica has not applied |
| `nvecd_replication_lag_seconds` | gauge | `replication_lag_ms` | seconds since this replica last held every durable record |
| `nvecd_replication_replicas` | gauge | `replication_replicas` | replicas connected to this primary |
| `nvecd_replication_config_mismatch` | gauge | `replication_config_mismatch` | 1 while a connected peer's event settings differ from this node's |
| `nvecd_replication_records_skipped_total` | counter | `replication_records_skipped` | replicated records skipped for the reasons startup replay skips them |
| `nvecd_replication_full_syncs_total` | counter | `replication_full_syncs` | full syncs received or served since start |
| `nvecd_replication_connections_refused_limit_total` | counter | `replication_connections_refused_limit` | replication-listener connections refused at accept because its 16 connection slots were taken |
| `nvecd_replication_connections_refused_acl_total` | counter | `replication_connections_refused_acl` | replication-listener connections refused at accept because `network.allow_cidrs` does not admit the address |
| `nvecd_replication_handshakes_refused_total` | counter | `replication_handshakes_refused` | replication handshakes answered with a `refuse` frame after the peer's hello was read |
| `nvecd_replication_handover_unresolved` | gauge | `replication_handover_state` | 1 while `replication_handover_state` is `unresolved` |

Every metric is always present. A node without a cache reports the cache series as zeros, and a node without replication reports `nvecd_replication_role 1` and zeros for the rest; see [Replication](./replication.md#monitoring).

There is no unlabelled total: sum the `command` series, for example `sum(rate(nvecd_commands_total[5m]))`.

## CORS

CORS headers are emitted only when `api.http.cors_enabled` is true. `api.http.cors_allow_origin` supplies the value of `Access-Control-Allow-Origin`; when it is empty the header is omitted entirely rather than sent as `null`, because `null` names the origin used by sandboxed iframes and `file://` pages. The remaining headers are still set, so a deployment can front the server with a proxy that injects the origin.

```bash
$ curl -i -X OPTIONS http://127.0.0.1:8080/sim -H 'Origin: https://example.com'
HTTP/1.1 204 No Content
Access-Control-Allow-Origin: https://example.com
Access-Control-Allow-Methods: GET, POST, OPTIONS
Access-Control-Allow-Headers: Content-Type, Authorization
Content-Length: 0
```

With CORS disabled, `OPTIONS` on a known path is `405`; see [Methods](#methods).

## Worked examples

Register two items with metadata, record an event, then search:

```bash
curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4],"metadata":{"category":"books","price":12}}'
# {"dimension":4,"status":"ok"}

curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Content-Type: application/json' \
  -d '{"id":"item2","vector":[0.1,0.2,0.3,0.5],"metadata":{"category":"books","price":30}}'
# {"dimension":4,"status":"ok"}

curl -X POST http://127.0.0.1:8080/event \
  -H 'Content-Type: application/json' \
  -d '{"ctx":"user_alice","id":"item1","type":"ADD","score":100}'
# {"status":"ok"}

curl -X POST http://127.0.0.1:8080/sim \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","top_k":5,"mode":"vectors","filter":"price>10"}'
# {"count":1,"mode":"vectors","results":[{"id":"item2","score":0.9940}],"status":"ok"}
```

Search by a query vector and drop weak matches:

```bash
curl -X POST http://127.0.0.1:8080/simv \
  -H 'Content-Type: application/json' \
  -d '{"vector":[0.1,0.2,0.3,0.4],"top_k":5,"min_score":0.99}'
# {"count":2,"dimension":4,"results":[{"id":"item1","score":1.0},{"id":"item2","score":0.994}],"status":"ok"}
```

Take a snapshot and wait for the background writer to finish:

```bash
curl -X POST http://127.0.0.1:8080/dump/save -H 'Authorization: Bearer s3cret' -H 'Content-Type: application/json' -d '{}'
# {"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}

until curl -s -H 'Authorization: Bearer s3cret' http://127.0.0.1:8080/dump/status \
      | grep -q '"status":"completed"'; do sleep 1; done
```

Scrape configuration for Prometheus:

```yaml
scrape_configs:
  - job_name: nvecd
    static_configs:
      - targets: ["127.0.0.1:8080"]
```
