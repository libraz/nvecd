# Replication

A primary nvecd node streams its write-ahead log to one or more replicas. Each replica applies the same records in the same order, keeps its own WAL and snapshots, and serves reads from its own copy. Writes go to the primary only. This page covers how to set the pair up, how a replica catches up, how to move the primary role on purpose and after a failure, and what to watch while it runs.

![A primary streaming its WAL to two replicas over the replication port, with clients writing to the primary and reading from all three](../images/replication-topology.svg)

## How it works

Every node that replicates has the WAL enabled with vector bodies in it, because the WAL is what a replica rebuilds from. A primary opens a dedicated replication listener, separate from the client TCP and HTTP ports. A replica connects to it, describes the history it already holds, and the primary answers in one of three ways:

- **Continue.** The replica's position is still on the primary's history and the records after it are still on disk. The primary streams from the next record.
- **Full sync.** The replica holds nothing, or the records it needs have been truncated. The primary sends a snapshot, the replica installs it, and streaming starts after the snapshot's checkpoint.
- **Refuse.** The replica cannot follow this primary as it is: wrong password, a history the primary does not know, a position past the end of the primary's history, and so on. The replica keeps retrying and reports the reason.

Once streaming, the primary sends each record after it is durable in its own WAL. The replica appends it to its own WAL, applies it to its stores, and acknowledges the position it reached. Both sides send a frame at least every quarter of `replication.timeout_ms` (default 10000, from 1000 to 600000), and a link with no frame for the whole timeout is dropped and reconnected.

Replication is asynchronous. A client's write is answered once the primary has applied it and has not waited for any replica. A write the primary acknowledged and no replica had received is lost if the primary is lost and a replica is promoted in its place. A planned handover, described below, loses nothing: it stops writes, waits for the target to hold every record, and only then moves the role.

A replica does not run decay maintenance of its own. Decay on the primary is written to the WAL like any other change, so the replica's co-occurrence scores follow the primary's.

## Setting up a primary and a replica

Both nodes need the WAL with vector bodies, and both should open a replication listener. The primary needs one to accept replicas. The replica needs one so it can accept the old primary as a replica after a handover, and a handover finds its target by that listener's port.

```yaml
wal:
  enabled: true
  include_vectors: true
  dir: /var/lib/nvecd/wal

network:
  allow_cidrs: ["10.0.0.0/24"]   # clients and the other nodes

replication:
  initial_role: primary          # replica on the second node
  password: "change-me"          # the same value on every node
  listen:
    enabled: true
    bind: 10.0.0.11              # this node's own address
    port: 11019
```

`replication.listen.bind` defaults to `127.0.0.1`, which no other node can reach. The listener admits only peers in `network.allow_cidrs`, and an empty list admits none, so the other nodes' addresses must be in it.

`initial_role` is read only on the first start, while `<wal.dir>/replication.state` does not exist. From then on the state file decides the role, and a role changes only through the `REPLICATION` commands below. With `listen.enabled` true the configuration is refused at startup with a `config_load_failed` line unless `initial_role` is written out and both WAL settings are true:

```text
{"time":"<time>","level":"error","event":"config_load_failed","path":"/etc/nvecd/config.yaml","error":"replication.initial_role must be set when replication.listen.enabled is true"}
{"time":"<time>","level":"error","event":"config_load_failed","path":"/etc/nvecd/config.yaml","error":"replication.listen.enabled requires wal.enabled and wal.include_vectors to be true"}
```

The node creates `wal.dir` itself. When it cannot, startup stops with `Error: wal.dir <dir>: <reason>` and exit status 1.

Start both nodes, then point the replica at the primary:

```bash
nvecd-cli -h 10.0.0.12 REPLICATION FOLLOW 10.0.0.11 11019
```

```text
OK REPLICATION_FOLLOWING source=10.0.0.11:11019 sync=fullsync
```

`sync` is the primary's answer to a probe sent before the role changes: `fullsync` for an empty replica, `continue` for one already on the primary's history. An empty replica needs no `DISCARD`. The source is saved in the state file, so a restarted replica reconnects by itself. When the probe fails, nothing changes and the command returns the reason:

| Reply | Meaning |
|---|---|
| `ERROR INTERNAL cannot connect: <detail>` | The primary's replication port did not answer |
| `ERROR CONFLICT follow refused: <code>` | The primary refused this replica; the codes are listed under [When the link fails](#when-the-link-fails) |
| `ERROR ARG cannot follow self` | The address is this node's own listener |
| `ERROR CONFLICT cannot change role: <reason>` | This node cannot change role now: `durability failed`, `snapshot in progress` (a `lock`-mode `DUMP SAVE` is running) or `loading` (a `DUMP LOAD` is running); or the state file could not be written. A shutdown that begins during a role change is answered `ERROR SHUTDOWN Server is shutting down` instead |

`FOLLOW` sent to a primary disconnects that primary's own replicas, which are then refused with `not_primary` until each is pointed at a primary.

A replica that has never completed a sync holds no data it can serve. Until the first full sync is installed it reports `loading`: `GET /health/ready` returns 503, TCP searches are refused with `ERROR LOADING Snapshot load in progress`, and `/sim`, `/simv`, `/rec`, `/top` and `/ctxget` over HTTP return 503 with `{"code":"LOADING","error":"Snapshot load in progress"}` and `Retry-After: 1`.

### Starting a node that must not take writes

`--standby` starts a node as a replica with no source, whatever its state file says:

```bash
nvecd --standby /etc/nvecd/config.yaml
```

It keeps the history in the state file and clears the source and any unfinished handover. The node takes no writes: it stays a replica until it is promoted with `PROMOTE` or a handover to it, and `REPLICATION FOLLOW` gives it a primary to follow. Use it to bring a failed primary back without it accepting writes on the old history (see [Unplanned failover](#unplanned-failover)). It requires the same WAL settings as a listener; without them startup stops with `Error: --standby requires wal.enabled and wal.include_vectors to be true`.

### A node with a WAL and no listener

A node with the WAL and vector bodies on, but `replication.listen.enabled` false, still accepts every `REPLICATION` command and can `FOLLOW` a primary. It accepts no replicas of its own and keeps no WAL for them, so `replication.wal_retain_mb` has no effect there. While such a node is a primary that has never followed anyone, it keeps its replication state in memory and writes no state file, and `replication_history_id` is empty. Its first `FOLLOW` writes the file.

A node without the WAL, or with `wal.include_vectors` false, cannot replicate. `REPLICATION STATUS` succeeds and reports a primary with no link and no replica lines, as `INFO` does; `FOLLOW`, `PROMOTE` and `HANDOVER` answer `ERROR CONFLICT replication is not enabled`.

## Catching up: continue or full sync

![A reconnecting replica: if its next record is still in the primary's WAL it continues from there, otherwise the primary sends a snapshot and streams from its checkpoint](../images/replication-catch-up.svg)

A replica that reconnects after a restart or a network break continues from where it stopped when the primary still holds the next record in a WAL segment. Otherwise it is sent a full sync. Two settings on the primary decide how long that stays possible:

- **`replication.wal_retain_mb`** (default 1024) keeps that much WAL on disk past each snapshot checkpoint, so a replica that was away briefly continues instead of taking a snapshot. It applies only while `listen.enabled` is true. The newest segment is never deleted.
- **`replication.max_lag_mb`** (default 4096, 0 = unlimited) bounds how much WAL one connected replica may hold back from truncation. A replica that falls further behind is disconnected and continues or takes a full sync when it reconnects.

Both can be changed at runtime with `SET`. A full sync reuses the primary's newest snapshot when the WAL written since it is small enough: at most half of `max_lag_mb`, or `wal_retain_mb` when `max_lag_mb` is 0. Otherwise, or when there is no snapshot to reuse, the primary takes a fresh one first.

A full sync replaces the replica's whole dataset. The replica receives the snapshot into a temporary file in its snapshot directory and verifies it; a replica that already holds data keeps serving it meanwhile. To install the snapshot, the replica marks itself as needing a sync, drops its current dataset and WAL, and loads the snapshot. From the start of the install it is `loading` and serves no reads, and its previous data is gone. An empty replica, or one whose last sync did not finish, is `loading` from the start of the transfer. If the install fails, the replica holds no data and stays `loading` until a later full sync succeeds.

### Histories and DISCARD

Each promotion starts a new history id, recorded in every node's state file with the sequence it began at. A replica can continue from a primary only if the replica's last history is one the primary knows and its position does not run past the end of that history. Two cases are refused instead:

- `unknown_history`: the replica holds data from a history the primary has never had, for example a node that was a primary on its own.
- `diverged`: the replica accepted writes on a history after the point where the primary left it, for example an old primary that kept taking writes after a replica was promoted.

`REPLICATION FOLLOW <host> <port> DISCARD` turns both into a full sync, so the replica's own data is dropped and replaced by the primary's. DISCARD is consent for the one `FOLLOW` it was given with. It is cleared once the replica adopts the primary's history: when a continue is accepted, or when the full sync is installed. A reconnect before that still carries it; a divergence found on a reconnect after that is refused until the operator repeats `DISCARD`.

`DUMP LOAD` on a primary replaces its data and starts a new history. Connected replicas are disconnected, and each reconnect is refused with `unknown_history` until it is given `FOLLOW ... DISCARD`. `DUMP LOAD` on a replica is refused with `ERROR CONFLICT DUMP LOAD is not allowed on a replica`. While a `FOLLOW`, `PROMOTE` or `HANDOVER` is running, `DUMP LOAD` on a primary is refused with `ERROR READONLY Role change in progress`, or with `ERROR CONFLICT Role change in progress` when the role change starts while the file is being read.

A replica holding vectors of a different dimension from the primary's is refused with `dimension`. An empty replica is not compared, whatever dimension its configuration names.

## Planned handover

![The primary stops writes, waits until the target acknowledges the final sequence, then asks it to become primary and follows it; the refusal window is at most timeout_ms plus one second](../images/replication-handover.svg)

`REPLICATION HANDOVER <host> <port> <timeout_ms>` moves the primary role to one of its replicas without losing an acknowledged write. It is sent to the current primary. `<host> <port>` name the target by the address the primary sees it connect from and by the target's own replication listener port. The target must be an IPv4 peer with a listener on exactly that port.

1. Check that the primary lists the target as streaming. Before that, `HANDOVER` is refused. Take `<host>` and `<port>` from this line: the port as shown, and a host that resolves to the address shown.

   ```bash
   nvecd-cli -h 10.0.0.11 REPLICATION STATUS
   ```

   ```text
   replica0: addr=10.0.0.12:11019,state=streaming,acked_sequence=48211,lag_records=0,lag_ms=0
   ```

2. Send the handover to the primary:

   ```bash
   nvecd-cli -h 10.0.0.11 REPLICATION HANDOVER 10.0.0.12 11019 5000
   ```

   ```text
   OK REPLICATION_HANDED_OVER final_sequence=48230 primary=10.0.0.12:11019 follow_blocked=false
   ```

   The old primary stops admitting writes, waits for in-flight writes to finish, makes its WAL durable, and records the last sequence as `final_sequence`. It waits up to `timeout_ms` for the target to acknowledge that sequence. It then records itself as a replica of the target and asks the target to become primary, giving it the rest of `timeout_ms` to do so. On success the old primary follows the target; on a rejection it records itself as primary again. Before replying `OK`, the old primary probes the new one, which can add up to `replication.timeout_ms` to the reply.

3. Move client traffic. A virtual IP or a proxy that routes by `GET /health/primary` follows by itself; anything else is repointed now.

4. Point the other replicas at the new primary. A successful handover disconnects every other replica of the old primary, and they are refused with `not_primary` until each is given `FOLLOW`:

   ```bash
   nvecd-cli -h 10.0.0.13 REPLICATION FOLLOW 10.0.0.12 11019
   ```

Writes to the old primary are refused with `ERROR READONLY Role change in progress` from step 2 until the outcome is known, at most `timeout_ms` plus one second. After that they are refused with `ERROR READONLY Replica; writes go to the primary`. Both are retryable (see [Clients during a role change](#clients-during-a-role-change)).

Every reply other than `OK` is one of these:

| Reply | State afterwards | What to do |
|---|---|---|
| `ERROR CONFLICT handover target is not a streaming replica` | Unchanged; still primary | Check the target's line in `REPLICATION STATUS`: it must be `state=streaming`, its port must equal `<port>`, and `<host>` must resolve to its address |
| `ERROR INTERNAL handover timed out; still primary` | Still primary; writes resume | The target did not reach `final_sequence` within `timeout_ms`. Check its `lag_records`, then retry with a longer timeout |
| `ERROR CONFLICT handover rejected: <code>; still primary` | Still primary; writes resume | The target refused: `not_following`, `position_mismatch`, `loading`, `durability_failed` or `window_exceeded`. Fix the target, wait for `state=streaming` again, retry |
| `ERROR CONFLICT handover failed: <reason>; still primary` | Primary, but writes are refused with `PERSISTENCE Writes are refused until restart` until restart and `/health/primary` reports `durability_failed` | The WAL sync or the state-file write failed. Fix the disk and restart before retrying |
| `ERROR INTERNAL handover unresolved; this node is now a replica` | Replica of the target, `replication_handover_state: unresolved` | See below |
| `ERROR CONFLICT Role change in progress` | Unchanged | Another `REPLICATION` command is running; retry after it finishes |
| `ERROR CONFLICT not primary` | Unchanged | `HANDOVER` was sent to a replica; send it to the primary |
| `ERROR CONFLICT cannot change role: <reason>` | Unchanged | `durability failed`, `snapshot in progress` (a `lock`-mode `DUMP SAVE` is running) or `loading` (a `DUMP LOAD` is running). Retry once it has passed; `durability failed` needs a restart. A shutdown that begins during the role change is answered `ERROR SHUTDOWN Server is shutting down` |
| `ERROR ARG Invalid host: <v> (must be 1 to 255 printable ASCII bytes)`, `ERROR ARG Invalid port: <v> (must be 1 to 65535)`, `ERROR ARG Invalid timeout_ms: <v> (must be 1 to 600000)` | Unchanged | An argument is out of range; the text echoes the rejected value |
| `ERROR CONFLICT replication is not enabled` | Unchanged | `FOLLOW`, `PROMOTE` or `HANDOVER` on a node that has no WAL with vector bodies |

**Unresolved** means the target was asked to become primary and no answer came back within the window. The old primary has already made itself a replica of the target and keeps trying to follow it. Two cases:

- The target became primary. The old primary's link reaches `streaming` and the unresolved state clears by itself. Check the target with `REPLICATION STATUS`: `role: primary`.
- The target did not become primary. No node is primary. Promote one of them deliberately: `REPLICATION PROMOTE` on the target, or `REPLICATION PROMOTE FORCE` on the old primary. Plain `PROMOTE` on the old primary is refused with `ERROR CONFLICT handover unresolved; promote <host>:<port> or use FORCE`, so the old primary does not become a second primary beside a target that may already have taken the role. Use `FORCE` only after confirming the target is not primary and cannot become one.

When the new primary runs a newer version the old primary cannot follow, the reply carries `follow_blocked=true`; otherwise it carries `follow_blocked=false`. The handover itself succeeded; upgrade the old primary before it can follow.

`REPLICATION STATUS` on the old primary reports the result as `replication_last_handover_result`, for example `ok final_sequence=48230 primary=10.0.0.12:11019 follow_blocked=false`, `timed_out`, `not_streaming_replica`, `rejected: position_mismatch`, `failed: <detail>` or `unresolved`.

## Unplanned failover

![The primary is lost; a replica is promoted and starts a new history; the old primary is later started with --standby and follows the new primary, dropping writes the new primary never received](../images/replication-failover.svg)

When the primary is gone:

1. Make sure the old primary cannot come back as primary. Its state file still says primary, so a service manager that restarts it puts it back to taking writes on the old history. Disable the automatic restart, or change the unit to start with `--standby`.

2. Choose the replica to promote: the one with the highest `replication_applied_sequence` in `REPLICATION STATUS` on each replica. Promoting any other one loses more writes, and a replica that applied past the promoted one is refused with `diverged` when it follows.

3. Promote it:

   ```bash
   nvecd-cli -h 10.0.0.12 REPLICATION PROMOTE
   ```

   ```text
   OK REPLICATION_PROMOTED replication_history_id=4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e first_sequence=48212
   ```

   The replica stops its link, makes its WAL durable, and starts a new history whose first sequence follows the last record it applied. Writes the old primary acknowledged after that record are not on the new primary.

4. Point the other replicas at the new primary with `REPLICATION FOLLOW 10.0.0.12 11019`. One that had applied past the new primary's `first_sequence` minus one is refused with `ERROR CONFLICT follow refused: diverged`; `FOLLOW ... DISCARD` drops those records and takes a full sync.

`PROMOTE` is refused with `ERROR CONFLICT cannot promote: loading` while the replica is receiving or installing a full sync, or after one did not finish, because it holds no complete dataset. It is also refused with `ERROR CONFLICT already primary` on a primary, with `ERROR CONFLICT cannot change role: <reason>` for the reasons listed under `FOLLOW`, and with `ERROR CONFLICT cannot promote: <reason>` when the WAL sync or the state-file write fails. A replica that has never synced and holds no history is the exception: `PROMOTE` makes it a primary with an empty dataset and `first_sequence=1`, which is how a fresh node is started as a primary without a configuration change.

**Nothing prevents two primaries.** Promoting a replica while the old primary is still running and reachable by clients leaves both accepting writes, on two histories that cannot be merged. Make sure the old primary is stopped or fenced off from clients before promoting, or use a handover when it is still alive.

To bring the old primary back as a replica, start it with `--standby` so it does not take writes, then point it at the new primary:

```bash
nvecd --standby /etc/nvecd/config.yaml
nvecd-cli -h 10.0.0.11 REPLICATION FOLLOW 10.0.0.12 11019
```

If the old primary accepted no writes after the record the new primary was promoted at, it is accepted without `DISCARD`: it continues when the new primary still holds the next record, and otherwise takes a full sync (`sync=fullsync`). If it did, the follow is refused with `ERROR CONFLICT follow refused: diverged`, because those writes exist only on the old primary. Repeat with `DISCARD` to drop them and take a full sync:

```bash
nvecd-cli -h 10.0.0.11 REPLICATION FOLLOW 10.0.0.12 11019 DISCARD
```

## Clients during a role change

Writes reaching a node that cannot take them are refused before anything is applied, so a refused write can be resent unchanged.

| Refusal | When | HTTP |
|---|---|---|
| `READONLY Replica; writes go to the primary` | The node is a replica | 503, `Retry-After: 1` |
| `READONLY Role change in progress` | A `FOLLOW`, `PROMOTE` or `HANDOVER` is running on this node | 503, `Retry-After: 1` |
| `DUMP LOAD is not allowed on a replica` | `DUMP LOAD` on a replica | 409 |

Over TCP the refusal is `ERROR <TOKEN> <text>`: `CONFLICT` for a refused command or state (a role change that collides with another is `ERROR CONFLICT cannot change role: <reason>`), `SHUTDOWN` for a shutdown that begins during a role change, `ARG` for `Invalid host`, `Invalid port` or `Invalid timeout_ms` or for `cannot follow self`, and `INTERNAL` for `cannot connect`, `handover timed out` and `handover unresolved`. Reads, `DUMP SAVE` and `REPLICATION STATUS` are served on a replica.

After a `READONLY Replica` refusal the replica closes the connection, over TCP and over HTTP keep-alive. A client behind a virtual IP or a proxy that follows the primary therefore reaches the new primary on its next connection. A client using a Unix socket reconnects to the same node, which is still a replica, so it keeps being refused until the operator moves it.

The C++ and C clients retry the `READONLY` class only: a replica, a role change and a lock-mode snapshot. They do so when `readonly_retry_ms` in the client configuration is above 0 (default 0, which returns the refusal at once). The client disconnects, waits with a backoff that starts at 50 ms and doubles up to 500 ms, reconnects, repeats the last `AUTH` and `DEBUG ON`, and resends the command. `LOADING`, `PERSISTENCE` and every other refusal are returned at once. Past the deadline the call fails with `ErrorCode::kReadOnly` (`NVECDCLIENT_ERR_READ_ONLY` in the C API), and the message is the server's text followed by ` (retried for <n> ms)`, where `<n>` is the elapsed time in whole milliseconds. See [Client library](./client-library.md).

## Monitoring

`REPLICATION STATUS` (TCP) and `GET /replication/status` (HTTP) report the node's replication state; `INFO` carries the same keys in its `# Replication` section.

```text
OK REPLICATION_STATUS

# Replication
role: replica
replication_history_id: 4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e
wal_sequence: 48230
wal_durable_sequence: 48230
replication_source: 10.0.0.11:11019
replication_link_state: streaming
replication_applied_sequence: 48230
replication_lag_records: 0
replication_lag_ms: 0
replication_replicas: 0
replication_config_mismatch: 0
replication_records_skipped: 0
replication_full_syncs: 1
replication_connections_refused_limit: 0
replication_connections_refused_acl: 0
replication_handshakes_refused: 0
replication_handover_state: none
replication_last_handover_result: 
END
```

| Key | Meaning |
|---|---|
| `role` | `primary` or `replica` |
| `replication_history_id` | The current history, 32 hex characters; empty while a WAL-only primary holds its state in memory |
| `replication_source` | The primary a replica follows, `host:port` |
| `replication_link_state` | The replica's link; see [When the link fails](#when-the-link-fails). `none` on a primary |
| `replication_applied_sequence` | The last record a replica applied |
| `replication_lag_records` | Records the primary has made durable that this replica has not applied |
| `replication_lag_ms` | Milliseconds since this replica last had every durable record the primary reported; 0 while streaming and caught up |
| `replication_replicas` | Replicas connected to this primary |
| `replication_config_mismatch` | 1 while a connected peer's event settings differ from this node's |
| `replication_records_skipped` | Replicated records skipped for the same reasons startup replay skips them |
| `replication_full_syncs` | Full syncs received (on a replica) or served (on a primary) since the process started. A handover does not add one |
| `replication_connections_refused_limit` | Connections to the replication listener refused at accept with the `capacity` code because its 16 connection slots were taken |
| `replication_connections_refused_acl` | Connections to the replication listener refused at accept with the `acl` code because `network.allow_cidrs` does not admit the address |
| `replication_handshakes_refused` | Handshakes the replication listener answered with a `refuse` frame after reading the peer's hello, for any refuse code but `acl` and `capacity` (see the refuse codes below). A connection refused at accept is not counted here |
| `replication_handover_state` | `none`, `in_progress`, or `unresolved` |
| `replication_last_handover_result` | The last `HANDOVER` on this node, empty until one has run |

A primary adds one line per connected replica:

```text
replica0: addr=10.0.0.12:11019,state=streaming,acked_sequence=48230,lag_records=0,lag_ms=0
```

`addr` is the replica's address and its own replication listener port, `0` when it has none. `state` is `syncing` while the replica is being sent a full sync and `streaming` once records flow. A replica waiting for the primary to take a fresh snapshot for it is not listed yet and not counted in `replication_replicas`.

Lag is measured on each node's own monotonic clock; no clock is compared between nodes. On a replica, `replication_lag_ms` keeps growing while the link is down, so it shows how long the replica has been behind, not only how far. On the primary, each replica's `lag_ms` counts from the last time that replica had acknowledged every durable record.

The `/metrics` endpoint exports the same state as `nvecd_replication_role` (1 = primary), `nvecd_replication_link_up` (1 while streaming), `nvecd_replication_lag_records`, `nvecd_replication_lag_seconds`, `nvecd_replication_applied_sequence`, `nvecd_replication_replicas`, `nvecd_replication_config_mismatch`, `nvecd_replication_handover_unresolved`, `nvecd_replication_records_skipped_total`, `nvecd_replication_full_syncs_total`, `nvecd_replication_connections_refused_limit_total`, `nvecd_replication_connections_refused_acl_total` and `nvecd_replication_handshakes_refused_total`, alongside `nvecd_wal_sequence` and `nvecd_wal_durable_sequence`. See [HTTP API](./http-api.md).

Two health endpoints serve routing:

- `GET /health/primary` returns 200 on the node currently taking writes, and 503 with `reason` `replica`, `role_change_in_progress` or `durability_failed` elsewhere. Point a virtual IP or a load balancer for writes at it.
- `GET /health/ready` returns 503 while the node is `loading`, including a replica installing a full sync. A replica that holds data returns 200 while a full sync is transferred, and serves its previous data until the install starts.

### Event settings must match

A replicated event record is applied with the replica's own `events` settings. When these differ between nodes, the same records produce different co-occurrence scores. The nodes compare a fingerprint of the settings that change what applying a record does: `context_buffer_size`, `max_contexts`, `retract_on_evict`, `max_neighbors_per_item`, `min_support`, `temporal_cooccurrence`, `temporal_half_life_sec`, `negative_signals` and `negative_weight`. A difference does not stop replication. Both nodes log `replication_config_mismatch` and report `replication_config_mismatch: 1`. On the primary it clears when that replica disconnects; on the replica, when a reconnect finds the settings equal or the replica stops following.

The fingerprint also covers the rules the build applies to events: the order in which states and contexts make room, that a score-0 event never makes room, and that a `SET` or `DEL` older than the state it meets changes nothing. Two builds that apply different rules report a mismatch. Records applied while the fingerprints differ can leave contexts different on the two sides; resync such a replica as follows:

1. Stop the replica.
2. Empty its `wal.dir`, which holds `replication.state`, and its `snapshot.dir`.
3. Start it with `--standby`. Without the state file, `initial_role` would decide the role again, and `--standby` keeps the empty node from taking writes.
4. Run `REPLICATION FOLLOW <host> <port>` on it. A node with no data and no history is given a full sync, and the reply shows `sync=fullsync`.

## When the link fails

`replication_link_state` on a replica is one of:

| State | Meaning | What the replica does next |
|---|---|---|
| `connecting` | Opening a connection to the source | Handshake |
| `syncing` | Receiving and installing a full sync | Streams once installed |
| `streaming` | Applying records | — |
| `disconnected` | The connection broke or could not be opened | Reconnects after 1 s, backing off to 30 s |
| `refused_<code>` | The primary refused the handshake, or refused the connection at accept (`acl`, `capacity`) | Reconnects with the same backoff, and is refused again until the cause is fixed |
| `failed_snapshot_verify` | A snapshot received in a full sync failed its integrity check | Discards it and requests a new full sync after 30 s |
| `failed_snapshot_load` | A verified snapshot could not be installed | Holds no data and stays `loading`; requests a new full sync after 30 s |
| `failed_durability` | The replica could not write its own WAL or state file, or could not apply a record | Stops the link and refuses writes until restarted; see [Persistence](./persistence.md) |
| `none` | No source: a primary, or a replica started with `--standby` | — |

The refuse codes are `auth` (wrong `replication.password`), `not_primary` (the source is itself a replica), `busy` (the source is changing role), `version` (the two builds share no WAL, snapshot or protocol version), `dimension`, `unknown_history`, `diverged`, `self` (the address is the replica's own listener; `FOLLOW` reports it as `ERROR ARG cannot follow self`) and `malformed` (the primary could not decode the replica's handshake), `acl` (the replica's address is outside `network.allow_cidrs` on the primary) and `capacity` (the primary's connection budget is used up). The primary's replication listener sends `acl` and `capacity` once, without waiting, when it accepts the connection, and then closes it; the replica reads the frame before it reports the failure, so the state is `refused_acl` or `refused_capacity`. A primary that closed before the frame could be read shows as a failed connection (`disconnected`), not as a refusal. `dimension`, `unknown_history` and `diverged` are described under [Histories and DISCARD](#histories-and-discard).

A replica whose last full sync did not finish starts in `loading` after a restart, drops the partial data, and syncs again from scratch.

## Security

`replication.password` is one value per node. As a primary, the node requires a connecting replica to present it, unless it is empty. As a replica, the node sends it to the primary it follows. Give every node in a set the same value. `NVECD_REPLICATION_PASSWORD` in the environment overrides the file value, so the password need not be written into the configuration file; an unset or empty variable leaves the file value, and the log names the variable, never its value.

The password and every record travel in plaintext. The replication port has no TLS. Keep it on a private network or inside a tunnel.

The replication listener admits peers by `network.allow_cidrs`, the same list as the client ports, and an empty list admits none; `network.monitoring_allow_cidrs` does not apply to it. A peer outside the list is sent a `refuse` frame with the code `acl`, once and without waiting, then closed, and the refusal is logged as `connection_rejected_acl` (see [Performance](./performance.md#info) for how often a refusal is logged); a peer over the connection budget gets `capacity` the same way. The listener accepts at most 16 connections (the budget `capacity` reports), separately from the client connection limit, and drops a peer that sends no handshake within `replication.timeout_ms`. The two refusals at accept are counted in `replication_connections_refused_acl` and `replication_connections_refused_limit`, and a handshake refused after the peer's hello in `replication_handshakes_refused`.

`REPLICATION FOLLOW`, `PROMOTE` and `HANDOVER` are admin commands: with `security.requirepass` set they need `AUTH` over TCP and credentials over HTTP. `REPLICATION STATUS` is a read command.

## HTTP

| Route | Body | Reply |
|---|---|---|
| `GET /replication/status` | — | The status keys as JSON, with a `replicas` array of `{addr, state, acked_sequence, lag_records, lag_ms}` |
| `POST /replication/follow` | `{"host": "...", "port": 11019, "discard": false}` | `{"source":{"host":"10.0.0.11","port":11019},"status":"ok","sync":"continue"}` |
| `POST /replication/promote` | `{"force": false}`, or empty | `{"first_sequence":48212,"replication_history_id":"4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e","status":"ok"}` |
| `POST /replication/handover` | `{"host": "...", "port": 11019, "timeout_ms": 5000}` | `{"final_sequence":48230,"follow_blocked":false,"primary":{"host":"10.0.0.12","port":11019},"status":"ok"}` |

`sync` is `continue` or `fullsync`. `follow_blocked` is always present in the handover reply and is `true` when this node cannot follow the new primary's version.

`GET /replication/status` answers with `"status":"ok"` and the same keys `GET /info` carries under `replication`, and answers `200` on a node without replication:

```json
{"replicas":[{"acked_sequence":48230,"addr":"10.0.0.12:11019","lag_ms":0,"lag_records":0,"state":"streaming"}],"replication_applied_sequence":0,"replication_config_mismatch":false,"replication_connections_refused_acl":0,"replication_connections_refused_limit":0,"replication_full_syncs":0,"replication_handover_state":"none","replication_handshakes_refused":0,"replication_history_id":"4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e","replication_lag_ms":0,"replication_lag_records":0,"replication_last_handover_result":"","replication_link_state":"none","replication_records_skipped":0,"replication_replicas":1,"replication_source":"","role":"primary","status":"ok","wal_durable_sequence":48230,"wal_sequence":48230}
```

Errors return `{"code":"<TOKEN>","error":"<text>"}` with the same texts as TCP: 409 `CONFLICT` for a refusal or an invalid state (including `replication is not enabled` on follow, promote and handover), 502 `INTERNAL` for `cannot connect`, 400 `ARG` for `cannot follow self` and invalid arguments, and 504 `INTERNAL` for `handover timed out` and `handover unresolved`. An invalid argument echoes the JSON member as written, so a string port `"80"` is `Invalid port: "80" (must be 1 to 65535)`. See [HTTP API](./http-api.md).

## Limits and non-goals

- **One primary.** Every write goes to the primary. There is no multi-primary mode and no conflict resolution.
- **Asynchronous only.** There is no synchronous mode.
- **No automatic failover.** nvecd does not elect a primary or detect a failed one. Promotion is an operator's command; see [Unplanned failover](#unplanned-failover).
- **No cascading.** A replica follows a primary, never another replica.
- **IPv4 handover targets.** `HANDOVER` matches its target by IPv4 address.
- **No encryption.** See [Security](#security).
- **Memory limits per node.** `memory.limit_mb` refuses growth writes on the node it is set on. A replica applies replicated records whatever its own limit, so give replicas at least the primary's memory. A primary refusing writes answers `NOMEMORY Memory limit reached; delete data or raise memory.limit_mb`; see [Performance](./performance.md#memory-sizing).
