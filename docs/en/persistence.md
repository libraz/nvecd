# Persistence

nvecd keeps its data in memory. Two mechanisms put that data on disk: a snapshot, which is a complete image of the stores at one point in time, and a write-ahead log, which records every mutation between snapshots. This page covers how each is written, what recovery does with them at startup, and how an operator drives both.

## Snapshot modes

`snapshot.mode` selects how a snapshot is taken.

| Mode | How it works | Cost |
|---|---|---|
| `fork` (default) | The process forks; the child serializes the copy-on-write image while the parent keeps serving | Write traffic during the child's run dirties pages, and each dirtied page is copied |
| `lock` | The server publishes a read-only flag, drains in-flight writes, and serializes in the calling thread | Every write is refused for the whole serialization; searches keep being served |

Fork is the default because the parent excludes writers only across the sequence capture and the `fork()` call, not across the serialization. Lock mode has no copy-on-write memory cost, but a client that sends `EVENT`, `VECSET`, `VECDEL`, `METASET`, `ITEMDEL` or `CTXDEL` during a lock-mode save receives `ERROR READONLY Snapshot in progress`.

`snapshot.mode` governs `DUMP SAVE`. Automated snapshots — the scheduler's and the decay maintenance snapshot written without a WAL — always use the fork writer regardless of the setting.

## The fork sequence

![A shared read lock across all four stores, a WAL sequence captured under it, fork, then the child serializes while the parent resumes](../images/snapshot-fork.svg)

A fork-mode save runs in this order. `DUMP SAVE`, the snapshot scheduler and decay maintenance all start their snapshots through the same routine, so the order is identical for each.

1. The capture is admitted as a snapshot session, which is refused while a `DUMP LOAD` or a lock-mode save is in flight and once shutdown has begun, and it takes the write serialization mutex — the mutex every write holds across appending its WAL record and applying it to the stores. No write can then sit between its append and its apply.
2. The writer publishes `in_progress`, so a second save is refused rather than racing. With a WAL configured, a checkpointed snapshot already at the target path is preserved first, as described under the durability handshake.
3. A shared read lock is acquired on all four stores at once — event store, co-occurrence index, vector store, metadata store — so no store is mid-mutation when the image is frozen.
4. **The WAL sequence is read while the session, the mutex and the locks are held.** Because no write can be in progress, the captured value is exactly the highest operation the about-to-be-frozen image contains. Everything downstream depends on this: the sidecar records it and the truncation uses it, so the log can never drop a record the snapshot does not carry.
5. The logger is quiesced **in the parent**, by a `pthread_atfork` prepare handler and a flush immediately before the call, and the process forks. The child never touches the logger at all — a sibling thread may have held its registry mutex at fork time, and that mutex would be permanently locked in the child.
6. The child re-initializes the four inherited locks, closes every descriptor above standard error, resets `SIGCHLD`, `SIGPIPE` and `SIGTERM` to their defaults, and serializes the stores with logging suppressed. It exits `0` on a complete write and `1` otherwise, reporting failure through an async-signal-safe `write(2)`, which is its only diagnostic.
7. The parent releases the locks, the mutex and the session, and resumes serving; from here the running child counts as the snapshot session. It hands the child to a session object and returns.

The session owns the child from that point. The parent's request threads never reap it: a completion thread inside the session performs the single `waitpid()` for that pid and then runs the durability handshake — the sidecar write and the WAL truncate — on that same thread, without waiting for a client request, a scheduler tick or shutdown.

## The durability handshake

Writing the file is only half of a snapshot. The other half is identical in both modes and runs through the same session object.

When the writer failed, the session removes the temporary files the writer left behind and leaves the WAL untouched, so the recovery base is exactly what it was before the attempt. A failed snapshot costs nothing in durability terms.

When the writer succeeded and a WAL is configured, the session does two things in a fixed order:

