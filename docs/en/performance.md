# Performance

This page is a tuning guide: which settings change what, what each one costs, and how to tell from the server's own output whether a change helped. Measured figures live in [Benchmarks](./benchmarks.md) and are not repeated here.

## Choosing the search mode

`SIM` and `REC` take `mode=` to select which signal answers the query; `SIMV` always searches vectors. The three modes have different costs because they read different structures.

| Mode | Reads | Cost |
|---|---|---|
| `mode=vectors` | The vector store only | A distance scan, or an ANN index lookup |
| `mode=events` | The co-occurrence index only | A lookup on the queried item's neighbour set |
| `mode=fusion` | Both, blended | The sum of the two, plus the blend |

Co-occurrence search is bounded by how many neighbours the queried item has accumulated, not by corpus size, so it stays cheap as the corpus grows. Vector search scales with the number of vectors scanned. Fusion search costs what both cost.

Pick the cheapest mode that answers the question. Content similarity needs only vectors; "items that appear alongside this one" needs only events. Reach for fusion when a result has to reflect both, and when the extra latency is worth it — see [Fusion](./fusion.md) for what the blend does.

`SIMV` takes a query vector rather than an item id, and accepts no `mode=` option at all: with no item to look the neighbours of up, it is always vector search.

## Sizing the event structures

Three settings bound how much the event side keeps, and each is a memory-against-quality decision.

```yaml
events:
  context_buffer_size: 50
  max_contexts: 0
  max_neighbors_per_item: 0
  min_support: 0.0
```

`context_buffer_size` is the number of distinct items a single context keeps a state for. An event pairs its item with every other state in the context, so this number sets how many items an association can span, and the work an `EVENT` costs grows with it. A small limit models a session; a large one models a history. `CTXDEL` costs time proportional to the square of the number of states the context holds, since every pair is taken back once, and other writes wait while it runs, so a large `context_buffer_size` makes deleting a full context slower: about 5,000 pairs at 100 states and about 50 million at the maximum of 10,000.

`max_contexts` caps how many contexts stay resident, evicting the one written least recently first. Left at 0 it is unlimited, and a workload that mints a fresh context per visitor grows without bound. Set it whenever contexts are not drawn from a closed set. A context allocates only for the states it holds, so a high limit costs nothing until contexts fill.

`max_neighbors_per_item` caps the neighbour set an item accumulates. The co-occurrence index is a map of maps, so this is the setting that decides its width; unbounded, a popular item accumulates an edge to everything it has ever appeared with, and both memory and the cost of a co-occurrence query grow with that count.

`min_support` drops edges whose absolute score falls below a threshold, which removes the long tail of associations seen once. It prunes by score rather than by count, so it interacts with decay: with `decay_factor` below 1, an edge that stops being reinforced eventually falls under the threshold and is dropped. Decay itself costs a constant amount of work however large the index is, and a background sweep reclaims the entries it leaves under the threshold; `INFO` reports the sweep and the time the newest decay held the index in its `# Maintenance` section.

Set at least one of `max_neighbors_per_item` and `min_support` on a workload with heavy-tailed popularity. Leaving both unbounded is the usual reason event memory grows without a ceiling.

### The cost of `retract_on_evict`

With `events.retract_on_evict` on, a state pushed out of a context by `context_buffer_size` costs one more update of its pairs, equal in size to the update of the event that pushed it out. A context evicted by `max_contexts` costs a number of pair updates that grows with the square of the states it held, the same cost as `CTXDEL` (4,950 pairs at 100 states), paid by the write that creates the new context while other writes wait and reads continue between steps. A deployment with `max_contexts` below its live contexts and a large `context_buffer_size` pays that on every write at a positive score that creates a context; raise `max_contexts` to the number of contexts in use, or lower `context_buffer_size`.

Measured with `stream_scale_benchmark` in a release build at `NVECD_BENCH_SCALE=0.1`, the scale `make bench-full` runs it at, which writes 203,942 contexts against `max_contexts` of 100,000:

| `context_buffer_size` | `retract_on_evict` | Ingest per second | Longest write (ms) | Longest `REC` wait (ms) | Contexts evicted | States evicted |
|---|---|---|---|---|---|---|
| 20 | off | 26,128 | 58.9 | 5.9 | 103,942 | 750,742 |
| 20 | on | 23,643 | 19.1 | 4.9 | 103,942 | 750,742 |
| 100 | off | 28,569 | 5.8 | 8.1 | 103,942 | 0 |
| 100 | on | 30,413 | 3.5 | 6.3 | 103,942 | 0 |

At `context_buffer_size` 20 the ingest rate is about 10% lower with the key on. At 100, where contexts are evicted but no state is pushed out, the rate with the key on is higher, and single runs cannot say whether that is more than noise. The longest write was shorter with the key on in both configurations. These are one run each on one machine, so read them as the order of magnitude of the cost rather than as a ranking.

Loading a snapshot under smaller limits than it was written with does the same work once, at the end of the load: with the key on, each context and state the limits no longer allow is subtracted from the index, which takes longer the more contexts are dropped. The load logs the number dropped and the time it took as `snapshot_limits_enforced`. No figure is given here because none has been measured. To skip the subtraction for one start, set `retract_on_evict: false`.

## Choosing an index type

`similarity.index_type` selects the structure that answers a vector query.

```yaml
similarity:
  index_type: "flat"
  sample_size: 0
```

`flat` scans vectors and returns the exact top-k as long as `sample_size` is 0, which is the default, the query carries a `filter=`, or the live vectors number at most twice `sample_size`; with a positive `sample_size`, an unfiltered query above that size scores a random sample (see `sample_size` below). It is the default, it needs no build step and no training, and it is the right answer for a corpus small enough that a scan fits the latency budget. Its cost is linear in both corpus size and dimension.

`hnsw` builds a navigable graph. Recall is tuned by `hnsw_ef_search`, the search width at query time: higher means more of the graph explored, higher recall and more latency. `hnsw_m` and `hnsw_ef_construction` govern the graph itself and take effect at build time, so changing them means rebuilding. `hnsw_max_elements` reserves capacity at startup; left at 0 the graph grows on demand.

`ivf` partitions the corpus into `ivf_nlist` cells and probes `ivf_nprobe` of them per query. Recall is tuned by `ivf_nprobe`. The index has to be trained before it can answer anything: training starts asynchronously once `ivf_train_threshold` vectors have arrived, and vectors written while it runs are buffered and published into the inverted lists by a background pass. Until both finish, queries fall back to scanning, so an IVF server is not at its steady-state latency immediately after a cold start or a bulk load.

