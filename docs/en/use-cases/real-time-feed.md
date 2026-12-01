# Real-time feed

An engagement-driven feed, where what the audience is reacting to right now outranks what it reacted to yesterday. This guide covers the two independent decay mechanisms, timestamps, negative signals from skips and dismissals, and the settings that keep a continuous high-rate write stream inside a fixed memory budget.

It assumes the co-occurrence model from the [recommendations guide](./recommendations.md).

## What makes this workload different

A catalogue recommender is read-heavy against a slowly changing dataset. A feed is the opposite: every impression, every scroll past and every dismissal is a write, and the association a query reads was often formed minutes ago. Two consequences follow.

Recency has to be part of the score rather than a post-processing step, because there is no separate "recent" list to intersect with. And memory has to be bounded by configuration rather than by the arrival rate, because nothing about the traffic will bound it.

## Two decays, and they are not the same

nvecd ages associations out in two independent ways. A feed usually wants both.

**Global decay** multiplies every score in the co-occurrence index by `events.decay_alpha` every `events.decay_interval_sec` seconds. It runs on a timer, applies uniformly, and does not care when any particular event arrived. It is what stops scores growing without bound. The pass is constant-time whatever the size of the index, so it does not stall reads or writes, and its schedule survives a restart: a server that was down for several intervals applies the missed ones when it starts.

**Temporal decay** is per pair and applies when a state is scored. With `events.temporal_cooccurrence` enabled, the contribution of a pair is multiplied by an exponential factor derived from the gap between the timestamps of the two states, halving once per `events.temporal_half_life_sec` seconds of that gap. Two events at the same instant contribute their full product; two events an hour apart under a one-hour half-life contribute half.

The distinction matters because they answer different questions. Global decay asks how old the association is; temporal decay asks how far apart the two engagements were. An item watched immediately after another is a stronger signal than one watched an hour later in the same session, and only temporal decay expresses that.

For a feed, set the half-life to the span over which co-engagement is still meaningful — an hour or a few hours for a fast-moving stream — and set the global decay interval short enough that yesterday's trend has visibly faded.

## Timestamps

Event timestamps are Unix seconds. `EVENT` accepts an explicit `timestamp=<seconds>` after the score, and falls back to the server clock when it is omitted:

```bash
nvecd-cli -p 11017 EVENT u_alice ADD clip_sunset 90 timestamp=1788400000
nvecd-cli -p 11017 EVENT u_alice ADD clip_sunset 90
```

Send the explicit form whenever the event is replayed from a queue or a log, so temporal decay is computed against when the engagement happened rather than when the write landed.

## Negative signals

A skip, a dismissal or an unfollow is information, and scoring it as a weak positive keeps it in the graph as a weak positive. `EVENT <ctx> DEL <id>` is the removal form: it takes no score and sets the item's score in that context to `0`. That takes back the item's contribution to every pair it formed in the context and to its popularity, so a dismissed item stops counting as co-engaged with what the user saw next to it.

With `events.negative_signals` enabled it does more. After the contribution is taken back, the item's edges to every other positively scored item in that context are reduced by `other_item_score × events.negative_weight`. The reduction is symmetric, it is not taken back by anything later, and it can leave an edge below zero, which search results leave out.

A second `DEL` for the same item changes nothing, and so does the negative reduction: it fires once, when the item goes from a positive score, or from no state at all, to `0`. It fires again only after the item is engaged with and removed again.

For a graded signal, a low `ADD` score is often the better tool: a two-second view at score `5` against a completed view at score `95` already separates them by a factor of nineteen on every pair it forms.

## Repeat engagement

A repeat `ADD` of the same context, item and score within `events.dedup_window_sec` seconds is dropped by default. That default protects a catalogue application from double-submitted forms, and it silently discards real signal in a feed where re-watching the same clip three times is exactly what the ranking should notice.

Set `events.dedup_window_sec: 0` to count every repeat. Each repeat adds its score to the item's score in that context, so three views at 30 give 90, and the score saturates at 100: a context cannot inflate an edge by repeating one item. `events.dedup_cache_size` sizes the `ADD` window only; repeated `SET` and `DEL` events are recognised from the stored state whatever its value.

## Importing prior preferences

A feed can start a viewer from preferences stated elsewhere, such as the categories picked at sign-up. Import them as events with an explicit old timestamp, so the import is not stamped with the time it ran:

```bash
nvecd-cli -p 11017 EVENT u_carol SET topic_travel 100 timestamp=1788000000
nvecd-cli -p 11017 EVENT u_carol SET topic_food 100 timestamp=1788000000
```

`REC` weights each state by its score and by its age against the newest state in the context, halving per `events.temporal_half_life_sec`. Without a floor, how much the import counts against the viewer's first actions depends on the day the viewer arrives, because the import keeps fading until then. `events.seed_recency_floor` stops the fade at a fixed fraction. With `0.25` and a one-day half-life, an import stamped two or more days before the newest state weighs a quarter of its score, whether the viewer arrives 13 days or 60 days later. Two imported topics and one live action, all at score 100, then weigh 25, 25 and 100, so the live action carries 2/3 of the seed weight on either day.

