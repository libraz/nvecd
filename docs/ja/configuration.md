# 設定

nvecd は起動時に YAML ファイルを 1 つ読みます。このページはパーサーが受け付けるすべてのキーをセクションごとに列挙し、オプション表が扱わないキーどうしの規則と運用上の帰結を説明します。

以下のオプション表は `src/config/config-schema.json` から描画されています。型、既定値、範囲、説明のすべてについて権威となるのはこのスキーマです。表を手で編集しても効果はありません。スキーマを直して再生成します。

## 設定ファイルを渡す

```bash
nvecd -c /etc/nvecd/config.yaml
nvecd /etc/nvecd/config.yaml
nvecd -t -c /etc/nvecd/config.yaml
```

| フラグ | 意味 |
|---|---|
| `-c <file>`、`--config <file>`、`--config=<file>` | 設定ファイルのパス |
| `-t`、`--config-test` | ファイルを検証し、設定を表示して終了する |
| `--standby` | 接続先のないレプリカとして起動する（[replication.md](./replication.md) を参照） |
| `-h`、`--help` | 使い方を表示して終了する |
| `-v`、`--version` | バージョンを表示して終了する |

パスは位置引数としても渡せます。設定ファイルを 2 つ与えるとエラーになります。ファイルをまったく指定せずに起動した場合、サーバーは以下の表に示す組み込みの既定値で動作するため、ローカルのクライアントだけを受け付けます（`network.allow_cidrs` の既定値は `["127.0.0.1/32"]` です）。ファイルなしの `--config-test` はエラーです。

コマンドラインの誤りは stderr に 1 行を出力し、終了ステータス 2 で終了します。`nvecd: unknown option '<arg>' (see nvecd --help)`、`nvecd: option '<arg>' requires a file path (see nvecd --help)`、`nvecd: more than one configuration file given (see nvecd --help)`、そしてファイルなしの `-t` では `nvecd: option '<arg>' requires a configuration file (see nvecd --help)` です。ファイルの読み込み、解析、検証に失敗した場合の終了ステータスは 1 で、サーバーの起動中に起きた失敗もすべて同じです。その場合は stderr に `Error: <message>` を出力します。たとえば `Error: snapshot.dir /var/lib/nvecd/snapshots: Permission denied` です。

`examples/config.yaml` は同じスキーマから描画されており、すべてのキーを既定値のまま載せています。

## 検証の流れ

読み込みは 3 段階で行われ、最初の失敗で起動が中断されます。

1. YAML を解析して JSON に変換します。
2. その JSON を埋め込みスキーマと照合します（型、列挙、キーごとの数値範囲）。
3. 解析済みの構造を意味の面で検査します。各セクションに挙げるキーどうしの規則はここで検査されます。

スキーマはルートおよびすべてのセクションで `additionalProperties: false` を指定しているため、綴りを誤ったキーは黙って無視されるのではなく拒否されます。セクションは省略可能で、存在しないセクションはすべて既定値になります。空のファイルやコメントだけのファイルも、すべて既定値として読み込まれます。真偽値のキーは `true`／`false`、`yes`／`no`、`on`／`off` を、それぞれ小文字、先頭大文字、全大文字のいずれでも受け付けます。ここでの `1` と `0` は整数なので型の検査で落ちますが、実行時の `SET` コマンドは真偽値の変数に対してこれらを受け付けます。YAML としては正しくても読み込み先の型に収まらない値は、そのキーを名指しして報告されます。たとえば `Invalid value for events.context_buffer_size: '...' is out of range for this setting` のようになります。

スキーマの違反は、キーのドット区切りのパスを付けて、同じキーと値に対する `SET` と同じ形で報告され、先頭に `Configuration validation failed: ` が付きます。

| 違反 | 文言 |
|---|---|
| 範囲外の数値 | `Configuration validation failed: Invalid memory.limit_mb: 99999999 (must be 0 to 16777216)`。最大値のないキーは `(must be <lo> or greater)` |
| 許される語以外の文字列 | `Configuration validation failed: Invalid logging.level value: loud (must be trace, debug, info, warn or error)` |
| 型の誤りや未知のキーなど、それ以外のスキーマ違反 | 検証器自身の文言の後ろに ` (see CONFIG HELP <path> for the allowed values)` |

整数値の境界は小数部なしで表示されます（`0.0 to 1.0` ではなく `0 to 1`）。読み込めないファイルに対する `CONFIG VERIFY` も、同じ文言を `ERROR CORRUPT` に続けて返します。

## `events`

イベントの取り込みと共起グラフの設定です。[events-and-co-occurrence.md](./events-and-co-occurrence.md) を参照してください。

<!-- BEGIN GENERATED: options events -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `context_buffer_size` | int | 50 | コンテキストごとに保持するアイテムの状態の最大数。満杯のコンテキストに新しいアイテムが来ると、スコア 0 の状態のうち最後に変更されてから最も時間が経ったもの、なければ最後に変更されてから最も時間が経った状態が捨てられる (10-10000) |
| `max_contexts` | int | 0 | 保持するコンテキストの最大数。上限に達すると最後に書かれてから最も時間が経ったコンテキストから追い出される（0 = 無制限） (0-100000000) |
| `retract_on_evict` | bool | false | context_buffer_size または max_contexts によって捨てられる状態の、共起と人気への寄与を取り消す |
| `max_neighbors_per_item` | int | 0 | アイテムごとに保持する共起の相手の最大数（0 = 無制限） (0-1000000) |
| `min_support` | float | 0.0 | 絶対スコアがこの閾値未満の共起のペアを削除する（0 = 無効） (>= 0.0) |
| `decay_interval_sec` | int | 3600 | 減衰間隔（秒、0 = 無効） (0-86400) |
| `decay_factor` | float | 0.99 | 減衰係数 (0.0-1.0) |
| `dedup_window_sec` | int | 60 | 重複除去ウィンドウ（秒、0 = 無効） (0-86400) |
| `dedup_cache_size` | int | 10000 | 重複除去キャッシュのサイズ（LRU）。重複除去ウィンドウの中で繰り返された ADD を捨てる。0 = 無効 (0-1000000) |
| `temporal_cooccurrence` | bool | false | 共起更新に時間減衰を適用する |
| `temporal_half_life_sec` | float | 86400.0 | 時間減衰の半減期（秒。経過秒数がこの値になるごとにスコアが半分になる） (> 0.0) |
| `seed_recency_floor` | float | 1e-06 | REC のシードの新しさの係数の下限。古い状態でもスコアのこの割合は保たれる (1e-06-1) |
| `negative_signals` | bool | false | DEL イベントによる負のシグナル（ランキング低下）を有効にする |
| `negative_weight` | float | 0.5 | 負のシグナルに適用する減少の重み (0.0-1.0) |
<!-- END GENERATED: options events -->

上の範囲に加えて意味の面で検査される規則があります。`context_buffer_size` は 0 より大きく、`min_support` は負でなく、`decay_factor` は 0.0〜1.0 に収まり、`temporal_half_life_sec` は 0 より大きく、`negative_weight` は 0.0〜1.0 に収まる必要があります。

`temporal_half_life_sec` が共起の組を重み付けるのは `temporal_cooccurrence` が true のときだけですが、`REC` はその設定に関係なくシードの重み付けにこの値を使います。`negative_weight` は `negative_signals` が true でなければ効きません。グラフの成長を抑える境界は `max_contexts`、`max_neighbors_per_item`、`min_support` の 3 つです。既定値のままではグラフは無制限で、データに比例して増えます。

