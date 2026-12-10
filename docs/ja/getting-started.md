# はじめての操作

空のサーバーからスナップショットの保存まで、1 つのセッションで通します。少数のイベント、3 つの検索モード、クエリベクトル、メタデータによる絞り込み、そしてサーバーの統計です。以下のコマンドはすべて同じサーバーに対して、この順番で実行します。各コマンドの網羅的な構文は [TCP プロトコル](./protocol.md) にあります。このページでは答えの意味を説明します。

## ビルド

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make
```

バイナリは `build/bin/` に生成されます。サーバーの `nvecd` とクライアントの `nvecd-cli` です。システムパッケージ、ビルドオプション、バイナリのインストールは [インストール](./installation.md) を参照してください。

## サーバーの起動

`examples/config.yaml` はすべての項目が既定値です。最初に動かす前に変えておきたいのはスナップショットの保存先で、既定値の `/var/lib/nvecd/snapshots` は一般ユーザーでは書き込めず、そのままだとサーバーは起動時に `Error: snapshot.dir /var/lib/nvecd/snapshots: Permission denied` を出力して止まります。書き込める場所に変えてください（ディレクトリが存在しなければサーバーが作成します）。

```bash
mkdir -p /tmp/nvecd-data
sed 's|/var/lib/nvecd/snapshots|/tmp/nvecd-data|' examples/config.yaml > /tmp/nvecd.yaml
./build/bin/nvecd -c /tmp/nvecd.yaml
```

サーバーが接続を受け付けるようになると、ログに `server_started` が出ます。その前に、開いたリスナーはそれぞれ `listener_started` の行を、開けなかったリスナーは `listener_start_failed` の行を書いています。このまま起動しておき、以下は別の端末で実行してください。設定項目の説明は [設定](./configuration.md) にあります。

## イベントを記録する

イベントは、あるコンテキストの中でアイテムが操作されたことを表します。コンテキストはまとめ方を決めるキーで、ここでは 3 つのセッションを使います。

```bash
./build/bin/nvecd-cli -p 11017 EVENT alice ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT alice ADD gasket 80
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD flange 95
./build/bin/nvecd-cli -p 11017 EVENT carol ADD gasket 70
./build/bin/nvecd-cli -p 11017 EVENT carol ADD flange 60
```

いずれも `EVENT` と応答します。スコアは 0 から 100 の整数の重みで、評価点ではなく、その操作の相対的な強さを表します。

`CTXGET alice` は、コンテキストがいま保持している状態を一覧します。アイテムごとに 1 行で、スコアと最後に変更された時刻が付き、変更の古いものが先に並びます。読み取りコマンドなので、認証は要りません。

## 共起で検索する

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=events
```

```text
(2 results)
1) flange (score: 9500.0000)
2) gasket (score: 8000.0000)
```

`widget` は `flange` と 1 回（`bob`、重み 100 と 95）、`gasket` と 1 回（`alice`、重み 100 と 80）同じコンテキストに現れました。コンテキストごとに 2 つの重みの積が加算され、合計が 9500 と 8000 になります。共起スコアは上限のない累積和で、[0, 1] の類似度ではありません。異なるクエリアイテム同士でスコアを比べても意味はありません。スコアの計算規則、減衰、枝刈りは [イベントと共起](./events-and-co-occurrence.md) で扱います。

一度もイベントに現れていないアイテムは、インデックスに項目自体がありません。

```bash
./build/bin/nvecd-cli -p 11017 SIM bolt 10 mode=events
```

```text
(0 results)
```

`nvecd-cli` が表示しているのは応答そのものではなく、整形した結果です。サーバーは行区切りのテキストプロトコルを話すので、同じクエリはワイヤ上では次のようになります。

```text
OK RESULTS 2\r\n
flange 9500.0000\r\n
gasket 8000.0000\r\n
END\r\n
```

ワイヤ上のスコアは常に小数点以下 4 桁で、CLI は受け取った値をそのまま表示します。

## ベクトルを登録する

ベクトルは外から与えます。nvecd は保存と比較を行いますが、生成はしません。4 アイテム、各 4 次元です。`bolt` はイベントを 1 件も持たず、`widget`・`gasket`・`flange` はここで両方の信号を持つことになります。

