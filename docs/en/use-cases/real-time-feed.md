# Real-time feed

An engagement-driven feed, where what the audience is reacting to right now outranks what it reacted to yesterday. This guide covers the two independent decay mechanisms, timestamps, negative signals from skips and dismissals, the settings that keep a continuous high-rate write stream inside a fixed memory budget, ranking against items that are popular everywhere, and exploration slots for items that have little engagement yet.

It assumes the co-occurrence model from the [recommendations guide](./recommendations.md).

## What makes this workload different

A catalogue recommender is read-heavy against a slowly changing dataset. A feed is the opposite: every impression, every scroll past and every dismissal is a write, and the association a query reads was often formed minutes ago. Two consequences follow.

Recency has to be part of the score rather than a post-processing step, because there is no separate "recent" list to intersect with. And memory has to be bounded by configuration rather than by the arrival rate, because nothing about the traffic will bound it.

## Two decays, and they are not the same

nvecd ages associations out in two independent ways. A feed usually wants both.

**Global decay** multiplies every score in the co-occurrence index by `events.decay_factor` every `events.decay_interval_sec` seconds. It runs on a timer, applies uniformly, and does not care when any particular event arrived. It is what stops scores growing without bound. The pass is constant-time whatever the size of the index, so it does not stall reads or writes, and its schedule survives a restart: a server that was down for several intervals applies the missed ones when it starts.

**Temporal decay** is per pair and applies when a state is scored. With `events.temporal_cooccurrence` enabled, the contribution of a pair is multiplied by an exponential factor derived from the gap between the timestamps of the two states, halving once per `events.temporal_half_life_sec` seconds of that gap. Two events at the same instant contribute their full product; two events an hour apart under a one-hour half-life contribute half.

The distinction matters because they answer different questions. Global decay asks how old the association is; temporal decay asks how far apart the two engagements were. An item watched immediately after another is a stronger signal than one watched an hour later in the same session, and only temporal decay expresses that.

For a feed, set the half-life to the span over which co-engagement is still meaningful — an hour or a few hours for a fast-moving stream — and set the global decay interval short enough that yesterday's trend has visibly faded.

## Timestamps

Event timestamps are Unix seconds. `EVENT` accepts an explicit `timestamp=<seconds>` after the score. When it is omitted, the server's clock is used, and a `SET` or `DEL` is never stamped older than the state it meets:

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
| `events.context_buffer_size` | Distinct items retained per context, states at score 0 dropped first, then the state changed longest ago. Also the set of items that can count as co-engaged. |
| `events.max_contexts` | Contexts retained, the one written least recently evicted first. `0` is unlimited. |
| `events.max_neighbors_per_item` | Neighbours kept per item, ranked by absolute score. `0` is unlimited. |
| `events.min_support` | Floor on absolute score below which an edge is removed. `0` disables the check. |
| `events.dedup_cache_size` | Entries in the `ADD` deduplication LRU. |

`max_contexts` is the one that scales with audience and is unlimited by default. A feed with one context per viewer accumulates one entry per viewer who has ever been seen, so set it to the number of active viewers the process should hold rather than leaving it open. A viewer who is gone for good is removed with `CTXDEL`, which also takes the viewer's contribution back out of the graph. A viewer evicted by `max_contexts` or a state pushed out by `context_buffer_size` leaves its contribution in the graph, to fade with decay, unless `events.retract_on_evict` is `true`, which subtracts it in the write that drops it at the cost described in [Performance](../performance.md#the-cost-of-retract_on_evict).

`min_support` and global decay work as a pair: decay pushes stale edges towards zero on a timer, and `min_support` is what removes them once they get there. With `min_support` at its default of `0`, a decay pass still erases an edge once its score falls below `1e-6`, so only edges decayed to effectively nothing leave; a meaningful `min_support` is what removes stale edges while they still carry weight.

## A worked session

```yaml
events:
  context_buffer_size: 30
  max_contexts: 500000
  max_neighbors_per_item: 200
  min_support: 1.0
  dedup_window_sec: 0
  decay_interval_sec: 900
  decay_factor: 0.9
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
nvecd-cli -p 11017 SIM clip_sunset 5 mode=events
```

```text
(1 results)
1) clip_reef (score: 8550.0000)
```

`90 × 95` with no temporal penalty, because the two engagements share a timestamp.

Bob watched `clip_sunset` an hour ago and `clip_forest` just now:

```bash
nvecd-cli -p 11017 EVENT u_bob ADD clip_sunset 90 timestamp=$((NOW - 3600))
nvecd-cli -p 11017 EVENT u_bob ADD clip_forest 95 timestamp=$NOW
nvecd-cli -p 11017 SIM clip_sunset 5 mode=events
```

```text
(2 results)
1) clip_reef (score: 8550.0000)
2) clip_forest (score: 4275.0000)
```

