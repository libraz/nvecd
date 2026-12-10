# Getting started

One session from an empty server to a saved snapshot: a handful of events, the three search modes, a query vector, a metadata filter, and the server statistics. Every command below is run against the same running server, in order. The exhaustive syntax for each command is in [TCP protocol](./protocol.md); this page explains what the answers mean.

## Build

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make
```

The binaries land in `build/bin/`: `nvecd` (the server) and `nvecd-cli` (the client). System packages, build options and installing the binaries are covered in [Installation](./installation.md).

## Start the server

`examples/config.yaml` carries every option at its default. The one value worth changing before a first run is the snapshot directory, which defaults to `/var/lib/nvecd/snapshots` and is not writable by an ordinary user; the server would stop at startup with `Error: snapshot.dir /var/lib/nvecd/snapshots: Permission denied`. Point it somewhere writable (the server creates the directory when it is missing):

```bash
mkdir -p /tmp/nvecd-data
sed 's|/var/lib/nvecd/snapshots|/tmp/nvecd-data|' examples/config.yaml > /tmp/nvecd.yaml
./build/bin/nvecd -c /tmp/nvecd.yaml
```

The log writes `server_started` once the server accepts connections; each listener that opened has written its `listener_started` line before it, and one that failed `listener_start_failed`. Leave it running and use a second terminal for everything below. Every configuration key is described in [Configuration](./configuration.md).

## Record events

An event says that an item was acted on inside a context. The context is any grouping key — here, three sessions:

```bash
./build/bin/nvecd-cli -p 11017 EVENT alice ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT alice ADD gasket 80
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD flange 95
./build/bin/nvecd-cli -p 11017 EVENT carol ADD gasket 70
./build/bin/nvecd-cli -p 11017 EVENT carol ADD flange 60
```

Each one answers `EVENT`. The score is an integer weight in the range 0 to 100; it is not a rating, only a relative strength for that interaction.

`CTXGET alice` lists what a context holds now: one line per item with its score and the timestamp of its last change, oldest change first. It is a read command, so it needs no authentication.

## Search on co-occurrence

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=events
```

```text
(2 results)
1) flange (score: 9500.0000)
2) gasket (score: 8000.0000)
```

`widget` shared a context with `flange` once (`bob`, weights 100 and 95) and with `gasket` once (`alice`, weights 100 and 80). Each shared context contributes the product of the two event weights, and the contributions add up: 9500 and 8000. Co-occurrence scores are unbounded sums, not similarities in [0, 1] — comparing them across two different query items is meaningless. [Events and co-occurrence](./events-and-co-occurrence.md) covers the scoring rule, decay and pruning.

An item that has never appeared in an event has no entry in the index at all:

```bash
./build/bin/nvecd-cli -p 11017 SIM bolt 10 mode=events
```

```text
(0 results)
```

`nvecd-cli` renders the response; it is not the response. The server speaks a line-based text protocol, and the same query on the wire looks like this:

```text
OK RESULTS 2\r\n
flange 9500.0000\r\n
gasket 8000.0000\r\n
END\r\n
```

Scores are always rendered with four decimal places on the wire, and the CLI prints them as it received them.

## Add vectors

Vectors come from outside — nvecd stores and compares them but does not produce them. Four items, four dimensions each. `bolt` has no events at all, and `widget`, `gasket` and `flange` now carry both signals:

```bash
./build/bin/nvecd-cli -p 11017 VECSET widget 0.10 0.20 0.30 0.40
./build/bin/nvecd-cli -p 11017 VECSET gasket 0.15 0.18 0.32 0.41
./build/bin/nvecd-cli -p 11017 VECSET flange 0.90 0.10 0.05 0.02
./build/bin/nvecd-cli -p 11017 VECSET bolt   0.11 0.21 0.29 0.39
```

Each answers `VECSET`. The first vector stored fixes the dimension for the whole store, and every later vector must have the same length. Four dimensions keep this example readable; `vectors.index_presize_dimension` in the shipped configuration is 768.

## Search on vectors

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors
```

```text
(3 results)
1) bolt (score: 0.9994)
2) gasket (score: 0.9954)
3) flange (score: 0.2677)
```

The metric is `vectors.distance_metric`, cosine by default, so the score is a cosine similarity and the query item itself is excluded. `bolt` ranks first even though nothing has ever been done with it: its embedding is close to `widget`'s, and that is all this mode looks at. [Vector search](./vector-search.md) covers the metrics and the ANN index types.

## Blend the two

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion
```

```text
(3 results)
1) bolt (score: 0.6000)
2) gasket (score: 0.5967)
3) flange (score: 0.4000)
```

