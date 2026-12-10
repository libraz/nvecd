# Events and co-occurrence

nvecd derives item-to-item association from behaviour: items that appear in the
same context are treated as related, and the strength of that relation is a
score built from what each context currently holds. This page covers what a
context is, what the three event verbs mean, how the pairwise score is computed,
normalized by popularity and taken back, and what the retention bounds discard.

![Items that appear in the same context accumulate a symmetric pairwise score](../images/co-occurrence.svg)

Command syntax is listed in full in [protocol.md](./protocol.md); every key named
here is described alongside its range in [configuration.md](./configuration.md).

## Contexts

A context is the grouping key of an `EVENT` command — its first argument. Every
event carries one, and two items co-occur when the same context holds a state
for both of them.

A context holds at most one state per item: the item's current score and the
timestamp of the newest event applied to it. The co-occurrence index is derived
from those states, so a context's contribution to it is a function of what the
context holds now rather than of the events that led there.

A context is an opaque identifier. What it should be depends on what "related"
means for the workload: a user ID groups items one person interacted with, a
session ID groups items seen in one visit, an order ID groups items bought
together. Narrower contexts produce sharper associations from fewer events;
wider ones fill the index faster but blur unrelated interests together. Contexts do
not nest and are not enumerated at query time — the co-occurrence index they feed
is global, so `SIM` never takes a context argument.

An identifier may not be empty and may not contain a space, a control character
or `0x7F`; bytes at or above `0x80` are accepted, so UTF-8 identifiers work. The
same rule applies to item IDs.

## The three verbs

```bash
EVENT user1 ADD item42 80
EVENT user1 SET item42 100
EVENT user1 DEL item42
```

Each returns `OK EVENT`. All three accept a trailing `timestamp=<unix_seconds>`;
without it the server stamps the event with its own clock.

Every verb is a transition of the item's state in that context. `old` is the
item's current score there, or 0 when the context holds no state for it:

| Verb | New score | Use |
|---|---|---|
| `ADD n` | `min(100, old + n)` | a click, a view, a play; repeats build up and saturate at 100 |
| `SET n` | `n` | a rating, a like, a bookmark; overwrites |
| `DEL` | `0` | an unlike, a removed bookmark, a dismissed recommendation |

`DEL` carries no score slot. It leaves a state at score 0 in the context
rather than removing the state: the item still counts as seen, so `REC`
with `exclude_seen` keeps it out of the results, but it no longer takes part in
any pair and is not a seed. A state at score 0 is also what `SET <ctx> <item> 0`
and `ADD <ctx> <item> 0` on a new item leave behind. Forgetting a whole context
is `CTXDEL`.