1. **Write the checkpoint sidecar.** A 32-byte file named `<snapshot path>.walseq` holds the magic `NWCP`, a format version, the captured WAL sequence, and the bound snapshot's size and whole-file CRC32, followed by a CRC32 over the preceding 28 bytes. It is written to a temporary file, fsynced, renamed into place, and the parent directory is fsynced.
2. **Truncate the WAL** up to the captured sequence, which unlinks every segment whose records are all at or below it.

The sidecar comes first so that a crash between the two steps leaves a WAL that is longer than necessary rather than one cut back to a snapshot no reader will accept as a recovery base. Reading the sidecar re-reads the snapshot's size and CRC32 and rejects the sidecar if either disagrees, so a sidecar left beside a replaced or truncated snapshot is not usable.

A failure in either step is a failed snapshot, reported as such, not a warning attached to a success.

Saving over a path that already holds a checkpointed snapshot replaces the file before its new sidecar exists, so for a moment the old sidecar describes bytes that are gone. Before such a save writes anything, the existing snapshot and its sidecar are hard-linked under a hidden name, `.<name>.prev<extension>` (for `nvecd.nvec`, `.nvecd.nvec.prev.nvec`), which recovery treats as an ordinary candidate. A crash in that window therefore recovers from the previous generation. The session removes the preserved pair as soon as the path validates on its own again; a save that fails and leaves the path without a valid sidecar keeps the pair as the recovery base until a later save succeeds.

## Snapshot file format

A snapshot is a little-endian binary file. Multi-byte integers are little-endian, strings are length-prefixed with a `uint32` byte count, and CRC32 uses the zlib polynomial.

```text
Fixed header      magic "NVEC" (4 bytes) + format version uint32
V1 header         header_size uint32
                  flags uint32
                  snapshot_timestamp uint64
                  total_file_size uint64
                  file_crc32 uint32
                  reserved_length uint32 + reserved bytes
Config section    length uint64 + crc32 uint32 + serialized configuration
Statistics        length uint64 + crc32 uint32 + snapshot statistics
                  (present only when the kWithStatistics flag is set)
Store data        store_count uint32
                  per store:
                    store name (length-prefixed string)
                    store statistics (length uint64 + crc32 uint32 + data,
                                      or a zero length when absent)
                    store data (length uint64 + crc32 uint32 + data)
```

Section lengths are `uint64`, so one section can exceed 4 GiB. Files of version 1 and 2 carry `uint32` lengths in the same positions. Counts and string lengths stay `uint32`.

The whole-file CRC32 lives in the header, not at the end of the file. The writer emits the header with that field zeroed, writes every section, seeks back to record the real total size, then recomputes the CRC32 over the complete file with the field still zeroed and patches it in at its fixed offset.

The current format is version 3. It always writes **six** store sections, in this order: `events`, `co_occurrence`, `vectors`, `metadata`, `deleted_items`, `item_scores`. A version 2 or 3 file must carry exactly those six in that order. A version 1 file, written before the last two existed, carries three sections (no metadata store) or four, and is still read. The reader rejects an unknown name and a repeated name in every version, and a section out of order in version 2 and 3.

| Section | Contents |
|---|---|
| `events` | `uint32` context count, then per context its name and a `uint32` state count, then per state the item ID, the score as `int32`, the timestamp as `uint64` and the decay position as `float64`. Contexts are written least recently written first and states in list order, so a load reproduces the eviction order |
| `co_occurrence` | the decay position, the floor position (contributions stamped at or below it are untracked) and the time of the newest decay, then a `uint32` row count and per row the item ID, the row's own decay position and its neighbours as an ID and a `float64`. Values are stored as they are in memory, with no decay factor applied, one direction per row |
| `deleted_items` | `uint32` count, then that many item IDs as length-prefixed strings |
| `item_scores` | the popularity base position as `float64`, then a `uint32` count and that many entries of an item ID (length-prefixed string) and its stored popularity as a little-endian `float64` |