`context_buffer_size` はイベント数ではなく相異なるアイテムの数を数えます。コンテキストはアイテムごとに 1 つの状態を持ち、満杯のコンテキストに新しいアイテムが届くと、スコア 0 の状態のうち最も古いものを捨て、スコア 0 の状態がなければ最も長く変更されていない状態を捨てます。スコア 0 の状態を持たない満杯のコンテキストに、新しいアイテムのスコア 0 の状態が届くと、その状態自身が捨てられる対象になるので、そのイベントは何も変えず、`total_events` に数えられません。コンテキストあたりのメモリは、実際に持っている状態の数に従います。`max_contexts` は、最後に書かれてから最も時間が経ったコンテキストを追い出します。読み取りで更新されることはありません。0 以外の `max_contexts` に達しているあいだ、まだ無いコンテキストへの `DEL`・`SET 0`・`ADD 0` は何も変えず、`total_events` に数えられません。WAL に書かれず、状態も作らないので、そのアイテムは `CTXGET` にも `exclude_seen` にも現れません。再生でも同じように判定します。`dedup_cache_size` が決めるのは `ADD` の時間窓のキャッシュだけです。`SET` と `DEL` の再送は、状態そのものから判別できるからです。`decay_interval_sec` と `decay_factor` は [events-and-co-occurrence.md](./events-and-co-occurrence.md#減衰) の減衰スケジュールを決め、スケジュールは再起動をまたいで続きます。

`retract_on_evict` は、`context_buffer_size` や `max_contexts` で捨てられた状態が、共起と人気への寄与を道連れにするかどうかを決めます。`false` では寄与が残り、減衰で薄れます。`decay_interval_sec` が 0 なら残り続けます。`true` では、状態が捨てられた時点で寄与が引かれます。そのため、状態が押し出されるたびに、捨てられた状態のペアの更新が 1 回増えます。追い出されたコンテキストでは、その状態数の 2 乗で増える数の更新が必要です。2 つの挙動とその近似は [events-and-co-occurrence.md](./events-and-co-occurrence.md#捨てられた状態が残すもの) に記載しています。このキーは起動時に読まれます。捨てられた状態は WAL に書かれず、再生は再起動時の設定で導き直すので、変更後は、最新のスナップショットより後の WAL のレコードから新しい設定が効きます。変更する前にスナップショットを取ってください。`false` のあいだに捨てられた状態の寄与は、`true` にしても引かれません。

書き込んだときより小さい `context_buffer_size` や `max_contexts` でスナップショットを読み込むと、新しい状態とコンテキストが残ります。`retract_on_evict: true` なら、読み込みで残りの寄与も引かれます。この取り消しには、捨てるコンテキストの数に応じた時間がかかります。その起動だけ引かずに捨てたいときは、`retract_on_evict: false` にします。

`seed_recency_floor` は、`REC` のシードの新しさの係数に下限を設けます。数半減期より古い状態は、ゼロに向かって薄れる代わりに `score × seed_recency_floor` の重みを保ちます。範囲は `1e-6` から 1 で、既定の `1e-6` は、重みを半減期だけで決めます。`1` にすると、シードの重みから新しさが完全に外れます。既定より大きくすると、古い状態は、どれだけ古くても新しい状態に対する一定の割合で数えられます。`0.25`、`temporal_half_life_sec: 86400` なら、最新の状態より 2 日以上古い状態の重みはスコアの 4 分の 1 になります。最初の実際の行動よりずっと前の時刻を付けた一括取り込みも、その行動に対して安定した重みを保ちます。下限は利用者自身の古い行動にも同じように効きます。`0.25` で、古い行動 99 件と新しい行動 1 件がすべてスコア 100 なら、新しい行動の重みは約 3.9% です。例は [protocol.md](./protocol.md#rec) で順を追って示しています。

`temporal_half_life_sec` や `temporal_cooccurrence` を変えて再起動すると、再起動前に読み込まれた状態について、取り消しが計算する重みが変わります。`temporal_cooccurrence: true` では、`DEL`、`CTXDEL`、`retract_on_evict` による追い出しの取り消しが近似になります。0 で止まり、負にはなりませんが、足した量と一致しないことがあります。イベントを流し直すと、厳密さが戻ります。

## `vectors`

<!-- BEGIN GENERATED: options vectors -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `index_presize_dimension` | int | 768 | 近似インデックス（ANN）を事前に確保する次元数。ストアが受け付ける次元は最初に保存されたベクトルで決まる (1-4096) |
| `distance_metric` | string | "cosine" | 類似検索に用いる距離尺度 (`cosine` `dot` `l2`) |
<!-- END GENERATED: options vectors -->

`index_presize_dimension` は 0 より大きい必要があります。この値は ANN インデックスの事前サイズを決めるだけです。ストアが受け付ける次元は最初に保存されたベクトルが確定させ、以降に長さの異なるベクトルを渡した `VECSET` は次元不一致で拒否されます。データが存在する状態でこの値を変えても、ストアが受け付ける次元は変わりません。スナップショットはベクトルを保存時の長さのまま復元し、その長さがストアの次元であり続けます。[vector-search.md](./vector-search.md) を参照してください。

## `similarity`

検索の挙動、統合の配分、ANN インデックスの設定です。[vector-search.md](./vector-search.md) と [fusion.md](./fusion.md) を参照してください。

<!-- BEGIN GENERATED: options similarity -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `default_top_k` | int | 100 | 本文が top_k を省いたときに HTTP の検索ルートが返す結果件数。TCP のコマンドでは top_k が必須 (1-10000) |
| `max_top_k` | int | 1000 | 類似検索で許可する結果件数の上限 (1-10000) |
| `fusion_vector_weight` | float | 0.6 | fusion モードにおけるベクトル類似度成分の重み (0.0-1.0) |
| `fusion_event_weight` | float | 0.4 | fusion モードにおける共起成分の重み (0.0-1.0) |
| `sample_size` | int | 0 | 近似検索のランダムサンプリング件数。サンプリングは生存しているベクトルがこの値の 2 倍を超え、かつクエリに filter が無い場合にのみ有効になる（0 = サンプリングしない）。上限は、その比較に使う 32 ビットカウンタ内に 2 倍した値が収まる最大値 (0-2147483647) |
| `ivf_nlist` | int | 256 | IVF インデックスのボロノイセル（クラスタ）数（0 = 自動で sqrt(n)） (0-65536) |
| `ivf_nprobe` | int | 8 | クエリ時に探索するクラスタ数 (1-65536) |
| `ivf_train_threshold` | int | 10000 | IVF インデックスを自動学習するまでに必要な最小ベクトル数。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-4294967295) |
| `ivf_seal_threshold` | int | 100000 | 書き込みバッファをこのベクトル数に達した時点で確定する。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-4294967295) |
| `adaptive_fusion` | bool | false | アイテムの成熟度に基づく適応的な fusion 重み計算を有効にする |
| `adaptive_min_vector_weight` | float | 0.2 | 共起が多い成熟したアイテムに対するベクトル重みの下限 (0.0-1.0) |
| `adaptive_max_vector_weight` | float | 0.9 | 共起が少ない新しいアイテムに対するベクトル重みの上限 (0.0-1.0) |
| `adaptive_maturity_threshold` | int | 50 | アイテムを成熟とみなす共起の相手の数。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-4294967295) |
| `index_type` | string | "flat" | 近似インデックスの種類: hnsw、ivf、flat（全探索） (`hnsw` `ivf` `flat`) |
| `hnsw_m` | int | 16 | HNSW のノードあたり接続数。上限は、最下層で 2 倍になるリンク数を保持する 32 ビットカウンタに収まる最大値 (2-2147483647) |
| `hnsw_ef_construction` | int | 200 | HNSW の構築時探索幅。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-4294967295) |
| `hnsw_ef_search` | int | 50 | HNSW のクエリ時探索幅。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-4294967295) |
| `hnsw_max_elements` | int | 0 | HNSW の事前確保容量（0 = 動的に拡張）。値は起動時に確保され、上限は単純な容量の上限 (0-10000000) |
<!-- END GENERATED: options similarity -->

