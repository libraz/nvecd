# TCP プロトコル

nvecd は TCP ポート上で行区切りのテキストプロトコルを提供し、設定した場合は Unix ドメインソケット上でも同じものを提供します。このページは全コマンドのリファレンスです。引数の個数、オプショントークン、サーバーが返す正確なバイト列、そして必要な権限を扱います。

## 接続する

TCP リスナーは `api.tcp.bind`（既定値 `127.0.0.1`）の `api.tcp.port`（既定値 `11017`）にバインドします。`api.tcp.enabled: false` にするとリスナーを作りません。その場合の入口は Unix ソケットか HTTP サーバーです。TCP、HTTP、Unix ソケットをすべて無効にした設定は拒否されます。`network.allow_cidrs` に一致しないアドレスからの接続には `ERROR NOPERM Access denied by network.allow_cidrs` を 1 度だけ送って切断し、`network.allow_cidrs` が空の場合はすべてのアドレスを拒否するため、到達可能な構成では最低ひとつの CIDR を列挙します。空のリストは起動時に警告 `network_acl_empty` として 1 回ログに出力され、拒否をログに出す行には理由 `allow_cidrs_empty` が付きます。[configuration.md](./configuration.md) を参照してください。

行単位で扱えるクライアントであれば何でも使えます。`nc` の場合は次のようになります。

```bash
$ printf 'VECSET item1 0.1 0.2 0.3 0.4\nSIM item1 5 mode=vectors\n' | nc 127.0.0.1 11017
OK VECSET
OK RESULTS 1
item2 0.9940
END
```

対話的に操作する場合は `telnet` を使います。

```bash
$ telnet 127.0.0.1 11017
Trying 127.0.0.1...
Connected to localhost.
Escape character is '^]'.
INFO
OK INFO
...
END
```

サーバーは接続時にバナーを送りません。クライアントが最初に受け取るバイト列は、最初のコマンドに対する応答です。

`api.unix_socket.path` を設定すると、同じプロトコルがそのソケット上でも提供されます。このソケットは CIDR チェックを完全に迂回し（ソケットファイルのファイルシステム権限がアクセス制御になります）、IP 単位の接続数上限とレート制限も適用されません。

```bash
$ printf 'INFO\n' | nc -U /var/run/nvecd.sock
```

同梱の[クライアントライブラリ](./client-library.md)と `nvecd-cli` はこのプロトコルを話します。`nvecd-cli` については後述します。

## フレーミング

リクエストは `\n` または `\r\n` で終端された 1 行です。コマンドが複数行にまたがることはできません。行中に改行や NUL バイトが含まれる場合は、黙って切り詰めるのではなく拒否します。複数のコマンドを 1 回の書き込みにパイプラインで詰め込むことができ、サーバーは順番に応答します。

応答は CRLF で終端された行の並びで、末尾の CRLF はちょうど 1 個です。ハンドラ本体が素の `\n` で組み立てたテキストもソケットに出る前に正規化されるため、クライアントは常に `\r\n` で分割できます。