The load also checks what the sections mean, not only their checksums. A repeated ID in `deleted_items` and a repeated ID in `item_scores` are each rejected. So is a popularity that is not finite or not above zero. A state with a score outside 0–100, an ID that breaks the identifier rules, or a decay position that is not finite fails the load, and so does a state, a row, the floor or the popularity base whose position is ahead of the co-occurrence index's own, because such a value would take back more than was ever added. A deleted ID that still has state in any other section — a state, a co-occurrence row, a vector, metadata or a popularity score — fails the load with `Deleted item '<id>' has live state`, because a snapshot that holds both contradicts itself.

After every section is in, the load applies the configured retention bounds once, so a snapshot written under looser `max_neighbors_per_item` or `min_support` values than the running configuration is trimmed to the new ones. With unchanged settings nothing is removed.

Loading a version 1 file starts with an empty deleted list and no popularity scores. `TOP` then counts only the events applied after the load.

A snapshot of version 1 or 2 stores events as a ring of events instead of states, and its co-occurrence edges and popularity as plain values. The load folds the events into states and takes the values as they are, at the current decay position. Nothing in such a snapshot records which context added how much, so that amount cannot be taken back: later events, `DEL` and `CTXDEL` retract only what they add after the load, and the carried-over values fade with decay. The first snapshot the server writes afterwards is version 3.

A release that predates version 3 refuses such a file with `Unsupported version: 3`. To move back to that release, restore a snapshot of version 1 or 2 taken before the upgrade.

The flags word carries `kWithCRC` (`0x10`), which is always set, and `kWithStatistics` (`0x08`), set only when the caller supplies statistics. Neither the server's save paths nor the fork child supplies them, so snapshots written by a running server report `flags: 16` and `has_statistics: false`.

No fixed size limit applies to a file. A load checks `total_file_size` against the size of the file on disk, each section length against the bytes that remain, and each count against the smallest record it could describe, all before allocating, so a damaged length is refused instead of becoming a huge allocation. The configuration and statistics sections are capped at 16 MiB and a single string at 256 MiB. A load reads a section whole into memory, so starting from a very large snapshot needs temporary memory of about the size of its largest section, on top of what the loaded data then occupies.

### Integrity

`DUMP VERIFY` runs the fast check: the file exists and is readable, the magic and version are right, the length on disk equals `total_file_size`, and the whole-file CRC32 matches. It does not verify individual section checksums and does not deserialize anything, which makes it cheap enough for a periodic health check.

A load is the full check. It repeats everything above and additionally verifies the CRC32 of the config section, the statistics section, each store's statistics, and each store's data, and it fails on trailing bytes inside any section. A failure reports which section failed — the error names the config, statistics, event store, co-occurrence, vector store, metadata store, deleted items or item scores checksum specifically.

Both size validation and CRC32 verification catch a truncated file, which is the shape a snapshot takes when the disk fills mid-write. The atomic rename means a partially written snapshot never appears under its final name in the first place.

## The write-ahead log

The WAL exists to recover the mutations that happened after the last snapshot. It is disabled by default (`wal.enabled: false`); without it, a restart recovers exactly the last snapshot and everything after it is lost.

Segments are files named `wal-NNNNNN.log` in `wal.dir`. Each starts with an 8-byte header (magic `NWAL` plus a version) and then carries records of the form:

```text
[body_length uint32] [crc32 uint32] [sequence uint64] [timestamp_us uint64] [op uint8] [payload]
```

Sequence numbers are contiguous across segments; replay treats a gap as corruption. The record kinds written are an event (`ADD` and `SET` share one kind, `DEL` has its own), a vector set, a vector delete, a metadata set, an item delete, a context delete, and a co-occurrence maintenance record that carries a decay factor and the Unix time the decay is scheduled at. The decay time is what lets a restart continue the decay schedule instead of restarting it. A maintenance record whose factor is 1 only stamps that time and decays nothing.

### Ordering

