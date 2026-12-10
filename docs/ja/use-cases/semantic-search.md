# 意味検索

文書コーパスに対する検索で、クエリはストアにあるアイテムではなく利用者が入力したテキストです。このガイドでは `SIMV`、ANN インデックスの選択とそれが再現率に及ぼす影響、関連度の下限としての `min_score`、そして検索範囲を絞るメタデータフィルタを扱います。

イベントはここでは登場しません。このページの内容に `EVENT` は不要で、共起インデックスは空のままです。

## `SIM` ではなく `SIMV` を使う理由

`SIM` はすでに保存されているアイテムを起点にします。そのアイテムを引き、ベクトルか共起の隣接を取り出して、そこから検索します。検索ボックスにはその起点がありません。利用者が入力したのは文であり、エンコーダがそれをベクトルに変え、そのベクトルはリクエストの間しか存在しません。

`SIMV` はクエリベクトルを直接受け取ります。

```text
SIMV <top_k> [filter=<式>] [min_score=<浮動小数>] [exclude=<id>|<id>...] [diversify=<フィールド>:<n>] <f1> <f2> ... <fN>
```

オプションはベクトルの成分より前に置かなければなりません。オプションの解釈は `=` を含まない最初のトークンで打ち切られ、そこから先はすべて浮動小数として読まれます。

```bash
nvecd-cli -p 11017 SIMV 3 0.90 0.25 0.12 0.05 filter=lang=en
```

```text
(error) ARG Invalid float: filter=lang=en
```

クエリベクトルはアイテムではないので、同一性を理由に結果から外れるものはありません。ベクトルがクエリと一致する保存済み文書も、ほかの候補と同じように、順位の先頭に返ります。

## コーパスの投入

nvecd は埋め込みを作りません。アプリケーションがすでに使っているモデルで各文書をエンコードし、その結果を安定した識別子のもとに保存します。

```bash
nvecd-cli -p 11017 VECSET doc_sorting  0.91 0.22 0.10 0.04
nvecd-cli -p 11017 VECSET doc_indexing 0.86 0.31 0.15 0.07
nvecd-cli -p 11017 VECSET doc_billing  0.09 0.14 0.90 0.35
```

ストアは最初に受理したベクトルで次元を確定し、それ以降の `VECSET` はその幅に一致していなければなりません。クエリベクトルも同じです。幅が違えば埋められるのではなく拒否されます。

```text
(error) ARG Query vector dimension mismatch: expected 4, got 3
```

`vectors.index_presize_dimension` は幅を強制するのではなく ANN インデックスを事前に確保するための値です。`vectors.distance_metric` は `cosine`（既定値）、`dot`、`l2` から選び、エンコーダが学習した前提に一致させます。コサイン類似度で学習したモデルを素の内積で順位づけると、長さの異なる文書に対して体系的に誤った答えが返ります。

検索を絞るために必要なものを付けます。

```bash
nvecd-cli -p 11017 METASET doc_sorting  lang:en,year:2024
nvecd-cli -p 11017 METASET doc_indexing lang:en,year:2021
nvecd-cli -p 11017 METASET doc_billing  lang:ja,year:2024
```

## 検索する

```bash
nvecd-cli -p 11017 SIMV 3 0.90 0.25 0.12 0.05
```

```text
(3 results)
1) doc_sorting (score: 0.9992)
2) doc_indexing (score: 0.9964)
3) doc_billing (score: 0.2613)
```

ワイヤ上の形式は `SIM` と同じで、件数の行に続いて結果 1 件につき `<id> <スコア>` の 1 行が並び、スコアは小数点以下 4 桁です。

```text
OK RESULTS 3
doc_sorting 0.9992
doc_indexing 0.9964
doc_billing 0.2613
END
```

## 関連度の下限としての `min_score`

