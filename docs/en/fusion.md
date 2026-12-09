# Fusion search

Fusion search combines the two signals nvecd maintains — co-occurrence from
events and similarity from embeddings — into one ranked list. This page covers
the three query modes, the two ways the score lists are made comparable
(min-max with `fusion_method=linear` and reciprocal rank with `fusion_method=rrf`), the blend
formula and its weights, adaptive weighting, and what a caller gets when one
side has nothing to contribute.

![Co-occurrence and vector candidates are normalized separately, then merged by weight](../images/fusion.svg)

## The three modes

`SIM` selects a mode with `mode=`:

```bash
SIM item42 10 mode=events
SIM item42 10 mode=vectors
SIM item42 10 mode=fusion
```

`mode=events` ranks by co-occurrence score alone. It works for any
item that has appeared in an event, whether or not it has a vector, and an item
with no co-occurrence neighbours gives an empty result rather than an error, so
a deployment without vectors uses it on every request. See
[events-and-co-occurrence.md](./events-and-co-occurrence.md).

`mode=vectors` ranks by the configured distance metric alone. It requires the
queried item to have a vector, and gives an empty result if it does not.
See [vector-search.md](./vector-search.md).

`mode=fusion` runs both and merges them. It is the default: a `SIM` with no
`mode=` is a fusion query.

Fusion applies to `SIM` and `REC`, both of which default to it and accept
`adaptive=`. `SIMV` has no `mode=` or `adaptive=` option — the parser rejects
both — because `SIMV` ranks against a raw query vector and there is no item ID
from which to look up co-occurrence neighbours.

## Normalizing before merging

The two signals are not on the same scale. A co-occurrence score is a sum of
products of event scores, each pair contributing up to 10000, and it grows
without bound as contexts accumulate. A cosine similarity sits between −1 and 1.
Adding those directly would make the co-occurrence term dominate by several
orders of magnitude, and the vector weight would have no observable effect.

With `fusion_method=linear`, the default, each list is therefore min-max normalized
to 0–1 within itself before the merge:

```text
normalized = (score - min) / (max - min)
```

The consequence worth knowing is that this is *relative*: the weakest candidate
in each list normalizes to exactly 0 and contributes nothing from that side, and
the strongest normalizes to 1 regardless of how strong it actually was. What the
merge consumes is where each candidate's score sits between the weakest and the
strongest in its own source, on a 0–1 scale; it is not the candidate's ordinal rank.

Two cases skip the spread and clamp the raw score into 0–1 instead: a list with
one or zero candidates, and a list whose scores are all within `1e-4` of each
other. Clamping preserves absolute confidence there — a lone candidate at 0.99
stays at 0.99 rather than being flattened to a fixed midpoint, and a cluster of
weak matches stays weak.

## The blend

Fusion is additive, not an intersection. Both searches run over their full
domain and their candidates are unioned, so an item that is content-similar but
has never co-occurred can still surface, and vice versa. Both sides are queried
for three times `top_k` candidates, capped at `similarity.max_top_k`, so the
merge has enough material to reorder.

For each candidate ID appearing in either list:

```text
fused = vector_weight * normalized_vector_score
      + event_weight  * normalized_event_score
```

Each candidate accumulates whatever each side gave it, and a side that did not
return that candidate contributes 0.

That last point is the one to keep straight, because the weights are decided per
*list*, not per item. Whether a source counts as contributing is a single boolean
per source, computed once from whether its list came back empty. An item present
in only one of two non-empty lists is not a one-sided query: both weights remain
in force, and the item simply scores 0 from the side that did not return it.
`itemE` in the example below is exactly that case — it takes 0.6 of its vector
score and nothing more, not a full-weight vector score.

The weights come from `similarity.fusion_vector_weight` (the vector side, default 0.6) and
`similarity.fusion_event_weight` (the co-occurrence side, default 0.4), rescaled to sum
to 1:

```text
vector_weight = fusion_vector_weight / (fusion_vector_weight + fusion_event_weight)
event_weight  = fusion_event_weight  / (fusion_vector_weight + fusion_event_weight)
```

With the defaults the two already sum to 1, so the rescaling changes nothing. It
matters when the pair is configured to something else — `0.8` and `0.4` behave
identically to `0.6` and `0.3`, because only the ratio between them is
meaningful.

The merged list is sorted descending and truncated to `top_k`.

### A worked example

`SIM item42 3 mode=fusion` with the default weights. Co-occurrence returns:

| Item | Raw score | Normalized |
|---|---|---|
| itemB | 120 | 1.00 |
| itemC | 80 | 0.50 |
| itemD | 40 | 0.00 |

Vector search returns:

| Item | Raw score | Normalized |
|---|---|---|
| itemC | 0.92 | 1.00 |
| itemE | 0.80 | 0.25 |
| itemB | 0.76 | 0.00 |

