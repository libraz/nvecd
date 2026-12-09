# Recommendations

The smallest thing nvecd does: a recommender built from a stream of interactions, with no vectors, no embedding model and no training step. It answers the question "what else did the people who acted on this item act on".

## The model

An `EVENT` records that one item was acted on inside one context. Two items that appear in the same context become co-occurrence neighbours, and the strength of that association is the product of the two item scores, summed over every context the pair appears in. `SIM` returns an item's neighbours, highest score first.

That is the whole model. The index exists from the second event onwards; there is nothing to train and nothing to rebuild.

## Choosing a context key

The context is the grouping unit — it decides what "together" means. It is an opaque string, so any grouping the application can name works:

| Context key | Association it produces |
|---|---|
| `user_<id>` | Items the same person acted on, over their recent history |
| `session_<id>` | Items acted on in one visit |
| `order_<id>` | Items bought in one transaction |
| `playlist_<id>` | Items a curator put side by side |

A context holds one state per item, up to `events.context_buffer_size` items (a new item drops a state at score 0 first, then the item changed longest ago), and only items the context currently holds co-occur. That limit is therefore the window over which "together" is defined: a per-user context with the default of 50 associates an item with the 50 items that user touched most recently, while a per-order context associates it with the rest of that order and nothing else. Narrower contexts give sharper associations from more events; wider ones build a usable graph sooner.

`events.max_contexts` caps how many contexts are retained, evicting the one written least recently first. It defaults to `0`, which is unlimited. A context that is no longer needed is removed with `CTXDEL <ctx>`, which also takes its contribution out of the graph.

Context and item identifiers must be non-empty and must not contain whitespace or control characters. Bytes at or above `0x80` are accepted, so UTF-8 identifiers work.

## Scoring an interaction

The score is an integer in the inclusive range `[0, 100]`. Because a pair contributes the product of the two scores, the scale is quadratic rather than linear: two purchases at `100` contribute `10000` to their edge, while two page views at `60` contribute `3600`. A score of `0` creates no edge at all.

A workable ladder for a catalogue application:

| Interaction | Score |
|---|---|
| Purchase | 100 |
| Add to cart | 85 |
| Add to wishlist | 70 |
| Product page view | 60 |
| Impression in a list | 40 |

The absolute numbers matter less than the gaps between them. Choose the gaps so that the ranking they produce is the ranking the application wants.

## ADD, SET and DEL

`EVENT` takes one of three types, each a change to the item's score in that context:

| Type | Meaning | Effect on the item's score in the context |
|---|---|---|
| `ADD` | A stream event: a click, a view, a purchase | Added to the current score, saturating at 100; a repeat within `events.dedup_window_sec` is dropped |
| `SET` | A state event: a rating, a bookmark, a like | Replaces the score; re-sending the same value with the same `timestamp=` is a no-op |
| `DEL` | A removal: an unlike, a removed bookmark | Sets the score to `0`, which takes back what the item contributed |

`SET` is what makes a client safe to retry. Sending `EVENT dave SET widget 90` twice, with the same `timestamp=`, leaves the index in the same state as sending it once, so a resend after a timeout cannot inflate a score. Seeding a context from a list of favourites with `SET` can likewise be run twice without effect, as long as every event carries its own `timestamp=`, no two events for the same item share one, the list fits in `context_buffer_size`, and the context has been neither evicted by `max_contexts` nor removed by `CTXDEL` in between.

## A worked session

Start the server with the shipped example configuration:

```bash
./build/bin/nvecd -c examples/config.yaml
```

Record what three shoppers did. Each shopper is a context; each purchase is an event.

```bash
nvecd-cli -p 11017 EVENT alice ADD widget 100
nvecd-cli -p 11017 EVENT alice ADD gasket 80
nvecd-cli -p 11017 EVENT bob   ADD widget 100
nvecd-cli -p 11017 EVENT bob   ADD flange 95
nvecd-cli -p 11017 EVENT carol ADD gasket 80
nvecd-cli -p 11017 EVENT carol ADD flange 95
```

Each of those prints the command that was accepted:

```text
EVENT
```

Now ask what goes with `widget`:

```bash
nvecd-cli -p 11017 SIM widget 10 mode=events
```

```text
(2 results)
1) flange (score: 9500.0000)
2) gasket (score: 8000.0000)
```

`flange` scores `9500` because bob bought it alongside `widget` at `100 × 95`. `gasket` scores `8000` from alice's `100 × 80`. Carol's pair contributed to the `gasket`–`flange` edge, not to either of `widget`'s.

## Reading the result

`nvecd-cli` renders the response for a terminal. The wire form is a count line followed by one line per result:

```text
OK RESULTS 2
flange 9500.0000
gasket 8000.0000
END
```

Scores in `mode=events` are the raw sums of the products. They are unbounded, they grow as more contexts hold the same pair, and they are comparable only within one result set — `9500` says nothing on its own.