```bash
./build/bin/nvecd-cli -p 11017 VECSET widget 0.10 0.20 0.30 0.40
./build/bin/nvecd-cli -p 11017 VECSET gasket 0.15 0.18 0.32 0.41
./build/bin/nvecd-cli -p 11017 VECSET flange 0.90 0.10 0.05 0.02
./build/bin/nvecd-cli -p 11017 VECSET bolt   0.11 0.21 0.29 0.39
```

いずれも `VECSET` と応答します。最初に保存されたベクトルがストア全体の次元を決め、以降のベクトルは同じ長さでなければなりません。この例では読みやすさのために 4 次元にしていますが、同梱の設定の `vectors.index_presize_dimension` は 768 です。

## ベクトルで検索する

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors
```

```text
(3 results)
1) bolt (score: 0.9994)
2) gasket (score: 0.9954)
3) flange (score: 0.2677)
```

尺度は `vectors.distance_metric` で、既定は cosine です。したがってスコアはコサイン類似度で、クエリアイテム自身は結果から除かれます。`bolt` は誰も操作していないのに 1 位です。埋め込みが `widget` に近く、このモードが見ているのはそれだけだからです。尺度と ANN インデックスの種類は [ベクトル検索](./vector-search.md) で扱います。

## 2 つを統合する

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion
```

```text
(3 results)
1) bolt (score: 0.6000)
2) gasket (score: 0.5967)
3) flange (score: 0.4000)
```

変わった点は 3 つあります。候補集合は両方の検索の和集合なので、ベクトルだけの `bolt` と、イベントに強くベクトルに弱い `flange` の双方が残ります。統合の前に、各ソースのスコアはそのソース自身の候補一覧の中で min-max 正規化されます。コサイン類似度と共起の累積和という比較できない 2 つの尺度を、同じ範囲に揃えるためです。正規化したスコアは設定した配分で足し合わされ、ベクトル側が `similarity.fusion_vector_weight` の 0.6、イベント側が `similarity.fusion_event_weight` の 0.4 です。

この正規化は相対的なので、共起の候補が 2 件しかない今回は癖が出ます。`gasket` はイベント側では 2 件のうち弱いほうなので min-max で 0 に落ち、0.5967 はすべてベクトル側から来ています。候補一覧が増えれば影響は薄れます。

イベントをまったく持たないアイテムでは、もう一方の挙動が見えます。

```bash
./build/bin/nvecd-cli -p 11017 SIM bolt 10 mode=fusion
```

```text
(3 results)
1) widget (score: 0.9994)
2) gasket (score: 0.9953)
3) flange (score: 0.2901)
```

`bolt` には共起の隣接がないため、イベント側は候補を出さず、ベクトル側だけが重み 1 で使われます。比べる相手がないので正規化もされず、スコアは `mode=vectors` が返すのと同じコサイン類似度そのものです。そのため `min_score=` はどちらのモードでも同じアイテムを切ります。

`adaptive=on` を付けると、配分は固定の 0.6 / 0.4 ではなくクエリアイテム自身のデータ密度に従います。

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion adaptive=on
```

```text
(3 results)
1) bolt (score: 0.8720)
2) gasket (score: 0.8672)
3) flange (score: 0.1280)
```

`widget` の共起の隣接は 2 件で、`adaptive_maturity_threshold` の 50 に対して新しいアイテムとみなされるため、ベクトル側の重みが 0.872 まで上がります。隣接数が閾値へ近づくにつれて、この重みは `adaptive_min_vector_weight` へ下がっていきます。配分と正規化の詳細は [統合検索](./fusion.md) で扱います。

## クエリベクトルで検索する

`SIMV` はアイテム ID ではなくベクトルを受け取るので、クエリが保存済みの何かに対応している必要はありません。

```bash
./build/bin/nvecd-cli -p 11017 SIMV 3 0.50 0.30 0.20 0.10
```

```text
(3 results)
1) flange (score: 0.8685)
2) gasket (score: 0.6569)
3) bolt (score: 0.6367)
```

クエリベクトルはストアの次元と一致していなければなりません。候補からは何も除外されません。クエリアイテムがない以上、除くべき自分自身も存在しないからです。したがってここでは `widget` も結果になり得ます。

## 結果を絞り込む

メタデータはアイテムごとに付与します。ベクトルは要らないので、イベントだけで知られているアイテムにもメタデータを付けられます。

```bash
./build/bin/nvecd-cli -p 11017 METASET widget category:tools
./build/bin/nvecd-cli -p 11017 METASET gasket category:seals
./build/bin/nvecd-cli -p 11017 METASET flange category:tools
./build/bin/nvecd-cli -p 11017 METASET bolt   category:tools
```

`filter=` はメタデータが一致しない候補を落とします。使える演算子は `=`、`:`、`!=`、`>`、`<`、`>=`、`<=`、`in(a|b|c)`、`nin(a|b|c)` で、カンマで区切った複数の条件は AND で結ばれます。

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors filter=category:tools
```