Three things changed. The candidate set is the union of both searches, so `bolt` (vector only) and `flange` (strong on events, weak on vectors) both survive. Each source's scores are min–max normalized across its own candidate list before the blend, which puts the two incomparable scales — a cosine similarity and a co-occurrence sum — onto the same range. The normalized scores are then combined with the configured weights, `similarity.fusion_vector_weight` 0.6 for vectors and `similarity.fusion_event_weight` 0.4 for events.

The normalization is relative, and with only two co-occurrence candidates it has an edge to it: `gasket` is the weaker of the two on the event side, so min–max maps it to 0 there and its 0.5967 comes entirely from the vector side. The effect fades as the candidate list grows.

An item with no events at all shows the other half of the behaviour:

```bash
./build/bin/nvecd-cli -p 11017 SIM bolt 10 mode=fusion
```

```text
(3 results)
1) widget (score: 0.9994)
2) gasket (score: 0.9953)
3) flange (score: 0.2901)
```

`bolt` has no co-occurrence neighbours, so the event source contributes no candidates and the vector source is taken alone at weight one. With nothing to weigh it against, it is not normalized either: the scores are the plain cosine similarities `mode=vectors` would return, so a `min_score=` cuts the same items in both modes.

Adding `adaptive=on` makes the weight follow the query item's own data density instead of the fixed 0.6 / 0.4:

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion adaptive=on
```

```text
(3 results)
1) bolt (score: 0.8720)
2) gasket (score: 0.8672)
3) flange (score: 0.1280)
```

`widget` has two co-occurrence neighbours against an `adaptive_maturity_threshold` of 50, so it counts as a new item and the vector weight rises to 0.872. As its neighbour count grows towards the threshold, that weight falls towards `adaptive_min_vector_weight`. [Fusion](./fusion.md) covers the weights and the normalization in full.

## Search with a query vector

`SIMV` takes the vector instead of an item ID, so the query does not have to correspond to anything stored:

```bash
./build/bin/nvecd-cli -p 11017 SIMV 3 0.50 0.30 0.20 0.10
```

```text
(3 results)
1) flange (score: 0.8685)
2) gasket (score: 0.6569)
3) bolt (score: 0.6367)
```

The query vector must have the store's dimension. Nothing is excluded from the candidate set — with no query item, there is no self-match to remove — so `widget` is a possible result here as well.

## Narrow the results

Metadata is attached per item. The item needs no vector, so an item known only from its events can carry metadata too:

```bash
./build/bin/nvecd-cli -p 11017 METASET widget category:tools
./build/bin/nvecd-cli -p 11017 METASET gasket category:seals
./build/bin/nvecd-cli -p 11017 METASET flange category:tools
./build/bin/nvecd-cli -p 11017 METASET bolt   category:tools
```

`filter=` drops any candidate whose metadata does not match. It accepts `=`, `:`, `!=`, `>`, `<`, `>=`, `<=`, `in(a|b|c)` and `nin(a|b|c)`, and several conditions separated by commas are combined with AND:

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors filter=category:tools
```

```text
(2 results)
1) bolt (score: 0.9994)
2) flange (score: 0.2677)
```

`min_score=` cuts the tail instead, after scoring:

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors min_score=0.5
```

```text
(2 results)
1) bolt (score: 0.9994)
2) gasket (score: 0.9954)
```

A threshold means different things in different modes: it is a cosine similarity in `mode=vectors`, a normalized blend in `mode=fusion` (or the lone side's own scale when only one side has candidates), and a raw co-occurrence sum in `mode=events`.

## Look at the server state

```bash
./build/bin/nvecd-cli -p 11017 INFO
```

```text
INFO

# Server
version: 0.9.0
uptime_seconds: 0

# Stats
total_commands_processed: 24
failed_commands: 0
total_connections_received: 24
active_connections: 1
http_connections_received: 0
http_active_connections: 0
connections_refused_limit: 0
connections_refused_acl: 0
connections_refused_per_ip: 0
connections_closed_response_buffer_limit: 0
requests_refused_acl: 0
requests_refused_rate_limit: 0
requests_refused_buffer_limit: 0
requests_refused_busy: 0
requests_refused_auth: 0
busy_workers: 1
queued_connections: 0
http_busy_workers: 0
event_commands: 6
sim_commands: 9
vecset_commands: 4
wal_replay_records_skipped: 0

# Commandstats
cmdstat_event: calls=6,failed=0
cmdstat_sim: calls=9,failed=0
cmdstat_vecset: calls=4,failed=0
cmdstat_vecdel: calls=0,failed=0
cmdstat_metaset: calls=4,failed=0
cmdstat_itemdel: calls=0,failed=0
cmdstat_ctxdel: calls=0,failed=0
cmdstat_ctxget: calls=0,failed=0
cmdstat_rec: calls=0,failed=0
cmdstat_top: calls=0,failed=0
cmdstat_info: calls=1,failed=0
cmdstat_config: calls=0,failed=0
cmdstat_dump: calls=0,failed=0
cmdstat_cache: calls=0,failed=0
cmdstat_replication: calls=0,failed=0
cmdstat_other: calls=0,failed=0