Choose the knob value from the recall you need rather than the latency you want. The [recall floors in Benchmarks](./benchmarks.md#approximate-index-recall) give the shape of both curves on clustered data: recall rises steeply at first and then flattens, so the last few points of recall cost disproportionately more latency than the first. Verify the setting on your own vectors — recall depends on how clustered the corpus is, and a corpus of near-orthogonal vectors is one where no approximate index pays for itself.

`sample_size` is an opt-in approximation that applies to the scanning path; it is 0 (exact) by default. With a positive value, once the live vectors, deleted rows not counted, exceed twice its value, an unfiltered query scores a random sample of about that many live rows instead of the whole corpus; a query with `filter=` always scans every row. Floyd sampling draws the rows without walking the whole corpus, so both selection and distance work scale with the sample size. The sampled rows are scattered across the matrix, though, so query cost still rises with corpus size rather than staying constant. Leave it at 0 for exact answers.

## Tuning the query cache

```yaml
cache:
  enabled: true
  max_memory_mb: 32
  min_query_cost_ms: 10.0
  ttl_sec: 3600
  compression_enabled: true
  eviction_batch_size: 10
```

`min_query_cost_ms` is the setting that decides whether the cache does anything at all. A result is only stored if producing it took at least this long, so on a corpus where queries finish in well under the threshold nothing is ever cached, and the cache costs memory and lookup time while returning nothing. Compare the threshold against the query latency you actually observe before raising `max_memory_mb`.

`max_memory_mb` bounds resident entries; when it is reached, `eviction_batch_size` entries are evicted at once rather than one at a time, which amortises the work under the exclusive lock. `ttl_sec` expires entries by age; 0 disables expiry, leaving invalidation and eviction as the only ways an entry leaves. `compression_enabled` runs results through LZ4, trading a little lookup time for more entries in the same budget.

### Reading the cache statistics

```bash
nvecd-cli CACHE STATS
```

The server's reply opens with `OK CACHE_STATS`; `nvecd-cli` drops the `OK ` prefix, so it prints `CACHE_STATS` first and then the counters one per line, ending with `END`:

```text
CACHE_STATS
cache_enabled: 1
cache_entries: 2450
cache_memory_bytes: 13056921
cache_memory_mb: 12.45
min_query_cost_ms: 10.00
ttl_sec: 3600
compression_enabled: 1
eviction_batch_size: 10
max_memory_mb: 32
total_queries: 10000
cache_hits: 8500
cache_misses: 1500
cache_misses_invalidated: 0
cache_misses_not_found: 1500
cache_hit_rate: 0.8500
evictions: 320
ttl_expirations: 12
avg_hit_latency_ms: 0.000
avg_miss_latency_ms: 0.920
total_time_saved_ms: 7820.00
END
```

Four readings decide whether the cache earns its memory.

`total_time_saved_ms` against `cache_memory_mb` is the direct answer: it is the latency the cache has actually removed, in exchange for that much resident memory. A cache saving little while holding its full budget is not paying for itself.

`cache_hit_rate` alone can mislead. `total_queries` always equals `cache_hits + cache_misses`, so it cannot separate the two causes. A low rate with `evictions` flat means the budget is not what loses entries — the misses are first-time queries, writes or TTL expiry — and more memory will not help; a low rate with `evictions` climbing means the budget is too small for the working set.

`cache_misses_not_found` counts every miss in practice. A write erases the cached entries it affects rather than flagging them, and the store generations in the cache key turn a repeat after a write into a new key, so `cache_misses_invalidated` stays at 0. A high not-found count with a low hit rate means the query mix has little repetition, or that writes advance a generation faster than queries repeat; more cache memory fixes neither. [Caching](./caching.md) defines both counters.

`avg_hit_latency_ms` against `avg_miss_latency_ms` is the ratio the cache is buying. When they are close, queries are already fast enough that `min_query_cost_ms` is the setting to look at rather than the budget.

`CACHE CLEAR` empties the cache; `CACHE ENABLE` and `CACHE DISABLE` turn it on and off without a restart, which makes an A/B measurement of a live workload possible.

## Vector dimension

The store's dimension is fixed by the first vector it receives; `vectors.index_presize_dimension` only pre-sizes the ANN index. The dimension multiplies three things at once: the memory each vector occupies, the work a distance computation does, and the size of an ANN index built over the vectors.

The scanning path is linear in dimension, so halving the dimension roughly halves scan cost. Only dimension 128 has measured figures, in [Benchmarks](./benchmarks.md#search-latency); other dimensions follow that scaling but have not been measured. Where the embedding model allows a choice, a smaller dimension is cheaper in every dimension of cost at once, and the quality difference is a property of the model rather than of nvecd.

`vectors.distance_metric` selects `cosine`, `dot` or `l2`. Cosine normalises, which lets the store keep a precomputed norm per vector and reduce the per-candidate work to a dot product.

## Confirming SIMD is active

The distance kernels have AVX2, NEON and scalar implementations, selected at run time from the CPU's reported features. The server logs the selection once at startup, in the `simd` field of the `server_starting` line:

```text
{"time":"<time>","level":"info","event":"server_starting","version":"<version>","simd":"NEON"}
```

With `logging.json: false` the same fields come as `[<time>] [info] event=server_starting version=<version> simd=NEON`.

The value is `AVX2` on x86_64 with AVX2, `NEON` on 64-bit ARM, and `Scalar` where neither is available. `Scalar` on a machine that should have one of the others points at the build rather than the CPU: an AVX2 build is only produced when the compiler accepted `-mavx2` at configure time, which CMake reports as a status line during configuration.

## Memory sizing

Vector memory is arithmetic rather than a measurement. The store keeps one contiguous matrix, one norm per vector, one bit each for the normalised and deleted flags, and the item id string with its index entry:

```text
bytes ≈ vectors × dimension × 4      (the matrix, float32)
      + vectors × 4                  (norms)
      + vectors × 2 / 8              (normalised and deleted bits)
      + vectors × (id length + index overhead)
```

The matrix dominates the store as soon as the dimension is more than a few dozen: at dimension 768, a million vectors is about 3 GB of matrix, and everything else in the store is rounding. An ANN index is a separate allocation on top of that. `hnsw` reads the store's matrix instead of copying it and holds a norm per vector and the graph's adjacency lists. When a vector is replaced, it keeps the old row in a stash until the next rebuild, so the graph keeps routing through it. `ivf` holds the centroids, the inverted lists of ids, and a copy of each vector still waiting in the write buffer. `INFO` reports the index as `ann_index_bytes` and the stash within it as `ann_stash_bytes`. Deleting a vector does not shrink the matrix — it sets a tombstone, and the space returns when the store defragments.

Event memory has no comparable formula, because the co-occurrence index is a map of maps whose width depends on the data. It grows with the number of items that have neighbours, times the neighbour count each has accumulated, and both string keys are stored, plus one state per item per context. `max_neighbors_per_item` is what bounds it.

Cache memory is bounded by `max_memory_mb` and reported exactly by `CACHE STATS`.

Rather than estimating the total, read it. `INFO` reports `used_memory_bytes`, the sum of `events_bytes`, `vectors_bytes`, `cooccurrence_bytes` and `metadata_bytes`, with `vector_matrix_bytes` (vectors times dimension times four) as the vector matrix alone; the HTTP metrics endpoint reports the same total as `nvecd_memory_bytes`. Both exclude the cache and the ANN index, which `cache_memory_bytes` and `ann_index_bytes` report. `process_rss_bytes` is what the operating system holds for the process, where the platform can tell. None of these includes allocator overhead, so size the machine against what the operating system reports for the process, using these to attribute it.

### Memory limit

`memory.limit_mb` (default 0, off) caps the process's resident memory. The server samples its RSS once a second. At or above the limit it refuses writes that grow the data (`EVENT ADD`, `EVENT SET`, `VECSET` and `METASET`) with `NOMEMORY Memory limit reached; delete data or raise memory.limit_mb`, or HTTP `507`, until RSS falls to 95% of the limit or below. Deletes (`EVENT DEL`, `VECDEL`, `ITEMDEL`, `CTXDEL`), reads and snapshots are served throughout. While limited, a glibc build asks the allocator to return free pages, once when the limit is reached and every 30 seconds after. `INFO` reports `memory_limit_bytes` and `memory_limited`, `/metrics` reports `nvecd_memory_limit_bytes` and `nvecd_memory_limited`, and `SET memory.limit_mb` changes the limit at runtime.

The check is a sample, so writes in the second before it can take RSS past the limit; set the limit below the memory the machine can give the process. A replica applies replicated records whatever its own limit (see [Replication](./replication.md#limits-and-non-goals)).

## Monitoring

### INFO

```bash
nvecd-cli INFO
```

The response is grouped into sections and ends with `END`. `total_commands_processed` and `failed_commands` give the error rate; `performance.max_connections` minus the sum of `active_connections` and `http_active_connections` gives connection headroom, idle HTTP keep-alive connections included, and the `connections_refused_*` counters say why connections were turned away; `busy_workers` and `queued_connections` show whether TCP connections wait for a worker, and `http_busy_workers` against the number of CPU cores shows HTTP saturation, since HTTP requests do not queue; `event_commands`, `sim_commands` and `vecset_commands` give the read-write mix; `memory_health` is the server's own assessment of memory pressure; `cache_hit_rate` repeats the cache's headline number; the `cmdstat_*` lines give calls and failures per command group, and `tracked_ids`, `contexts`, `vectors`, `metadata_items` and `total_events` give the data volume the rest of the numbers apply to.

The three `connections_refused_*` counters count TCP, Unix-socket and HTTP connections refused when they were accepted, each under the first check that refused it, in the order the checks run (connection limit, allow lists, per-address limit); a Unix-socket connection has no address, so it can only be counted under `connections_refused_limit`: `connections_refused_limit` rising means `performance.max_connections` is too low for the load, `connections_refused_acl` means connections arrive from addresses outside the allow lists, and `connections_refused_per_ip` means one address is using up its share. A request refused after its connection was admitted is counted in a `requests_refused_*` counter instead, described next. The replication listener counts its own refusals in `replication_connections_refused_limit`, `replication_connections_refused_acl` and `replication_handshakes_refused` (see [Replication](./replication.md#monitoring)).

The five `requests_refused_*` counters count requests refused after their connection was admitted, by reason: `requests_refused_acl` an HTTP request whose route's allow-list does not admit the address, `requests_refused_rate_limit` a TCP or HTTP request that found its rate-limit bucket empty, `requests_refused_buffer_limit` a request refused as too large, `requests_refused_busy` a TCP or Unix-socket request refused because the worker pool did not accept it, and `requests_refused_auth` a request refused for no or a wrong password while `security.requirepass` is set. A refused request that names a command, any TCP or Unix-socket line or an HTTP request to a command route, is also counted in `failed_commands` under its group; one to another HTTP path is counted only in its `requests_refused_*` counter. `requests_refused_rate_limit` rising means `api.rate_limiting` is too tight for the load or one client sends too fast, and `requests_refused_busy` means `performance.thread_pool_size` is too small for the load.

`connections_closed_response_buffer_limit` counts TCP and Unix-socket connections the server closed after admitting them because a reply did not fit the response buffer: the reply would have taken the connection's unsent replies past 16 MiB, or the reactor's process-wide budget `performance.reactor_max_total_buffered_bytes` was used up. The reply is dropped, the requests still waiting are discarded, and the connection is closed once its earlier replies are flushed. A connection is counted once, however many of its replies did not fit; a command whose reply was dropped stays counted in `total_commands_processed` and, if it failed, in `failed_commands`. A rising count means clients send requests faster than they read the replies, ask for replies larger than 16 MiB, or `performance.reactor_max_total_buffered_bytes` is too low for the load.

A listener logs each refusal type at most once per address in a 60-second window, and for at most 10 addresses per window. The lines held back are reported in `suppressed_since_last_log` on the first line of that type logged after the window ends; until another refusal of that type arrives they are not reported. The counts stay exact: `connections_refused_*` and `replication_connections_refused_*` for refused connections, `replication_handshakes_refused` for refused handshakes, the `requests_refused_*` counters for refused requests, a too-large one included (`request_buffer_limit_reached`: `ERROR TOOLARGE` on TCP, `413` on HTTP), with `failed_commands` under the group its verb or route names for each that names a command, and `connections_closed_response_buffer_limit` for connections closed on a response buffer limit (`response_buffer_limit_reached`).

### The metrics endpoint

With `api.http.enabled` set, the server exposes Prometheus text format:

```bash
curl http://localhost:8080/metrics
```

It publishes `nvecd_start_time_seconds`, `nvecd_commands_total` and `nvecd_commands_failed_total` broken down by command group, `nvecd_memory_bytes`, `nvecd_vectors`, `nvecd_events_total`, `nvecd_contexts`, and the cache series `nvecd_cache_queries_total`, `nvecd_cache_hits_total`, `nvecd_cache_misses_total`, `nvecd_cache_hit_ratio` and `nvecd_cache_entries`, among the others that [http-api.md](./http-api.md#metrics) lists against their `INFO` keys.

Rate of change is what to alert on. A `nvecd_cache_hit_ratio` that falls while `nvecd_commands_total` for `vecset` rises means writes are invalidating faster than reads can repopulate; `nvecd_memory_bytes` rising while `nvecd_vectors` is flat means the growth is on the event or metadata side, which `events_bytes`, `cooccurrence_bytes` and `metadata_bytes` tell apart.

### Health endpoints

Four endpoints, all uncounted, so probing them does not move the command counters:

| Endpoint | Purpose |
|---|---|
| `GET /health` | A bare liveness answer with a timestamp |
| `GET /health/live` | Liveness probe; 200 while the process is running |
| `GET /health/ready` | Readiness probe; 200 when ready, 503 while a snapshot is loading |
| `GET /health/detail` | Per-component status, uptime, and counts for the event store, vector store, co-occurrence index and metadata store |

`GET /health/ready` is the one to put behind a load balancer: it reports `not_ready` with a 503 while the server is loading a snapshot, which is exactly the window in which it is listening but cannot answer usefully.

```bash
curl -s http://localhost:8080/health/detail
```

The response carries `status`, `uptime_seconds` and a `components` object, whose `vector_store` names the vector count and dimension, `event_store` the context and event counts, `cooccurrence_index` the number of items with neighbours, and `metadata_store` the number of items with a metadata map.

## Diagnosing a slow query

Work through the settings in the order they affect cost.

1. Check the startup log for the SIMD selection. `Scalar` where AVX2 or NEON was expected costs more than any configuration change will recover.
2. Turn on debug output with `DEBUG ON` and re-run the query in the same session — the setting is per-connection, so a separate one-shot invocation does not inherit it. Each `SIM` and `SIMV` response then carries an appended block giving the mode that answered, the query time in microseconds, the result count before `min_score=` was applied (`candidates`) and the count after it (`results`). Candidates far above results means `min_score=` is discarding most of what the search returned, so a smaller `top_k` would answer the same question for less work.
3. Read `CACHE STATS`. A hit rate near zero with `total_queries` climbing usually means `min_query_cost_ms` is above the query's actual cost, so nothing is being stored.
4. Check whether the mode is doing more work than the question needs — a fusion query where `mode=vectors` would answer pays for both signals.
5. Check the corpus size against the index type. A `flat` index scans everything; if the corpus has outgrown the latency budget, that is a structural answer, not a tuning one.

For memory rather than latency, `nvecd_memory_bytes` says only that the stores are growing; the `INFO` rows `events_bytes`, `vectors_bytes`, `cooccurrence_bytes` and `metadata_bytes` say which one, alongside `cache_memory_bytes` and `ann_index_bytes`. Then bound that side: `max_memory_mb` for the cache, `max_neighbors_per_item` and `max_contexts` for events, and dimension or corpus size for vectors.

## Running on more than one machine

A primary streams its WAL to replicas over a dedicated replication port; [Replication](./replication.md) covers setup, handover and failover. Each replica serves reads from its own copy, so read traffic can be spread across replicas, each answering from the records it has applied; `replication_lag_records` shows how far behind it is. Writes go to the primary only. There is no clustering, sharding or distributed query: every node holds the whole dataset and is sized as one server.

A new replica, or one that fell behind past what the primary keeps, receives a full sync, which costs one snapshot on the primary and one load on the replica.

To measure what a snapshot costs on your data, since no benchmark in the repository produces it: time the `DUMP SAVE` round trip and read the resulting file's size.

```bash
time nvecd-cli DUMP SAVE
ls -l /var/lib/nvecd/snapshots/
```

Run it against a populated server at the scale you actually operate at. In `fork` mode the save happens in a forked child, so the round trip is close to the fork cost rather than the write cost, and the file appears after the command has already returned; `DUMP STATUS` reports whether one is still in progress. See [Persistence](./persistence.md) for what the modes do.