Merging with `vector_weight = 0.6` and `event_weight = 0.4`:

| Item | Vector term | Event term | Fused |
|---|---|---|---|
| itemC | 0.6 × 1.00 = 0.60 | 0.4 × 0.50 = 0.20 | 0.80 |
| itemB | 0.6 × 0.00 = 0.00 | 0.4 × 1.00 = 0.40 | 0.40 |
| itemE | 0.6 × 0.25 = 0.15 | absent | 0.15 |
| itemD | absent | 0.4 × 0.00 = 0.00 | 0.00 |

The response is `itemC`, `itemB`, `itemE`. `itemC` wins because it is the only
candidate strong on both sides — it is second by raw co-occurrence and first by
vector similarity, and co-occurrence alone would have ranked `itemB` first. `itemE`,
which co-occurrence never saw, still places third on vector similarity alone.
`itemD` ranks fourth and is cut by `top_k=3`: it was the weakest co-occurrence
candidate and normalized to 0.

## Rank-based fusion

`fusion_method=rrf` replaces the min-max step with a value that depends only on each
candidate's position in its own list. `SIM` and `REC` accept it; `fusion_method=linear`
selects the default explicitly.

```bash
SIM item42 10 mode=fusion fusion_method=rrf
REC u_alice 10 mode=fusion fusion_method=rrf
```

When both sources return candidates, each candidate in a list gets

```text
rr = 61 / (60 + r)
r  = 1 + the number of rows in the same list with a strictly higher score
```

and the fused score is

```text
fused = vector_weight * rr_vector + event_weight * rr_event
```

A candidate missing from one list takes 0 from that side, as in the linear
blend. The weights are resolved exactly as for `fusion_method=linear`, from
`fusion_vector_weight` and `fusion_event_weight` or from adaptive fusion, and rescaled to sum
to 1. Only the per-list value changes; the merge, the sort (score descending,
ties by ascending ID) and the `explain=on` breakdown are shared.

The rank is a competition rank: rows with equal scores share a rank and the
next rank is skipped. Co-occurrence scores end in long runs of small equal
values, such as twenty neighbours each seen once, and giving those rows
consecutive positions would rank them by the spelling of their IDs. Tied rows
get the same value, as they do under min-max.

The constant puts the top of each list at exactly 1, so `rrf` scores sit on the
same 0–1 scale as `linear` scores. The ordering is the same as with the
unscaled `1 / (60 + r)`, which tops out at about 0.0164 and would leave lower
rows indistinguishable at the four decimal places a response carries.

Score magnitude does not enter: multiplying the top co-occurrence score by a
thousand, without changing the order, changes no fused score. That is the
reason to choose it. Under `linear`, one very large co-occurrence sum compresses
every other event candidate towards 0; under `rrf`, the second candidate is
second whatever the gap.

### The window edge

Each source is fetched to the same depth as for `linear`, three times `top_k`
capped at `similarity.max_top_k`. With a window of `W` rows, `rr` runs from
`61 / (60 + W)` at the last row to 1 at the first: with `top_k=10` the window is
30 rows and the range is about 0.68 to 1. A candidate at the bottom of a window
still takes about two thirds of that side's weight, and a candidate just outside
it takes nothing. Min-max has no such step, because the weakest row of a window
already maps to 0.