**The record is appended before the in-memory mutation, not after.** A write handler validates the command, appends the record, and only then applies it to the stores. A refused append propagates as an error, so a client never receives `OK` for a write the log would not accept; the server also latches a fail-stop state, because a WAL that cannot accept a record can no longer describe what the server did. Until a restart, `EVENT`, `VECSET`, `VECDEL`, `METASET`, `ITEMDEL` and `CTXDEL` are refused on both surfaces, over TCP with `ERROR PERSISTENCE Writes are refused until restart` and over HTTP with `503`, no `Retry-After` and `{"code":"PERSISTENCE","error":"Writes are refused until restart"}`; the WAL error detail goes to the `wal_append_failed` log line only; the latch is separate from the lock-mode snapshot flag, so a save finishing does not clear it.

An event that the deduplication window rejects is applied as a no-op and writes no record. So does an event that would leave its context's state unchanged, and an event for an item that `ITEMDEL` deleted. A `CTXDEL` for a context the server does not hold writes no record either; a known one is logged before it is applied, so replay performs the same removal and retraction.

Replay applies each record under the same decay position the live server had when it wrote it, so the recovered states and values equal the live ones. The one difference is an entry within rounding distance of the pruning threshold, which the background sweep may or may not have removed by the time the server stopped.

The mutation and its append run together under a serialization mutex shared by the TCP and HTTP surfaces. WAL order therefore matches dependency order across both: a `VECDEL` cannot be replayed before the `VECSET` that created the vector it removed, and a `VECSET` refused after an `ITEMDEL` never reaches the log at all.

### fsync policy

With `wal.sync_on_write: true`, every append is fsynced before the handler returns, so an acknowledged write has been handed to the storage device with a plain `fsync()`. What that survives depends on the platform: on Linux, `fsync()` also flushes the drive's volatile write cache where the filesystem and device support it; on macOS `fsync()` does not force the drive to flush that cache and nvecd asks for nothing stronger, so a power loss there can still lose writes the drive had cached. Otherwise a background thread fsyncs at most every `wal.sync_interval_ms` milliseconds — cheaper, but up to one interval's worth of acknowledged writes is lost to a power failure. Setting `sync_interval_ms: 0` with `sync_on_write: false` would leave nobody to perform the fsync at all, so the server promotes that combination to per-append fsync when it opens the log.

A short or failed write closes the current segment and refuses further appends to it. Recovery repairs only a torn tail: a record header or body cut short by the end of the newest segment is cut off, the cut is fsynced, and replay continues. A torn record in any other segment, a length prefix outside the valid range, or a CRC mismatch anywhere stops startup, so a record appended after a short write would either be cut with the torn one or make the server fail to start.

### Rotation and truncation

A new segment is started when the current one would exceed `wal.max_file_size_bytes` (64 MiB by default). Segment numbers are six digits wide; the reader matches that fixed width only.

A crash between creating a new segment and writing its 8-byte header leaves the newest segment with a partial header. It holds no record, so opening the log removes it. A short header in any other segment, or a complete header with the wrong magic or version, stops startup.

Truncation, which runs as part of the snapshot durability handshake (`DUMP SAVE`, an automatic snapshot, `DUMP LOAD`), and a replica's full sync are the only things that reclaim WAL space. A deployment that enables the WAL and takes no snapshot accumulates segments without bound; when `wal.enabled` is true and `snapshot.interval_sec` is 0, the server logs the warning `wal_without_snapshots` once at startup, on a primary and a replica alike.

### Omitting vector bodies

`wal.include_vectors: false` omits the vector payload: a `VECSET` writes no record, unless it carries metadata (the HTTP `/vecset` form), in which case that metadata is logged as the equivalent `METASET` record. Operators choose it when snapshots are their intended durability boundary for vector data and the log only needs to carry events and metadata.