```text
(2 results)
1) bolt (score: 0.9994)
2) flange (score: 0.2677)
```

`min_score=` のほうは、スコアを付けたあとで下位を切り落とします。

```bash
./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=vectors min_score=0.5
```

```text
(2 results)
1) bolt (score: 0.9994)
2) gasket (score: 0.9954)
```

閾値が指す尺度はモードごとに違います。`mode=vectors` ではコサイン類似度、`mode=fusion` では正規化した統合値（片側にしか候補がないときはその側の尺度そのまま）、`mode=events` では生の共起の累積和です。

## サーバーの状態を見る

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

`tracked_ids` が 4 ではなく 3 なのは、これが共起インデックスの知っているアイテムを数えていて、`bolt` はベクトルしか持たないからです。`cooccurrence_pairs` が 6 なのは、3 つのペアがそれぞれ両方向に保存されているためです。`# Maintenance` セクションは、減衰、バックグラウンドの掃除、追い出しのカウンタ、直近のスナップショットを報告します。まだ何も減衰していないので、`decay_last_timestamp` は減衰スケジュールが始まった時刻です。`vector_matrix_bytes` はベクトル行列だけの大きさで、4 次元のベクトル 4 本ぶんの 64 バイトです。`used_memory_bytes` はイベント、ベクトル、共起インデックス、メタデータの各ストアの合計です。

キャッシュには何も入っていません。ここまでのクエリはいずれも `cache.min_query_cost_ms` の 10 ミリ秒をはるかに下回っており、それより安いクエリは保存する価値がないと判断されます。ミス 8 件は `SIM` の照会 8 件で、絞り込みのない `SIMV` は既定の方針ではキャッシュ対象になりません。方針と無効化の規則は [キャッシュ](./caching.md) で扱います。

## 状態を保存する

ここまでの状態はすべてメモリ上にあります。`DUMP SAVE` は、イベント・共起・ベクトル・メタデータのスナップショットを `snapshot.dir` に書き出します。起動時の復旧が候補にするのは名前が `.nvec` か `.dmp` で終わるファイルだけなので、`DUMP SAVE` はそれ以外の名前を拒否します。引数を省くと同梱の `snapshot.default_filename` である `nvecd.nvec` に書き出します。ここでは名前を明示します。

```bash
./build/bin/nvecd-cli -p 11017 DUMP SAVE nvecd.dmp
```

```text
DUMP_SAVE_STARTED /tmp/nvecd-data/nvecd.dmp
```

スナップショットの既定モードは `fork` なので、応答は保存の完了ではなくバックグラウンド保存の開始を報告します。パスは `snapshot.dir` を絶対パスに解決したもので、macOS では `/tmp` が `/private/tmp` に解決されます。結果は `DUMP STATUS` で確認します。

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

同じ設定でサーバーを起動し直すと、これが読み込まれます。ログに `filepath` が `/tmp/nvecd-data/nvecd.dmp` の `recovery_snapshot_loaded` の行が出て、`SIM widget 10 mode=events` は再起動前と同じ答えを返します。自動スナップショット（`snapshot.interval_sec`）、先行書き込みログ、再起動時に何が再生されるかは [永続化](./persistence.md) で扱います。

同じコマンドは `api.http.enabled` を有効にすれば HTTP でも使えます（[HTTP API](./http-api.md)）。C と C++ からはクライアントライブラリを使います（[クライアントライブラリ](./client-library.md)）。