`SIMV` のスコアは距離尺度の素の値です。正規化は入らないので、`cosine` なら `[-1, 1]` に収まり、そのコーパスが扱うどの検索でも同じ意味を持ちます。ここで絶対的なしきい値が使えるのはそのためで、統合検索の結果に同じしきい値を当てても意味を成しません。統合検索は結果セットごとに独自の範囲へ収め直すからです。

`top_k` だけでは、どれほど無関係でも最大 `top_k` 件が返ります。`min_score` を指定しなければ何も落とされず、`min_score=0` が落とすのはスコアが負の行だけです。検索ボックスが欲しいのは、何にも当たらないクエリに対する空の結果で、それを与えるのが `min_score` です。

```bash
nvecd-cli -p 11017 SIMV 3 min_score=0.8 0.90 0.25 0.12 0.05
```

```text
(2 results)
1) doc_sorting (score: 0.9992)
2) doc_indexing (score: 0.9964)
```

比較は以上判定で、下限は取得のあとに適用されます。見つかった `top_k` 件から取り除くだけで、追加で取りに行くことはありません。値は実際のクエリを実際のコーパスに当てて決めてください。妥当なしきい値はエンコーダの性質であって、nvecd の性質ではありません。

## フィルタで範囲を絞る

```bash
nvecd-cli -p 11017 SIMV 3 'filter=lang=en,year>=2022' 0.90 0.25 0.12 0.05
```

```text
(1 results)
1) doc_sorting (score: 0.9992)
```

条件はカンマ区切りで AND で結合し、演算子は `=`、`:`、`!=`、`>`、`<`、`>=`、`<=`、`in(a|b|c)`、`nin(a|b|c)` を使えます。値は受け取る時点で型が決まるので、`year>=2022` は数値として、`lang=en` は文字列として比較されます。メタデータを持たない文書がフィルタに一致するのは、すべての条件が `!=` か `nin(...)` の場合だけです。

全件走査では、各行を採点する前にフィルタを判定します。ANN インデックスを使う場合はインデックスが返した候補にフィルタをかけるため、選択性の高いフィルタほど 1 回あたりのコストが上がります。検索は `top_k` 件が残るかインデックスを汲み尽くすまで取得件数を広げて再試行します。

## インデックスの選択と再現率

`similarity.index_type` は、検索が候補をどう見つけるかを選びます。

**`flat`** は既定値で、コーパスを走査するので厳密です。`similarity.sample_size` の既定値は `0` なので、走査は全ベクトルを対象にし、コストはコーパスに比例して伸びます。`sample_size` に正の値を設定するとサンプリングを任意に有効にでき、生存しているベクトルがその倍を超えると、フィルタのない走査は全件ではなくその件数の無作為標本を対象にします。厳密なはずの経路の中で再現率が落ちるということです。`filter=` 付きのクエリは例外で、常に全行を走査します。

**`hnsw`** はたどれるグラフを構築し、そこから答えます。検索時のつまみは `similarity.hnsw_ef_search` で、探索幅を広げるほどグラフを多く辿って真の近傍を多く拾い直しますが、1 回あたりの仕事量もそれに比例します。`similarity.hnsw_m` と `similarity.hnsw_ef_construction` はグラフそのものを決める構築時のコストで、上げると挿入が遅くなり、グラフの連結はよくなります。インデックスは挿入を逐次受け付けるので、コーパスは作り直しなしに増やせます。

**`ivf`** はコーパスを `similarity.ivf_nlist` 個のセルに分割し、1 回の検索で `similarity.ivf_nprobe` 個を探ります。再現率は `ivf_nprobe` を上げると上がり、`ivf_nprobe` を固定したまま `ivf_nlist` を増やすと下がります。分割は学習が必要で、コーパスが `similarity.ivf_train_threshold` 件に達するまでインデックスは使われず、検索は全件走査の経路に落ちます。新しいベクトルはいったん書き込みバッファに入り、`similarity.ivf_seal_threshold` に従ってまとめて転置リストへ公開されます。バッファにあるベクトルにも検索は届きますが、セルの探索ではなくバッファの走査によって届きます。