An `ADD` sets the timestamp to the later of the state's and the event's, so an `ADD`
that arrives late never makes a state look older. A `SET` or `DEL` whose timestamp is
older than the state it meets changes nothing; see
[Events that change nothing](#events-that-change-nothing). Scores on `ADD` and
`SET` are integers in the inclusive range 0–100, checked both at parse time and in
the event store.

A context that is sent only `ADD` events (which stop at 100) and `SET 100` ends up
with the same state regardless of arrival order, because the sum saturates at the same
value in any order and the timestamp is the latest of the events. Two limits apply: the
`ADD` window of `dedup_window_sec` drops a repeat by the difference between the two events'
timestamps, and the state that `context_buffer_size` pushes out depends on the scores and on
which states were changed last. For any other `SET`, the one with the later timestamp wins;
with the same timestamp, the last one to arrive.

In a full context, a state at score 0 is the first to make room for the next new item
(see [The state list](#the-state-list)). In a full context that holds no state at score 0,
`DEL`, `SET 0` and `ADD 0` on an item that has no state change nothing: they leave no state,
so `exclude_seen` does not cover the item, they send no negative signal, and they are counted
as deduplicated events. To know whether an item is held before deleting it, read the context
with `CTXGET`.

### Reading a context

`CTXGET <ctx>` returns the states a context holds, each with its item, score and timestamp,
ordered by the time of the last change with the oldest first. The next new item pushes out
the first state at score 0, or the first state when none is at score 0. Reading does not
change that order, does not use the query cache
and is not written to the write-ahead log. A context the server does not know answers with
zero states. The HTTP form is `GET /ctxget?ctx=<ctx>`. Both forms are described in
[protocol.md](./protocol.md#ctxget) and [http-api.md](./http-api.md#get-ctxget).

### Events that change nothing

An event that leaves the item's state exactly as it is — the same score and a
timestamp no later than the stored one — is not stored, not written to the
write-ahead log and answered `OK EVENT`, like any other deduplicated event. It
is not counted in the `total_events` that `INFO`
reports. Re-sending a `SET` or a `DEL` with the same `timestamp=` is therefore
idempotent whatever the time between the two. An `ADD` of 0 on
an item that has a state is the same no-op, and so is a state at score 0 for a new item in a
full context that holds no state at score 0, since that state would be the one pushed out.
A `SET` or `DEL` whose timestamp is older than the item's state is a no-op as well: it is
answered `OK EVENT`, is not counted in `total_events`, is not written to the write-ahead log
and sends no negative signal.
When a nonzero `max_contexts` is reached, a `DEL`, `SET 0` or `ADD 0` for a context that
does not exist is the same no-op: it creates no state, so the item appears in neither
`CTXGET` nor `exclude_seen`, and replay judges it the same way.

Replaying a seeding run that carries its own timestamps changes nothing, event by event,
when four conditions hold:

- the run uses `SET` and `DEL` only; an `ADD` is recognised as a repeat only inside
  `dedup_window_sec`,
- no two events of the run for the same item carry the same timestamp; with a tie, a replay
  stopped part-way can leave the value that arrived first, and a replay run to the end leaves
  the same states,
- the context holds fewer than `context_buffer_size` states, which `CTXGET` counts,
- the context has not been evicted by `max_contexts` or removed by `CTXDEL` since the first
  run.

Each replayed event then meets a state at least as new as itself, so the states and the
index stay as one run left them, wherever the replay stops. A replay that crosses the list's
limit does not give the same result: an item that was pushed out re-enters as a new state and
pushes out another, which may be one from live activity. With `retract_on_evict` off, the
contribution of the first copy is also still in the index, so the replay counts it twice.

An event that carries the same score and a newer timestamp is stored and
logged, because it moves the state's recency, which decides its place in the
context's list and its weight as a `REC` seed. It does not change the score, so it
does not move the state's position in the decay schedule, and with
`temporal_cooccurrence` disabled it changes no co-occurrence or popularity value.
An event without `timestamp=` is never older than the state it meets: the server stamps a
`SET` or `DEL` with its clock, or with the state's timestamp when that is later. A repeated
`SET` without a timestamp is therefore of this kind, except against a state whose timestamp
is ahead of the server's clock, where it changes nothing. To make an item count as
freshly engaged again, send `DEL` and then `SET`.

## The path an event takes

![An event is validated, deduplicated, applied to its context's state list, then scored against the other states](../images/event-path.svg)

An accepted event is applied to its context's state list, and the change is then
scored: the new state is compared with the state it replaces, and each other state
in the context contributes the difference to the pair it forms with the item. The
state list and the resulting transition are captured under the same lock, so
two events arriving concurrently in one context each see a distinct prior view
and neither pair is lost or double-counted.

Scoring is incremental: only the pairs of the changed item are touched, and
states that did not change are not re-paired.

### The state list

Each context owns a list of item states, ordered by when each was last changed,
oldest first. `context_buffer_size` (default 50) is the number of distinct items a
context keeps. Memory is allocated as states arrive, so a context with three
items holds three states regardless of the limit.

A changed state moves to the end of the list. When the list is full and an
event arrives for a new item, the list drops the state at score 0 changed longest ago, or
the state at the front, the one changed longest ago, when no state is at score 0. States at score 0
go first because they take part in no pair. A new item's state at score 0 that arrives at a
full list without a state at score 0 would itself be the one dropped, so that event changes
nothing (see [Events that change nothing](#events-that-change-nothing)). A dropped state no
longer takes part in later scoring. What happens to
the contribution it already made depends on `retract_on_evict`, described under
[Retention bounds](#retention-bounds). An event for an item the context already holds
never drops anything.

`context_buffer_size` bounds how many items a pair can be drawn from within one
context, so it also bounds the cost of one event: scoring compares the changed
item with every other state in the list.

### Deduplication

`ADD` repeats inside a time window are dropped before the transition is
computed. A bounded LRU cache of `dedup_cache_size` entries (default 10000), keyed
by `(context, item, score)`, holds the latest timestamp among the accepted events for
that triple; a repeat of the same triple within `dedup_window_sec` is counted and
dropped, and a deduplicated repeat does not refresh the entry, so a burst of
repeats cannot extend the window.

Idempotency of `SET` and `DEL` does not use the cache. It follows from the state
list, as described above, and holds with `dedup_cache_size` at 0.

Setting `dedup_cache_size` to 0 disables the `ADD` window. Setting
`dedup_window_sec` to 0 disables it as well. Without the window, a repeated `ADD`
is applied each time and raises the score until it saturates at 100.

After a restart from a snapshot the cache starts empty, because a snapshot holds
states and not the events that produced them, so an `ADD` re-sent shortly after
a restart is not deduplicated by the window. Events replayed from the write-ahead
log seed the cache as they are applied.

A deduplicated event is still an accepted command, and it is not written to the
write-ahead log. What it does not do is change a state or a score.

## How the pairwise score is computed

A context contributes to the edge between items `i` and `j` when it holds a state
for both, with scores `s_i` and `s_j`:

```text
contribution = s_i * s_j
```

The edge in the index is the sum of the contributions of every context, and it is
stored in both directions, so the matrix is symmetric and both directions always
carry the same number. With the 0–100 score bound, one context contributes at most
10000 to a pair. A pair with a zero contribution creates no edge.

An event changes a context's contributions by the difference between the new
state and the one it replaces. Setting an item from 40 to 70 adds
`(70 - 40) * s_j` to each of its pairs; setting it to the value it already has
adds nothing. An item's popularity, which `TOP` ranks by, is built the same way:
the sum of its current scores over every context.

With `temporal_cooccurrence` enabled, a contribution is additionally weighted by
the distance between the two states' timestamps:

```text
contribution = s_i * s_j * max(2^(-|t_i - t_j| / temporal_half_life_sec), 1e-6)
```

The quantity being decayed is the interval *within the pair*, not how old either
state is. Two states a half-life apart contribute half as much as two simultaneous
ones, but two states that are both a year old and were recorded seconds apart
decay by nothing at all. `temporal_half_life_sec` therefore answers "how far apart
may two actions be and still count as one behaviour", not "how long should an
association last". The latter is the decay scheduler's job, below.

The weighting is computed per pair from the two timestamps alone, and the floor of
`1e-6` keeps a widely separated pair from vanishing into exactly zero. The default
half-life is 86400 seconds.

`SIM ... mode=events` returns the neighbours of the queried item sorted by this
score, descending, with non-positive scores excluded. An item the index does not
know is not an error in this mode: the answer is an empty result.

## Popularity normalization

A raw co-occurrence sum favours items that appear everywhere. An item present in
thousands of contexts co-occurs a little with almost everything, and its sum
outgrows the sum of an item that co-occurs with the query item in nearly every
context it appears in. `events_norm=popularity` divides each edge by the
popularity of both of its items:

```bash
SIM item42 10 mode=events events_norm=popularity
REC u_alice 10 mode=events events_norm=popularity
```

```text
norm(i, j) = C_ij / sqrt(max(P_i, 1) * max(P_j, 1))
```

`C_ij` is the effective value of the edge, positive edges only as without the
option, and `P` is an item's effective popularity, the same value `TOP` ranks by.
An item with no popularity entry, or one at or below `1e-6`, counts as 0 and
therefore divides by `max(P, 1) = 1`. The value is computed in double precision
and returned as a float. Results are ordered by the returned float, descending,
with ties broken by ascending item ID, and the `top_k` boundary is drawn on the
same float.

`events_norm=none`, the default, returns the raw sums. The option is accepted on
`SIM` and `REC` and is refused in `mode=vectors` as
`events_norm= applies only to mode=events or mode=fusion`. `SIMV` and `TOP`
reject it. In `mode=fusion` it changes the event list before the
fusion step, so it applies under both fusion methods.

A hub `H` that appears in 50 contexts and shares 3 of them with `item42`, against
a niche item `N` that appears in 2 contexts and shares both with it, every state
at score 100:

| Item | `C` | `P` | Raw rank | `C / sqrt(P)` |
|---|---|---|---|---|
| `H` | 30000 | 5000 | 1 | 424.3 |
| `N` | 20000 | 200 | 2 | 1414.2 |

In a `SIM` the query item's own popularity divides every candidate equally, so
the order is decided by `C_ij / sqrt(max(P_j, 1))`, the last column. Dividing by
the query item's popularity as well keeps `SIM` and `REC` on one formula, and on
a `REC` with several seeds it keeps the row of a popular seed from dominating the
sum.

### What the value measures

When the states of a pair are at the same decay position,

```text
norm(i, j) = cos_w(i, j) * sqrt(m_i * m_j)
```

where `cos_w` is the cosine of the two items' context vectors weighted by
score, and `m_x` is the item's mean score weighted by contribution, between 1
and 100. When every state has the same score `s`, `norm(i, j)` is `s` times the
number of shared contexts divided by the square root of the product of the two
context counts: the cosine of the two context sets, times `s`. Two consequences
follow. The value is a ranking scale, not a 0–1 similarity, with an upper bound
of 100 for pairs at the same decay position. And it keeps a bias towards strong
reactions: at equal overlap, an item engaged at score 100 ranks ten times higher
than one engaged at score 1, where the raw sum ranks it a hundred times higher
and an exact cosine would rank them equally.

A pair whose states are at different decay positions can exceed 100. The edge
of a pair is placed at its newer state, while the popularity of an item last
engaged long ago has already decayed, so an old item paired with fresh states
divides by a smaller number than an item of the same generation. With
`explain=on`, an `event_score` above 100 identifies such a row.

### The floor of 1

`max(P, 1)` stops the denominator at 1, the amount a single state at the
smallest positive score adds to popularity before decay. An item whose
popularity is below 1 is not divided, so a nearly unknown item cannot spike to
a large value, and `norm(i, j) ≤ C_ij` always holds.

The floor is an absolute value on a scale that decays. Every decay cycle shrinks
all popularity values, so the share of items below the floor grows after each
cycle and shrinks again as events arrive. The ranking among those items is then
the raw ranking.

### Interaction with the rest of the index

- `max_neighbors_per_item` keeps each item's strongest edges by absolute raw
  score, which are the hub edges. An edge to a niche item that would rank high
  after normalization can already have been trimmed, and nothing reports which.
  Raise `max_neighbors_per_item` on a deployment that relies on the option.
- Items carried over from a version 1 snapshot have edges but no popularity, as
  [persistence.md](./persistence.md) describes. They are not divided, while items
  that received events since are, and an
  [exploration slot](./use-cases/real-time-feed.md#exploration-slots) counts them
  all as unpopular. Use neither option on such data, or send the events again;
  each item is corrected as new events for it arrive.
- `min_score` applies to the returned value, so a cutoff tuned on raw sums has
  to be chosen again. A raw cutoff left in place usually drops every row.
- With `explain=on`, `event_score` is the normalized value, the one that entered
  fusion, and the `seeds` of a `REC` are ordered by their normalized contribution.
- The cost is one popularity lookup, one square root and one division per edge
  read.

The query cache keys on the option and on a popularity generation; see
[caching.md](./caching.md#the-cache-key).

## Decay

Two mechanisms reduce old associations. They are independent, they measure
different things, and conflating them is the natural mistake.

`temporal_cooccurrence` weights each pair by the gap between the two states'
timestamps, as above. It does not know or care how old the pair is in absolute
terms. Absolute ageing is the other mechanism's job.

The decay scheduler ages the whole index. Every `decay_interval_sec` seconds
(default 3600) it multiplies every score, co-occurrence and popularity alike, by
`decay_factor` (default 0.99). The multiplication is lazy: the index advances a
single decay position in constant time, whatever its size, and a value is brought
up to date when it is next read or written. Readers and writers are not held up
by a decay pass, and the cost does not grow with the number of edges.

A background sweep reclaims what decay leaves behind. It runs in short slices
every 200 ms, removes every edge whose effective absolute value has fallen below
`min_support`, or below `1e-6` when `min_support` is 0, removes the popularity
entries that fell to `1e-6` or below, and drops items left with no neighbours.
The sweep pauses while a background snapshot is being written and while writes are
refused. Search results never include a value below the threshold,
so the sweep affects memory use and not answers. `INFO` reports its progress as
`cooccurrence_sweep_passes` and `cooccurrence_sweep_removed`.

The size-based bound `max_neighbors_per_item` is applied to the rows a write
touches, and once more after a snapshot is loaded. It is not part of the decay
pass.

The schedule survives restarts. The index records the time of the newest decay,
and the snapshot and the write-ahead log carry it. On start the scheduler reads
that time, and when `n` whole intervals have elapsed since then it applies
`decay_factor` to the power of `n` in one step and schedules the next decay one
interval after the last one it accounts for. A server that was down for three and
a half hours with `decay_interval_sec: 3600` therefore decays three intervals' worth
immediately on start, and the next decay falls half an hour later. A restart
changes nothing about how much an association has aged. When no decay has ever
been applied, the scheduler records the current time without decaying anything, and
the schedule counts from there. Every later tick applies the same rule, so a tick
skipped while writes were refused is made up at the next one.

The scheduler refuses to decay when the clock cannot be trusted: when the wall
clock is earlier than the recorded time of the last decay, or more than 366 days
ahead of it. It logs the error event `decay_clock_untrusted` with the two times
and tries again at the next tick, so a corrected clock resumes decay without
intervention. A catch-up long enough to bring the factor to zero clears the index,
which is the correct limit of a long enough stop.

Setting `decay_interval_sec` to 0 disables the scheduler. Scores then keep their
value indefinitely and nothing ages out, but the background sweep still runs.

`decay_factor` must be finite and within 0–1 inclusive; any other value is
rejected at config load, so the server does not start with it. A `decay_factor`
of exactly 0 clears the entire index on the next cycle.

## Negative signals

With `negative_signals` enabled, a `DEL` that changes the state of an item whose
score was positive, or that the context had not seen, does more than stop
contributing: for each other state `p` in the context with a positive
score, `p.score * negative_weight` (default 0.5) is subtracted from both directions
of the pair between the deleted item and `p`. This subtraction is a penalty on top of
taking back the item's own contribution, and it is not undone by anything later.

A score driven to zero or below is kept in the matrix but excluded from search
results, which return only positive scores. It stays subtractable, so repeated
removals push it further down, and it survives a snapshot round trip — the
baseline a negative signal established is not silently reset by a restart. Decay
moves a negative score back toward zero along with everything else, and the sweep
removes it once its absolute value drops below the threshold.

## Retraction

Because the index is defined by the states of the contexts, a state can be taken
back. A `DEL` subtracts the contribution of the state it zeroes from every pair
and from the popularity of the item, as of the moment that contribution was
added, so the item is left with exactly what the other states give it. Setting an
item to 0 and setting it back to its value in a loop leaves no trace in the index.

`CTXDEL <ctx>` takes back an entire context: it subtracts the contribution of every
state the context holds, then removes the context and its states. The HTTP form
is `POST /ctxdel` with `{"ctx": "<ctx>"}`. A known context is written to the write-ahead
log before it is removed, and an unknown one writes nothing. Both forms answer success,
`OK CTXDEL` over TCP, whether or not the context existed, so a repeated `CTXDEL` does nothing. Cached search results that involve
the context's items are invalidated.

The cost of `CTXDEL` grows with the square of the number of states in the context,
because every pair of states is retracted once: 100 states mean 4,950 pairs, and
a context at the `context_buffer_size` limit of 10,000 means about 50 million. Other
writes wait while it runs, reads continue between steps. Keep `context_buffer_size`
modest on a deployment that deletes contexts.

Retraction is exact for what the state table still holds, and approximate where
the table no longer reaches:

- A pair whose edge was removed by `max_neighbors_per_item` or `min_support` has
  no value left to subtract. A retraction never drives an edge below zero, so
  it takes back nothing on such a pair, and it can take away a part of what other
  contexts added to the same edge after the trim.
- With `retract_on_evict` off, a state dropped by `context_buffer_size` or by `max_contexts`
  keeps the contribution it made. It is no longer in the table to be taken back, so it
  only fades with decay, and with `decay_interval_sec` at 0 it stays. With `retract_on_evict`
  on, the contribution is taken back when the state is dropped, and `CTXDEL` of every
  remaining context empties the index, within the other approximations in this list.
- With `temporal_cooccurrence` on, a retraction recomputes the weight of each pair from the
  half-life in force now. After `temporal_half_life_sec` or `temporal_cooccurrence` changes
  across a restart, the amount subtracted for a state loaded before the change differs
  from what was added. The result is approximate, stops at zero and never goes negative.
- A negative signal is a penalty rather than a contribution and is not taken back.
- Edges and popularity loaded from a snapshot written by an older version are not
  tracked. Changing or deleting a state loaded from such a snapshot does not
  subtract the carried-over amount, and only the contributions added after the
  load can be taken back.

## Retention bounds

Three bounds cap what the index and the event store retain. All three default to
unlimited or to a fixed size, and all three discard data permanently when they bite.

`max_neighbors_per_item` and `min_support` both judge an edge by its *absolute*
score, so an edge pushed negative by a removal is trimmed on magnitude rather
than sign. Both run inside the same write lock as the update that triggered them,
once for each ID that update touched. Trimming is part of the write, not a later
sweep.

`max_neighbors_per_item` caps the neighbour list of a single item. When an item
exceeds it, its neighbours are sorted by absolute score and everything past the
cap is erased — from that item and from the reverse direction on each dropped
neighbour. The dropped pairs are gone: they cannot be returned by a later query
and will only reappear if the two items are scored together again. Because a write
grows both endpoints of every new edge, both are checked, so a popular hub is
trimmed even when the item that just arrived is small. This is the main lever on
co-occurrence memory, which grows with the number of distinct pairs, not with the
number of events.

`min_support` erases any edge whose absolute score is below the threshold, in
both directions. It removes weak associations — a pair seen once, at a low score
— which is what makes it a noise filter rather than only a memory bound. Every
write prunes the items it touched, so a contribution that leaves a pair below
the threshold is erased in the same write and cannot accumulate: a pair is
retained only if one contribution clears `min_support` on its own, or lands on an
existing edge that the sum lifts above it. A pair whose every contribution falls
short, `5 × 5 = 25` against a `min_support` of 30 for example, never forms
however often it is scored. Set it too high and legitimate long-tail
associations never appear at all; decay then lowers surviving edges until they
too drop below it.

`max_contexts` caps how many contexts the event store keeps. When a new context
arrives and the cap is reached, the context written least recently is evicted,
which is the one whose newest state change is oldest; reads do not count. An event at
score 0 (`DEL`, `SET 0`, `ADD 0`) for a context that does not exist evicts nothing: while
the cap is reached it changes nothing, is answered `OK EVENT`, is not counted in
`total_events` and is not written to the write-ahead log. It creates no state, so the
item appears in neither `CTXGET` nor `exclude_seen`, and replay judges such an event the
same way. The limit accepts values up to 100,000,000, and 0 (the default) means unlimited. The
evicted context starts from an empty list, so its next event pairs with nothing and the
association between its older and newer items is never formed. What becomes of the
scores the context already contributed is decided by `retract_on_evict`, below. A deployment
that mints a context per visitor should set a limit, because the number of contexts
otherwise grows without bound.

### What a dropped state leaves behind

`context_buffer_size` drops a state and `max_contexts` drops every state of a context. The key
`events.retract_on_evict` chooses between two behaviours for the contribution those states
already made.

- **Off (the default).** The contribution stays in the index and only fades with decay, so
  the index keeps what it learned after the state was dropped. This suits a deployment that
  treats co-occurrence as accumulated knowledge. A `DEL` or `CTXDEL` then takes back only what
  the context still holds. With `decay_interval_sec` at 0 nothing fades, so the dropped
  contribution stays for good.
- **On.** The contribution of each dropped state is subtracted in the same write that drops
  it, as if the state had been set to 0 first: the pairs with the other states it was
  compared with, and its share of the item's popularity. A state the table no longer holds
  is then absent from the index too, so `DEL` and `CTXDEL` keep their promise for a context
  at the limit as for any other, and a context that is reset leaves nothing behind. The
  approximations listed under [Retraction](#retraction) apply to this subtraction as they
  do to `DEL`.

When a context pushes out another one, the subtraction costs a number of pair updates that
grows with the square of the states the evicted context held, as `CTXDEL` does, and other
writes wait for it. A dropped state in a context costs one extra update of its pairs in the
write that dropped it. Reads are held up only between steps. With `max_contexts` below the
number of live contexts and a large `context_buffer_size`, the first write of a new context pays
this. [performance.md](./performance.md#the-cost-of-retract_on_evict) gives measured figures.

The same applies when a snapshot is loaded under smaller limits than it was written with.
The load keeps every state while it reads, then drops what the limits no longer allow:
the oldest contexts, then from each context its states at score 0, the one changed longest
ago first, and, while it is still over the limit, the states changed longest ago. With `retract_on_evict` on it
subtracts what they contributed, so that the table and the index agree after the load. With
it off the load only drops them.

`INFO` reports `tracked_ids`, the number of items holding at least one neighbour,
and `contexts`, the number of contexts holding states, and its `# Maintenance`
section reports `contexts_evicted` and `context_states_evicted`, the contexts
evicted by `max_contexts` and the states dropped by `context_buffer_size`. Watching
those against the configured bounds is how a bound is observed to be biting. The
`cooccurrence_bytes` that `INFO` reports is the memory of the co-occurrence index,
and `used_memory_bytes` includes it.
