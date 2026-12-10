# E-commerce

A product recommender that answers from two signals at once: what the catalogue says a product is, and what shoppers did with it. This guide covers engagement-weighted events, storing product embeddings, `mode=fusion` with weighting that follows each item's data density, and the metadata filter a real catalogue needs on its results.

It assumes the co-occurrence model from the [recommendations guide](./recommendations.md).

## Engagement is not one signal

A view, a cart addition and a purchase are all interactions, and treating them as one event type throws away the difference. `EVENT` carries an integer score in `[0, 100]`, and the co-occurrence contribution of a pair is the product of the two scores, so the gap between the tiers is amplified rather than averaged:

```bash
nvecd-cli -p 11017 EVENT alice ADD lamp 60    # product page view
nvecd-cli -p 11017 EVENT alice ADD lamp 85    # added to cart
nvecd-cli -p 11017 EVENT alice ADD bulb 100   # purchased
```

Those three events leave alice's context holding all three, so the `lamp`–`bulb` edge receives `60 × 100` from the view and `85 × 100` from the cart addition. A purchase pair contributes `100 × 100`; a pair of views contributes `60 × 60`. Nothing in the configuration encodes the ladder — the scores themselves are the ladder.

Use `ADD` for stream events of this kind. For a state a shopper toggles, such as a wishlist entry, use `SET`. Replaying it with the same `timestamp=` is idempotent while the context holds fewer than `context_buffer_size` states and has been neither evicted by `max_contexts` nor removed by `CTXDEL`.

## Storing product vectors

nvecd does not produce embeddings. Encode each product with whatever model the catalogue already uses — an image encoder over the product photo, a text encoder over title and description, or a concatenation of both — and send the result:

```bash
nvecd-cli -p 11017 VECSET lamp 0.82 0.31 0.11 0.05
```

The store fixes its dimension on the first vector it accepts, and every later `VECSET` must match that width. `vectors.index_presize_dimension` pre-sizes the ANN index rather than enforcing a width, so a store whose first vector has 768 components serves 768-dimensional queries regardless of what the key says. The examples in this guide use four components so the commands fit on one line.

`vectors.distance_metric` selects how closeness is measured: `cosine` (the default), `dot` or `l2`. Match it to what the encoder was trained for.

Metadata rides along on the same write over HTTP, which avoids a second round trip per product. The HTTP server is off by default; set `api.http.enabled: true` to reach it.

```bash
curl -s -X POST http://127.0.0.1:8080/vecset \
  -H 'Content-Type: application/json' \
  -d '{"id":"lamp","vector":[0.82,0.31,0.11,0.05],"metadata":{"category":"lighting","in_stock":true,"price":39.9}}'
```

```json
{"dimension":4,"status":"ok"}
```

Over TCP the equivalent is `METASET`, which takes comma-separated pairs:

```bash
nvecd-cli -p 11017 METASET lamp category:lighting,in_stock:true
```

## Fusion

`mode=fusion` runs both searches and merges them. Each side is min-max normalised to `[0, 1]` within its own result set, then combined as `vector_weight × vector_score + event_weight × event_score`, where `vector_weight` and `event_weight` are `similarity.fusion_vector_weight` and `similarity.fusion_event_weight` rescaled to sum to 1. When only one side returns candidates, that side is used alone, unnormalised and at weight 1.

The union matters: the vector search runs over the whole store rather than over the event neighbours, so a content-similar product that has never been co-purchased can still surface, and a co-purchased product with no vector can too.

## Adaptive weighting

A fixed blend serves a mature catalogue and fails a new listing. A product stored yesterday has little purchase history. With none at all the vector side is used alone, but once a few co-purchases exist, a fixed `event_weight` gives those sparse event scores the same share of the blend as a mature product's.

`similarity.adaptive_fusion` makes the blend follow how much event data the query item actually has. The weight is interpolated from the item's count of co-occurrence neighbours with a positive score:

```text
ratio = min(1, neighbour_count / adaptive_maturity_threshold)
vector_weight = adaptive_max_vector_weight - ratio × (adaptive_max_vector_weight - adaptive_min_vector_weight)
event_weight  = 1 - vector_weight
```

A new item sits near `adaptive_max_vector_weight` and is ranked mostly by its vector; a well-observed one approaches `adaptive_min_vector_weight` and is ranked mostly by behaviour. The neighbour count is read from the co-occurrence index directly rather than from the truncated result list, so a small `top_k` cannot make a mature item look new.

Per query, `adaptive=on` and `adaptive=off` override the configured default.

## A worked session

```yaml
events:
  context_buffer_size: 100
  decay_interval_sec: 86400
  decay_factor: 0.98

vectors:
  index_presize_dimension: 768
  distance_metric: "cosine"

similarity:
  fusion_vector_weight: 0.6
  fusion_event_weight: 0.4
  adaptive_fusion: true
  adaptive_min_vector_weight: 0.2
  adaptive_max_vector_weight: 0.9
  adaptive_maturity_threshold: 50
```