キーどうしの規則は次のとおりです。

- `default_top_k` は 0 より大きく、`max_top_k` は `default_top_k` 以上である必要があります。
- `adaptive_min_vector_weight` は `adaptive_max_vector_weight` 以下、`adaptive_maturity_threshold` は 0 より大きい必要があります。この 3 つは `adaptive_fusion` が true のとき、またはリクエストが `adaptive=on` を渡したときにだけ効きます。
- IVF 系のキーはインデックスが IVF のとき、つまり `index_type: ivf` のときにだけ検証されます。`ivf_nprobe` と `ivf_train_threshold` は 0 より大きく、`ivf_nlist` が `0` でない限り `ivf_nprobe` は `ivf_nlist` 以下である必要があります。
- HNSW 系のキーは `index_type: hnsw` のときにだけ検証されます。`hnsw_m` は 2 以上、2 つの `ef` はどちらも 0 より大きい必要があります。
- `fusion_vector_weight` と `fusion_event_weight` は独立した 2 つの数値であり、ひとつの配分を分け合う関係ではありません。合計が 1 になる必要はありません。両方を 0 にすることはできません。統合検索に順位付けの根拠がなくなるため、検証で拒否されます。

`sample_size` の既定値は 0 なので、flat の走査はコーパスの大きさによらず厳密で、サンプリングは任意に有効にするものです。正の値を設定したときにサンプリングを始めるのはフィルタのない走査だけで、しかも生存しているベクトル（削除済みの行は数えません）がその値の 2 倍を超えた場合に限ります。flat の経路では `filter=` 付きのクエリは全行を走査します。準備のできた ANN インデックスがあれば、インデックスから答えます。[vector-search.md](./vector-search.md) を参照してください。

`hnsw_max_elements` は起動時に確保されます。上限の 10,000,000 は単純な容量の上限です。インデックスはスナップショットから読むのではなく、読み込み時にベクトルストアから再構築されるため、ローダーによる制約はありません。

## `snapshot`

[persistence.md](./persistence.md) を参照してください。

<!-- BEGIN GENERATED: options snapshot -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `dir` | string | "/var/lib/nvecd/snapshots" | スナップショットディレクトリのパス |
| `default_filename` | string | "nvecd.nvec" | 引数なしの DUMP SAVE がスナップショットディレクトリ内に書き込むファイル名。クライアント指定のパスと同様に検証されるため、空白や制御文字を含む名前、`..` の要素を持つ名前、スナップショットディレクトリそのものかその外を指す名前は拒否される（空 = タイムスタンプ付きの名前にフォールバック）。起動時の復旧が探す拡張子である .nvec か .dmp で終わる必要があり、それ以外の名前は設定の読み込み時に拒否される |
| `interval_sec` | int | 0 | スナップショット間隔（秒、0 = 無効） (0-86400) |
| `retain` | int | 3 | 保持する自動スナップショット数。刈り込むのは auto_*.nvec という名前のファイルだけ（0 = すべてのファイルを残す） (0-100) |
| `mode` | string | "fork" | スナップショットの一貫性モード: fork（コピーオンライト。書き込みが止まるのはシーケンスの取得と fork() の間だけ）または lock（グローバル書き込みロック、ブロッキング） (`fork` `lock`) |
<!-- END GENERATED: options snapshot -->

`interval_sec` と `retain` は負であってはならず、`mode` は 2 つの値のいずれかである必要があります。

起動時にサーバーは `dir` が存在しなければ親ディレクトリごと作成し、作成した各ディレクトリのモードは `0700` です。すでに存在するディレクトリのモードは変更しません。そのうえで書き込めることを確かめます。どちらかに失敗すると起動を中止し、`Error: snapshot.dir <path>: <reason>` を出力して終了ステータス 1 で終了します。たとえば `Error: snapshot.dir /var/lib/nvecd/snapshots: Permission denied` です。

`default_filename` はクライアントが渡したパスとまったく同じように検証されるため、空白や制御文字を含む名前、`..` の要素を持つ名前、`dir` そのものかその外を指す名前は拒否され、絶対パスは `dir` 内のファイルを指すときだけ受け付けられます。値が空の場合はタイムスタンプ付きの名前にフォールバックします。`retain` は名前で選びます。数えて刈り込むのは `dir` 内の `auto_*.nvec` という名前、つまりスケジューラが書く名前のファイルだけなので、明示的な `DUMP SAVE` が作ったファイルは、そうした名前を付けない限り削除されません。

`mode: fork` はコピーオンライトのイメージ上でフォークした子プロセスが書き込みます。書き込み側が止まるのは WAL のシーケンスを取得してプロセスをフォークする間だけですが、メモリ使用量が一時的に跳ね上がります。`mode: lock` はその間書き込みをブロックし、完成したファイルを同期的に報告します。モードは `DUMP SAVE` の応答も変えます。`fork` では `OK DUMP_SAVE_STARTED`、`lock` では `OK DUMP_SAVED` です。

## `performance`

<!-- BEGIN GENERATED: options performance -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `thread_pool_size` | int | 8 | ワーカースレッド数（0 = 検出したハードウェアスレッドごとに 1 本）。HTTP はこの本数から始まり、処理中のリクエストに応じて、max_connections のほうが大きければその本数まで増やす (0-128) |
| `max_connections` | int | 1000 | 最大同時接続数。TCP・Unix ソケット・HTTP を合わせて数える。HTTP は待機中の keep-alive 接続も数える (1-100000) |
| `max_connections_per_ip` | int | 100 | IP アドレスごとの最大接続数。TCP と HTTP を合わせて数え、待機中の HTTP keep-alive 接続も数える（0 = 無制限） (0-100000) |
| `connection_timeout_sec` | int | 300 | アイドル接続のタイムアウト、および最初の完全なリクエストを受け取るまでの期限（秒）。待機中の HTTP keep-alive 接続もこの秒数で閉じる (1-3600) |
| `recv_buffer_bytes` | int | 4096 | TCP 受信バッファサイズ（バイト） (1024-1048576) |
| `send_buffer_bytes` | int | 65536 | TCP 送信バッファサイズ（バイト） (1024-16777216) |
| `max_query_bytes` | int | 1048576 | リクエスト 1 件あたりの最大バイト数 (1024-16777216) |
| `shutdown_timeout_ms` | int | 5000 | グレースフルシャットダウンのタイムアウト（ミリ秒） (100-60000) |
| `reactor_max_total_buffered_bytes` | int | 268435456 | TCP リアクタがバッファするバイト数のプロセス全体での上限 (1048576-1073741824) |
<!-- END GENERATED: options performance -->

`thread_pool_size` は負であってはならず、`max_connections` と `connection_timeout_sec` は 0 より大きい必要があります。