The floor applies to every state in the context. At `0.25` and a one-day half-life, every action older than two days is held at the same weight, so a viewer with 99 old actions and one new one gives the new action about 3.9% of the weight. Choose the floor for the import and check that it does not bury the viewer's own history; the default of `1e-6` leaves the weights as the half-life alone sets them, and `1` removes recency from them. `REC` with `explain=on` shows which seeds contributed to a result.

## Bounding memory

Nothing in a continuous write stream stops the index growing. These five keys bound the per-context states and the co-occurrence edges. They do not bound the deleted list, which keeps one ID per item passed to `ITEMDEL`, or the popularity table, which keeps one entry per item that drew a positive score until decay or `ITEMDEL` removes it.

| Key | Bounds |
|---|---|
| `events.ctx_buffer_size` | Distinct items retained per context, the state changed longest ago dropped first. Also the set of items that can count as co-engaged. |
| `events.max_contexts` | Contexts retained, the one written least recently evicted first. `0` is unlimited. |
| `events.max_neighbors_per_item` | Neighbours kept per item, ranked by absolute score. `0` is unlimited. |
| `events.min_support` | Floor on absolute score below which an edge is removed. `0` disables the check. |
| `events.dedup_cache_size` | Entries in the `ADD` deduplication LRU. |

`max_contexts` is the one that scales with audience and is unlimited by default. A feed with one context per viewer accumulates one entry per viewer who has ever been seen, so set it to the number of active viewers the process should hold rather than leaving it open. A viewer who is gone for good is removed with `CTXDEL`, which also takes the viewer's contribution back out of the graph. A viewer evicted by `max_contexts` or a state pushed out by `ctx_buffer_size` leaves its contribution in the graph, to fade with decay, unless `events.retract_on_evict` is `true`, which subtracts it in the write that drops it at the cost described in [Performance](../performance.md#the-cost-of-retract_on_evict).

`min_support` and global decay work as a pair: decay pushes stale edges towards zero on a timer, and `min_support` is what removes them once they get there. With `min_support` at its default of `0`, a decay pass still erases an edge once its score falls below `1e-6`, so only edges decayed to effectively nothing leave; a meaningful `min_support` is what removes stale edges while they still carry weight.

## A worked session

```yaml
events:
  ctx_buffer_size: 30
  max_contexts: 500000
  max_neighbors_per_item: 200
  min_support: 1.0
  dedup_window_sec: 0
  decay_interval_sec: 900
  decay_alpha: 0.9
  temporal_cooccurrence: true
  temporal_half_life_sec: 3600.0
  negative_signals: true
  negative_weight: 0.5
```

Alice watches two clips back to back:

```bash
NOW=$(date +%s)
nvecd-cli -p 11017 EVENT u_alice ADD clip_sunset 90 timestamp=$NOW
nvecd-cli -p 11017 EVENT u_alice ADD clip_reef   95 timestamp=$NOW
nvecd-cli -p 11017 SIM clip_sunset 5 using=events
```

```text
(1 results)
1) clip_reef (score: 8550)
```

`90 × 95` with no temporal penalty, because the two engagements share a timestamp.

Bob watched `clip_sunset` an hour ago and `clip_forest` just now:

```bash
nvecd-cli -p 11017 EVENT u_bob ADD clip_sunset 90 timestamp=$((NOW - 3600))
nvecd-cli -p 11017 EVENT u_bob ADD clip_forest 95 timestamp=$NOW
nvecd-cli -p 11017 SIM clip_sunset 5 using=events
```

```text
(2 results)
1) clip_reef (score: 8550)
2) clip_forest (score: 4275)
```

The same `90 × 95` product, halved to `4275` by one half-life of separation. That is temporal decay doing the whole job: without it the two pairs would be indistinguishable.

Alice then dismisses `clip_reef`:

```bash
nvecd-cli -p 11017 EVENT u_alice DEL clip_reef
nvecd-cli -p 11017 SIM clip_sunset 5 using=events
```

```text
(1 results)
1) clip_forest (score: 4275)
```

The `DEL` took back the `8550` that Alice's two clips had contributed, and `negative_signals` then subtracted `90 × 0.5 = 45` from the edge, which leaves it at `-45`, below the results cut-off. Repeating the same `DEL` changes nothing, because the item already has score `0` in that context.

## Limits

The write-ahead log is disabled by default, and a feed generating writes continuously loses everything since the last snapshot on an unclean stop. Enabling `wal.enabled` appends every accepted write to the log before it is acknowledged (a `VECSET` without its vector when `wal.include_vectors` is off); `wal.sync_on_write` and `wal.sync_interval_ms` set how much of that is traded back for throughput.

There is no replication and no sharding: one dataset, one process, one node. An operator can build a read-only copy by scripting `DUMP SAVE`, copying the file, then `DUMP LOAD` on the target instance, but that is a point-in-time procedure with nothing continuous behind it, and writes arriving on the source after the save are not in the copy.

This guide quotes no throughput or latency figure, because the numbers depend entirely on the shape of the traffic and the machine. [Benchmarks](../benchmarks.md) records what has been measured and on what hardware.

The scoring rules, both decay mechanisms and the pruning behaviour are described in full in [Events and co-occurrence](../events-and-co-occurrence.md).