The same `90 × 95` product, halved to `4275` by one half-life of separation. That is temporal decay doing the whole job: without it the two pairs would be indistinguishable.

Alice then dismisses `clip_reef`:

```bash
nvecd-cli -p 11017 EVENT u_alice DEL clip_reef
nvecd-cli -p 11017 SIM clip_sunset 5 mode=events
```

```text
(1 results)
1) clip_forest (score: 4275.0000)
```

The `DEL` took back the `8550` that Alice's two clips had contributed, and `negative_signals` then subtracted `90 × 0.5 = 45` from the edge, which leaves it at `-45`, below the results cut-off. Repeating the same `DEL` changes nothing, because the item already has score `0` in that context.

## Popular items and niche items

A feed has a few items that everyone engages with. In raw co-occurrence sums they sit next to almost everything, so `REC` and `SIM` keep returning them whatever the viewer did. `events_norm=popularity` divides each edge by the popularity of its two items, which ranks an item that co-occurs consistently with the viewer's history above one that co-occurs with everybody's:

```bash
nvecd-cli -p 11017 REC u_alice 20 events_norm=popularity
```

Normalized values are on a different scale from raw sums, so a `min_score` tuned on raw sums has to be chosen again. The formula, its floor and its interaction with decay and `max_neighbors_per_item` are described in [Events and co-occurrence](../events-and-co-occurrence.md#popularity-normalization).

In `mode=fusion`, `fusion_method=rrf` blends the two sources by rank rather than by min-max value, so a co-occurrence list headed by one very large sum no longer pushes the rest of that list towards zero. It also makes candidates returned by only one source rank lower; [Fusion](../fusion.md#rank-based-fusion) describes when that matters. The three ranking options are independent and can be combined in `mode=fusion`; `fusion_method=` and `adaptive=` are refused in the other modes, and `events_norm=` in `mode=vectors`.

## Exploration slots

An item that nobody has engaged with yet has no co-occurrence and cannot be recommended from events, and an item with little engagement ranks below items with a lot. `explore=<ratio>:<max_popularity>` on `REC` reserves part of the answer for such items:

```bash
nvecd-cli -p 11017 REC u_alice 20 explore=0.1:5
```

With `top_k` of 20 and a ratio of 0.1, up to two rows go to items whose popularity is at most 5. The number of slots is `min(top_k, floor(top_k × ratio + 0.5))`. `ratio` runs from 0 to 1, and 0 turns the slots off; `max_popularity` is 0 or greater. Only `REC` accepts the option; `SIM` rejects it.

### Who is in the pool

The pool is every item that has a vector and an effective popularity at or below `max_popularity`. An item with no popularity entry counts as 0, so `max_popularity` of 0 selects only items nobody has engaged with. The vector is required because it is the only source that can list an item without events and order it by closeness to the viewer.

Popularity is the decayed sum of the scores contexts currently hold for an item. It measures engagement and is not an impression count. An item shown a thousand times without a reaction keeps a popularity of 0 and stays in the pool indefinitely. For one viewer, `exclude=` and `exclude_seen` stop it from being shown twice, but nothing in the pool definition caps how often it is shown across all viewers. A deployment that needs that cap counts impressions itself and acts on the count: `ITEMDEL` or `VECDEL` removes the item, and metadata with `filter=` hides it.

The definition has three more edges:

- An item whose every state was removed with `DEL` also has popularity 0 and enters the pool for other contexts. A rejected item and an untouched item look the same. Remove or mark the items that should not come back, with `ITEMDEL` or with metadata and `filter=`.
- Popularity decays. Right after a decay cycle the pool grows, because items that were above the threshold drop below it, and it shrinks again as events arrive. Choose `max_popularity` against the decay interval and factor, not as a fixed count of engagements.
- Items carried over from a version 1 snapshot have no popularity and all enter the pool. See [Persistence](../persistence.md).

Setting `max_popularity` too high fills the slots with ordinary items that merely missed the main result. `TOP` shows the popularity of the items that appear.

### How the slots are filled

The main result is computed first, exactly as without the option, including `explain=on` breakdowns. The slot candidates come from a vector search with the context's query vector, the weighted mean of the seeds' vectors that `mode=vectors` uses, whatever `mode=` the request names. That search applies the request's `filter=`, and excludes the request's `exclude=` list, every selected seed, the context's items when `exclude_seen` is on, and every row of the main result. Of the candidates it returns, those with a popularity of at most `max_popularity` are taken in order of similarity. When too few qualify and the store holds more vectors, the search is repeated four times wider, up to `similarity.max_top_k`.

With `e` slots filled, the response holds the first `top_k − e` rows of the main result, with their `explain=on` breakdowns, and the `e` exploration rows in a separate block, ordered by similarity to the query vector with ties by ascending ID. An exploration row's score is that similarity, on the scale of a `mode=vectors` row, and it carries no breakdown. Over TCP the block follows the result lines and any explain block as `# EXPLORE <e>`, before the closing `END`, and is present even when `e` is 0; over HTTP it is the `explored` array. [Protocol](../protocol.md) and [HTTP API](../http-api.md) give the exact form.

What follows from this order:

- The main result is a prefix of the answer without `explore=`. Matching scores between `SIM` and a single-seed `REC`, unchanged scores under `diversify=`, and the explain breakdown all hold for it.
- No exploration row is one of the `top_k` rows of the answer without `explore=`. An unpopular item that ranked past row `top_k − e` of that answer is cut from the main result and does not reappear in the exploration block.
- A seed is never an exploration row, even with `exclude_seen=off`. Other items of the context are, with `exclude_seen=off`, as the option means.
- Exploration never shortens the answer. When fewer than the reserved number of slots fill, the main result keeps the remaining rows: the two blocks together hold `min(top_k, |main| + e)` rows.
- When the pool is empty, or the seeds have no vectors, the exploration block is empty and the main result is the answer without `explore=`. A context that does not exist, or has no seeds, answers with no results and an empty exploration block.
- With a ratio of 1 and enough candidates, the main result is empty.
- Only the `similarity.max_top_k` items nearest to the query vector are examined. If fewer of them are in the pool than there are slots, fewer slots fill. Raising `max_popularity` or `similarity.max_top_k` widens that.
- No randomness is involved. The same state and the same request give the same response, except where the vector search itself samples: a flat scan with `similarity.sample_size` above 0 on a large store.

### Interaction with other options

| Option | Effect on the exploration rows |
|---|---|
| `filter=` | Applies, with the same expression as the main result |
| `exclude=`, `exclude_seen` | Apply; a seed is excluded even with `exclude_seen=off` |
| `diversify=` | The cap counts the `top_k` rows of the answer without `explore=` together with the exploration rows. Rows cut from the main result do not return their share of the cap, so fewer exploration rows may fill |
| `min_score` | Does not apply; the two blocks are on different scales |
| `mode=`, `events_norm=`, `fusion_method=`, `adaptive=`, `max_seeds=` | Decide the main result only. The query vector comes from the seeds' vectors in every mode |
| `explain=on` | Applies to the main result only |
| `DEBUG` | `candidates` and `results` count the main result only, after the cut |

### What stays with the application

The server holds the mechanism; the policy stays with the caller, per request.

| Decision | Where it is made |
|---|---|
| How much of the feed is exploration | `ratio`, per request |
| What counts as little engagement | `max_popularity`, per request |
| Where exploration rows appear on screen | The application; the rows come back as a separate block |
| Not showing an item to the same viewer again | `exclude=` and `exclude_seen`, as for the main result |
| Counting impressions, stopping exploration of an item, spreading exposure | The application; the server keeps no impression count |
| Restricting to new items by creation time | `filter=` on metadata the application stores |
| Exploration without a viewer, and random sampling | Not provided; `TOP` takes no `explore=` |

Exploration rows also concentrate: contexts with similar query vectors keep receiving the same unpopular items, and an unpopular item far from every context's vector is never chosen. A deployment that wants exposure spread wider adds shown items to `exclude=`, or rotates the pool with metadata and `filter=`.

### Cost

The slots cost extra vector searches on top of the main result: up to `1 + ceil(log4(max_top_k / (3 × slots)))` of them, each started from scratch. A flat index scans the whole store on each one, so a store of 200,000 vectors of 128 dimensions is read several times per request. When a tenth of the neighbourhood is unpopular, two or three searches suffice. When no unpopular item is near the query vector, every request widens to `max_top_k`; drop `explore=`, lower the ratio, or use an ANN index there. `DEBUG` reports the query time.

## Limits

The write-ahead log is disabled by default, and a feed generating writes continuously loses everything since the last snapshot on an unclean stop. Enabling `wal.enabled` appends every accepted write to the log before it is acknowledged (a `VECSET` without its vector when `wal.include_vectors` is off); `wal.sync_on_write` and `wal.sync_interval_ms` set how much of that is traded back for throughput.

There is no sharding: every node holds the one dataset. Read replicas follow the primary's write-ahead log and serve feed reads, each answering from the events it has applied, so a just-recorded event reaches a replica's results a little after the primary's. Events go to the primary. See [Replication](../replication.md).

This guide quotes no throughput or latency figure, because the numbers depend entirely on the shape of the traffic and the machine. [Benchmarks](../benchmarks.md) records what has been measured and on what hardware.

The scoring rules, both decay mechanisms and the pruning behaviour are described in full in [Events and co-occurrence](../events-and-co-occurrence.md).