The consequence is direct: **a vector written while that setting was off cannot be recovered from the WAL.** Only a snapshot taken after the write holds it. Replay tolerates the resulting gap narrowly — a `VECDEL` whose subject vector is missing is a deliberate absence rather than corruption, so it is skipped and counted. A `METASET` no longer depends on a vector, so it replays whether or not one exists, and an `ITEMDEL` is never skipped. `INFO` reports the running total as `wal_replay_records_skipped`, so the size of the gap survives log rotation. Replay likewise skips and counts a record that validation added after it was logged now rejects: a `VECSET` whose item ID would break the line protocol (empty, or carrying whitespace or a control byte) or whose components the store refuses, and a legacy text `METASET` record whose pairs used a comparison or `in(...)`, which the `METASET` grammar now rejects instead of storing one value. Otherwise a text `METASET` record written by release 0.7.0 or earlier replays with the pair syntax it was written with: a value is read literally, so a `"` is an ordinary byte, an empty pair is skipped, a repeated key keeps its last value, and a record left with no pair is skipped and counted. Every other operation and every other failure, including a CRC mismatch, a truncation anywhere but the end of the newest segment, a decode failure or a dimension mismatch, stops recovery.

## Restart recovery

![Selecting the newest checkpointed snapshot, loading it, then replaying only the WAL records after the checkpointed sequence](../images/recovery.svg)

Before recovery, the server creates `snapshot.dir`, and `wal.dir` when the WAL is enabled, if they are missing, parents included, each created directory with mode `0700`. A directory it cannot create or write to aborts startup with `Error: snapshot.dir <path>: <reason>` (or `wal.dir`) and exit status 1.

With the WAL enabled, startup runs this sequence, and the order is load-bearing.

1. **Select a snapshot.** The server lists regular files in `snapshot.dir` whose extension is `.nvec` or `.dmp` and which have a `.walseq` sidecar beside them, newest modification time first. For each candidate it validates the sidecar, then deserializes the snapshot into a staged set of stores and publishes them only on success. The first candidate that survives both wins.
2. **Open the WAL.** Opening scans the segment directory, discards header-only segments left by a previous run that appended nothing, recovers the current sequence, and starts a fresh segment. The recovered sequence is never lower than the loaded snapshot's checkpoint, so a log that truncation and idle restarts emptied does not hand out sequence numbers the snapshot already covers. A log whose last record lies below the checkpoint contradicts the snapshot, and startup fails.
3. **Replay.** Records strictly after the checkpointed sequence are re-applied — the floor is the sidecar's sequence plus one, or one when no snapshot was loaded. When the log holds records past the floor but not the floor itself, as it does after truncation against a snapshot that is no longer there, startup fails rather than replaying a partial tail. Each record goes through the same write path live traffic uses, so recovery reconstructs exactly the state the original command produced.
4. **Publish the WAL.** Only now do the write handlers and the fork writer receive the WAL pointer. Until this moment it is null, which is what keeps replay from appending every replayed record a second time.

The ANN index is rebuilt from the restored vector store afterwards. Both the snapshot load and the replay repopulate the store directly rather than through the incremental add path, so the index would otherwise be empty or hold only the replayed tail.

A snapshot **without** a sidecar is not a candidate while any snapshot with a sidecar exists, because nothing says where replay should begin. When no snapshot has a sidecar and the WAL is enabled, the WAL decides. If it holds no records, the newest valid snapshot is loaded and given a sidecar with checkpoint 0, and replay then starts at sequence 1. If it holds records, the server cannot tell which of them the snapshot already contains, so startup fails with `snapshot <file> has no WAL checkpoint and wal.dir <dir> holds records; move one of them aside`. Move the snapshot or the WAL segments out of the way to proceed. A **stale** sidecar — one whose recorded size or CRC32 does not match the snapshot beside it — is rejected with a warning and the server moves to the next-newest candidate. When candidates exist and every one of them fails, startup fails rather than silently starting on empty stores; when the directory holds no candidate at all, the server starts empty.

With the WAL disabled, the same candidate scan runs without the sidecar requirement, the newest valid snapshot is loaded, and nothing is replayed.

What a reader should conclude about the durability window: with the WAL enabled and `sync_on_write` set, everything acknowledged before a process crash survives, and across a power loss everything the platform's `fsync()` made durable (see the fsync policy above). With batched fsync, a process crash loses nothing and a power loss loses at most the last `sync_interval_ms`. With the WAL disabled, the boundary is the last completed snapshot.