オプション名、真偽値の綴り、列挙値（`mode=`、`fusion_method=`、`events_norm=`）は ASCII の大文字と小文字を区別しないため、`MODE=EVENTS` や `explain=On` も受け付けます。アイテム ID、コンテキスト ID、メタデータのキーと値、フィルタのフィールドと値は区別します。拒否した値は、クライアントが書いた綴りのままエラー文に出ます。`MODE=Vectorz` への応答は `Invalid mode value: Vectorz (must be events, vectors or fusion)` です。値を二重引用符で囲める 3 か所は [引用符](#引用符) を参照してください。

`performance.max_query_bytes`（既定値 1 MiB）を超えるリクエストには `ERROR TOOLARGE Request too large` を返します。改行で終わらない行は、その上限を超えた時点で改行を待たずに `ERROR TOOLARGE Request too large (no newline detected)` で応答します。同じ `ERROR TOOLARGE Request too large` は、リアクタのプロセス全体のバッファ予算 `performance.reactor_max_total_buffered_bytes` を使い切った接続にも返されます。ワーカープールがリクエストを受け付けられない場合の応答は `ERROR SERVER_BUSY Worker pool is saturated` です。どちらの条件でも、応答を送り出したあとに接続を閉じます。大きすぎるリクエストと、ワーカープールが満杯の応答で断ったリクエストは、それぞれの動詞が表すグループの `failed_commands` と、`requests_refused_buffer_limit` か `requests_refused_busy` に数えます。ワーカープールが満杯で断ったリクエストは `request_rejected_busy` としてログに出します（拒否をどの頻度でログに出すかは [性能](./performance.md#info) を参照してください）。接続あたり 16 MiB のレスポンスのバッファかリアクタの予算に収まらない応答は捨て、それまでの応答を送り出したあとに接続を閉じ、その接続を `connections_closed_response_buffer_limit` に 1 回だけ数えます。大きすぎるリクエストやワーカープールが満杯の拒否で、その応答そのものも収まらなかった場合は、両方に数えます。

応答の枠は 1 行目だけで決まります。1 行目が次の表にある応答は、ちょうど `END` だけの行が現れるまで続きます。`END` という名前のアイテムの結果行 `END 0.5` のように、`END` で始まるだけの行では終わりません。

| 1 行目 | 本文（このあとに `END`） | 使うコマンド |
|---|---|---|
| `OK RESULTS <n>` | `<id> <score>` の行が `<n>` 行、続いて `# EXPLAIN`、`# EXPLORE`、`# DEBUG` の各ブロック（あるもののみ） | `SIM`、`SIMV`、`REC`、`TOP` |
| `OK VARIABLES <n>` | `<name>: <value> (mutable\|immutable)` の行が `<n>` 行 | `GET`、`SHOW VARIABLES` |
| `OK CTXGET <n>` | `<id> <score> <timestamp>` の行が `<n>` 行 | `CTXGET` |
| `OK CACHE_STATS` | `key: value` の行 | `CACHE STATS` |
| `OK INFO` | `key: value` の行をまとめたセクション | `INFO` |
| `OK DUMP_INFO <filepath>` | `key: value` の行 | `DUMP INFO` |
| `OK DUMP_STATUS` | `key: value` の行 | `DUMP STATUS` |
| `OK REPLICATION_STATUS` | `key: value` の行 | `REPLICATION STATUS` |
| `+OK` | ヘルプ、設定、検証結果のテキスト | `CONFIG HELP`、`CONFIG SHOW`、`CONFIG VERIFY` |

それ以外の応答はすべてちょうど 1 行です。

| 行 | 使うコマンド |
|---|---|
| `OK EVENT`、`OK VECSET`、`OK VECDEL`、`OK METASET`、`OK ITEMDEL`、`OK CTXDEL` | 書き込み系 |
| `OK SET` | `SET` |
| `OK AUTH`、`OK AUTH no_password_required` | `AUTH` |
| `OK DEBUG_ON`、`OK DEBUG_OFF` | `DEBUG` |
| `OK CACHE_CLEARED`、`OK CACHE_ENABLED`、`OK CACHE_DISABLED` | `CACHE CLEAR`、`CACHE ENABLE`、`CACHE DISABLE` |
| `OK DUMP_SAVED <filepath>`、`OK DUMP_SAVE_STARTED <filepath>`、`OK DUMP_LOADED <filepath>`、`OK DUMP_VERIFIED <filepath>` | `DUMP SAVE`、`DUMP LOAD`、`DUMP VERIFY` |
| `OK REPLICATION_FOLLOWING ...`、`OK REPLICATION_PROMOTED ...`、`OK REPLICATION_HANDED_OVER ...` | `REPLICATION FOLLOW`、`REPLICATION PROMOTE`、`REPLICATION HANDOVER` |
| `ERROR <TOKEN> <text>` | すべての失敗 |

したがってクライアントは、送ったコマンドも接続の `DEBUG` 状態も知らずに応答の終わりを見つけられます。

スコアは小数点以下ちょうど 4 桁で描画されます（`0.9940`）。HTTP 面も同じ精度に丸めるため、同一のクエリに対して両者は同じ数値を報告します。

## 認証と権限

各コマンドは 3 段階の権限のいずれかを持ちます。`security.requirepass` が空の場合、3 段階すべてが開放されています。設定されている場合、未認証の接続で提供されるのは読み取りコマンドだけで、書き込みコマンドと管理コマンドは、その接続で `AUTH` が成功するまで `ERROR NOAUTH Authentication required` で拒否されます。

| 権限 | コマンド |
|---|---|
| 読み取り | `SIM`、`SIMV`、`REC`、`TOP`、`CTXGET`、`INFO`、`CONFIG HELP`、`CONFIG SHOW`、`CACHE STATS`、`DEBUG ON`、`DEBUG OFF`、`GET`、`SHOW VARIABLES`、`REPLICATION STATUS` |
| 書き込み | `EVENT`、`VECSET`、`VECDEL`、`METASET`、`ITEMDEL`、`CTXDEL`、`SET`、`CACHE CLEAR`、`CACHE ENABLE`、`CACHE DISABLE` |
| 管理 | `DUMP SAVE`、`DUMP LOAD`、`DUMP VERIFY`、`DUMP INFO`、`DUMP STATUS`、`CONFIG VERIFY`、`REPLICATION FOLLOW`、`REPLICATION PROMOTE`、`REPLICATION HANDOVER` |

`CTXGET` は読み取りコマンドなので、`security.requirepass` を設定していても `AUTH` なしで提供されます。返されるコンテキストの状態は、`explain=on` の `REC` が示すシードと同じ状態に由来するため、読み取りの範囲です。認証は接続単位であり、再接続には引き継がれません。`NOAUTH` と `WRONGPASS` による拒否は、そのトークンを `code` に入れた `request_rejected_auth` としてログに出します（拒否をどの頻度でログに出すかは [性能](./performance.md#info) を参照してください）。

### `AUTH <password>`

```text
AUTH <password>
```

パスワードは `AUTH` キーワードを終える 1 個の空白またはタブより後のすべてのバイトで（キーワードの前の空白は無視されます）、不透明なバイト列として扱われます。トリムも分割も大文字化もしないため、空白を含むパスワードも設定どおりに認証できます。比較は定数時間です。

```text
> AUTH s3cret
OK AUTH

> AUTH wrong
ERROR WRONGPASS Invalid password
```

パスワードが設定されていないサーバーでは、`AUTH` は成功し、その旨を返します。

```text
> AUTH anything
OK AUTH no_password_required
```

## 書き込みコマンド

応答が届かなかった書き込み（クライアントがタイムアウトした場合や、接続が切れた場合）は、適用されていることがあります。サーバーはコマンドを読み終えた時点で適用し、応答を届けられなくても取り消しません。したがってタイムアウトは、失敗ではなく結果が不明であることを意味します。`SET` と `DEL` は、同じ `timestamp=` を付ければ送り直せます。状態が変わらない再送は何も変えないからです。`ADD` を送り直すと、最初の 1 件が `events.dedup_window_sec` の時間窓の中にあって重複として捨てられる場合を除き、二重に数えられます。窓が 0 の場合や窓を過ぎた場合は、望むスコアで `SET` を送るか、先に `CTXGET` でコンテキストを読んでください。

### `EVENT`

```text
EVENT <ctx> ADD <id> <score> [timestamp=<epoch_sec>]
EVENT <ctx> SET <id> <score> [timestamp=<epoch_sec>]
EVENT <ctx> DEL <id> [timestamp=<epoch_sec>]
```

コンテキスト `<ctx>` がアイテム `<id>` について持つ状態にイベントを適用します。`ADD` と `SET` はスコアを取り、`DEL` は取りません。スコアは 0〜100 の範囲の整数（両端を含む）で、サブコマンドのキーワードは大文字小文字を区別しません。`timestamp=` は 10 進数字だけで書いた符号なしの epoch 秒を取ります。符号、小数部、2^64−1 を超える値は拒否され、HTTP 面が受け付ける集合と一致します。省略した場合と `0` の場合はサーバー自身の時計で刻印します。`SET` と `DEL` は、状態のタイムスタンプのほうが新しければそちらで刻印します。3 つの形すべてが `OK EVENT` を返します。これは何も変えない重複除去済みの再送でも同じです。

```text
> EVENT user_alice ADD item1 100
OK EVENT

> EVENT user_alice SET item2 90 timestamp=1730000000
OK EVENT

> EVENT user_alice DEL item2
OK EVENT
```

コンテキストはアイテムごとに 1 つの状態を持ち、各動詞はその遷移です。

| 動詞 | コンテキスト内のアイテムの新しいスコア |
|---|---|
| `ADD n` | 現在のスコアに `n` を加えた値。100 で頭打ち |
| `SET n` | `n` |
| `DEL` | 0。アイテムは「見た」扱いのままコンテキストに残り、信号は持たない |

状態をまったく変えないイベント（スコアが同じで、タイムスタンプが保存済みの値以前）は、重複と同じように `OK EVENT` で応答され、WAL に書かれず、共起にも人気にも影響しません。スコア 0 の状態を持たない満杯のコンテキストに、新しいアイテムのスコア 0 の状態が届いた場合も同じです。アイテムの状態のタイムスタンプより古い `SET` や `DEL` も同じように応答され、何も変えません。したがって、同じ `timestamp=` を付けた `SET` や `DEL` の再送は冪等です。0 以外の `events.max_contexts` に達しているときの、まだ無いコンテキストへの `DEL`・`SET 0`・`ADD 0` も、同じように何も変えません。`total_events` に数えられず、状態を作らないので、そのアイテムは `CTXGET` にも `exclude_seen` にも現れません。再生でも同じように判定します。スコアが同じでタイムスタンプが新しいイベントは、状態がサーバーの時計より先にない限り `timestamp=` を省略した場合も含めて、状態の新しさだけを更新します。`events.context_buffer_size` は、コンテキストが保持する相異なるアイテムの数です。それぞれの遷移が共起グラフと人気に何をするかは [events-and-co-occurrence.md](./events-and-co-occurrence.md) で説明します。

2 つの識別子はどちらも検証されます。空であってはならず、`0x20` 以下のバイトと `0x7F` の削除バイトを含んでもなりません。ID にそうしたバイトが入ると、ある取り込み面が別の面のフレーミングを壊せてしまうためです。`0x80` 以上のバイトはそのまま通すので、マルチバイトの UTF-8 識別子は使えます。空白区切りのコマンドではどちらの違反も送れないため、これらの拒否に届くのは JSON 面からです。

`ITEMDEL` で削除したアイテムへのイベントは `OK EVENT` を返したうえで捨てられます。何も保存されず WAL にも書かれず、`INFO` では `total_events` ではなく `deleted_item_events_dropped` に数えられます。削除済みアイテムの閲覧通知が遅れて届いても、送ったクライアントにとってはエラーになりません。

### `VECSET`

```text
VECSET <id> <f1> <f2> ... <fN>
```

`<id>` のベクトルを登録または置換します。次元は浮動小数点トークンの個数から決まり、ストアがすでに使っている次元と一致しなければなりません。その次元は最初に保存されたベクトルが確定させ、`vectors.index_presize_dimension` は ANN インデックスの事前サイズを決めるだけです。

`<id>` は `EVENT` のアイテム ID と同じ識別子の規則に従います。空白区切りのコマンドでは違反を送れないため、拒否に届くのは JSON 面からで、そこでは 400 になり、何も保存もログ記録もされません。

```text
> VECSET item1 0.1 0.2 0.3 0.4
OK VECSET

> VECSET item1 0.1 0.2 0.3
ERROR ARG Vector dimension mismatch: expected 4, got 3
```

`ITEMDEL` で削除した ID は再登録できません。

```text
> VECSET removed 0.1 0.2 0.3 0.4
ERROR GONE Item is deleted: removed
```

TCP の形はメタデータを運びません。メタデータには `METASET` を使います。

### `VECDEL`

```text
VECDEL <id>
```

ベクトルとその ANN エントリを削除します。アイテムのメタデータは残ります。メタデータはベクトルではなくアイテムに属するため、同じ ID を後で `VECSET` し直すとメタデータはそのまま残っています。すべてを消すコマンドは `ITEMDEL` です。`VECDEL` は冪等です。ベクトルを持たない ID にも `OK VECDEL` を返し、WAL には何も書きません。

```text
> VECDEL item2
OK VECDEL

> VECDEL nope
OK VECDEL
```

### `METASET`

```text
METASET <id> [<key:value[,key:value...]>]
```

`<id>` のメタデータマップを置き換えます。アイテムにベクトルは要りません。イベントだけで知られているアイテムにもメタデータを付けられ、そのアイテムにはどの検索モードでも `filter=` と `diversify=` が効きます。組は 1 トークンで、`key:value` または `key=value` を `,` で区切って並べ、それぞれがメタデータの 1 エントリになります。値を [引用符](#引用符) で囲まない限り、トークンに空白は含められません。比較演算子や `in(...)`、`nin(...)` の値は、保存値に縮めずに拒否されます。`k:1,,j:2` のような空のエントリは `metadata contains an empty pair`、同じキーを 1 コマンドに 2 回書くと `Duplicate metadata key: <key>` です。組のトークンを付けない `METASET <id>` は、そのアイテムのメタデータを消去します。マップが空集合に置き換わります。値は綴りから型付けされます。小文字の `true`／`false` は真偽値、裸の整数は整数、有限の 10 進リテラル（符号、数字、省略可能な小数部と指数部）は倍精度浮動小数点（64 ビットに収まらない整数も含みます）になり、`nan`、`inf`、16 進表記を含むそれ以外は文字列のままです。引用符で囲んだ値は常に文字列です。

```text
> METASET item1 category:books,price:12,active:true
OK METASET

> METASET item1 zip:"007",title:"red shoes"
OK METASET

> METASET item1
OK METASET

> METASET removed category:books
ERROR GONE Item is deleted: removed
```

メタデータは絞り込み結果に広く影響するため、`METASET` が成功するとクエリキャッシュ全体が消去されます。

### `ITEMDEL`

```text
ITEMDEL <id>
```

アイテムをすべてのストアから恒久的に削除します。対象は次のとおりです。

- すべてのコンテキストにあるそのアイテムの状態
- 共起グラフの行と、そのアイテムを指すすべての辺
- 人気スコア
- ベクトルと ANN エントリ
- メタデータ

ほかのアイテムを持たなかったコンテキストは一緒に消えます。削除後の ID は削除済みリストに残り、元に戻す手段はありません。

```text
> ITEMDEL flange
OK ITEMDEL
```

応答は nvecd がその ID を知っていたかどうかに関係なく同じです。未知の ID も削除済みリストに記録されるので、アプリケーションはデータより先に削除を送れます。同じ ID への `ITEMDEL` の繰り返しは何もしません。クエリキャッシュが消去されるのは、コマンドが実際に何かを取り除いたときだけです。

削除後、各コマンドはその ID を次のように扱います。

| コマンド | 削除済み ID に対する結果 |
|---|---|
| `EVENT` | `OK EVENT`。イベントは捨てられ、`deleted_item_events_dropped` に数えられます |
| `VECSET`、`METASET` | `ERROR GONE Item is deleted: <id>` |
| `VECDEL` | `OK VECDEL`、変化なし |
| `SIM <id>`、その ID を起点にする `REC` | どのモードでも空の結果 |
| `ITEMDEL` | `OK ITEMDEL`。変化なし |

登録系の書き込みをはっきり失敗させるのは、削除済みアイテムを送り直す定期同期ジョブはそのジョブの不具合だからです。書き込みを拒否すれば、アイテムが気付かれずに復活することはありません。イベントを黙って捨てるのは、削除を知りようのないクライアントから遅れて届くものだからです。

ストアは順に消去されるため、同時に走っている検索がアイテムを途中まで削除された状態で見ることがあります。たとえば状態は消えているのにベクトルはまだ残っている状態です。その間に書き込みでアイテムが復活することはありません。どのストアに触れるよりも前に、ID が削除済みリストに入るためです。

削除済みリストはスナップショットに含まれます。`ITEMDEL` より前に取ったスナップショットを読み込むとアイテムが戻ります。その対処は [persistence.md](./persistence.md#itemdel-後の復元) で説明します。

### `CTXDEL`

```text
CTXDEL <ctx>
```

コンテキストを忘れます。コンテキストが保持するすべての状態の寄与を共起と人気から引き、そのあとで状態とコンテキストを消します。コンテキスト識別子は `EVENT` のコンテキストと同じ規則に従います。

```text
> CTXDEL user_alice
OK CTXDEL
```

応答は、サーバーがそのコンテキストを知っていたかどうかに関係なく同じです。未知のコンテキストは WAL に書かれないので、`CTXDEL` を繰り返しても何も起きません。既知のコンテキストは適用の前に WAL に記録され、そのコンテキストが持っていたアイテムのキャッシュ済みの結果は無効になります。`CTXDEL` は書き込みコマンドで、書き込み権限が必要です。`lock` モードの保存がストアを掴んでいる間は拒否されます。

引かれるのは、コンテキストの状態表がまだ保持している分です。`events.context_buffer_size` や `events.max_contexts` で捨てられた状態、`events.max_neighbors_per_item` や `events.min_support` で刈られたペア、負のシグナル、古い形式のスナップショットから読み込んだ値は、正確には取り消せません。該当するものは [events-and-co-occurrence.md](./events-and-co-occurrence.md#取り消し) に挙げています。コストはコンテキストの状態数の 2 乗で増え、状態が 100 件なら約 5,000 ペア、上限の 10,000 件なら約 5,000 万ペアです。実行中はほかの書き込みが待たされます。HTTP の形は `POST /ctxdel` です。

## 読み取りコマンド

### `CTXGET`

```text
CTXGET <ctx>
```

コンテキストが現在保持している状態を返します。1 行目は `OK CTXGET <n>`、続いて `<id> <score> <timestamp>` の行が `n` 行、最後が `END` です。状態は最後に変更された順で、古いものが先に並びます。コンテキストが満杯のとき、次の新しいアイテムは、スコア 0 の状態のうち最初のものを押し出し、スコア 0 の状態がなければ先頭の行の状態を押し出します。`DEL` が残すスコア 0 の状態も載ります。未知のコンテキストには `OK CTXGET 0` と `END` を返します。

```text
> CTXGET user_alice
OK CTXGET 2
item1 100 1730000000
item2 0 1730000100
END
```

識別子に空白や改行は含められないので、行が `END` の行と衝突することはありません。

読み取りは何も変えません。並び順は動かず、WAL には書かれず、クエリキャッシュを通らず、イベントとしても数えられません。コマンドグループは `ctxget` で、`INFO` と `/metrics` が報告します。スナップショットの読み込みの反映中は、検索コマンドと同じく `ERROR LOADING Snapshot load in progress` で拒否されます。HTTP の形は `GET /ctxget` です。

件数を見れば、コンテキストが満杯かどうかが分かります。`events.context_buffer_size` 件の状態を持つコンテキストは、新しいアイテムの状態を保存するイベントごとに状態を 1 件押し出します。押し出すのはスコア 0 の状態のうち最も古いもので、なければ先頭の状態です。スコア 0 の状態を持たないときは、新しいアイテムへの `DEL`・`SET 0`・`ADD 0` は何も保存せず、何も押し出しません。

## 検索コマンド

### `SIM`

```text
SIM <id> <top_k> [mode=events|vectors|fusion] [adaptive=on|off] [filter=<expr>] [min_score=<float>]
                 [exclude=<id>|<id>...] [diversify=<field>:<n>] [explain=on|off]
                 [events_norm=none|popularity] [fusion_method=linear|rrf]
```

`<id>` に似たアイテムを検索します。`top_k` は正の整数で、`similarity.max_top_k` を超えてはなりません。オプションは `top_k` の後ろであれば任意の順に書けます。認識できないトークンは無視されるのではなく拒否されます。

| オプション | 値 | 既定値 |
|---|---|---|
| `mode=` | `events`、`vectors`、`fusion` | `fusion` |
| `adaptive=` | 真偽値の綴り | サーバーの `similarity.adaptive_fusion` |
| `filter=` | フィルタ式（後述） | フィルタなし |
| `min_score=` | 有限の浮動小数点数 | 足切りなし |
| `exclude=` | `\|` で区切ったアイテム ID | 除外なし |
| `diversify=` | `<field>:<n>` | 上限なし |
| `explain=` | 真偽値の綴り | `off` |
| `events_norm=` | `none`、`popularity` | `none` |
| `fusion_method=` | `linear`、`rrf` | `linear` |

真偽値のオプションは `true`、`false`、`on`、`off`、`yes`、`no`、`1`、`0` のいずれかを、ASCII の大文字小文字を問わず受け付けます。それ以外は `Invalid <name> value: <v> (must be true, false, on, off, yes, no, 1 or 0)` です。同じオプションを複数回書くと `Duplicate SIM option: <name>` になります。名前は小文字で、たとえば `Duplicate SIM option: exclude` です。`SIMV`、`REC`、`TOP` も、それぞれ自分のコマンド名で同じように報告します。

`min_score=` は検索後に適用されるため、結果集合を広げるのではなく削ります。指定しなければどの行も削らないので、スコアが負の行も返ります。`min_score=0` ならスコアが 0 以上の行を残します。

`events_norm=popularity` は、候補を順位付けする前に各共起スコアを、それが結ぶ 2 つのアイテムの人気度で割ります。何とでも共起するアイテムが、量だけで特定の近傍より上に来ることはなくなります。式は [イベントと共起](./events-and-co-occurrence.md) にあります。このオプションが変えるのは `events` モードと `fusion` のイベント側です。`fusion_method=rrf` は、[統合検索](./fusion.md) で説明するとおり 2 つのリストを正規化スコアではなく順位で混ぜ、`mode=fusion` だけを変えます。

実効モードが無視するオプションは構文エラーです。検索が実際に動くモードで判定するので、`mode=` を省略したときは `fusion` として扱います。複数が該当するときは `adaptive=`、`events_norm=`、`fusion_method=` の順で、最初の失敗を報告します。

| 指定したオプション | 拒否される実効モード | 文言 |
|---|---|---|
| `adaptive=` | `events`、`vectors` | `adaptive= applies only to mode=fusion` |
| `events_norm=` | `vectors` | `events_norm= applies only to mode=events or mode=fusion` |
| `fusion_method=` | `events`、`vectors` | `fusion_method= applies only to mode=fusion` |

`mode=events events_norm=popularity` と `mode=fusion fusion_method=rrf` は有効です。`mode=events fusion_method=rrf` と `mode=vectors adaptive=on` は有効ではありません。`SIMV` と `TOP` はどちらのオプションも `Invalid SIMV option: <t>`、`Invalid TOP option: <t>` として拒否し、`SIM` は `explore=` を `Invalid SIM option: <t>` として拒否します。

```text
> SIM item1 5 mode=vectors
OK RESULTS 1
item2 0.9940
END

> SIM item1 5 mode=fusion adaptive=on min_score=0.5
OK RESULTS 1
item2 0.9947
END
```

`candidate_limit=` は認識したうえで明示的に拒否されます。これを使うクライアントは、絞り込まれていない答えを受け取るのではなく、はっきり失敗します。

```text
> SIM item1 5 candidate_limit=100
ERROR SYNTAX candidate_limit option is not supported
```

その他の未知のトークンは構文エラーです。

```text
> SIM item1 5 bogus=1
ERROR SYNTAX Invalid SIM option: bogus=1

> SIM item1 5 mode=events fusion_method=rrf
ERROR SYNTAX fusion_method= applies only to mode=fusion

> SIM item1 5 exclude=a exclude=b
ERROR SYNTAX Duplicate SIM option: exclude
```

ベクトルも共起の隣接も持たない ID は、nvecd が一度も見ていない ID や削除済みの ID も含めて、エラーではなく、どのモードでも `OK RESULTS 0` を返します。

```text
> SIM nosuch 5
OK RESULTS 0
END
```

`mode=vectors` の検索にはその ID のベクトルが必要です。`mode=fusion` は、ID にベクトルがなければ共起の候補だけで順位を付けます。`mode=events` はベクトルストアを参照しません。HTTP のルートでは同じ選択を `mode` で指定し、空の `results` 配列を付けた `200` を返します。

3 つのモードについては [vector-search.md](./vector-search.md) と [fusion.md](./fusion.md) で説明します。

### `SIMV`

```text
SIMV <top_k> [filter=<expr>] [min_score=<float>] [exclude=<id>|<id>...] [diversify=<field>:<n>] <f1> <f2> ... <fN>
```

既存の ID ではなくクエリベクトルで検索します。すべてのオプショントークンはベクトルより前に置きます。パーサーは `=` を含まない最初のトークンでオプションの解釈をやめ、それ以降を浮動小数点数として読みます。`SIMV` は `mode=` も `adaptive=` も受け付けず、常にベクトル検索を行います。

```text
> SIMV 3 0.1 0.2 0.3 0.4
OK RESULTS 2
item1 1.0000
item2 0.9940
END

> SIMV 3 filter=active:true 0.1 0.2 0.3 0.4
OK RESULTS 1
item1 1.0000
END
```

クエリベクトルの次元はストアの次元と一致しなければなりません。

```text
> SIMV 3 1 2 3
ERROR ARG Query vector dimension mismatch: expected 4, got 3
```

`SIMV` は単一ソースでスコアの内訳がないため、`explain=` を拒否します。

```text
> SIMV 3 explain=on 0.1 0.2 0.3 0.4
ERROR SYNTAX explain option is not supported
```

### `REC`

```text
REC <ctx> <top_k> [mode=events|vectors|fusion] [adaptive=on|off] [filter=<expr>] [min_score=<float>]
                  [max_seeds=<n>] [exclude_seen=on|off] [exclude=<id>|<id>...] [diversify=<field>:<n>] [explain=on|off]
                  [events_norm=none|popularity] [fusion_method=linear|rrf] [explore=<ratio>:<max_popularity>]
```

コンテキストが保持するアイテムの状態をクエリとして、そのコンテキスト向けのおすすめを返します。応答の形は `SIM` と同じで、要求に `explore=` があれば `# EXPLORE` ブロックが加わります。`mode=`、`adaptive=`、`filter=`、`min_score=`、`events_norm=`、`fusion_method=` は、実効モードが無視するオプションの拒否も含めて `SIM` と同じように働きます。`REC` だけが取るオプションは次のとおりです。

| オプション | 値 | 既定値 |
|---|---|---|
| `max_seeds=` | 1〜10000 の整数 | すべてのシード |
| `exclude_seen=` | 真偽値の綴り | `on` |
| `explore=` | `<ratio>:<max_popularity>` | 探索行なし |

シードは、コンテキストの状態から選ばれます。

- 現在のスコアが正のアイテムがシードになります。`DEL` が残すスコア 0 のアイテムはシードになりません。
- 重みは、そのアイテムのスコアです。スコアは、コンテキストの状態のうち最も新しいタイムスタンプ（スコア 0 の状態も含む）を基準に `events.temporal_half_life_sec` で減衰させ、減衰の係数は `events.seed_recency_floor` を下回りません。この半減期は `events.temporal_cooccurrence` の設定に関係なく適用されます。
- シードはタイムスタンプの新しい順に並び、同じタイムスタンプなら、より最近変更された状態が先です。`max_seeds=<n>` は先頭の `n` 個を残します。順序はイベントの `timestamp=` で決まるので、過去の時刻を付けた一括取り込みが、最近の行動をシードから押し出すことはありません。
- 残した重みは、合計が 1 になるよう正規化されます。

すべてのイベントに同じタイムスタンプを付けた一括取り込みでは、取り込まれた状態はどれも同じ新しさを持ちます。その後に最初のイベントが届くと、経過した時間ぶんがまとめて割り引かれたうえで、重みが比べられます。取り込みのタイムスタンプをどれだけ過去に置くかが、取り込みと実際の行動の重みの比を決めます。

下限はこの比を固定します。`seed_recency_floor: 0.25`、半減期 1 日のとき、コンテキストの最新の状態より 2 日以上前の時刻を付けた取り込みは、それがどれだけ古くても `score × 0.25` の重みになります。同じ時刻を付けた取り込み 3 件と、その 13 日後の実際の行動 1 件が、すべてスコア 100 なら、重みは 25、25、25、100 で、正規化した seed の重みは 1/7、1/7、1/7、4/7 です。行動が 60 日後でも同じです。取り込みには、明示した古い `timestamp=` を付けてください。付けないと、サーバーは現在の時刻を付け、取り込みが実際の行動と同じ重みになります。

下限は取り込みに限らず、すべての状態に適用されます。`seed_recency_floor: 0.25`、半減期 1 日で、2 日より古い行動 99 件と新しい行動 1 件がすべてスコア 100 なら、新しい行動の重みは 100 / (100 + 99 × 25)、つまり合計の約 3.9% です。既定の `1e-6` ではほぼ全体になります。`1` にすると新しさが効かなくなり、seed の重みはスコアだけで決まります。コンテキストの最新の状態と同じタイムスタンプの状態は減衰しないので、下限の影響を受けません。

各モードは候補を次のように採点します。

- **events**: 候補のスコアは、すべてのシードについて「シードの重み × そのシードと候補の共起スコア」を足したものです。各シードの近傍リスト全体を対象に足すため、候補のスコアは `top_k` に左右されません。
- **vectors**: ベクトルを持つシードが 1 つなら、`SIM` と同じくそのベクトルをそのまま使います。複数あれば、それらのベクトルの重み付き平均（距離関数が cosine なら各ベクトルを先に単位長にそろえます）をクエリとして `SIMV` と同じように検索します。
- **fusion**: 両方のリストを `SIM` と同じソースごとの深さで切り、同じ方法で混ぜます。`adaptive=on` の成熟度は、シードの正の近傍数を同じ重みで足して求めます。

`exclude_seen=on` では、コンテキストが状態を持つすべてのアイテムが結果から除外されます。スコア 0 のアイテムも含みます。`off` ではそれらのアイテムも返りうるので、あるシードが別のシードの近傍として戻ってくることもあります。

```text
> EVENT dave ADD widget 100 timestamp=1767225600
OK EVENT

> EVENT dave ADD flange 95 timestamp=1767225600
OK EVENT

> EVENT carol ADD widget 100 timestamp=1767225600
OK EVENT

> EVENT carol ADD gasket 100 timestamp=1767225600
OK EVENT

> REC carol 10 mode=events
OK RESULTS 1
flange 4750.0000
END

> REC carol 10 mode=events exclude_seen=off
OK RESULTS 3
gasket 5000.0000
widget 5000.0000
flange 4750.0000
END
```

carol の 2 つのアイテムは同じタイムスタンプで重み 100 なので、どちらも重み 0.5 のシードです。`flange` は dave のコンテキストで `widget` と 100 × 95 = 9500 で共起し、スコアは 0.5 × 9500 = 4750 です。2 つのシードどうしは carol のコンテキストで 100 × 100 = 10000 で共起するので、`exclude_seen=off` ではそれぞれが相手の近傍として 0.5 × 10000 = 5000 で返ります。

未知のコンテキスト、シードのないコンテキスト、候補のない検索は、いずれもエラーではなく `OK RESULTS 0` を返します。ベクトルを持つシードがない状態での `mode=vectors` も空の結果です。既定の `mode=fusion` では、ベクトルを持たないシードについてはイベント側だけで答えます。空の答えを受け取ったアプリケーションは `TOP` に切り替えられます。

コンテキストにアイテムが 1 つだけあり、`exclude_seen` が `on` で、そのアイテムでの `SIM` が成功する場合、`REC` は 3 つのモードすべてで、同じオプションを付けた `SIM <item>` とまったく同じ結果を返します。`exclude_seen=off` では、そのアイテム自身がベクトルの近傍として返ることがあります。

### `TOP`

```text
TOP <top_k> [filter=<expr>] [exclude=<id>|<id>...] [diversify=<field>:<n>]
```

人気の高いアイテムを、スコアの降順、同点なら ID の昇順で返します。アイテムの人気は、すべてのコンテキストにわたって、各コンテキストがそのアイテムに現在付けているスコアの合計です。人気はイベントではなく状態に従います。`SET 80` のあとに `SET 20` を送ると 20 になり、`DEL` はそのコンテキストでのアイテムのスコアを 0 に戻し、`CTXDEL` はコンテキスト全体の分を取り除きます。

```text
> TOP 2
OK RESULTS 2
widget 300.0000
gasket 180.0000
END
```

人気は共起グラフと一緒に減衰します。減衰のたびにすべてのスコアに `events.decay_factor` を掛け、スコアが `1e-6` 以下になったアイテムは外れます。`events.decay_interval_sec: 0` ではスコアは古びません。刈り込みは人気に影響しません。どのコンテキストでも正のスコアを持たないアイテム（ベクトルしか持たないアイテムなど）は現れません。浮動小数点の範囲を超えるスコアは浮動小数点の最大値として報告し、並び順は元の値で決めます。

`TOP` は `min_score=`、`mode=`、`adaptive=` を取らず、これらには `Invalid TOP option: <token>` を返します。`explain=` は `explain option is not supported` で拒否します。結果はキャッシュされません。

### `exclude=`

`SIM`、`SIMV`、`REC`、`TOP` は `exclude=<id>|<id>|...` を取ります。結果に含めてはならないアイテム ID の並びです。除外は上位 `k` 件を選んだ後ではなく候補を集める段階で行うため、候補が尽きない限り結果は `top_k` 行そろいます。重複はまとめられます。空の並び、つまり等号の後ろに何も書かない `exclude=` は何も除外せず、オプションを付けない要求と同じに扱われます。空の要素は含められません。`a||b`、先頭の `|`、末尾の `|` は `exclude contains an empty ID` で、`exclude=""` も同じです。ID は最大 10000 個で、重複をまとめる前の個数で数えます。`|`、空白、`"` を含む ID は [引用符](#引用符) で囲んで書きます。`exclude="a|b"|c` は `a|b` と `c` の 2 つの ID を除外します。HTTP 面はこの並びを JSON 配列で受け取り、同じ上限を同じメッセージで適用します。要求全体は引き続き `performance.max_query_bytes` で制限されるので、ID がとても長ければ、個数より先にその上限に達します。

空でない `exclude=` を付けた `SIM` と `SIMV` は、クエリキャッシュを読みも書きもしません。

### `diversify=`

`diversify=<field>:<n>` は、メタデータフィールドの同じ値を持つ結果の数に上限を設けます。検索は候補をスコア順にたどり、`<field>` が同じ値のアイテムを `n` 個残した後は、その値のアイテムを読み飛ばします。そのフィールドを持たないアイテムは読み飛ばしません。値の比較は `filter=` の等価比較と同じです。整数の `1` と倍精度の `1.0` は同じ値、文字列の `"1"` は別の値で、真偽値は真偽値とだけ等しくなります。

多様化で変わるのは残る行で、スコアは変わりません。候補の大半を 1 つのグループが占めると、結果が `top_k` 行に満たないことがあります。単一ソースの検索は、あきらめる前に候補の取得数を `similarity.max_top_k` まで広げます。統合検索は広げません。取得数を広げると正規化が変わり、スコアも変わるためです。`<n>` は 1 から `similarity.max_top_k` までです。フィールドはメタデータのキーの規則に従うので、`diversify=` は常に最後の `:` で分割します。

### `explain=`

`SIM` または `REC` に `explain=on` を付けると、各スコアを成分に分けたブロックが応答の `END` 行の前に付きます。結果の行は変わりません。

```text
> SIM item1 2 explain=on
OK RESULTS 2
item7 1.0000
item3 0.0000
# EXPLAIN 2
item7 event_score=10000.0000 event_score_normalized=1.0000 vector_score=0.9940 vector_score_normalized=1.0000 event_weight=0.4000 vector_weight=0.6000
item3 vector_score=0.6667 vector_score_normalized=0.0000 event_weight=0.4000 vector_weight=0.6000
END
```

このブロックは `explain=on` を付けた要求が成功したときに必ず付きます。結果が 0 件なら `# EXPLAIN 0` になり、`ERROR` には付きません。`explore=` を付けた `REC` では `# EXPLAIN` の後ろに `# EXPLORE` ブロックが続き、`DEBUG ON` の接続ではその後ろ、`END` の前に `# DEBUG` が付きます。

ブロックは結果の行ごとに 1 行で、順序も同じです。

- その行についてソースが候補を出さなかった成分は省きます。
- `event_score_normalized` と `vector_score_normalized` は混合に使った値です。単一ソースの結果では生のスコアと同じです。
- 重みは適応的な重み付けを反映した実効値です。
- `REC` では `seeds=` がイベントスコアに寄与したシードを、寄与の大きい順（同点なら ID の昇順）に並べます。イベント側の寄与がない行には付きません。
- シードはフィルタに合わなくても並びます。フィルタが適用されるのは候補で、シードではないためです。
- `seeds=` はシード ID を `|` でつないだものです。`|`、`"`、`\`、`,` を含む ID や空の ID は、[引用符](#引用符) のエスケープを使って引用符付きで書かれるため、並びはいつでも元に分割できます。HTTP の形は配列を返します。

`min_score=` で落ちた行はブロックからも消えます。`explain=on` の要求はクエリキャッシュを読みも書きもしません。`SIMV` と `TOP` はこのオプションを拒否します。

### `explore=`

`REC` の `explore=<ratio>:<max_popularity>` は、答えのうち最大 `min(top_k, floor(top_k × ratio + 0.5))` 行を、ベクトルを持ち人気度が `max_popularity` 以下のアイテムに割り当てます。どのアイテムを選ぶかはコンテキストとの類似度で決まります。候補の集め方、枠の埋め方、人気度が何を表し何を表さないかは [リアルタイムフィード](./use-cases/real-time-feed.md#探索枠) で説明しています。`ratio` は 0 から 1、`max_popularity` は 0 以上で、両方とも必須です。2 つの値は 1 つの `:` で区切ります。`0:0` も有効です。

探索行は専用のブロックで返ります。

```text
> REC carol 4 mode=events explore=0.5:0
OK RESULTS 1
flange 4750.0000
# EXPLORE 2
cold1 0.6100
cold2 0.5800
END
```

- `OK RESULTS <n>` が数えるのは主結果の行だけです。`# EXPLORE <e>` は探索行の数で、各行は結果行と同じ `<id> <score>` の形です。
- 探索行のスコアはコンテキストのクエリベクトルとの類似度で、`mode=vectors` の行と同じ尺度です。行はこのスコアの高い順に並び、同点は ID の昇順です。
- このブロックは `explore=` を付けた `REC` が成功したときに必ず付き、埋まった枠がなければ `# EXPLORE 0` になります。枠はベクトルを持つアイテムから、シードのベクトルから作るコンテキストのクエリベクトルとの類似度で埋めるため、ベクトルを持たない配備や、ベクトルを持つシードがないコンテキストでは常に `# EXPLORE 0` になります。未知のコンテキストやシードのないコンテキストは `OK RESULTS 0` の後に `# EXPLORE 0` と `END` を返します。オプションのない要求にはブロックが付かず、`ERROR` にも付きません。
- ブロックの順序は、結果行、`# EXPLAIN`（`explain=on` のとき）、`# EXPLORE`、`# DEBUG`（`DEBUG ON` の接続）で、最後に `END` が来ます。`# EXPLAIN` は主結果の行だけを対象とし、探索行には内訳が付きません。
- `min_score=` は主結果の行だけに適用され、探索行を落とすことはありません。2 つは尺度が異なるためです。

このブロックを解釈しないクライアントも、応答の終わりは `END` で見つけられます。

### `filter=` の文法

フィルタ式はカンマ区切りの条件の並びで、そのすべてが一致する必要があります。各条件は `<field><operator><value>` です。TCP では式全体が空白で区切られた 1 つのトークンなので、空白を含められません。HTTP の `filter` 文字列では、空白もフィールドや値の一部としてそのまま扱われます。フィールドは空であってはならず、値も空であってはなりません。値の型付けは `METASET` と同じで、[引用符](#引用符) で囲んだ値は常に文字列です。`a:1,,b:2` や先頭・末尾の `,` のような空の条件は `filter contains an empty condition` です。等号の後ろに何も書かない `filter=` はフィルタなしです。

| 演算子 | 意味 | 例 |
|---|---|---|
| `=` | 等しい | `filter=category=books` |
| `:` | 等しい（`=` の別名） | `filter=category:books` |
| `!=` | 等しくない | `filter=category!=books` |
| `>` | より大きい | `filter=price>10` |
| `<` | より小さい | `filter=price<10` |
| `>=` | 以上 | `filter=price>=20` |
| `<=` | 以下 | `filter=price<=5` |
| `in(a\|b\|c)` | 列挙のいずれか | `filter=category=in(books\|music)` |
| `nin(a\|b\|c)` | 列挙のどれでもない | `filter=category=nin(books\|music)` |

`in(...)` と `nin(...)` は `=` または `:` の後ろの値として書き、要素を `|` で区切ります。空の要素は、たとえば `in(a||b)` や要素のない `in()` が `in() contains an empty value` になり、`in("")` は空文字列そのものを 1 つの要素とします。`nin(...)` は各要素に対する `!=` の連言です。条件は `,` で連言として結合され、条件どうしの選言もグループ化もありません。集合を表現する手段が `in(...)` です。

```text
> SIM item1 5 mode=vectors filter=active:true,price>10
OK RESULTS 1
item2 0.9940
END

> SIM item1 5 mode=vectors filter=bogus
ERROR ARG Invalid filter condition: bogus
```

メタデータを持たないアイテムは空のメタデータマップとして評価されます。`!=` と `nin(...)` 以外のすべての条件に失敗し、この 2 つは欠けたフィールドをどの値とも異なるものとして扱います。そのためフィルタがこの 2 つだけで構成されていない限り、結果は `METASET` または HTTP の `/metaset` と `/vecset` を通ったアイテムに絞り込まれます。

### 引用符

値を二重引用符で囲めるのは 3 か所です。`METASET` の組のトークン、`filter=` の値、`exclude=` の値です。引用符で囲むと、引用符なしの文法が予約している空白、`,`、`|`、`(`、`)`、`"` を値に含められます。それ以外の場所の `"` は普通のバイトなので、位置引数の ID `sku:"42"` は引用符を含むそのままのバイト列で、`mode="events"` は `Invalid mode value: "events" (must be events, vectors or fusion)` になります。

```text
> METASET item1 zip:"007",title:"red shoes"
OK METASET

> SIM item1 5 filter=title="red shoes" exclude="a|b"|c
OK RESULTS 0
END
```

- `"` が引用符を開くのは、値の先頭のバイトであるとき、または直前のバイトが `:`、`=`、`|`、`,`、`(` のいずれかであるときです。それ以外の `"` は普通のバイトです。
- 引用符の内側では空白でトークンが分かれず、`,`、`|`、`(` も意味を持ちません。エスケープは `\"` と `\\` だけで、次のエスケープされていない `"` で閉じます。それ以外のバックスラッシュの並びは `Invalid escape in quoted value` です。
- 閉じ引用符の後ろは、トークンの終わりか、`,`、`|`、`)` が続きます。それ以外は `Unexpected text after quoted value` で、引用符の内側で行が終わると `Unterminated quoted value` です。
- 引用符で囲めるのは、`METASET` の値、`filter=` の値（`in(...)` と `nin(...)` の各要素を含みます）、`exclude=` の要素です。`METASET` のキーや `filter=` のフィールドの位置で引用符を開くと `Quoted value is not allowed here` で、キーは引用符で囲めません。
- 引用符で囲んだ値は常に文字列です。`zip:"007"` は文字列 `007` を保存し、`price="10"` は整数の 10 ではなく文字列 `10` に一致します。`""` は空文字列で、`in("")` は要素として受け付けますが、`exclude=""` は空の ID なので `exclude contains an empty ID` で拒否されます。

クライアントが送るのは引用符付きの形で、保存される値は引用符を外した形です。`# EXPLAIN` の `seeds=` に載る ID にも同じエスケープが使われます。

## 管理コマンド

### `INFO`

```text
INFO
```

サーバー、トラフィック、メモリ、キャッシュ、データの各カウンタを `END` 終端のブロックで報告します。

```text
> INFO
OK INFO

# Server
version: 0.9.0
uptime_seconds: 0

# Stats
total_commands_processed: 1
failed_commands: 0
total_connections_received: 1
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
event_commands: 0
sim_commands: 0
vecset_commands: 0
wal_replay_records_skipped: 0

# Commandstats
cmdstat_event: calls=0,failed=0
cmdstat_sim: calls=0,failed=0
cmdstat_vecset: calls=0,failed=0
cmdstat_vecdel: calls=0,failed=0
cmdstat_metaset: calls=0,failed=0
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
used_memory_bytes: 1880
used_memory_human: 1.84KB
vector_matrix_bytes: 0
events_bytes: 960
vectors_bytes: 416
cooccurrence_bytes: 296
metadata_bytes: 208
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
total_queries: 0
cache_hits: 0
cache_misses: 0
cache_hit_rate: 0.0000
evictions: 0
total_time_saved_ms: 0.00

# Data
tracked_ids: 0
contexts: 0
vectors: 0
dimension: 0
metadata_items: 0
total_events: 0
deleted_items: 0
deleted_item_events_dropped: 0

# Maintenance
decay_runs: 0
decay_last_duration_ms: 0
decay_last_timestamp: 0
cooccurrence_pairs: 0
cooccurrence_sweep_passes: 0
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

`used_memory_bytes` は、イベント、ベクトル、共起インデックス、メタデータの各ストアが保持するメモリで、`events_bytes`、`vectors_bytes`、`cooccurrence_bytes`、`metadata_bytes` の合計です。`used_memory_human` は同じ値を単位付きのバイト数表記（`1.63KB`、`0B`）で示します。`vector_matrix_bytes` はベクトル行列だけの大きさです（`vectors × dimension × 4`）。`process_rss_*` の行はプロセスの常駐メモリとそのピーク、`*_system_memory_*` の行と `system_memory_usage_ratio` はマシン全体の値で、どちらのグループもプラットフォームへの問い合わせが失敗したときは行ごと省かれ、0 として出力されることはありません。フラグは `0` または `1` で出力します。`# Cache` セクションの行は常にそろっていて、キャッシュが付いていなければすべて 0 です。同名の行は `CACHE STATS` にもあるので、2 つの場合は `cache_enabled` で見分けます。HTTP の `/info` も同じキー名を使います。`ann_index_bytes` は ANN インデックス自身のメモリ、`ann_stash_bytes` はそのうち置き換えられたベクトルの古い行を次の再構築まで持っている部分で、インデックスが無ければどちらも 0 です。`memory_limit_bytes` は `memory.limit_mb` をバイトにした値で、上限が無ければ 0 です。`memory_limited` は、その上限でデータを増やす書き込みを拒否している間 1 になります。`cmdstat_<group>` の行はコマンドグループごとの呼び出し数と失敗数で、呼び出し数の合計は `total_commands_processed` に、失敗数の合計は `failed_commands` に一致します。HTTP の `/info` と `/metrics` も同じグループを報告します。`wal_replay_records_skipped` は復旧が復元できなかった WAL レコードの累計で、[persistence.md](./persistence.md) で説明します。`deleted_items` は削除済みリストにある ID の数、`deleted_item_events_dropped` はアイテムがそのリストにあったために捨てたイベントの数で、サーバーの起動時または直前の `DUMP LOAD` から数えます。リストと違い、この数はスナップショットに保存されません。`total_events` は、コンテキストの状態を変えたイベントの数です。何も変えなかったイベントと、重複除去の時間窓で捨てたイベントは含みません。`metadata_items` は、メタデータのマップを保存しているアイテムの数です。ペアなしの `METASET` でマップを空にしたアイテムも、`ITEMDEL` で消すまでは数えます。

`# Maintenance` セクションは、共起インデックスとスナップショットのバックグラウンド処理を報告します。HTTP の `/info` は同じ値を `maintenance` オブジェクトで、`/metrics` は `nvecd_decay_*`、`nvecd_cooccurrence_*`、`nvecd_context*`、`nvecd_snapshot_last_*` の系列で報告します。INFO のキーとメトリクスの対応は [http-api.md](./http-api.md#メトリクス) の表にあります。

| 行 | 意味 |
|---|---|
| `decay_runs` | 起動以降に適用した、係数が 1 未満の減衰の回数。停止後の追い付きは 1 回と数え、WAL から再生した減衰も数えます |
| `decay_last_duration_ms` | 直近の減衰がインデックスを排他的に握っていた時間。読み手が待たされた最長の時間にあたります |
| `decay_last_timestamp` | 直近の減衰の Unix 時刻。一度も減衰していなければ 0 |
| `cooccurrence_pairs` | 保存されている有向の辺の数。掃除がまだ消していない閾値未満の辺も含むので、ペア 1 組は 2 と数えます |
| `cooccurrence_sweep_passes` | バックグラウンドの掃除がインデックスを 1 周し終えた回数 |
| `cooccurrence_sweep_removed` | 掃除が消した辺の数 |
| `contexts_evicted` | `events.max_contexts` で追い出したコンテキストの数 |
| `context_states_evicted` | `events.context_buffer_size` で捨てた状態の数 |
| `snapshot_last_size_bytes` | 直近に成功したスナップショットの大きさ。まだなければ 0 |
| `snapshot_last_duration_ms` | そのスナップショットにかかった時間 |

書き込みの合間に掃除が 1 周を終えられないと、`cooccurrence_sweep_passes` が進まないまま `cooccurrence_pairs` が増え続けます。閾値未満の値は結果に返らないので、検索結果には影響せず、遅れるのはメモリの回収だけです。

`# Replication` セクションは `REPLICATION STATUS` が返すものと同じ内容で、プライマリでは接続中のレプリカごとに `replica<N>:` の行が付きます。レプリケーションの無いサーバーは、リンクの無いプライマリとして、WAL のシーケンス（WAL が無ければ 0）とともに報告します。各キーは [replication.md](./replication.md#監視) で説明します。

### `CONFIG`

```text
CONFIG HELP [path]
CONFIG SHOW [path]
CONFIG VERIFY <filepath>
```

`CONFIG HELP` はパスなしで設定セクションの一覧を、パスありでそのキーの型、既定値、許容値、説明を表示します。

```text
> CONFIG HELP similarity.index_type
+OK
similarity.index_type

Type: string (enum)
Default: "flat"
Allowed values:
  - "hnsw"
  - "ivf"
  - "flat"
Description: ANN index type: hnsw, ivf, or flat (brute-force)
END
```

`CONFIG SHOW` は稼働中の設定を YAML で表示し、1 セクションに絞ることもできます。`security.requirepass` と `replication.password` は `***` に伏せられ、その隣に派生値の `security.auth_enabled` フラグが表示されます。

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

`CONFIG VERIFY` は設定ファイルを適用せずに読み込んで検証します。引数がなければ `CONFIG VERIFY requires 1 argument: <filepath>` です。パスは稼働中の設定ファイルがあったディレクトリの内側で解決され、設定ファイルなしで起動したサーバーの場合はスナップショットディレクトリの内側で解決されます。そのルートの外側に解決されるパス、存在しないパス、開けないパスはすべて同じメッセージで拒否されるため、このコマンドは周囲のファイルシステムについて何も答えません。

```text
> CONFIG VERIFY /etc/passwd
ERROR NOPERM Configuration file is not accessible
```

### `DUMP`

```text
DUMP SAVE [filepath]
DUMP LOAD <filepath>
DUMP VERIFY <filepath>
DUMP INFO <filepath>
DUMP STATUS
```

`<filepath>` はすべて `snapshot.dir` の内側で解決され、そこから逃げ出すパスは `ERROR ARG Invalid filepath: path traversal detected` で拒否されます。パスを省略できるのは `DUMP SAVE` だけで、その場合は `snapshot.default_filename` に書き込み、これも同じ検証を通ります。パスのない `LOAD`、`VERIFY`、`INFO` は `DUMP <S> requires 1 argument: <filepath>` で拒否されます。

`DUMP LOAD`、`DUMP VERIFY`、`DUMP INFO` は下層で起きたことを解決済みのパスを含む 1 つのメッセージに包むため、ファイルが存在しない場合と壊れている場合はメッセージの形ではなく理由の側で区別します。

`DUMP SAVE` の応答は `snapshot.mode` によって異なり、その違いは言い回しではなく永続性の保証そのものです。`fork` モードではファイルはまだ読めません。

```text
> DUMP SAVE
OK DUMP_SAVE_STARTED /var/lib/nvecd/snapshots/nvecd.nvec
```

`lock` モードでは応答が届いた時点でファイルは完成しています。

```text
> DUMP SAVE
OK DUMP_SAVED /var/lib/nvecd/snapshots/nvecd.nvec
```

`DUMP STATUS` はバックグラウンドの書き込みプロセスを報告します。fork によるスナップショットはすべてここを通ります。`fork` モードの `DUMP SAVE`、スナップショットスケジューラ、減衰保守のスナップショットがそれで、`snapshot.mode: lock` でも自動スナップショットや保守スナップショットが表示されることがあります。`lock` モードの `DUMP SAVE` が表示されることはありません。まだ何も動いていないときのフィールドは `status: idle` だけで、他の 3 状態はパスと時刻を、失敗はさらにメッセージを運びます。

```text
> DUMP STATUS
OK DUMP_STATUS
status: completed
filepath: /var/lib/nvecd/snapshots/nvecd.nvec
start_time: 1788427643
end_time: 1788427643
file_size: 465
END
```

`in_progress` 状態は `pid` を、`failed` 状態は `error` を追加します。`completed` 状態は `file_size` を追加します。公開されたファイルのバイト数で、fork の保存では、親が子の終了を確認した時点で読みます。`start_time` と `end_time` は Unix 秒です。

`fork` モードの `DUMP SAVE` はファイルができる前に応答を返します。バックグラウンドの保存が終わったことを知るには、`status` が `completed` になり、`filepath` が要求したファイルを指すまで `DUMP STATUS` をポーリングし、そのあとで `file_size` を読みます。`failed` なら `error` に理由があります。スナップショットが 1 度でも成功していれば、`INFO` の `snapshot_last_size_bytes` も同じ大きさを報告します。

`DUMP LOAD` は稼働中のストアをスナップショットの内容で置き換え、ANN インデックスを再構築し、キャッシュを消去します。WAL を設定している場合は、そのスナップショットを復旧の基点にし、読み込み前の WAL の末尾を破棄します。WAL がない場合、再起動時の復旧は通常どおり更新時刻が最も新しいスナップショットを選びます。`DUMP VERIFY` は読み込まずに整合性を検査します。`DUMP INFO` はヘッダを読みます。`version` はサーバーのバージョンではなくスナップショットファイル形式のバージョンで、`timestamp` はスナップショットを書いた時刻を Unix 秒で表します。空のサーバから始めた例です。

```text
> VECSET item1 0.1 0.2 0.3 0.4
OK VECSET

> EVENT user_alice ADD item1 100
OK EVENT

> DUMP SAVE nvecd.nvec
OK DUMP_SAVE_STARTED /var/lib/nvecd/snapshots/nvecd.nvec

> DUMP INFO nvecd.nvec
OK DUMP_INFO /var/lib/nvecd/snapshots/nvecd.nvec
version: 3
stores: 6
flags: 16
file_size: 465
timestamp: 1795872917
has_statistics: false
END

> DUMP VERIFY nvecd.nvec
OK DUMP_VERIFIED /var/lib/nvecd/snapshots/nvecd.nvec

> DUMP LOAD nvecd.nvec
OK DUMP_LOADED /var/lib/nvecd/snapshots/nvecd.nvec
```

`lock` モードの保存がストアを掴んでいる間は、`EVENT`、`VECSET`、`VECDEL`、`METASET`、`ITEMDEL`、`CTXDEL` が `ERROR READONLY Snapshot in progress` で拒否されます。読み込みの反映中は、これらに加えて `SIM`、`SIMV`、`REC`、`TOP`、`CTXGET` が `ERROR LOADING Snapshot load in progress` で拒否されます。診断コマンドと管理コマンドは動き続け、競合はそれぞれが報告します。受け付けた書き込みの WAL 追記が失敗すると、サーバーはフェイルストップ状態に入り、再起動するまで同じ 6 つの書き込みを `ERROR PERSISTENCE Writes are refused until restart` で拒否します。仕組みは [persistence.md](./persistence.md) で扱います。

### `REPLICATION`

```text
REPLICATION STATUS
REPLICATION FOLLOW <host> <port> [DISCARD]
REPLICATION PROMOTE [FORCE]
REPLICATION HANDOVER <host> <port> <timeout_ms>
```

プライマリとレプリカの組の中で、このノードの役割を操作します。各サブコマンドをいつ使い、その後に何が起きるかは [replication.md](./replication.md) で説明します。

| サブコマンド | 応答 |
|---|---|
| `STATUS` | `OK REPLICATION_STATUS` の後に、`INFO` で説明する `# Replication` セクションと `END` |
| `FOLLOW <host> <port> [DISCARD]` | `OK REPLICATION_FOLLOWING source=<host>:<port> sync=<continue\|fullsync>`。ノードは、レプリケーションのリスナーが `<host>:<port>` にあるプライマリのレプリカになる |
| `PROMOTE [FORCE]` | `OK REPLICATION_PROMOTED replication_history_id=<id> first_sequence=<n>`。レプリカが新しい履歴のプライマリになる |
| `HANDOVER <host> <port> <timeout_ms>` | `OK REPLICATION_HANDED_OVER final_sequence=<n> primary=<host>:<port> follow_blocked=<true\|false>`。`follow_blocked` は必ず付き、このノードが新しいプライマリのバージョンをフォローできないときに `true` になる（ハンドオーバー自体は成功している） |

`<host>` は空白を含まない 1 から 255 バイトの印字可能な ASCII、`<port>` は 1 から 65535 の 10 進数、`<timeout_ms>` は 1 から 600000 の 10 進数で、他の何より先に検査し、それぞれ `Invalid host: <v> (must be 1 to 255 printable ASCII bytes)`、`Invalid port: <v> (must be 1 to 65535)`、`Invalid timeout_ms: <v> (must be 1 to 600000)` で拒否します。`DISCARD` や `FORCE` を置くべき位置に別の語があると `Invalid REPLICATION FOLLOW option: <t>` または `Invalid REPLICATION PROMOTE option: <t>` で、余分な引数はそのサブコマンド固有の引数の個数の文言で拒否されます。`DISCARD` と `FORCE` は大文字小文字を区別しません。`STATUS` は読み取りコマンドで、残りの 3 つは管理コマンドです。

`wal.enabled` と `wal.include_vectors` が有効でないノードは、`STATUS` にはリンクも `replica<N>:` の行も無いプライマリを返し、`FOLLOW`、`PROMOTE`、`HANDOVER` には `ERROR CONFLICT replication is not enabled` を返します。役割の変更が実行中に別の変更を送ると `ERROR CONFLICT Role change in progress` で拒否されます。その他の拒否は[エラー応答](#エラー応答)に一覧があります。

### `CACHE`

```text
CACHE STATS
CACHE CLEAR
CACHE ENABLE
CACHE DISABLE
```

`CACHE ENABLE` と `CACHE DISABLE` は実行時変数 `cache.enabled` を設定する短縮形です。この 2 つは `CACHE CLEAR` と同じく書き込み権限を必要とします。

4 つのいずれも、依存先が欠けているときに黙って縮退することはありません。`CACHE STATS` と `CACHE CLEAR` はキャッシュコントローラに触れ、それがない場合は `Cache controller is not initialized` で失敗します。`CACHE ENABLE` と `CACHE DISABLE` はコントローラをまったく参照せず、実行時変数マネージャを経由するため、それがない場合は `Runtime variable manager is not initialized` で失敗します。

```text
> CACHE CLEAR
OK CACHE_CLEARED

> CACHE DISABLE
OK CACHE_DISABLED

> CACHE ENABLE
OK CACHE_ENABLED
```

`CACHE STATS` は `END` 終端のブロックです。

```text
> CACHE STATS
OK CACHE_STATS
cache_enabled: 1
cache_entries: 0
cache_memory_bytes: 0
cache_memory_mb: 0.00
min_query_cost_ms: 10.00
ttl_sec: 3600
compression_enabled: 1
eviction_batch_size: 10
max_memory_mb: 32
total_queries: 9
cache_hits: 0
cache_misses: 9
cache_misses_invalidated: 0
cache_misses_not_found: 9
cache_hit_rate: 0.0000
evictions: 0
ttl_expirations: 0
avg_hit_latency_ms: 0.000
avg_miss_latency_ms: 0.000
total_time_saved_ms: 0.00
END
```

フラグは `0` または `1` で出力します。`cache_memory_mb` は `cache_memory_bytes` をメガバイトにした値、`max_memory_mb` は設定された上限 `cache.max_memory_mb` です。`INFO` の `# Cache` セクションの行は、これらのうち同名のもので、`GET /cache/stats` は全部を同じキーで返します。各カウンタの意味は [caching.md](./caching.md) で説明します。

### `DEBUG`

```text
DEBUG ON
DEBUG OFF
```

デバッグモードはそれを発行した接続の性質であってサーバーの性質ではなく、接続が閉じると失われます。

```text
> DEBUG ON
OK DEBUG_ON
```

有効な間は、すべての `SIM`、`SIMV`、`REC`、`TOP` の応答が `END` 行の前に追加のブロックを運びます。

```text
> SIM item1 3 mode=vectors
OK RESULTS 0
# DEBUG 4
mode: vectors
query_time_us: 2
candidates: 0
results: 0
END
```

`# DEBUG 4` は続くフィールド数を表します。`mode` は検索モード（`SIMV` では `vectors`、`TOP` では `popularity`）、`candidates` は `min_score=` を適用する前の結果数、`results` は適用後の数です。`explore=` を付けた `REC` では、どちらも探索枠を取った後に残る主結果の行を数え、`# EXPLORE` の行は数えません。キャッシュヒット時の `query_time_us` は `0` です。この計測が対象とするのは、ヒットが置き換えた検索そのものだからです。

`DEBUG OFF` で無効に戻します。

```text
> DEBUG OFF
OK DEBUG_OFF
```

### 実行時変数

```text
SET <variable> <value>
GET <variable>
SHOW VARIABLES [LIKE <pattern>]
```

`SET` は `OK SET` を返し、`GET` はその変数 1 行だけの `SHOW VARIABLES` 形式の応答を返します。変更可能な変数は `logging.level`、`logging.json`、`cache.enabled`、`cache.min_query_cost_ms`、`cache.ttl_sec`、`replication.wal_retain_mb`、`replication.max_lag_mb`、`memory.limit_mb` の 8 つだけで、既知のその他の変数は読み取れますが書き込みは拒否されます。未知の変数への `GET` と `SET` は `ERROR NOTFOUND` を返します。

```text
> SET cache.ttl_sec 600
OK SET

> GET cache.enabled
OK VARIABLES 1
cache.enabled: true (mutable)
END

> SET vectors.index_presize_dimension 8
ERROR ARG Variable 'vectors.index_presize_dimension' is immutable (requires restart)

> GET nosuch
ERROR NOTFOUND Unknown variable: nosuch
```

真偽値は `true`／`false`、`on`／`off`、`yes`／`no`、`1`／`0` を ASCII の大文字小文字を問わず受け付け、保存されるのは `true` または `false` の正規形です。それ以外は [エラー応答](#エラー応答) にある真偽値用の文言で拒否されます。整数の変数は 10 進数の数字だけを取り、整数でない値も範囲外の値と同じ文言になります。たとえば `Invalid memory.limit_mb: 99999999 (must be 0 to 16777216)` です。`cache.ttl_sec` と `cache.min_query_cost_ms` は `(must be 0 or greater)`、`logging.level` は許される語を並べます。

`SHOW VARIABLES` は `OK VARIABLES <n>` に続けて、変数ごとに `<name>: <value> (mutable|immutable)` の行を名前順に返し、最後に `END` を返します。`LIKE` は名前全体と照合します。`%` は空を含む任意の文字列に、`_` はちょうど 1 文字に一致し、エスケープ文字はありません。英字は ASCII の大文字と小文字を区別せずに照合します。`cache.%` は `cache.` の変数を、`%ttl%` は名前に `ttl` を含むすべての変数を列挙します。`cache` のようにワイルドカードを含まないパターンは、ちょうどその名前の変数にだけ一致します。

```text
> SHOW VARIABLES LIKE cache.%
OK VARIABLES 6
cache.compression_enabled: true (immutable)
cache.enabled: true (mutable)
cache.eviction_batch_size: 10 (immutable)
cache.max_memory_mb: 32 (immutable)
cache.min_query_cost_ms: 10 (mutable)
cache.ttl_sec: 600 (mutable)
END

> SHOW VARIABLES LIKE cache
OK VARIABLES 0
END
```

変数の一覧と可変性は [configuration.md](./configuration.md) にあります。

## エラー応答

すべての失敗は `ERROR <TOKEN> <text>` の 1 行です。トークンはエラーのクラスを表し、テキストは人が読むためのもので変わることがあります。クライアントはトークンで分岐します。レート制限で拒否されたものを含め、拒否されたコマンドもその動詞のグループで `total_commands_processed` と `failed_commands` の両方に計上されるため、運用者がアラートを設定する失敗率が 1 を超えることはありません。ハンドラに届く前に `Request too large`、`Request too large (no newline detected)`、`Worker pool is saturated` で拒否された要求も同じく、その動詞のグループで計上されます。レート制限によるものを含むこうした拒否と、パスワードがないか間違っていたための拒否は、理由ごとの `requests_refused_*` の行にも数えます（[性能](./performance.md#info) を参照してください）。

トークンの集合は閉じており、すべてのエラーはそのうちちょうど 1 つを持ちます。

| トークン | 意味 |
|---|---|
| `ARG` | 値が不正 |
| `SYNTAX` | リクエストの形が不正。未知のコマンド・オプション・フィールド、引数の数の誤りや必須部分の欠落、重複、効果のないオプション、空のリスト要素、引用符の誤りなど |
| `NOTFOUND` | 指定したものが存在しない |
| `GONE` | 恒久的に削除された ID への書き込み |
| `NOAUTH` | 認証が必要 |
| `WRONGPASS` | パスワードが違う |
| `NOPERM` | 許可されていない。ネットワーク ACL、またはサーバーが使ってはならないパス |
| `CONFLICT` | ノードの現在のレプリケーションの役割と衝突する |
| `SNAPSHOT_BUSY` | スナップショットの操作がすでに実行中 |
| `CORRUPT` | 指定したファイル（スナップショット、設定）が使えない |
| `TOOLARGE` | リクエストがサイズの上限を超えた |
| `RATELIMIT` | レート制限に達した |
| `LOADING` | スナップショットを読み込み中 |
| `READONLY` | 書き込みを一時的に拒否している。レプリカ、役割の変更中、lock モードのスナップショット |
| `PERSISTENCE` | 永続化に失敗した。再起動まで書き込みを拒否する |
| `NOMEMORY` | メモリ上限に達した |
| `SERVER_BUSY` | 接続数またはワーカーの余力が尽きた |
| `SHUTDOWN` | サーバーがシャットダウン中 |
| `INTERNAL` | それ以外 |

各トークンの HTTP ステータスは [HTTP API](./http-api.md#エラーコード)にあります。以下の行はメッセージのテキストで引きます。行が大文字のトークン（`NOAUTH`、`WRONGPASS`、`NOPERM`、`LOADING`、`READONLY`、`PERSISTENCE`、`NOMEMORY`、`SERVER_BUSY`、`SHUTDOWN`、`SNAPSHOT_BUSY`、`RATELIMIT`、`CONFLICT`）で始まる場合、その語がトークンです。それ以外の行は、原因に合う意味のトークンに続けて送られます。

| メッセージ | 原因 |
|---|---|
| `Empty command` | 空白やタブだけの行（何も含まない空行は応答なしで読み飛ばす） |
| `Command must be a single line` | CR または LF が行中にある |
| `Command must not contain embedded NUL bytes` | リクエストに NUL バイトがある |
| `Unknown command: <NAME>` | 先頭トークンが未知 |
| `Request too large` | `performance.max_query_bytes` 超過、またはリアクタの共有バッファ予算の枯渇 |
| `Request too large (no newline detected)` | 改行が届く前に上限に達した |
| `Worker pool is saturated` | ワーカープールがリクエストを受け付けられなかった |
| `Rate limit exceeded` | TCP クライアントのアドレスが `api.rate_limiting` の上限を超えた。Unix ソケット接続は対象外 |
| `Internal server error` | 処理中のリクエストが予期しない例外を送出した |
| `NOAUTH Authentication required` | 未認証接続での書き込み／管理コマンド |
| `WRONGPASS Invalid password` | `AUTH` のパスワード誤り |
| `NOPERM Access denied by network.allow_cidrs` | `network.allow_cidrs` の外のアドレスからの接続。接続の受け付け時に 1 度だけ送り、サーバーは接続を閉じる |
| `SERVER_BUSY Too many connections (performance.max_connections)` | `performance.max_connections` を超える接続。TCP・Unix ソケット・HTTP の接続を合わせて数える。1 度だけ、可能な範囲で送り、サーバーは接続を閉じる |
| `SERVER_BUSY Too many connections from this address (performance.max_connections_per_ip)` | 1 つのアドレスからの接続が `performance.max_connections_per_ip` を超えた場合。そのアドレスの TCP と HTTP の接続を合わせて数える。同じ方法で送って閉じる |
| `LOADING Snapshot load in progress` | `DUMP LOAD` が反映中 |
| `READONLY Snapshot in progress` | `lock` モードの `DUMP SAVE` がストアを掴んでいる間の `EVENT`、`VECSET`、`VECDEL`、`METASET`、`ITEMDEL`、`CTXDEL` |
| `PERSISTENCE Writes are refused until restart` | WAL 追記の失敗後の同じ書き込み。再起動でしか解除されない |
| `READONLY Replica; writes go to the primary` | レプリカでの同じ 6 つの書き込み。サーバーは応答の後に接続を閉じる。書き込みはプライマリへ再送できる |
| `READONLY Role change in progress` | `REPLICATION` コマンドかハンドオーバーが役割を握っている間の、同じ 6 つの書き込み、`DUMP SAVE`、`DUMP LOAD`。何も適用されていないので再送できる |
| `CONFLICT DUMP LOAD is not allowed on a replica` | レプリカでの `DUMP LOAD` |
| `NOMEMORY Memory limit reached; delete data or raise memory.limit_mb` | 常駐メモリ量が `memory.limit_mb` 以上の間の `EVENT ADD`、`EVENT SET`、`VECSET`、`METASET`。削除と読み取りは処理される |
| `AUTH requires 1 argument: <password>` | 区切りの後に何もない `AUTH` |
| `EVENT requires at least 3 arguments: <ctx> <type> <id> [<score>]` | `EVENT` の引数個数 |
| `EVENT ADD requires 4-5 arguments: <ctx> ADD <id> <score> [timestamp=<value>]` | `EVENT ADD` の引数個数 |
| `EVENT SET requires 4-5 arguments: <ctx> SET <id> <score> [timestamp=<value>]` | `EVENT SET` の引数個数 |
| `EVENT DEL requires 3-4 arguments: <ctx> DEL <id> [timestamp=<value>]` | `EVENT DEL` の引数個数 |
| `Invalid type value: <T> (must be ADD, SET or DEL)` | `EVENT` の type が、大文字小文字を問わず `ADD`、`SET`、`DEL` のどれでもない（綴りはクライアントが書いたまま） |
| `Score must be in range [0, 100], got <n>` | イベントスコアが範囲外 |
| `Invalid integer: <t>` | 10 進の整数として読めない整数トークン（小数のスコアや `top_k` など） |
| `Invalid timestamp value: <v>` | `timestamp=` が 64 ビットに収まる符号なし 10 進数字でない |
| `Invalid EVENT option: <t>` | スコアの後（`DEL` では ID の後）のトークンが `timestamp=` でない |
| `Context cannot be empty` ／ `ID cannot be empty` | `EVENT` のコンテキストまたはアイテム ID が空 |
| `Context must not contain whitespace or control characters` | `EVENT`、`CTXDEL`、`REC` のコンテキストに `0x20` 以下のバイトか `0x7F` が含まれる |
| `ID must not contain whitespace or control characters` | 同じ規則を、`EVENT` のアイテム ID、`VECSET`、`VECDEL`、`METASET`、`ITEMDEL`、`SIM` の ID、`exclude=` の各要素に適用 |
| `VECSET requires at least 2 arguments: <id> <floats>` | `VECSET` の引数個数 |
| `Invalid float: <t>` | 数値として読めない浮動小数点トークン（末尾に余分な文字が付いたもの（16 進表記を含む）、`nan` や `inf` などの非有限の綴り、浮動小数点の範囲を超える大きさ） |
| `ID cannot be empty` | アイテム ID が空の `VECSET` |
| `Vector cannot be empty` | 成分のない `VECSET` |
| `Vector dimension exceeds maximum of <n>` | ストアの上限を超える `VECSET` |
| `Vector dimension mismatch: expected <n>, got <m>` | `VECSET` の次元 |
| `Vector norm must be finite` | 成分は有限だがノルムが浮動小数点の範囲を超える `VECSET` |
| `Query vector cannot be empty` | 成分のない `SIMV` |
| `Query vector components must be finite` | `SIMV` のクエリベクトルに非有限の成分がある |
| `Query vector norm must be finite and non-zero` | `SIMV` のクエリベクトルのノルムが使えない |
| `Query vector dimension mismatch: expected <n>, got <m>` | `SIMV` の次元 |
| `VECDEL requires 1 argument: <id>` | `VECDEL` の引数個数 |
| `ITEMDEL requires 1 argument: <id>` | `ITEMDEL` の引数個数 |
| `CTXDEL requires 1 argument: <ctx>` | `CTXDEL` の引数個数 |
| `CTXGET requires 1 argument: <ctx>` | `CTXGET` の引数個数 |
| `Item is deleted: <id>` | `ITEMDEL` で削除した ID への `VECSET` または `METASET` |
| `METASET requires at least 1 argument: <id> [<key:value[,key:value...]>]` | ID のない `METASET` |
| `METASET takes at most 2 arguments: <id> [<key:value[,key:value...]>]` | ID と組のトークン 1 個を超える `METASET`（値の中の引用符なしの空白など） |
| `METASET accepts only key:value pairs, got <key> with a comparison or in(...) value` | `>`、`<`、`>=`、`<=`、`!=`、`in(...)` を使った `METASET` の組 |
| `metadata contains an empty pair` | `k:1,,j:2` のように空のエントリを含む `METASET` の組の並び |
| `Duplicate metadata key: <key>` | 同じキーを 2 回書いた `METASET` |
| `Metadata keys must be non-empty with no whitespace, control character, ',' or filter operator (: = < > !)` | `filter=` の条件で指定できない `METASET` のキー |
| `SIM requires at least 2 arguments: <id> <top_k>` | `SIM` の引数個数 |
| `SIMV requires at least 2 arguments: <top_k> <floats>` | `SIMV` の引数個数（`top_k` の後ろのトークンがすべてオプションだった場合を含む） |
| `REC requires at least 2 arguments: <ctx> <top_k>` | `REC` の引数個数 |
| `TOP requires at least 1 argument: <top_k>` | `TOP` の引数個数 |
| `top_k must be positive, got <n>` | `top_k` が正でない |
| `top_k <n> exceeds maximum allowed: <m>` | `top_k` が `similarity.max_top_k` 超過（値の大きさを問わない） |
| `Invalid mode value: <v> (must be events, vectors or fusion)` | モードが未知 |
| `Invalid <name> value: <v> (must be true, false, on, off, yes, no, 1 or 0)` | `adaptive=`、`exclude_seen=`、`explain=` の値が真偽値の綴りでない |
| `Invalid SIM option: <t>` ／ `Invalid SIMV option: <t>` ／ `Invalid REC option: <t>` ／ `Invalid TOP option: <t>` | オプショントークンが未知、またはそのコマンドが取らないオプション（`TOP` の `min_score=`・`mode=`・`adaptive=`、`REC` 以外の `max_seeds=`・`exclude_seen=`・`explore=`、`SIMV` と `TOP` の `events_norm=`・`fusion_method=`） |
| `Duplicate SIM option: <name>` ／ `Duplicate SIMV option: <name>` ／ `Duplicate REC option: <name>` ／ `Duplicate TOP option: <name>` | 同じオプションを複数回書いた。`<name>` は小文字のオプション名 |
| `adaptive= applies only to mode=fusion` | 実効モードが `events` または `vectors` の検索での `adaptive=` |
| `events_norm= applies only to mode=events or mode=fusion` | 実効モードが `vectors` の検索での `events_norm=` |
| `fusion_method= applies only to mode=fusion` | 実効モードが `events` または `vectors` の検索での `fusion_method=` |
| `exclude contains an empty ID` | `a\|\|b` のように空の要素を含む `exclude=` のリスト、または `exclude=""` |
| `exclude accepts at most 10000 IDs, got <n>` | 10000 件を超える `exclude=` のリスト（重複を畳む前の件数で数える） |
| `Invalid diversify value: <v> (expected <field>:<n>)` | `diversify=` に `:` がない、フィールドが空、フィールドに `,`・`:`・`=`・`<`・`>`・`!` を含む、または上限が整数でない |
| `diversify limit <n> is out of range (1 to <m>)` | `diversify=` の上限が 1 未満、または `similarity.max_top_k` 超過 |
| `Invalid max_seeds value: <v> (must be between 1 and 10000)` | `max_seeds=` が 1 から 10000 の整数でない |
| `Invalid events_norm value: <v> (must be none or popularity)` | `events_norm=` の値が `none` でも `popularity` でもない |
| `Invalid fusion_method value: <v> (must be linear or rrf)` | `fusion_method=` の値が `linear` でも `rrf` でもない |
| `Invalid explore value: <v> (expected <ratio>:<max_popularity>)` | `explore=` が 1 つの `:` で区切った 2 つの有限な 10 進数でない |
| `explore ratio <v> is out of range (0 to 1)` | `explore=` の ratio が 0 未満、または 1 超過 |
| `explore max_popularity <v> is out of range (0 or greater)` | `explore=` の max_popularity が 0 未満 |
| `explore max_popularity exceeds the finite float range` | `explore=` の max_popularity が float の最大値を超える |
| `candidate_limit option is not supported` | `candidate_limit=` |
| `explain option is not supported` | `SIMV` または `TOP` の `explain=` |
| `Invalid filter condition: <pair>` | `filter=` の条件が不正 |
| `filter contains an empty condition` | `a:1,,b:2` や末尾の `,` のように空の条件を含む `filter=` のリスト |
| `in() contains an empty value` | `in(a\|\|b)` のように空の要素を含む `in(...)` または `nin(...)` |
| `Unexpected text after quoted value` | 閉じ引用符の後ろが、トークンの終わり、`,`、`\|`、`)` のいずれでもない |
| `Unterminated quoted value` | 行の終わりで引用符が閉じていない |
| `Invalid escape in quoted value` | 引用符の中のバックスラッシュの後ろが `"` でも `\` でもない |
| `Quoted value is not allowed here` | `METASET` のキーまたは `filter=` のフィールドの位置で引用符を開いた |
| `INFO takes no arguments` | 後ろにトークンが続く `INFO` |
| `CONFIG requires subcommand: HELP\|SHOW\|VERIFY` | `CONFIG` の引数個数 |
| `Unknown CONFIG subcommand: <S>` | `CONFIG` のサブコマンドが未知 |
| `CONFIG <S> takes at most 1 argument: [path]` | パスが 2 つ以上続く `CONFIG` サブコマンド |
| `Configuration path not found: <path>` | スキーマが定義していないパスへの `CONFIG HELP` |
| `CONFIG VERIFY requires 1 argument: <filepath>` | 引数のない `CONFIG VERIFY` |
| `Configuration file is not accessible` | `CONFIG VERIFY` のパスが許可ルート外、存在しない、または読めない |
| `Configuration validation failed: <reason>` | 読み込めないファイルへの `CONFIG VERIFY`。スキーマの範囲を外れた値は `Invalid <key>: <v> (must be <lo> to <hi>)` または `(must be <lo> or greater)`、許される語を外れた値は `Invalid <key> value: <v> (must be a, b or c)` で、それ以外のスキーマ違反は末尾に ` (see CONFIG HELP <path> for the allowed values)` が付く |
| `DUMP requires subcommand: SAVE\|LOAD\|VERIFY\|INFO\|STATUS` | `DUMP` の引数個数 |
| `Unknown DUMP subcommand: <S>` | `DUMP` のサブコマンドが未知 |
| `DUMP <S> takes at most 1 argument: <filepath>` | パスが 2 つ以上続く `DUMP` サブコマンド |
| `DUMP STATUS takes no arguments` | 後ろにトークンが続く `DUMP STATUS` |
| `DUMP LOAD requires 1 argument: <filepath>` | 引数のない `DUMP LOAD` |
| `DUMP VERIFY requires 1 argument: <filepath>` | 引数のない `DUMP VERIFY` |
| `DUMP INFO requires 1 argument: <filepath>` | 引数のない `DUMP INFO` |
| `Invalid filepath: must not contain whitespace or control characters` | `0x20` 以下または `0x7F` のバイトを含むスナップショットパス |
| `Invalid filepath: path traversal detected` | `..` の要素を含む、または解決すると `snapshot.dir` の外に出るスナップショットパス |
| `Invalid filepath: names the dump directory itself, not a file` | 解決すると `snapshot.dir` そのものになるスナップショットパス |
| `Invalid filepath: snapshot name must end in .nvec or .dmp` | `DUMP SAVE`、または WAL を設定した状態の `DUMP LOAD` で、起動時の復旧が走査しない名前 |
| `Invalid filepath: <reason>` | ファイルシステムが解決できないスナップショットパス |
| `Invalid dump directory: <reason>` | `snapshot.dir` を解決できない |
| `Failed to load snapshot from <path>: <reason>` | `DUMP LOAD` のすべての失敗。整合性の詳細がある場合は括弧で追記される |
| `Context already holds a state for item: <id>` | `DUMP LOAD` の失敗の理由。スナップショットが 1 つの context に同じ item を 2 回持っている |
| `Snapshot verification failed for <path>: <reason>` | `DUMP VERIFY` のすべての失敗。同じ詳細が付くことがある |
| `Failed to read snapshot info from <path>: <reason>` | `DUMP INFO` がヘッダを読めなかった |
| `SNAPSHOT_BUSY Another snapshot is already in progress` | スナップショット操作の実行中に来た 2 つ目の操作。実行中の保存や読み込みの間に来た、どちらのモードの `DUMP LOAD` と `DUMP SAVE` も対象。どのセッションが枠を持っていたかは `snapshot_refused` のログ行にだけ出る |
| `Role change in progress` | `REPLICATION` コマンドか handover が役割を握っている間に primary で出した `DUMP LOAD`。何も読み込まないので、`REPLICATION STATUS` で役割の切り替えが終わったのを確かめてから再送する |
| `Failed to save snapshot to <path>: <reason>` | ファイルを書き込めなかった、または公開できなかった `lock` モードの `DUMP SAVE` |
| `SHUTDOWN Server is shutting down` | シャットダウン開始後に来た `DUMP SAVE`、`DUMP LOAD`、`REPLICATION` コマンドと、シャットダウンに中断された役割の変更 |
| `REPLICATION requires subcommand: STATUS\|FOLLOW\|PROMOTE\|HANDOVER` | `REPLICATION` の引数の数 |
| `Unknown REPLICATION subcommand: <S>` | 未知の `REPLICATION` サブコマンド |
| `REPLICATION FOLLOW requires 2-3 arguments: <host> <port> [DISCARD]` | `REPLICATION FOLLOW` の引数の数 |
| `REPLICATION HANDOVER requires 3 arguments: <host> <port> <timeout_ms>` | `REPLICATION HANDOVER` の引数の数 |
| `REPLICATION STATUS takes no arguments` | 後ろにトークンのある `REPLICATION STATUS` |
| `REPLICATION FOLLOW takes at most 3 arguments: <host> <port> [DISCARD]` | 引数が 3 個を超える `REPLICATION FOLLOW` |
| `REPLICATION PROMOTE takes at most 1 argument: [FORCE]` | 引数が 1 個を超える `REPLICATION PROMOTE` |
| `REPLICATION HANDOVER takes at most 3 arguments: <host> <port> <timeout_ms>` | 引数が 3 個を超える `REPLICATION HANDOVER` |
| `Invalid REPLICATION FOLLOW option: <t>` | ポートの後ろが `DISCARD` 以外の語 |
| `Invalid REPLICATION PROMOTE option: <t>` | `FORCE` 以外の語 |
| `Invalid host: <v> (must be 1 to 255 printable ASCII bytes)` | 空、255 バイト超、または印字可能な ASCII 以外のバイトを含む `REPLICATION FOLLOW`・`HANDOVER` のホスト |
| `Invalid port: <v> (must be 1 to 65535)` | 1 から 65535 の 10 進数でないポート |
| `Invalid timeout_ms: <v> (must be 1 to 600000)` | 1 から 600000 の 10 進数でない `REPLICATION HANDOVER` のタイムアウト |
| `replication is not enabled` | `wal.enabled` と `wal.include_vectors` が有効でないサーバーでの `REPLICATION FOLLOW`、`PROMOTE`、`HANDOVER` |
| `Role change in progress` | 別の `REPLICATION` コマンドの実行中に送った `REPLICATION` コマンド |
| `cannot change role: <reason>` | 耐久性の失敗を確定している（`durability failed`）、`lock` モードで保存している（`snapshot in progress`）、プライマリとしてスナップショットを読み込んでいる（`loading`）ために拒否された `FOLLOW`・`PROMOTE`・`HANDOVER`、または状態ファイルを書けなかった `FOLLOW` |
| `cannot connect: <detail>` | `FOLLOW` がプライマリのレプリケーション用リスナーに届かなかった |
| `follow refused: <code>` | プライマリが `FOLLOW` を拒否した。`<code>` は [replication.md](./replication.md#リンクが失敗したとき) の拒否コードのいずれか |
| `cannot follow self` | このサーバー自身のリスナーを指定した `FOLLOW` |
| `already primary` | プライマリでの `PROMOTE` |
| `handover unresolved; promote <host>:<port> or use FORCE` | ハンドオーバーで unresolved になったノードでの `FORCE` なしの `PROMOTE` |
| `cannot promote: loading` | 全体同期を取り込んでいる、または取り込みが中断されたレプリカでの `PROMOTE` |
| `cannot promote: <reason>` | WAL の同期か状態ファイルの書き込みに失敗した `PROMOTE` |
| `not primary` | レプリカでの `HANDOVER` |
| `handover target is not a streaming replica` | そのアドレスとポートに `state=streaming` のレプリカをプライマリが持っていない `HANDOVER` |
| `handover timed out; still primary` | 移行先が `<timeout_ms>` の間に最終シーケンスを確認応答しなかった |
| `handover rejected: <code>; still primary` | 移行先がプライマリになるのを拒否した。`<code>` は `not_following`、`position_mismatch`、`loading`、`durability_failed`、`window_exceeded` のいずれか |
| `handover failed: <reason>; still primary` | ハンドオーバーの途中で、プライマリが WAL を永続化できなかったか、状態ファイルを書けなかった |
| `handover unresolved; this node is now a replica` | 移行先が時間内に昇格へ応答しなかった。このノードは移行先をフォローしている |
| `CACHE requires subcommand: STATS\|CLEAR\|ENABLE\|DISABLE` | `CACHE` の引数個数 |
| `Unknown CACHE subcommand: <S>` | `CACHE` のサブコマンドが未知 |
| `CACHE <S> takes no arguments` | 後ろにトークンが続く `CACHE` サブコマンド |
| `Cache controller is not initialized` | キャッシュコントローラのないサーバーでの `CACHE STATS` または `CACHE CLEAR` |
| `Runtime variable manager is not initialized` | 変数マネージャがない状態での `CACHE ENABLE` または `CACHE DISABLE` |
| `DEBUG requires 1 argument: ON\|OFF` | `DEBUG` の引数個数 |
| `Invalid DEBUG value: <A> (must be ON or OFF)` | `DEBUG` の引数が `ON` でも `OFF` でもない |
| `SET requires 2 arguments: <variable_name> <value>` | `SET` の引数個数 |
| `GET requires 1 argument: <variable_name>` | `GET` の引数個数 |
| `SHOW requires subcommand: VARIABLES` | `SHOW` の引数個数 |
| `Unknown SHOW subcommand: <S>` | `SHOW` の後が `VARIABLES` でない |
| `SHOW VARIABLES takes at most 2 arguments: [LIKE <pattern>]` | 後ろが 1 つの `LIKE <pattern>` でない `SHOW VARIABLES` |
| `Unknown variable: <name>` | 実行時変数が未知 |
| `Variable '<name>' is immutable (requires restart)` | 変更不可の変数への書き込み |
| `Invalid <name> value: <v> (must be true, false, on, off, yes, no, 1 or 0)` | 真偽値の変数への、それ以外の綴りでの `SET` |
| `Invalid <name>: <v> (must be 0 to <max>)` | 整数でない値、または範囲外の値での `replication.wal_retain_mb`、`replication.max_lag_mb`、`memory.limit_mb` の `SET`。たとえば `Invalid memory.limit_mb: 99999999 (must be 0 to 16777216)` |
| `Invalid <name>: <v> (must be 0 or greater)` | 数値でない値、または負の値での `cache.ttl_sec`、`cache.min_query_cost_ms` の `SET` |
| `Invalid logging.level value: <v> (must be trace, debug, info, warn or error)` | 未知のレベルでの `SET logging.level` |

エラーコードはモジュールごとに区切られています。1000〜1999 は設定、2000〜2999 はイベント処理、3000〜3999 はコマンド解析、4000〜4999 はベクトルと類似度、5000〜5999 はストレージとスナップショット、6000〜6999 はネットワークとサーバー、7000〜7999 はクライアント、8000〜8999 はキャッシュです。TCP 面が報告するのはメッセージだけで、[HTTP 面](./http-api.md)はコードをステータスに対応付けます。

### サーバーの状態ごとの拒否

サーバーの各状態は、そこに至るどの経路でも、1 つのトークンと 1 つのテキストで拒否されます。HTTP は同じ状態に同じトークンで応答し、ステータスは [HTTP API](./http-api.md#サーバーの状態ごとの拒否)にあります。

| 状態 | 行 |
|---|---|
| 役割の変更中 | `ERROR READONLY Role change in progress` |
| レプリカ | `ERROR READONLY Replica; writes go to the primary`。その後に接続を閉じる |
| `lock` モードのスナップショット | `ERROR READONLY Snapshot in progress` |
| 永続化の失敗 | `ERROR PERSISTENCE Writes are refused until restart` |
| メモリ上限 | `ERROR NOMEMORY Memory limit reached; delete data or raise memory.limit_mb` |
| スナップショットの読み込みの反映中 | `ERROR LOADING Snapshot load in progress` |
| シャットダウン | `ERROR SHUTDOWN Server is shutting down` |
| レプリカでの `DUMP LOAD` | `ERROR CONFLICT DUMP LOAD is not allowed on a replica` |
| 未認証 | `ERROR NOAUTH Authentication required` |
| パスワード誤り | `ERROR WRONGPASS Invalid password` |
| `network.allow_cidrs` の外のアドレス | `ERROR NOPERM Access denied by network.allow_cidrs`。受け付け時に送り、その後に接続を閉じる |
| 接続数の上限 | `ERROR SERVER_BUSY Too many connections (performance.max_connections)` |
| アドレスごとの接続数の上限 | `ERROR SERVER_BUSY Too many connections from this address (performance.max_connections_per_ip)` |
| レート制限 | `ERROR RATELIMIT Rate limit exceeded` |
| スナップショット操作の実行中 | `ERROR SNAPSHOT_BUSY Another snapshot is already in progress` |

受け付け時に拒否した接続には、行を待たずに 1 度だけ書いてから閉じます。相手が読んでいなければ行は失われることがあります。何も適用されていないため、そのまま再送してよいのは `READONLY` だけです。`LOADING` は読み込みが終われば解消します。`PERSISTENCE` と `SHUTDOWN` は、運用者の操作か再起動がなければ解消しません。

## nvecd-cli

`nvecd-cli` は同じプロトコルを話す REPL であり、単発コマンドの実行環境でもあります。接続は TCP のほか、`-s` で Unix ドメインソケットでも行えます。TCP リスナーを無効にした配備では、`-s` が入口になります。

```text
Usage: nvecd-cli [OPTIONS] [--] [COMMAND]
```

| フラグ | 意味 |
|---|---|
| `-h`, `--host HOST` | サーバーのホスト名または IPv4 アドレス（既定値 `127.0.0.1`） |
| `-p`, `--port PORT` | サーバーのポート。1 から 65535（既定値 `11017`） |
| `-s`, `--socket PATH` | サーバーの Unix ドメインソケットのパス（`api.unix_socket.path`）。`-h`、`-p` とは併用できない |
| `--retry N` | 接続を拒否されたとき N 回再試行する（既定値 `0`） |
| `--wait-ready` | サーバーが受け付けるまで最大 100 回再試行する |
| `--password-file FILE` | `AUTH` のパスワードを専用ファイルから読む |
| `--password-env NAME` | `AUTH` のパスワードを環境変数から読む |
| `--raw` | 応答をサーバーが送ったとおりに表示する |
| `--help` | 使い方を表示して終了する |
| `--version` | `nvecd-cli <version>` を表示して終了する |
| `--` | オプションの終わり。以降はすべてコマンド |

未知のフラグは拒否されます。フラグでない最初の引数からコマンドが始まります。そこから先はすべて半角空白 1 個で連結されて 1 つのコマンドとして送られ、プロセスは終了します。コマンドを与えない場合は対話モードに入り、`help` ですべてのコマンドとその全オプションを表示し、`quit` または `exit` で抜けます（どちらも大文字小文字を区別しません）。ヘルプとタブ補完はサーバーのコマンド表から生成されます。`AUTH` の行は readline の履歴に入りません。

`<`、`>`、`|`、`(`、`)` を含む引数は引用符で囲んでください。`nvecd-cli SIM item1 10 'filter=price>10' 'exclude=a|b'`。`--retry N` は試行の間に 3 秒待ちます。`--wait-ready` は `--retry 100`（約 5 分）と同じで、両方を指定した場合は後に書いたほうが有効です。応答は 5 秒待ちます。ただし `DUMP SAVE`、`DUMP LOAD`、`DUMP VERIFY` と、`STATUS` を除くすべての `REPLICATION` サブコマンドは最大 1 時間待ちます。

### 終了ステータス

| ステータス | 意味 |
|---|---|
| `0` | 成功。対話モードでは `quit`、`exit`、入力の終端も含む |
| `1` | サーバーが `ERROR` 応答を返した |
| `2` | 使い方の誤り。未知のフラグ、不正な値、矛盾するオプション、空の引数 |
| `3` | 接続または転送の失敗。対話モードでは、接続が切れて再接続にも失敗した場合 |

エラーはすべて stderr に出力され、stdout には応答だけが出ます。サーバーのエラーは `(error) <TOKEN> <text>` と表示され、使い方の誤りには `nvecd-cli:` が前置されます。

```bash
$ nvecd-cli VECSET item42 0.1 0.2 0.3 0.4
(error) GONE Item is deleted: item42
$ nvecd-cli --port2 7
nvecd-cli: unknown option '--port2' (see nvecd-cli --help)
$ nvecd-cli -p 0 INFO
nvecd-cli: -p: Invalid port: 0 (must be 1 to 65535)
$ nvecd-cli --password-file a --password-env B INFO
nvecd-cli: --password-file and --password-env are mutually exclusive
```

### 出力

応答は読みやすい形に整形されます。検索の応答は `(N results)` に続けて `1) <id> (score: <score>)` の行を表示し、スコアはワイヤで送られた値のまま（小数 4 桁）です。`GET <var>` は値だけを表示し、`OK <WORD>` のステータス応答は `OK ` を除いた語を表示します。ただし `OK DEBUG_ON` と `OK DEBUG_OFF` は `Debug mode enabled` と `Debug mode disabled` を表示します。`--raw` は整形せず、応答を受信したとおりに表示します。エラーは stderr にワイヤの形のまま出ます。

```bash
$ nvecd-cli --raw SIM item1 2
OK RESULTS 2
item7 1.0000
item3 0.0000
END
```

```bash
$ nvecd-cli -p 11017 INFO
INFO

# Server
version: 0.9.0
...

$ nvecd-cli -p 11017 BOGUS; echo "exit=$?"
(error) SYNTAX Unknown command: BOGUS
exit=1
```

エラー応答は非ゼロで終了するため、単発の形はスクリプトで使えます。再試行が効くのは接続を拒否された場合だけです。名前解決に失敗した場合やその他の接続エラーは即座に失敗します。Unix ソケットでは、ソケットファイルがまだ存在しない場合も再試行します。サーバーが起動してからファイルを作るためです。

```bash
$ nvecd-cli -s /var/run/nvecd.sock INFO
```

`--password-file` と `--password-env` は排他で、どちらか一方だけを指定できます。パスワードファイルは実行ユーザーが所有するモード `0600` 以下の通常ファイルであり、4096 バイトを超えず、CR、LF、NUL を含まないことが必要です。末尾の改行 1 個は取り除かれます。パスワードは接続直後に `AUTH` で送られ、拒否された場合はコマンドを 1 つも実行せずに中断します。

```bash
$ NVECD_PASSWORD=s3cret nvecd-cli --password-env NVECD_PASSWORD VECSET item1 0.1 0.2 0.3 0.4
VECSET
```

標準入力が端末でない場合、`nvecd-cli` はバナー・プロンプト・行編集・履歴なしで 1 行ずつ読み込み、標準出力には応答だけを書きます。

readline が利用できる環境でビルドした場合、対話モードには履歴と、コマンド名・サブコマンド・`mode=` の値・`events_norm=popularity`・`fusion_method=rrf` に対する文脈依存のタブ補完が付きます。

検索の応答は件数と番号付きの行で表示されます。`# EXPLAIN` と `# DEBUG` のブロックは 1 行ずつそのまま表示され、`# EXPLORE` の行は結果と同じように番号付きで表示されます。

```bash
$ nvecd-cli -p 11017 REC carol 4 mode=events explore=0.5:0
(1 results)
1) flange (score: 4750.0000)
# EXPLORE 2
1) cold1 (score: 0.6100)
2) cold2 (score: 0.5800)
```