これらのキーは TCP 専用ではありません。HTTP サーバーも自身の上限をここから取ります。`thread_pool_size` は HTTP のワーカースレッドの最初の本数です（TCP と同じ方法で解決されるため、`0` はどちらでも検出したハードウェアスレッドごとに 1 本を意味します）。処理中のリクエストに応じてスレッドを増やし、`max_connections` と `thread_pool_size` の大きいほうの本数まで増えます。`max_connections` は TCP・Unix ソケット・HTTP の接続を合わせて数え、`max_connections_per_ip` は同じアドレスの TCP と HTTP の接続を合わせて数えます。HTTP の接続は受け付けた時点から閉じるまで数えられるので、待機中の keep-alive 接続はワーカースレッドを使わなくても枠を使い続けます。`/health/*` と `/metrics` も同じ枠を使うので、TCP のクライアントが枠を使い切るとプローブも `503` を返します。`max_connections` は監視の接続の分も見込んで決めます。待機中の HTTP keep-alive 接続は `connection_timeout_sec` が過ぎると閉じられます。この値は TCP のアイドルタイムアウトと、TCP の接続が最初の完全なリクエストを送るまでの期限でもあるので、待機中の HTTP 接続を早く閉じるために下げると、その 2 つも短くなります。`max_query_bytes` は両方の面でリクエストボディの上限で、超えるボディは拒否されます。HTTP は、リクエストターゲットが 8192 バイトを超えるリクエストも `TOOLARGE` で拒否します。

## `api`

### `api.tcp`

<!-- BEGIN GENERATED: options api.tcp -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | true | TCP の受け口を有効にする（TCP・HTTP・Unix ソケットのうち少なくとも 1 つを有効にする） |
| `bind` | string | "127.0.0.1" | TCP の IPv4 バインドアドレス（"0.0.0.0" は全インターフェースで待ち受ける） |
| `port` | int | 11017 | TCP ポート (1-65535) |
<!-- END GENERATED: options api.tcp -->

`enabled: false` にすると、サーバーは TCP リスナーを開きません。その場合は `api.http` か `api.unix_socket` で応答します。3 つをすべて無効にした設定は `api: at least one of tcp, http or unix_socket must be enabled` で拒否されます。HTTP だけで動かす設定は次のとおりです。

```yaml
api:
  tcp:
    enabled: false
  http:
    enabled: true
    port: 8080
```

Unix ソケットだけで動かすサーバーは、`api.unix_socket.path` を設定し、`api.tcp.enabled` と `api.http.enabled` を false のままにします。`nvecd-cli -s <path>` は、`nc -U` と同じくソケット経由で接続します。

### `api.http`

<!-- BEGIN GENERATED: options api.http -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | false | HTTP サーバーを有効にする |
| `bind` | string | "127.0.0.1" | HTTP の IPv4 バインドアドレス（"0.0.0.0" は全インターフェースで待ち受ける） |
| `port` | int | 8080 | HTTP ポート (1-65535) |
| `cors_enabled` | bool | false | CORS ヘッダを有効にする |
| `cors_allow_origin` | string | "" | CORS 有効時の Access-Control-Allow-Origin ヘッダの値 |
| `timeout_sec` | int | 5 | HTTP の読み書きタイムアウト（秒） (1-300) |
<!-- END GENERATED: options api.http -->

`port` の範囲検査は `enabled` が true のときにだけ行われ、`timeout_sec` はどちらでも検査されます。`cors_allow_origin` が空の場合はヘッダを `null` として送るのではなく省くため、`cors_enabled` だけではどのオリジンも許可されません。HTTP のバインドに失敗した場合はログに記録され、サーバーは TCP の受け口と Unix ソケットのうち起動できたもので動作を続けます。3 つのどれも起動できなかったときだけ起動に失敗します。[http-api.md](./http-api.md) を参照してください。

### `api.unix_socket`

<!-- BEGIN GENERATED: options api.unix_socket -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `path` | string | "" | Unix ソケットのパス（空文字列 = 無効） |
<!-- END GENERATED: options api.unix_socket -->

Unix ソケットは TCP ポートと同じプロトコルを提供しますが、`network.allow_cidrs`、`performance.max_connections_per_ip`、レート制限を迂回します。ソケットファイルのファイルシステム権限がそのアクセス制御です。Unix ソケットのバインドに失敗した場合は `listener_start_failed` としてログに記録され、サーバーは TCP の受け口と HTTP のうち起動できたもので動作を続けます。3 つのどれも起動できなかったときだけ起動に失敗します。

### `api.rate_limiting`

<!-- BEGIN GENERATED: options api.rate_limiting -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | false | レート制限を有効にする |
| `capacity` | int | 100 | クライアントごとの最大トークン数（バースト幅） (1-10000) |
| `refill_rate` | int | 10 | クライアントごとに毎秒補充されるトークン数 (1-1000) |
| `max_clients` | int | 10000 | 追跡するクライアントの最大数（メモリ管理用） (10-100000) |
<!-- END GENERATED: options api.rate_limiting -->

3 つの数値キーが正であるかどうかは `enabled` が true のときにだけ検査されます。レート制限はクライアントアドレスを鍵にします。アドレスを読めない接続は、同じくアドレスを読めないほかの接続すべてと 1 つのレート制限のバケットを共有します。Unix ソケットの接続はレート制限の対象外です。上限を超えた HTTP リクエストには `429` を、TCP リクエストには接続を開いたまま `ERROR RATELIMIT Rate limit exceeded` を返します。

## `network`

<!-- BEGIN GENERATED: options network -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `allow_cidrs` | list | ["127.0.0.1/32"] | 接続を許可する CIDR のリスト（空 = すべて拒否） |
| `monitoring_allow_cidrs` | list | [] | HTTP のヘルスプローブと /metrics だけに接続を許可する CIDR のリスト（空 = なし） |
<!-- END GENERATED: options network -->

このリストの既定値は `["127.0.0.1/32"]` で、設定ファイルの有無によりません。そのため、リストにほかの範囲を載せるまで、サーバーはローカルのクライアントだけを受け付けます。検査はフェイルクローズで、明示的な空のリスト（`allow_cidrs: []`）はすべてのアドレスを拒否しますが、サーバーは起動します。すべてのエントリは CIDR として解析できなければならず、解析できないエントリは読み飛ばされるのではなく、読み込みそのものを失敗させます。この検査は TCP リスナー、受け付けた時点の各 HTTP 接続、各 HTTP ルート、レプリケーションのリスナーに適用され、Unix ソケットには適用されません。

IPv6 には対応していません。`::1/128` のような IPv6 のエントリは、解析できないほかのエントリと同じく読み込みを失敗させます。`api.tcp.bind`、`api.http.bind`、`replication.listen.bind` は IPv4 アドレスを取り、全インターフェースは `0.0.0.0` で指定します。空の値は `<key> must not be empty` で、`localhost` のようなホスト名を含むそれ以外の値は `<key> must be an IPv4 address: <value>` で、設定の読み込みが失敗します。