While the window is shallower than the constant 60, whether a candidate appears
in both windows decides most of its score, and its position within each list
moves it by about a third of that. A candidate returned by only one side ranks
below every candidate returned by both whenever the larger weight is below
`61 / (60 + W)`. With the static weights 0.6 and 0.4 that holds for every
`top_k` up to 13, so a new item that is close in vector space but has no events
sinks under items both sides know. Adaptive fusion raises the vector weight
when the query item or the seeds have few neighbours, which counters it for
those queries; an [exploration slot](./use-cases/real-time-feed.md#exploration-slots)
on `REC` is the other remedy.

A candidate's `rrf` score depends only on its two ranks, so a larger `top_k`
leaves the score of a candidate already inside both windows unchanged, provided
the vector side is an exact search. When `filter=` or `diversify=` leaves fewer
rows than `top_k`, fusion still does not widen its fetch, under either method.

### The same example by rank

The lists from the worked example above, with `top_k=3` and the default weights:

| Item | Event rank | Vector rank | Event term | Vector term | Fused |
|---|---|---|---|---|---|
| itemC | 2 | 1 | 0.4 × 61/62 | 0.6 × 1 | 0.9935 |
| itemB | 1 | 3 | 0.4 × 1 | 0.6 × 61/63 | 0.9810 |
| itemE | absent | 2 | absent | 0.6 × 61/62 | 0.5903 |
| itemD | 3 | absent | 0.4 × 61/63 | absent | 0.3873 |

The order is the same as with min-max, but the scale is not. `itemB`, last on the
vector side, keeps nearly all of its vector weight instead of none, and `itemD`
keeps most of its event weight. The gap that separates the two blocks is between
candidates both sides returned and candidates only one side returned.

### Choosing a method

`linear` uses the score gaps: a candidate far ahead in one source stays far
ahead in the blend. Prefer it when the raw scores are meaningful and their
spread carries information. `rrf` uses only the order, which suits a source
whose scores are dominated by a few outliers, such as raw co-occurrence sums on a
catalogue with a handful of very popular items. A larger `top_k`, cut down by
the caller, softens the window-edge step.

`fusion_method=` applies to `mode=fusion` only. In `mode=events` and `mode=vectors`
nothing is fused, so the option is refused as `fusion_method= applies only to mode=fusion`,
as `adaptive=` is. `SIMV` and `TOP` reject it too.

The fused scores of the two methods are both within 0–1 but are distributed
differently, so a `min_score` cutoff tuned under one needs to be chosen again
under the other. With `explain=on`, `event_score` and `vector_score` are the
values that entered the merge, `event_score_normalized` and `vector_score_normalized` are the `rr`
values, and the score is still `event_weight × event_score_normalized + vector_weight × vector_score_normalized`. The rank can be recovered as `61 / rr − 60`; at four decimal
places that is exact down to about the 700th row.

## Adaptive fusion

A fixed blend weight suits a corpus of uniformly mature items. It does not suit
one where a new item has an embedding but almost no event history: the
co-occurrence side is not merely weaker there, it is close to noise, and giving
it a fixed 0.4 of the score actively degrades the result.

Adaptive fusion moves the weight with how much co-occurrence data the queried
item actually has. Maturity is the number of the item's co-occurrence
neighbours with a positive score, counted in the index — not the number of
candidates the query fetched, so a small `top_k` cannot make a mature item look
new:

```text
ratio         = min(1, neighbor_count / adaptive_maturity_threshold)
vector_weight = adaptive_max_vector_weight - ratio * (adaptive_max_vector_weight - adaptive_min_vector_weight)
event_weight  = 1 - vector_weight
```

The defaults are `adaptive_min_vector_weight` 0.2, `adaptive_max_vector_weight` 0.9 and
`adaptive_maturity_threshold` 50. An item with no neighbours gets a vector weight
of 0.9 — it is judged almost entirely on its embedding. An item at or above 50
neighbours gets 0.2, and its established behavioural signal carries the ranking.
An item with 10 neighbours sits at `0.9 − 0.2 × 0.7 = 0.76`.

The weight moves linearly with the ratio and stops at the bounds, so
`adaptive_min_vector_weight` and `adaptive_max_vector_weight` are the range the weight is allowed
to travel, and `adaptive_maturity_threshold` sets how quickly it travels. A lower
threshold reaches full maturity sooner.

Adaptive fusion replaces `fusion_vector_weight` and `fusion_event_weight` for the queries it
applies to; the two are not combined.

It is turned on globally with `similarity.adaptive_fusion`, and per query with
`adaptive=`:

```bash
SIM item42 10 mode=fusion adaptive=on
SIM item42 10 mode=fusion adaptive=off
```

The per-query value wins in both directions — `adaptive=off` disables it under a
configuration that enables it, and `adaptive=on` enables it under one that does
not. Omitting the option leaves the configured value in force. `adaptive=` is
accepted in `mode=fusion` only; in another mode it is refused as
`adaptive= applies only to mode=fusion`.

## When one side has nothing

A cold-start item with a vector but no events, and an item with a long event
history but no embedding, are both ordinary cases. Here one *whole list* comes
back empty — not one item missing from one list. Fusion handles that by dropping
the empty side out of the blend entirely and giving the surviving side a weight
of 1, rather than letting it contribute its configured fraction of the score.

This holds under both `fusion_method=linear` and `fusion_method=rrf`: a lone source is never
rescaled.

That keeps the score scale identical to the corresponding single-source query, so
a `min_score` cutoff means the same thing whether a query fell back to one source
or used both. Without it, a fusion result standing on the vector side alone would
top out at 0.6 with the default weights, and a cutoff tuned against
`mode=vectors` would silently reject everything.

Without `diversify=`, the answer is then identical to the `mode=<that source>`
answer. With `diversify=`, the scores of the IDs both answers contain agree, but
the rows can differ: fusion applies the cap within the rows it fetched, while a
single-source query widens its fetch until the cap leaves enough rows. On `REC`,
a `mode=fusion` query whose seeds have no vectors falls back to events by the
same rule.

The co-occurrence side returns a list, possibly empty, and never fails. A
missing vector is the expected cold-start case: the query proceeds on the
co-occurrence candidates alone, and an ID that exists in neither store gets an
empty result rather than an error.

An item that genuinely has no candidates on either side returns an empty result:

```text
OK RESULTS 0
END
```