これらがあるコーパスでどれだけの再現率を出すかは、推測ではなく計測できます。計測しているのは `tests/benchmark/ann_recall_benchmark.cpp` で、結果は[ベンチマーク](../benchmarks.md)に記録しています。

## `SIMV` に統合検索はありません

`SIMV` が受け取るオプションは `filter`、`min_score`、`exclude`、`diversify` の 4 つで、`mode=` はその中にありません。

```bash
nvecd-cli -p 11017 SIMV 3 mode=fusion 0.90 0.25 0.12 0.05
```

```text
(error) SYNTAX Invalid SIMV option: mode=fusion
```

HTTP の `/simv` のリクエストにも `mode` フィールドはありません。レスポンスには常に `"mode":"vectors"` が入ります。理由は構造的なものです。統合検索はアイテムのベクトルの近傍と共起の相手を混ぜるもので、共起はアイテム識別子を鍵にしています。クエリベクトルには識別子がなく、したがって共起の相手もないので、混ぜるものが存在しません。

両方が欲しいアプリケーションは、`SIMV` で文書を見つけてから、その結果のひとつに対して `SIM <id> <k> mode=fusion` を実行して行動で広げられます。これは 1 回の統合された検索ではなく、2 回の往復と 2 つの順位です。

## 組み込みの例

HTTP API は同じ操作を JSON で扱えるので、検索サービスには行指向のプロトコルより向いています。`api.http.enabled: true` で公開します。

```python
import json
import urllib.request

BASE = "http://127.0.0.1:8080"


def post(path, payload):
    request = urllib.request.Request(
        BASE + path,
        data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(request) as response:
        return json.load(response)


def index_document(doc_id, vector, metadata):
    post("/vecset", {"id": doc_id, "vector": vector, "metadata": metadata})


def search(query_vector, top_k=10, min_score=0.0, metadata_filter=None):
    body = {"vector": query_vector, "top_k": top_k, "min_score": min_score}
    if metadata_filter is not None:
        body["filter"] = metadata_filter
    return post("/simv", body)["results"]


index_document("doc_pricing", [0.88, 0.28, 0.13, 0.06], {"lang": "en", "year": 2023})

for hit in search(encode("how to sort a large file"), top_k=3, min_score=0.8, metadata_filter="lang=en"):
    print(hit["id"], hit["score"])
```

`encode` はアプリケーション自身の埋め込み呼び出しです。`POST /vecset` はベクトルとメタデータを 1 回のリクエストで受け取るので、文書の投入は往復 1 回で済みます。`POST /simv` は件数、クエリの次元、順位づけされた結果を返します。

```json
{"count":2,"dimension":4,"results":[{"id":"doc_sorting","score":0.9992},{"id":"doc_indexing","score":0.9964}],"status":"ok"}
```

JSON 応答のスコアは、TCP 側が描画するのと同じ小数点以下 4 桁に丸めた同じ値です。JSON の数値なので末尾の 0 は省かれ、TCP の `0.9000` は JSON では `0.9` になります。

## 制約

コーパスは各ノードのメモリに載ります。メモリに載らない規模は対象外で、シャーディングもノードをまたぐ検索もありません。読み取り用のレプリカはプライマリの先行書き込みログに追従するので、インデックスの登録はプライマリへ送りつつ、検索のトラフィックはレプリカに分散できます。[レプリケーション](../replication.md)を参照してください。

テキスト処理は一切ありません。トークナイザも、キーワードインデックスも、字句とベクトルを組み合わせた順位づけもありません。nvecd が順位づけるのはベクトルで、ベクトルより手前はすべてアプリケーションの領分です。

距離尺度、インデックスの実装、検索経路の詳細は[ベクトル検索](../vector-search.md)で説明しています。