# Memory
used_memory_bytes: 4440
used_memory_human: 4.34KB
vector_matrix_bytes: 64
events_bytes: 1480
vectors_bytes: 640
cooccurrence_bytes: 1136
metadata_bytes: 1184
ann_index_bytes: 0
ann_stash_bytes: 0
memory_limit_bytes: 0
memory_limited: 0
memory_health: healthy
process_rss_bytes: 12189696
process_rss_human: 11.6MB
process_rss_peak_bytes: 12189696
process_rss_peak_human: 11.6MB
total_system_memory_bytes: 137438953472
total_system_memory_human: 128GB
available_system_memory_bytes: 76718260224
available_system_memory_human: 71.4GB
system_memory_usage_ratio: 0.4418

# Cache
cache_enabled: 1
cache_entries: 0
cache_memory_bytes: 0
total_queries: 8
cache_hits: 0
cache_misses: 8
cache_hit_rate: 0.0000
evictions: 0
total_time_saved_ms: 0.00

# Data
tracked_ids: 3
contexts: 3
vectors: 4
dimension: 4
metadata_items: 4
total_events: 6
deleted_items: 0
deleted_item_events_dropped: 0

# Maintenance
decay_runs: 0
decay_last_duration_ms: 0
decay_last_timestamp: 1788427790
cooccurrence_pairs: 6
cooccurrence_sweep_passes: 3
cooccurrence_sweep_removed: 0
contexts_evicted: 0
context_states_evicted: 0
snapshot_last_size_bytes: 0
snapshot_last_duration_ms: 0

# Replication
role: primary
replication_history_id: 
wal_sequence: 0
wal_durable_sequence: 0
replication_source: 
replication_link_state: none
replication_applied_sequence: 0
replication_lag_records: 0
replication_lag_ms: 0
replication_replicas: 0
replication_config_mismatch: 0
replication_records_skipped: 0
replication_full_syncs: 0
replication_connections_refused_limit: 0
replication_connections_refused_acl: 0
replication_handshakes_refused: 0
replication_handover_state: none
replication_last_handover_result: 
END
```

`tracked_ids` is 3, not 4: it counts items known to the co-occurrence index, and `bolt` has only a vector. `cooccurrence_pairs` is 6 because each of the three pairs is stored in both directions. The `# Maintenance` section reports the decay, the background sweep, the eviction counters and the newest snapshot; `decay_last_timestamp` is the moment the decay schedule started, because nothing has decayed yet. `vector_matrix_bytes` is the vector matrix alone — four vectors of four floats, 64 bytes — while `used_memory_bytes` totals the event, vector, co-occurrence and metadata stores.

The cache stored nothing. Every query above ran far below `cache.min_query_cost_ms`, which is 10 ms, and a query cheaper than that is not worth caching. The eight misses are the eight `SIM` lookups; an unfiltered `SIMV` is not cached at all under the default policy. [Caching](./caching.md) covers the policies and the invalidation rules.

## Keep the state

Everything so far lives in memory. `DUMP SAVE` writes a snapshot of events, co-occurrence, vectors and metadata into `snapshot.dir`. Startup recovery only considers files whose name ends in `.nvec` or `.dmp`, so `DUMP SAVE` refuses any other name. Without an argument it writes the shipped `snapshot.default_filename`, `nvecd.nvec`; here the name is given explicitly:

```bash
./build/bin/nvecd-cli -p 11017 DUMP SAVE nvecd.dmp
```

```text
DUMP_SAVE_STARTED /tmp/nvecd-data/nvecd.dmp
```

The default snapshot mode is `fork`, so the response reports that a background save has started rather than that it has finished, and the path is the resolved absolute form of `snapshot.dir` (on macOS, `/tmp` resolves to `/private/tmp`). `DUMP STATUS` reports the outcome:

```bash
./build/bin/nvecd-cli -p 11017 DUMP STATUS
```

```text
DUMP_STATUS
status: completed
filepath: /tmp/nvecd-data/nvecd.dmp
start_time: 1788427835
end_time: 1788427836
file_size: 1065
END
```

Restarting the server with the same configuration loads it — the log writes a `recovery_snapshot_loaded` line whose `filepath` is `/tmp/nvecd-data/nvecd.dmp`, and `SIM widget 10 mode=events` answers as it did before the restart. Automatic snapshots (`snapshot.interval_sec`), the write-ahead log and what a restart replays are covered in [Persistence](./persistence.md).

The same commands are available over HTTP when `api.http.enabled` is on ([HTTP API](./http-api.md)), and from C and C++ through the client library ([Client library](./client-library.md)).