A raw sum also favours items that many contexts hold. `events_norm=popularity` divides each edge by `sqrt(max(P_i, 1) × max(P_j, 1))`, where `P` is the item's popularity, the sum of the scores contexts hold for it:

```bash
nvecd-cli -p 11017 SIM widget 10 mode=events events_norm=popularity
```

In this session `widget` has popularity 200, `flange` 190 and `gasket` 160, so `flange` scores `9500 / sqrt(200 × 190) ≈ 48.73` and `gasket` scores `8000 / sqrt(200 × 160) ≈ 44.72`. The order is unchanged here. On a catalogue with best-sellers it changes: an item bought with everything stops outranking one bought specifically with `widget`. [Events and co-occurrence](../events-and-co-occurrence.md#popularity-normalization) describes the value and its scale.

Omitting `mode=` selects fusion, which is the default mode. With no vectors in the store, fusion falls back to the event signal alone. A lone source is taken at weight one and is not normalised, so the answer is the events-mode answer, raw sums included:

```bash
nvecd-cli -p 11017 SIM widget 10
```

```text
(2 results)
1) flange (score: 9500.0000)
2) gasket (score: 8000.0000)
```

Min-max normalisation applies only when both sides return candidates, so adding vectors to the store changes the scale of this query from raw sums to `[0, 1]`. A cutoff tuned against these numbers stops meaning anything at that point; an events-mode query with a raw cutoff stays predictable either way:

```bash
nvecd-cli -p 11017 SIM widget 10 mode=events min_score=9000
```

## Ageing associations out

Co-occurrence scores grow without bound as contexts are added unless something removes weight. Two independent mechanisms do that.

Global decay multiplies every score in the index by `events.decay_factor` every `events.decay_interval_sec` seconds. The shipped defaults are `0.99` every hour, and the schedule carries across restarts. Slower decay suits stable preferences; faster decay suits catalogues where relevance turns over quickly.

Pruning drops what has already decayed into irrelevance. `events.min_support` removes edges whose score falls below a threshold, and `events.max_neighbors_per_item` keeps only the strongest neighbours of each item. Both default to disabled, which is fine for a small catalogue and not fine for a large one — see the [real-time feed guide](./real-time-feed.md) for the settings that keep a high-write workload bounded.

## What co-occurrence alone cannot do

An item nobody has interacted with has no neighbours, and a query for it returns an empty result rather than an error:

```bash
nvecd-cli -p 11017 SIM sprocket 10 mode=events
```

```text
(0 results)
```

The same holds in every mode: an item that has neither a vector nor a co-occurrence neighbour, or that nvecd has never seen, gets an empty result, and HTTP answers `200` with `"count":0`. A deployment without vectors can send `mode=events` (HTTP: `"mode": "events"`) on every `SIM` and `REC` to skip the vector store.

There is no fallback: no amount of tuning makes an unobserved item recommendable from events. That is the cold-start limit, and it is the reason to add vectors.

Metadata filtering works without vectors. `METASET` attaches metadata to any item that `ITEMDEL` has not deleted, including one known only from its events:

```bash
nvecd-cli -p 11017 METASET sprocket category:tools
```

```text
METASET
```

`filter=` then applies to events-only results as it does to vector results. An item that has never been given metadata, by `METASET` or by the `metadata` field of HTTP `POST /vecset`, has none and fails every condition except `!=` and `nin(...)`.

## Recommending for a session

`SIM` answers "what goes with this item". `REC` answers "what goes with what this user has been doing", using the items the context holds as the query:

```bash
nvecd-cli -p 11017 REC alice 5 mode=events
```

The items the context holds, including those removed with `DEL`, are excluded from the answer by default, so the user is not recommended what they just viewed. A context with no usable history answers with no results rather than an error; `TOP` is the fallback for that case, ranking items by the scores contexts currently hold for them:

```bash
nvecd-cli -p 11017 TOP 5
```

Items with few interactions rank low in that answer, and items with none do not appear at all. With vectors in the store, `explore=<ratio>:<max_popularity>` reserves part of a `REC` answer for items whose popularity is at most `max_popularity`, chosen by similarity to the context. The [real-time feed guide](./real-time-feed.md#exploration-slots) describes the pool, its limits and what the application still decides.

A removed listing goes away with `ITEMDEL`, which purges it from every context and from the graph and keeps late events for it from bringing it back. [Protocol](../protocol.md) has the full option list for all three commands.

## When vectors start to pay

Add vectors once the cold-start limit above becomes a real cost: a catalogue with continuous new listings that cannot wait for interaction data. A vector makes an item recommendable on its content from the moment it is stored, and `mode=fusion` blends the two signals per query, by min-max value or, with `fusion_method=rrf`, by rank. A vector also puts a new item in reach of a `REC` exploration slot before anyone has interacted with it. The [e-commerce guide](./e-commerce.md) covers that, including weighting that follows how much event data each item has.

Adding vectors does not change anything written above. Events keep working exactly as they did, and `mode=events` keeps answering from them alone.

The scoring rules, decay and pruning are described in full in [Events and co-occurrence](../events-and-co-occurrence.md).