## The DUMP commands

[Protocol](./protocol.md) carries the exhaustive argument syntax. What each subcommand is for:

**`DUMP SAVE [path]`** writes a snapshot. With no argument it uses `snapshot.default_filename`, which goes through the same path validation as a client-supplied name. The name must end in `.nvec` or `.dmp`, the extensions startup recovery scans for; any other name is refused before a file is written, so no save can checkpoint the WAL against a file recovery would skip. In fork mode the response comes back as soon as the child exists:

```bash
nvecd-cli DUMP SAVE backup.nvec
```

```text
OK DUMP_SAVE_STARTED /var/lib/nvecd/snapshots/backup.nvec
```

In lock mode the response comes back after the whole handshake has completed, as `OK DUMP_SAVED /var/lib/nvecd/snapshots/backup.nvec`.

A fork-mode save is finished when `DUMP STATUS` (over HTTP, `GET /dump/status` after a `POST /dump/save` that answered `"completed":false`) reports `completed` for the path that was requested. Poll it, then read `file_size`; `failed` carries the reason. Only after that is the file safe to copy or verify. `INFO` shows the same figures as `snapshot_last_size_bytes` and `snapshot_last_duration_ms`.

One snapshot session runs at a time: a lock-mode save, a load, or a background save from its capture until its child has been reaped. A `DUMP SAVE` or `DUMP LOAD` that arrives while another session is running is refused rather than queued with `ERROR SNAPSHOT_BUSY Another snapshot is already in progress`, whichever operation is running. Which session held the slot goes to the `snapshot_refused` log line only: `requested` is the refused operation (`save`, `load` or `cleanup`), `reason` names the running session (listed under [Log reasons](./configuration.md#log-reasons)), and `child_pid` is the background save's child while one exists. A retention cleanup that finds the slot taken is retried on every scheduler tick until it runs, and each refused attempt is logged the same way, with `requested` set to `cleanup`. Once shutdown has begun both commands are refused with `ERROR SHUTDOWN Server is shutting down`.

**`DUMP LOAD <path>`** replaces the live state with a snapshot. The file is deserialized into staged stores first, so a corrupt or semantically invalid snapshot can only damage those; the live stores are swapped in under exclusive gates, the ANN index is rebuilt and the query cache is cleared. With a WAL configured, a load is treated as a deliberate rollback: the loaded snapshot becomes the newest recovery base and the pre-load WAL tail is discarded, so a later restart does not replay the mutations the operator just rolled back. Because the loaded file becomes the recovery base, its name must end in `.nvec` or `.dmp` when a WAL is configured; without a WAL any name loads. A load is refused while a background fork save is still writing, since that save would finish later and outrank the loaded snapshot. If any durability step of a load fails after publication, the server latches the same fail-stop state, keeps refusing commands as loading, and needs a restart — it will not resume serving on a state whose recovery base is uncertain.

**`DUMP VERIFY <path>`** runs the integrity check described above without loading anything.

**`DUMP INFO <path>`** reports the header without reading store data:

```bash
nvecd-cli DUMP INFO backup.nvec
```

For a snapshot of a server that holds one four-dimensional vector and one event (`VECSET item1 0.1 0.2 0.3 0.4`, then `EVENT user_alice ADD item1 100`), the header reads:

```text
OK DUMP_INFO /var/lib/nvecd/snapshots/backup.nvec
version: 3
stores: 6
flags: 16
file_size: 465
timestamp: 1795872917
has_statistics: false
END
```

**`DUMP STATUS`** reports the state of the fork writer. It has four states, and all but `idle` carry extra fields:

| Status | Fields |
|---|---|
| `idle` | none |
| `in_progress` | `filepath`, `pid`, `start_time` |
| `completed` | `filepath`, `start_time`, `end_time`, `file_size` |
| `failed` | `filepath`, `start_time`, `end_time`, `error` |

```text
OK DUMP_STATUS
status: completed
filepath: /var/lib/nvecd/snapshots/backup.nvec
start_time: 1767225600
end_time: 1767225601
file_size: 465
END
```

`file_size` is the size in bytes of the published file. `completed` and `failed` describe the last snapshot, not a current one, and persist until the next save starts. Issuing `DUMP STATUS` also publishes a finished background snapshot's outcome, which is how a server with no snapshot scheduler running leaves `in_progress`.

## Automated snapshots

```yaml
snapshot:
  dir: "/var/lib/nvecd/snapshots"
  default_filename: "nvecd.nvec"
  interval_sec: 3600
  retain: 3
  mode: "fork"
```

`interval_sec` is `0` by default, which disables the scheduler entirely. When it is positive, a background thread starts a fork snapshot every interval, named `auto_YYYYMMDD_HHMMSS.nvec`.

`retain` bounds the number of automatic snapshots kept. Retention matches `auto_*.nvec` only and sorts by modification time, so a snapshot written by `DUMP SAVE` under any other name is never deleted. A pruned snapshot's `.walseq` sidecar is removed with it, sidecar first, so no orphaned sidecar accumulates. Cleanup runs after a fork child has been reaped, not while one is in flight, so a newly started snapshot cannot appear after the file count was taken and leave `retain + 1` files behind.

Each scheduler tick also publishes the outcome of a finished background snapshot, which is what moves the writer out of `in_progress` so the next snapshot can start. The durability handshake itself does not wait for that tick — the session's own thread has already run it. On a server with the scheduler disabled, the next `DUMP SAVE` or `DUMP STATUS` publishes the outcome instead.

### Decay maintenance without a WAL

With the WAL disabled, every co-occurrence decay (`events.decay_interval_sec`, hourly by default) is followed by a fork snapshot to `maintenance.nvec` in `snapshot.dir`, whether or not the snapshot scheduler is enabled. A time stamp without a decay, which the decay scheduler records the first time it runs on an index that has never decayed, takes no snapshot. Writes are excluded only across its capture and `fork()`, as for any fork snapshot. When it is the newest snapshot, restart selects it by the ordinary rules, so decayed or pruned pairs do not come back. If the snapshot cannot start because another save is running, or its child fails, the failure is logged and the server stays writable; the decayed scores already in memory reach disk with the next snapshot. With the WAL enabled, a decay is a WAL record instead and no maintenance snapshot is written.

The time of the newest decay is part of the index state. A snapshot stores it and a WAL record carries it, so after a restart the scheduler computes how many intervals were missed and applies them at once, as described in [events-and-co-occurrence.md](./events-and-co-occurrence.md#decay). When the system clock is behind the stored time, or more than 366 days ahead of it, the scheduler logs `decay_clock_untrusted` and decays nothing until the clock is sane.

Temporary files left by a writer whose process no longer exists are reclaimed at startup and on every retention pass. A temporary is named `.<snapshot name>.tmp.<pid>.<n>` and can only be published by the process that created it, so one whose owner is gone can never complete.

## File permissions and path restrictions

Snapshot temporary files, WAL segments and checkpoint sidecars are created mode `0600`. Directories the server creates for `snapshot.dir` and `wal.dir`, parents included, are mode `0700`; the mode of an existing directory is not changed.

Before writing, the parent directory must be owned by the server's effective user and must not be writable by group or others, and no ancestor directory may be group- or world-writable without the sticky bit. Once validated, the directory is held open as a descriptor and every later operation — creating the temporary, renaming it into place, fsyncing — is performed relative to that descriptor, so replacing a directory in the path after validation cannot redirect the write.

A path supplied to any `DUMP` subcommand is rejected outright if it contains `..` anywhere, and after canonicalization it must resolve inside `snapshot.dir`. The same validation applies to `snapshot.default_filename`, because that value comes from a configuration file rather than from the code: a configured name that escapes the snapshot directory is refused rather than resolved against it. A name that will become a recovery base — every `DUMP SAVE`, and `DUMP LOAD` with a WAL configured — must also end in `.nvec` or `.dmp`.

## Backups and copying state between machines

A replica kept current by [Replication](./replication.md) copies state continuously. To move a dataset to a machine that is not a replica, or to keep a copy outside the replica set, script it from outside:

```bash
nvecd-cli -h source-host DUMP SAVE transfer.nvec
scp source-host:/var/lib/nvecd/snapshots/transfer.nvec \
    target-host:/var/lib/nvecd/snapshots/
nvecd-cli -h target-host DUMP VERIFY transfer.nvec
nvecd-cli -h target-host DUMP LOAD transfer.nvec
```

Copy only the snapshot file. The `.walseq` sidecar is bound to the WAL of the machine that wrote it and means nothing on another; `DUMP LOAD` writes the destination's own sidecar as part of its handshake.

In fork mode `DUMP SAVE` returns before the snapshot is published. It is written to a temporary file and renamed into place only on success, so a script that copies immediately finds no file at that path, or an earlier snapshot of the same name. Poll `DUMP STATUS` until it reports `completed` for that path, or use `DUMP VERIFY` on the destination before loading — which is worth doing regardless, since it is the only check that the transfer itself was clean.

For a backup, copying a completed snapshot file is sufficient: it is a self-contained image whose integrity is verifiable offline. The WAL is not a backup artifact — it is truncated against each snapshot and describes only the interval since the last one.

### Restoring after ITEMDEL

The deleted list lives in the snapshot, so restoring a snapshot taken before an `ITEMDEL` brings the item back with everything it had at that time. With a WAL configured, `DUMP LOAD` also discards the WAL tail that held the delete. Restart recovery is not affected: it replays the `ITEMDEL` records written after the snapshot it loads.

After restoring an older snapshot, the application re-issues its deletions. `ITEMDEL` succeeds for an ID that is already deleted and for one nvecd has never seen, so re-sending the application's whole deletion list is safe.

### Upgrading from a release without ITEMDEL

Take a `DUMP SAVE` before stopping the old server, and let the new one start from that snapshot.

In a release without `ITEMDEL`, `VECDEL` also removed the item's metadata. Now `VECDEL` removes only the vector. A WAL written by the older release still holds its `VECDEL` records, and replaying them on the new server keeps the metadata those deletes had removed. A snapshot taken just before the upgrade truncates the WAL, so no such record is replayed.

The older snapshot itself loads as version 1, as described under [Snapshot file format](#snapshot-file-format). The first snapshot the new server writes is version 3, which the older release cannot read.

### Upgrading to snapshot format version 3

Take a `DUMP SAVE` before stopping the old server and let the new one start from that snapshot. With a WAL, the snapshot also truncates the log, so no record in the old form is replayed.

- A release that predates version 3 cannot read a version 3 file and refuses it with `Unsupported version: 3`. The first snapshot or maintenance snapshot the new server writes is version 3, so keep the last older snapshot if a rollback may be needed.
- The WAL records of the new release, the context delete and the maintenance record with its decay time, are not understood by an older release. A WAL written by an older release replays on the new one, but its events are applied with the current rules: a repeated `ADD` saturates at 100, and `SET` and `DEL` act on states.
- Repeated `ADD` and `SET` events no longer behave as before. An `ADD` of an item the context already holds is added to its score up to 100, a repeated `SET` changes nothing, and a `DEL` takes the item's contribution back, so scores built from the same event stream differ from those of an older release.
- Data loaded from an older snapshot keeps its values, and they decay as usual, but a later `DEL` or `CTXDEL` cannot take them back, as described under [Snapshot file format](#snapshot-file-format). To get exact retraction for all data, load the events into an empty data directory again.
- `events.context_buffer_size` counts items rather than events and `events.dedup_cache_size` sizes the `ADD` window only. The `ADD` window is not primed from a snapshot after a restart.