Load a four-product catalogue. `shade` is the new listing: it has a vector and metadata, but no shopper has touched it.

```bash
nvecd-cli -p 11017 VECSET lamp  0.82 0.31 0.11 0.05
nvecd-cli -p 11017 VECSET bulb  0.79 0.35 0.14 0.04
nvecd-cli -p 11017 VECSET shade 0.71 0.44 0.20 0.09
nvecd-cli -p 11017 VECSET desk  0.12 0.20 0.88 0.40

nvecd-cli -p 11017 METASET lamp  category:lighting,in_stock:true
nvecd-cli -p 11017 METASET bulb  category:lighting,in_stock:true
nvecd-cli -p 11017 METASET shade category:lighting,in_stock:false
nvecd-cli -p 11017 METASET desk  category:furniture,in_stock:true

nvecd-cli -p 11017 EVENT alice ADD lamp 60
nvecd-cli -p 11017 EVENT alice ADD lamp 85
nvecd-cli -p 11017 EVENT alice ADD bulb 100
nvecd-cli -p 11017 EVENT bob   ADD lamp 100
nvecd-cli -p 11017 EVENT bob   ADD desk 60
```

Each signal on its own. Behaviour:

```bash
nvecd-cli -p 11017 SIM lamp 5 mode=events
```

```text
(2 results)
1) bulb (score: 14500.0000)
2) desk (score: 6000.0000)
```

Content:

```bash
nvecd-cli -p 11017 SIM lamp 5 mode=vectors
```

```text
(3 results)
1) bulb (score: 0.9978)
2) shade (score: 0.9750)
3) desk (score: 0.3150)
```

Behaviour knows nothing about `shade`; content ranks it second. Fusion, with adaptive weighting on:

```bash
nvecd-cli -p 11017 SIM lamp 5 mode=fusion
```

```text
(3 results)
1) bulb (score: 1.0000)
2) shade (score: 0.8429)
3) desk (score: 0.0000)
```

`lamp` has two co-occurrence neighbours against a maturity threshold of 50, so the ratio is `0.04` and `vector_weight` lands at `0.872`. The same query with the fixed weights shows what that bought:

```bash
nvecd-cli -p 11017 SIM lamp 5 mode=fusion adaptive=off
```

```text
(3 results)
1) bulb (score: 1.0000)
2) shade (score: 0.5800)
3) desk (score: 0.0000)
```

`shade` scores `0.58` under the fixed `0.6 / 0.4` split and `0.8429` under the adaptive one, because the adaptive weights recognise that `lamp`'s event signal is thin and lean on its vector instead.

Querying the new product itself works from the first moment it has a vector:

```bash
nvecd-cli -p 11017 SIM shade 5 mode=fusion
```

```text
(3 results)
1) bulb (score: 0.9865)
2) lamp (score: 0.9750)
3) desk (score: 0.4486)
```

`shade` has no events at all. When only one side has candidates, that side is taken alone at weight one and keeps its own scale: these are the cosine similarities `mode=vectors` returns, not min-max normalised values, so the surviving signal is neither shrunk by the weight of the missing one nor stretched to `[0, 1]`.

## Filtering the catalogue

A recommendation that names an out-of-stock product or crosses a category boundary is a bug in the storefront. `filter=` constrains the result against item metadata:

```bash
nvecd-cli -p 11017 SIM lamp 5 mode=fusion filter=category=lighting,in_stock=true
```

```text
(1 results)
1) bulb (score: 0.9981)
```

Conditions are comma-separated and combined with AND. The available operators are `=`, `:` (an alias for `=`), `!=`, `>`, `<`, `>=`, `<=`, `in(a|b|c)` and `nin(a|b|c)`, so `price<50` and `category=in(lighting|decor)` are both valid. Values are typed on the way in: `true` and `false` become booleans, anything parsing as an integer or a float becomes a number, and everything else stays a string.

An item with no metadata matches a filter only when every condition is `!=` or `nin(...)`. Metadata does not depend on a vector, so a listing that has only events can be filtered once it has been through `METASET`.

The score for `bulb` changed from `1` to `0.9981` when the filter was applied. Normalisation is computed over the candidates that survive filtering, so scores are relative within one result set and are not comparable across queries. Rank the results; do not threshold them against a number remembered from another query.

## Limits

nvecd holds one dataset in the memory of each node. Read replicas follow a primary's write-ahead log, so recommendation reads can be spread across them while events go to the primary; a replica answers from the records it has applied, slightly behind the primary. There is no sharding and no cross-node query. See [Replication](../replication.md).

Query cost is set by catalogue size and configuration, not by anything on this page; see [Benchmarks](../benchmarks.md) for what has actually been measured.

The weighting rules, the normalisation and the single-source fallback are described in full in [Fusion](../fusion.md).