リストが空で、TCP、HTTP、レプリケーションのいずれかのリスナーが有効なとき、サーバーは起動時に警告 `network_acl_empty` を 1 回ログに出力し、拒否をログに出す行には理由 `allow_cidrs_empty` を付けます（拒否をどの頻度でログに出すかは [performance.md](./performance.md#info) を参照してください）。

コンテナ内のサーバーや別ホストのクライアントは、ループバックの既定値の外にいます。ポートを公開しただけでは許可されません。外部から到達できるようにするには、`allow_cidrs` にクライアントの範囲を設定し、`api.tcp.bind`、`api.http.bind`、`replication.listen.bind` にはコンテナのネットワークが公開するアドレスを設定します。

`monitoring_allow_cidrs` が許可するのは 6 つの HTTP ルートだけです。`GET /health`、`/health/live`、`/health/ready`、`/health/detail`、`/health/primary`、`/metrics` です。このリストに入っていて `allow_cidrs` に入っていないアドレスには、それ以外のすべてのルートで `403` を返します。どちらのリストにも入っていないアドレスには、接続の時点でリクエストを読む前に `403` を返して切断します。リストは既定で空で、検査は fail-closed です。TCP ポートと Unix ソケットは、このリストを参照しません。エントリの検証は `allow_cidrs` と同じで、起動時の警告 `network_acl_empty` が見るのは `allow_cidrs` だけです。

ループバックの既定値を保ったまま範囲を足すには、ループバックアドレスも並べます。

```yaml
network:
  allow_cidrs:
    - "127.0.0.1/32"
```

ほかのホストにもサービスする配備では、そのホストの範囲を並べます。

```yaml
network:
  allow_cidrs:
    - "127.0.0.1/32"
    - "10.0.0.0/8"
```

## `logging`

<!-- BEGIN GENERATED: options logging -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `level` | string | "info" | ログレベル (`trace` `debug` `info` `warn` `error`) |
| `json` | bool | true | JSON 形式で出力する |
| `file` | string | "" | ログファイルのパス（空文字列 = 標準出力、パス指定 = ファイル出力） |
<!-- END GENERATED: options logging -->

`level` と `json` はどちらも実行時に変更できます。`file` はできません。ハンドルの開き直しは再起動相当の変更だからです。ファイルは追記モードで開くため、再起動しても前回のログは残ります。開けない `file` は起動エラーとして標準出力に報告され、サーバーは終了ステータス 1 で終了します。

`json: true` のとき、1 行は 1 つの JSON オブジェクトです。鍵は `time`（ミリ秒とオフセット付きの RFC 3339 のローカル時刻。例: `2026-12-10T12:34:56.789+09:00`）、`level`（`level` に書ける 5 つの語のどれか）、`event`、あれば `message` の順に並び、そのあとに行ごとの欄が続きます。`json: false` のときは、同じ時刻とレベルの語を使った `[<time>] [<level>] ` で始まり、残りの値を `key=value` の形で並べます。警告の行は `[<time>] [warn] event=...` です。`config_load_failed` のように設定を読む前に書かれる行は、常に JSON です。

### Log events

各行は、起きたことを `event` 欄で示します。`server_warning` と `server_error` の行は、詳細を `type` 欄で、または失敗した手順を `operation` 欄で示します。この表には、各ガイドが触れる語を載せています。Level はその行自身のレベルで、`logging.level` がその値か、それより詳しい値のときに書かれます。

| Word | Level | Event | Meaning |
|---|---|---|---|
| `config_loaded` | info | — | `path` の設定ファイルを読み、検証を通した。`path` がなければ、サーバーは既定値で動いています |
| `config_load_failed` | error | — | 設定ファイルを読めなかった、検証を通らなかった、適用できなかった、そのディレクトリを解決できなかった、または設定ファイルなしで起動して既定値と環境変数の秘密の値が検証を通らなかった。サーバーは終了ステータス 1 で終了します |
| `config_secret_from_env` | info | — | 起動時に環境変数が秘密の値を与えた。行は設定の鍵と変数の名前を示し、値は書きません |
| `server_starting` | info | — | 設定を適用し、サーバーの起動を始めた。`version` と `simd` がビルドと使っている距離計算の実装を示します |
| `network_acl_empty` | warn | — | TCP、HTTP、レプリケーションのいずれかのリスナーが有効なのに `network.allow_cidrs` が空。起動時に 1 回だけ書きます |
| `wal_without_snapshots` | warn | — | `wal.enabled` が true なのに `snapshot.interval_sec` が 0。起動時に 1 回だけ書きます |
| `recovery_snapshot_loaded` | info | — | 起動時の復旧が `filepath` のスナップショットを読み込んだ |
| `recovery_skipped` | warn | — | 起動時の復旧が、`reason` の理由で手元のデータを読み込まなかった |
| `config_validated` | info | — | `path` の設定ファイルが検証を通った。読み込んだときと、`CONFIG VERIFY` のたびに書きます |
| `listener_started` | info | — | リスナーが 1 つ開いた。`listener` は `tcp`、`unix_socket`、`http`、`replication` のどれかです |
| `listener_start_failed` | error | — | 設定したリスナーを開けなかった。TCP とレプリケーションでは起動が止まり、Unix ソケットと HTTP では別のリスナーが開いていれば起動を続けます |
| `server_started` | info | — | 開いたすべてのリスナーで要求を受け付けている |
| `component_disabled` | info | — | `component` の裏方の部品が、`reason` の理由で動かない |
| `decay_clock_untrusted` | error | — | 時計が保存された減衰の時刻より前か、366 日より後を指している。減衰は行わず、次の周期でやり直します |
| `snapshot_limits_enforced` | info | — | スナップショットの読み込みで、コンテキストと状態を今の上限まで切り詰めた |
| `snapshot_refused` | warn | — | 別のスナップショットのセッションかバックグラウンドの保存が動いていたため、保存、読み込み、保持数による古いスナップショットの削除のいずれかを断った |
| `wal_append_failed` | warn | — | WAL への追記に失敗した。再起動まで書き込みを断ります |
| `replication_config_mismatch` | warn | — | 接続している複製の相手と、イベントの設定が違う |
| `replication_link_refused` | warn | — | このレプリカのハンドシェイクを一次側が断った。`refuse_code` が拒否の理由を示し、リンクの状態もその理由を示し、間隔をおいて再接続します |
| `replication_link_state_changed` | info | — | このレプリカのリンクが `replication_link_state` の示す状態に移った。`connecting` のときと、最後に書いた状態と同じときは書かないので、止まった一次側への再接続を繰り返すリンクが書くのは `disconnected` の 1 行です |
| `replication_link_failed` | error | — | このレプリカがリンクを止め、永続化の失敗を記録した。一次側が順に適用できないレコードを送った（`reason`）か、適用に失敗した（`error`）ときです。再起動まで書き込みと役割の変更を断ります |
| `replication_session_closed` | warn | — | 一次側がレプリカのセッションを終えた。`reason` が決まった原因を、`error` が下から上がってきた失敗を示し、`session` と `client_ip` がセッションを示します |
| `server_warning` | warn | — | 詳細を `type`、または失敗した手順の `operation` と `error` に持つ警告。Event が `server_warning` の下の行は、その `type` の一部です |
| `server_error` | error | — | 詳細を `type`、または失敗した手順の `operation` と `error` に持つエラー |
| `connection_limit_reached` | warn | `server_warning` | リスナーの接続の枠が埋まっていたため、接続を受け付け時に断った。枠は TCP、Unix ソケット、HTTP では `performance.max_connections`、レプリケーションのリスナーでは 16 です |
| `connection_rejected_acl` | warn | `server_warning` | `network.allow_cidrs` がアドレスを許さないため、TCP、HTTP、レプリケーションの接続を受け付け時に断った（HTTP では `network.allow_cidrs` も `network.monitoring_allow_cidrs` も許さないとき） |
| `per_ip_limit_reached` | warn | `server_warning` | `performance.max_connections_per_ip` に達したため、接続を受け付け時に断った |
| `request_rejected_acl` | warn | `server_warning` | ルートの許可リストがアドレスを許さないため、HTTP の要求を断った。`requests_refused_acl` に数え、コマンドのルートでは `failed_commands` にも数えます |
| `request_rate_limited` | warn | `server_warning` | TCP か HTTP の要求で、レート制限のバケットが空だった。`requests_refused_rate_limit` に数え、コマンドのルートでは `failed_commands` にも数えます |
| `request_buffer_limit_reached` | warn | `server_warning` | 要求が `performance.max_query_bytes` より長かった（TCP と Unix ソケットでは、読んでいない要求の滞留がその 2 倍を超えたときも）か、HTTP の要求で本文が `performance.max_query_bytes` を超えたか、リクエストターゲットが 8192 バイトを超えた。要求を断って `requests_refused_buffer_limit` に数え、コマンドを名指す要求（TCP と Unix ソケットのすべての行と、HTTP のコマンドのルート）は `failed_commands` にも数えます。TCP と Unix ソケットでは応答を送ってから接続を閉じます |
| `response_buffer_limit_reached` | warn | `server_warning` | TCP か Unix ソケットの接続で、応答が接続ごとの 16 MiB のレスポンスバッファか `performance.reactor_max_total_buffered_bytes` に収まらなかった。接続を閉じ、`connections_closed_response_buffer_limit` に数えます |
| `request_rejected_busy` | warn | `server_warning` | ワーカープールが受け付けなかったため、TCP か Unix ソケットの要求を `SERVER_BUSY` で断った。`requests_refused_busy` と `failed_commands` に数え、接続は先の応答を送り終えてから閉じます |
| `request_rejected_auth` | warn | `server_warning` | `security.requirepass` が設定されていて、要求にパスワードが無いか違っていたため、TCP、Unix ソケットか HTTP の要求を断った。`code` は `NOAUTH` か `WRONGPASS` で、要求は `requests_refused_auth` と `failed_commands` に数えます |
| `replication_handshake_refused` | warn | `server_warning` | レプリケーションのリスナーがレプリカのハンドシェイクを断った。`refuse_code` が拒否の理由を示し（例: `auth`）、`replication_handshakes_refused` に数えます |

`server_warning` の拒否の行はどれも `client_ip` と `suppressed_since_last_log` を持ち、`request_rejected_auth` はさらにエラーの分類を `code` に、`replication_handshake_refused` はレプリケーションの拒否の理由を `refuse_code` に持ちます。レプリカ側の `replication_link_refused` の行は `refuse_code` と `detail` を持ち、アドレスは持ちません。`network.allow_cidrs` が空のとき、`connection_rejected_acl` と `request_rejected_acl` の行はさらに `reason` 欄に `allow_cidrs_empty` を持ちます。拒否の行をどれだけの頻度で書くかは [performance.md](./performance.md#info) で説明しています。

### Log reasons

`reason` は決まった語を持ちます。この表には、すべての語と、それを書くイベントを載せています。

| Word | Event | Meaning |
|---|---|---|
| `allow_cidrs_empty` | `server_warning` | `connection_rejected_acl` か `request_rejected_acl` の拒否が、どのアドレスも断る空の許可リストによるものだった |
| `background_save_in_progress` | `snapshot_refused` | バックグラウンドの保存が動いていた。子プロセスがあるあいだは `child_pid` がそれを示します |
| `checkpoint_not_durable` | `replication_session_closed` | `replication.timeout_ms` のうちに、WAL がスナップショットのチェックポイントまで永続化されなかった |
| `config_not_available` | `server_warning` | `CONFIG SHOW` に示す設定が無かった（`operation` は `config_show`） |
| `cooccurrence_index_not_available` | `component_disabled` | 減衰のスケジューラーに、減衰させる共起インデックスが無い（`component` は `decay_scheduler`） |
| `decay_interval_sec_zero` | `component_disabled` | `events.decay_interval_sec` が 0 なので、定期的な減衰を行わない（`component` は `decay_scheduler`） |
| `first_frame_not_hello` | `replication_session_closed` | レプリカの最初のフレームが hello ではなかった。`frame_type` がそのフレームを示します |
| `frame_type_unexpected` | `replication_session_closed` | レプリカが、セッションの受け付けないフレームを送った。`frame_type` がそのフレームを示します |
| `full_sync_interrupted` | `recovery_skipped` | このレプリカの前回のフル同期が終わっていない。途中のデータを捨て、最初から同期し直します |
| `hello_not_received` | `replication_session_closed` | レプリカが `replication.timeout_ms` のうちに hello を送らなかった |
| `interval_sec_zero` | `component_disabled` | `snapshot.interval_sec` が 0 なので、自動のスナップショットを取らない（`component` は `snapshot_scheduler`） |
| `load_in_progress` | `snapshot_refused` | スナップショットの読み込みが動いていた |
| `lock_mode_save_in_progress` | `snapshot_refused` | `lock` モードの保存が動いていた |
| `max_lag_exceeded` | `replication_session_closed` | レプリカの遅れが `replication.max_lag_mb` を超えた |
| `path_not_allowed` | `server_warning` | `CONFIG VERIFY` が設定ディレクトリの外のファイルを指した。設定ファイルなしで動いているときは `snapshot.dir` の外です（`operation` は `config_verify`） |
| `promotion_answer_unexpected` | `replication_session_closed` | 昇格の依頼を送っていないのに、レプリカが昇格の応答を送った。`frame_type` がそのフレームを示します |
| `receiver_thread_start_failed` | `replication_session_closed` | レプリカの確認応答を読むスレッドを起動できなかった。`error` が原因を示します |
| `records_sequence_mismatch` | `replication_link_failed` | `records` フレームの最初のレコードが、フレームの示すシーケンスを持っていない |
| `records_trailing_bytes` | `replication_link_failed` | `records` フレームの最後のレコードの後ろにバイトが残っている |
| `recovery_base_not_available` | `replication_session_closed` | 新しく取り直しても、続きの WAL が残っているスナップショットをフル同期のために見つけられなかった |
| `snapshot_read_failed` | `replication_session_closed` | 送っているスナップショットを読めなかった。`filepath` がファイルを、`error` が原因を示します |
| `snapshot_start_failed` | `replication_session_closed` | フル同期のためのバックグラウンドの保存を始められなかった。`error` が原因を示します |
| `wal_not_available` | `replication_session_closed` | このノードに、送り出す WAL が無い |

## `cache`

クエリキャッシュの設定です。[caching.md](./caching.md) を参照してください。

<!-- BEGIN GENERATED: options cache -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | true | キャッシュの有効/無効 |
| `max_memory_mb` | int | 32 | キャッシュの最大メモリ量（MB）。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-2147483647) |
| `min_query_cost_ms` | float | 10.0 | キャッシュ対象とする最小クエリコスト（ms） (>= 0.0) |
| `ttl_sec` | int | 3600 | キャッシュエントリの TTL（秒、0 = TTL なし）。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (0-2147483647) |
| `compression_enabled` | bool | true | LZ4 圧縮を有効にする |
| `eviction_batch_size` | int | 10 | 一度に退避するエントリ数。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (1-2147483647) |
<!-- END GENERATED: options cache -->

`enabled` が true のとき `max_memory_mb` は 0 より大きく、`ttl_sec` は負でなく、`min_query_cost_ms` は負でなく、`eviction_batch_size` は 0 より大きい必要があります。

`enabled`、`min_query_cost_ms`、`ttl_sec` は実行時に変更できます。残りの 3 つは確保量か保存形式を決めるため、起動時に固定されます。

`min_query_cost_ms` は、小さなコーパスでヒット率が低く見える理由でもあります。閾値より速く終わる検索はそもそも保存されないため、ヒットするものが存在しません。

## `security`

<!-- BEGIN GENERATED: options security -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `requirepass` | string | "" | write/admin コマンドに必要なパスワード（空 = 認証なし） |
<!-- END GENERATED: options security -->

`requirepass` を設定すると両方の面が同時に閉じます。TCP 接続は書き込みや管理のコマンドの前に `AUTH` を発行する必要があり、対象の HTTP ルートは `Authorization: Bearer <password>` またはパスワードが一致する `Basic` 資格情報を要求します。読み取りコマンドとヘルスチェックは両方の面で開放されたままです。この値は `CONFIG SHOW` と実行時変数 `security.requirepass` で `***` に伏せられます。長さは 4096 バイトまでで、CR、LF、NUL を含んではなりません。これは `nvecd-cli` がパスワードファイルに課す規則と同じで、どちらかに反する値は読み込みを失敗させます。

環境変数 `NVECD_SECURITY_REQUIREPASS` を設定すると、ファイルの値を上書きします。変数が未設定または空のときは、ファイルの値のままです。上書きした値は上記の長さと文字の規則を含め、ファイルの値とまったく同じ検証を受け、失敗すれば終了ステータス 1 で終了します。起動ログに記録されるのはキーと変数の名前（`config_secret_from_env`）だけで、値は出力されません。

平文の YAML ファイルに置いたパスワードを守るのはファイルの権限だけです。環境変数で渡せば、パスワードをファイルに書かずに済みます。

## `wal`

先行書き込みログ（WAL）の設定です。[persistence.md](./persistence.md) を参照してください。

<!-- BEGIN GENERATED: options wal -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | false | WAL によるクラッシュ復旧を有効にする |
| `dir` | string | "/var/lib/nvecd/wal" | WAL セグメントファイルを置くディレクトリ |
| `max_file_size_bytes` | int | 67108864 | WAL ファイル 1 本あたりの最大サイズ（バイト）。上限は設定リーダーが扱える最大の整数であり、チューニング上の制限ではない (1-9223372036854775807) |
| `sync_on_write` | bool | false | 追記ごとに fsync する（高い耐久性、低いスループット）。false のときは sync_interval_ms がバッチ間隔を決める |
| `sync_interval_ms` | int | 100 | sync_on_write が false のときのバッチ fsync 間隔（ミリ秒、0 = 追記ごとに fsync）。上限は読み込み先の型の範囲であり、チューニング上の制限ではない (0-4294967295) |
| `include_vectors` | bool | true | VECSET の WAL レコードにベクトル本体を永続化する（VECSET に付けたメタデータはどちらでも記録される）。無効化してよいのは、ベクトルの耐久性をスナップショットで満たせる場合だけ |
<!-- END GENERATED: options wal -->

`enabled` が true のとき `dir` は空であってはなりません。WAL が有効なとき、サーバーは起動時に `dir` を `snapshot.dir` と同じ方法で作成し（親ディレクトリを含め、モードは `0700`、書き込めるかも確認します）、作成できなければ `Error: wal.dir <path>: <reason>` を出力して起動を中止します。WAL が無効なときはディレクトリを作りません。`sync_on_write` が true の間は `sync_interval_ms` は効きません。ここが永続性と書き込みスループットの取引になります。`enabled` が true で `snapshot.interval_sec` が 0 のとき、サーバーは起動時に警告 `wal_without_snapshots` を 1 回ログに出力します。詳しくは [persistence.md](./persistence.md) を参照してください。

`include_vectors` は復旧に直接影響します。false にすると `VECSET` はレコードを書かず（一緒に送られたメタデータだけが同等の `METASET` として記録されます）、再起動後に復元されるベクトルは最後のスナップショットまでになります。スナップショットに含まれないベクトルを参照するログ中の `VECDEL` は読み飛ばされ、その回数が数えられ、`INFO` の `wal_replay_records_skipped` として報告されます。`METASET` はベクトルの有無にかかわらず再適用されます。これを切るのは、ベクトルデータの永続性の境界をスナップショットに置くという判断であり、結果として生じる欠落で復旧を失敗させるのではなくサーバーを起動可能に保ちます。

## `replication`

1 台のプライマリとそのレプリカの間のレプリケーションです。

<!-- BEGIN GENERATED: options replication -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `password` | string | "" | プライマリとしてのこのノードにレプリカが提示するパスワード（空 = 照合しない） |
| `timeout_ms` | int | 10000 | フレームを受けないままこの時間（ミリ秒）が過ぎると、どちらの側もレプリケーション接続を切る。ハートビートと ACK はこの 4 分の 1 ごとに送る (1000-600000) |
| `wal_retain_mb` | int | 1024 | 再接続したレプリカが全同期なしで追いつけるよう、スナップショットの checkpoint より前の WAL をディスクに残す量（MiB、0 = 残さない）。listen.enabled が true のときだけ使う。実行時に変更できる (0-1048576) |
| `max_lag_mb` | int | 4096 | 1 台のレプリカが切り詰めを止めておける WAL の量（MiB、0 = 無制限）。超えるとプライマリがそのレプリカを切り離す。実行時に変更できる (0-1048576) |
| `initial_role` | string | "primary" | レプリケーションの状態ファイルがまだ無いときに取る役割。listen.enabled が true のときは必須 (`primary` `replica`) |
<!-- END GENERATED: options replication -->

`initial_role` を読むのは、ノードにレプリケーションの状態がまだ無い間だけです。それ以降は保存された状態が役割を決めます。`listen.enabled` が true のとき、`initial_role` を明示し、`wal.enabled` と `wal.include_vectors` をどちらも true にしていなければ読み込みは失敗します。レプリカは先行書き込みログからデータを組み立て直すためです。`password` は `CONFIG SHOW`、`GET /config`、実行時変数 `replication.password` で `***` に伏せられます。環境変数 `NVECD_REPLICATION_PASSWORD` はこの値を上書きします。変数が未設定または空のときはファイルの値のままで、上書きした値はファイルの値と同じ検証を受け、起動ログには変数の名前だけが記録されて値は出力されません。`wal_retain_mb` と `max_lag_mb` は実行時に変更できます。

### `replication.listen`

<!-- BEGIN GENERATED: options replication.listen -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `enabled` | bool | false | レプリケーションの待受を開く。wal.enabled と wal.include_vectors が true で、initial_role を明示していることが必要 |
| `bind` | string | "127.0.0.1" | レプリケーションの IPv4 バインドアドレス（"0.0.0.0" は全インターフェースで待ち受ける） |
| `port` | int | 11019 | レプリケーションのポート（0 = OS が空いているポートを選ぶ） (0-65535) |
<!-- END GENERATED: options replication.listen -->

## `memory`

<!-- BEGIN GENERATED: options memory -->
| オプション | 型 | 既定値 | 説明 |
|--------|------|---------|-------------|
| `limit_mb` | int | 0 | この常駐メモリ量（MiB）に達すると、データを増やす書き込みを上限の 95% 以下に下がるまで拒否する（0 = 無効）。実行時に変更できる (0-16777216) |
<!-- END GENERATED: options memory -->

常駐メモリ量が `limit_mb` 以上の間、`EVENT ADD`、`EVENT SET`、`VECSET`、`METASET` は拒否され、読み取りと削除は通ります。データを削除しても常駐メモリ量が下がるのはアロケータがシステムへ返した分だけなので、確実に抜けるには上限を上げます。`limit_mb` は実行時に変更できます。

## 最小限の設定

起動してローカルホストから到達できるだけの最小構成です。

```yaml
vectors:
  index_presize_dimension: 384

api:
  tcp:
    bind: "127.0.0.1"
    port: 11017

network:
  allow_cidrs:
    - "127.0.0.1/32"
```

これ以外はすべて既定値になります。`network` セクションがなければ `allow_cidrs` は `["127.0.0.1/32"]` になり、サーバーはローカルのクライアントだけを受け付けます。

## 堅牢寄りの設定

認証を有効にし、両方の面をプライベートなインターフェースにバインドし、レート制限を入れ、WAL と定期スナップショットを有効にし、グラフに上限を設けた構成です。

```yaml
events:
  context_buffer_size: 100
  max_contexts: 500000
  max_neighbors_per_item: 200
  min_support: 0.5
  decay_interval_sec: 3600
  decay_factor: 0.99

vectors:
  index_presize_dimension: 768
  distance_metric: "cosine"

similarity:
  default_top_k: 20
  max_top_k: 200
  index_type: "hnsw"
  hnsw_m: 32
  hnsw_ef_construction: 400
  hnsw_ef_search: 100
  adaptive_fusion: true
  adaptive_min_vector_weight: 0.2
  adaptive_max_vector_weight: 0.9
  adaptive_maturity_threshold: 50

snapshot:
  dir: "/var/lib/nvecd/snapshots"
  default_filename: "nvecd.nvec"
  interval_sec: 900
  retain: 12
  mode: "fork"

wal:
  enabled: true
  dir: "/var/lib/nvecd/wal"
  max_file_size_bytes: 134217728
  sync_on_write: false
  sync_interval_ms: 100
  include_vectors: true

performance:
  thread_pool_size: 0
  max_connections: 2000
  max_connections_per_ip: 50
  connection_timeout_sec: 120
  max_query_bytes: 1048576

api:
  tcp:
    bind: "10.0.1.5"
    port: 11017
  http:
    enabled: true
    bind: "10.0.1.5"
    port: 8080
    timeout_sec: 10
  rate_limiting:
    enabled: true
    capacity: 200
    refill_rate: 50
    max_clients: 20000

network:
  allow_cidrs:
    - "10.0.1.0/24"

security:
  requirepass: "replace-this"

cache:
  enabled: true
  max_memory_mb: 512
  min_query_cost_ms: 5.0
  ttl_sec: 600

logging:
  level: "info"
  json: true
  file: "/var/log/nvecd/nvecd.log"
```

再起動する前に検証します。`--config-test` はファイルを読んで検証するだけで `logging.file` は開かないため、稼働中のサーバーの横で設定を検査してもそのサーバーのログには触れません。成功すると `config_validated` と `config_loaded` のログ行、環境変数から読んだ秘密の値ごとに `config_secret_from_env` の行、続いて `Configuration file is valid`、空行、`CONFIG SHOW` が表示するテキスト（秘密の値は `***`）を出力し、終了ステータス 0 で終了します。

```bash
$ nvecd -t -c /etc/nvecd/config.yaml
{"time":"<time>","level":"info","event":"config_validated","path":"/etc/nvecd/config.yaml"}
{"time":"<time>","level":"info","event":"config_loaded","path":"/etc/nvecd/config.yaml"}
Configuration file is valid

api:
  ...
security:
  auth_enabled: true
  requirepass: ***
...
```

## 実行中の設定を確認する

TCP の `CONFIG SHOW` は稼働中の設定を YAML で表示し、セクションに絞ることもできます。

```text
> CONFIG SHOW cache
+OK
compression_enabled: true
enabled: true
eviction_batch_size: 10
max_memory_mb: 32
min_query_cost_ms: 10.0
ttl_sec: 3600
END
```

`requirepass` は `***` として現れ、その隣にファイルにもスキーマにも対応するものがない派生値の `auth_enabled` フラグが並びます。`CONFIG HELP <path>` は 1 つのキーの型、既定値、許容値、説明を表示します。読み出し元はローダーが検証に使うのと同じスキーマです。

HTTP の `GET /config` は同じツリーを JSON で返し、`security.requirepass` と `replication.password` は `***` と表示されます。`nvecd -t` も同じ内容を表示します。3 つの面は 1 つの伏せ字規則を通るため、どの面でも秘密の値は隠れます。説明は [protocol.md](./protocol.md) と [http-api.md](./http-api.md) にあります。

`CONFIG VERIFY <filepath>` は別のファイルを適用せずに検証します。引数がなければ `CONFIG VERIFY requires 1 argument: <filepath>` です。パスは稼働中の設定ファイルがあったディレクトリの内側、設定ファイルなしで起動したサーバーでは `snapshot.dir` の内側で解決され、そのルートの外側にあるものは拒否されます。

## 実行中に設定を変更する

稼働中のサーバーで変更できる変数は 8 つです。

| 変数 | 変更の効果 |
|---|---|
| `logging.level` | 次のログレコードから効く |
| `logging.json` | レコードの形式を切り替える |
| `cache.enabled` | クエリキャッシュを有効・無効にする |
| `cache.min_query_cost_ms` | どの検索をキャッシュする価値があるかを変える |
| `cache.ttl_sec` | エントリの寿命を変える |
| `replication.wal_retain_mb` | 再接続するレプリカのために残す WAL の量を変える |
| `replication.max_lag_mb` | レプリカが切り離されるまでに遅れてよい量を変える |
| `memory.limit_mb` | メモリ上限を動かす。0 で無効になる |

このページのその他のキーは `GET` と `SHOW VARIABLES` で読めますが、書き込みは `Variable '<name>' is immutable (requires restart)` で拒否されます。

```text
> SET cache.ttl_sec 600
OK SET

> SET logging.level debug
OK SET

> GET cache.enabled
OK VARIABLES 1
cache.enabled: true (mutable)
END
```

真偽値は `true`／`false`、`on`／`off`、`yes`／`no`、`1`／`0` を ASCII の大文字小文字を問わず受け付け、`true` または `false` の正規形で保存されるため、別名で書いた値は正規形で読み出されます。それ以外の綴りは拒否されます。

```text
> SET cache.enabled maybe
ERROR ARG Invalid cache.enabled value: maybe (must be true, false, on, off, yes, no, 1 or 0)
```

整数の変数は 10 進数の数字だけを取り、整数でない値も範囲外の値と同じ文言になります。たとえば `Invalid memory.limit_mb: 99999999 (must be 0 to 16777216)` で、`cache.ttl_sec` と `cache.min_query_cost_ms` は `(must be 0 or greater)` です。

`SHOW VARIABLES LIKE <prefix>%` は名前と値と可変性を一覧します。

実行時の変更はファイルに書き戻されないため、再起動すると設定ファイルの値に戻ります。`CACHE ENABLE` と `CACHE DISABLE` は `cache.enabled` を設定する短縮形で、HTTP の `/cache/enable` と `/cache/disable` も同じことをします。
