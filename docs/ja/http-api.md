# HTTP API

HTTP サーバーは [TCP プロトコル](./protocol.md)のデータ、検索、キャッシュ、スナップショットのコマンドを JSON のルートとして公開し、加えてヘルスチェックと Prometheus 用のスクレイプエンドポイントを提供します。`AUTH`、実行時変数のコマンド（`SET`、`GET`、`SHOW VARIABLES`）、`CONFIG HELP`、`CONFIG VERIFY` には HTTP のルートがありません。既定では無効で、`api.http.enabled` で有効にします。

## サーバーを有効にする

```yaml
api:
  http:
    enabled: true
    bind: "127.0.0.1"
    port: 8080
    timeout_sec: 5
network:
  allow_cidrs:
    - "127.0.0.1/32"
```

リスナーは接続を受け付けるときに送信元アドレスを検査します。`network.allow_cidrs` にも `network.monitoring_allow_cidrs` にも入っていないアドレスには、リクエストを読む前に `403` を返して切断します。`network.monitoring_allow_cidrs` にだけ入っているアドレスはルートごとに検査し、許可された 6 つのルート以外では `403` を返します。`allow_cidrs` が空の場合は、`monitoring_allow_cidrs` に入っていないすべてのアドレスを拒否します。このとき起動時に警告 `network_acl_empty` が 1 回ログに出力され、拒否をログに出す行には理由 `allow_cidrs_empty` が付きます（拒否をどの頻度でログに出すかは [性能](./performance.md#info) を参照してください）。リクエストボディは `performance.max_query_bytes` で、同時接続は `performance.max_connections` と `performance.max_connections_per_ip` で上限が決まり、`api.rate_limiting.enabled` を設定した場合はクライアントアドレスごとにトークンバケットで制限されます。

接続は、受け付けた時点から閉じるまで、リクエストの合間に待機している間も含めて、2 つの接続数の上限の枠を使います。HTTP の接続は TCP と Unix ソケットの接続と同じ枠を使い、同じアドレスの TCP と HTTP の接続はアドレスごとの数を共有します。`/health/*` と `/metrics` もこの枠を使うので、どちらかのポートで接続を開いたままにする呼び手がいると、これらも `503` を返すことがあります。`performance.max_connections` は監視の接続の分も見込んで決めます。1 本の接続で送れるリクエストの数に上限はありません。待機中の keep-alive 接続はワーカースレッドを使わず、`performance.connection_timeout_sec` が過ぎると閉じられます。読み取りを送り続ける接続をサーバーが閉じることはないので、L4 のロードバランサーの背後や役割の交代のあとで読み取りを別のノードに移す必要がある呼び手は、自分で接続を張り直します。

リクエストボディはすべて JSON で、ボディを持つ `POST` は `Content-Type: application/json` を宣言する必要があります（[Content-Type](#content-type)を参照）。`/metrics` を除くすべての JSON 応答は `application/json` として返します。

クライアント側でタイムアウトしたリクエストは、適用されていることがあります。サーバーはリクエストを読み終えた時点で処理し、クライアントが待つのをやめた場合や、応答が届く前に接続が切れた場合でも、書き込みを取り消しません。したがってタイムアウトは、結果が不明であることを意味します。`SET` や `DEL` の `POST /event` は、同じ `timestamp` を付ければ送り直せます。`ADD` を送り直すと、最初の 1 件が `events.dedup_window_sec` の時間窓の中にある場合を除き、二重に数えられます。判断する前に `GET /ctxget` でコンテキストを読んでください。TCP プロトコルでも同じで、[protocol.md](./protocol.md) に記載しています。

## ルート一覧

| メソッド | パス | 対応する TCP コマンド | 権限 |
|---|---|---|---|
| `POST` | `/event` | `EVENT` | 書き込み |
| `POST` | `/events` | `EVENT`（要素ごとに 1 回） | 書き込み |
| `POST` | `/vecset` | `VECSET` | 書き込み |
| `POST` | `/vecdel` | `VECDEL` | 書き込み |
| `POST` | `/metaset` | `METASET` | 書き込み |
| `POST` | `/itemdel` | `ITEMDEL` | 書き込み |
| `POST` | `/ctxdel` | `CTXDEL` | 書き込み |
| `GET` | `/ctxget` | `CTXGET` | 読み取り |
| `POST` | `/sim` | `SIM` | 読み取り |
| `POST` | `/simv` | `SIMV` | 読み取り |
| `POST` | `/rec` | `REC` | 読み取り |
| `POST` | `/top` | `TOP` | 読み取り |
| `GET` | `/info` | `INFO` | 読み取り |
| `GET` | `/config` | `CONFIG SHOW` | 読み取り |
| `GET` | `/cache/stats` | `CACHE STATS` | 読み取り |
| `POST` | `/cache/clear` | `CACHE CLEAR` | 書き込み |
| `POST` | `/cache/enable` | `CACHE ENABLE` | 書き込み |
| `POST` | `/cache/disable` | `CACHE DISABLE` | 書き込み |
| `POST` | `/dump/save` | `DUMP SAVE` | 管理 |
| `POST` | `/dump/load` | `DUMP LOAD` | 管理 |
| `GET` | `/dump/verify` | `DUMP VERIFY` | 管理 |
| `GET` | `/dump/info` | `DUMP INFO` | 管理 |
| `GET` | `/dump/status` | `DUMP STATUS` | 管理 |
| `GET` | `/replication/status` | `REPLICATION STATUS` | 読み取り |
| `POST` | `/replication/follow` | `REPLICATION FOLLOW` | 管理 |
| `POST` | `/replication/promote` | `REPLICATION PROMOTE` | 管理 |
| `POST` | `/replication/handover` | `REPLICATION HANDOVER` | 管理 |
| `GET` | `/health` | — | なし |
| `GET` | `/health/live` | — | なし |
| `GET` | `/health/ready` | — | なし |
| `GET` | `/health/detail` | — | なし |
| `GET` | `/health/primary` | — | なし |
| `GET` | `/metrics` | — | なし |

この表にないパスは `404` を返します。表にあるパスに別のメソッドで到達した場合は `405` を返します（[メソッド](#メソッド)を参照）。`DEBUG ON` と `DEBUG OFF` は 1 本の接続の性質なので、TCP だけにあります。

レプリケーションのルートのリクエストボディと応答オブジェクトは、[replication.md の HTTP の節](./replication.md#http)で説明します。

各ルートは自分がどの TCP コマンドの HTTP 形であるかを宣言し、その 1 つの宣言が権限とリクエストの計上先カウンタの両方を決めます。そのため 2 つの面がどちらの点でも食い違うことはありません。コマンドのルートへのリクエストがルーティング前に `403` や `429` で拒否された場合も、そのルートのグループで失敗したコマンド 1 件として計上されます。ルーティング前に `403` や `429` で拒否したリクエストは、コマンドのルートかどうかにかかわらず、`requests_refused_acl` か `requests_refused_rate_limit` にも数えます。接続数の上限によって、またはアドレスが `network.allow_cidrs` にも `network.monitoring_allow_cidrs` にも入っていないために、受け付けの時点で拒否された接続はリクエストを送っていないので、TCP と同じく計上されません。表にないパスと、ヘルスチェックおよびメトリクスのエンドポイントはコマンドではないので、`failed_commands` とコマンドごとのカウンタには計上されません。

## 認証

`security.requirepass` が空の場合、すべてのルートが開放されています。設定した場合、書き込みルートと管理ルートはリクエストごとに資格情報を要求し、読み取りルートとヘルスチェックは開放されたままです。これは TCP の権限区分と一致します。

`GET /ctxget` は読み取りルートなので、`POST /rec` と同じく資格情報なしで利用できます。`POST /rec` の `explain` は、同じ状態から選ばれたシードのアイテムを示します。

対象となるのは `POST /event`、`POST /events`、`POST /vecset`、`POST /vecdel`、`POST /metaset`、`POST /itemdel`、`POST /ctxdel`、`POST /cache/clear`、`POST /cache/enable`、`POST /cache/disable`、`POST /dump/save`、`POST /dump/load`、`GET /dump/verify`、`GET /dump/info`、`GET /dump/status`、`POST /replication/follow`、`POST /replication/promote`、`POST /replication/handover` です。

資格情報の形は 2 つ受け付けます。

```bash
curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Authorization: Bearer s3cret' \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4]}'

curl -X POST http://127.0.0.1:8080/vecset \
  -u ignored:s3cret \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4]}'
```

`Basic` ではユーザー名は無視され、パスワードだけが比較されます。これはパスワードのみを検証する TCP の `AUTH` に合わせたものです。どちらの比較も定数時間です。資格情報がない、または誤っている場合の応答は次のとおりです。

`Authorization` ヘッダがないリクエストには `NOAUTH` を返します。正しい Bearer または Basic の資格情報ではないヘッダは、スキームが違う場合も含め、すべて `WRONGPASS` を返します。

```json
{"code":"NOAUTH","error":"Authentication required"}
```

```json
{"code":"WRONGPASS","error":"Invalid password"}
```

どちらもステータスは `401` で、ヘッダ `WWW-Authenticate: Bearer realm="nvecd"` が付きます。この検査はハンドラが状態を読む前、応答本文を組み立てる前に走ります。この拒否は、そのトークンを `code` に入れた `request_rejected_auth` としてログに出します（拒否をどの頻度でログに出すかは [性能](./performance.md#info) を参照してください）。

## リクエストの規約

### メソッド

`GET` ルートは `HEAD` にも応答し、`GET` と同じステータスとヘッダを、空のボディで返します。ルート一覧にあるパスへのそれ以外のメソッドは、`Allow` ヘッダと次のボディを付けて `405` を返します。対象は PUT、PATCH、DELETE、TRACE、CONNECT、`POST` ルートへの `HEAD`、`GET` ルートへの `POST`、`POST` ルートへの `GET`、そして CORS が無効のときの `OPTIONS` です。

```json
{"code":"SYNTAX","error":"Method Not Allowed"}
```

| ルート | `Allow` |
|---|---|
| ヘルスチェックと `/metrics` を含む `GET` ルート | `GET, HEAD` |
| `POST` ルート | `POST` |

`api.http.cors_enabled` が true のときは、どちらの値にも `, OPTIONS` が追加されます。表にないパスは、メソッドにかかわらず `{"code":"NOTFOUND","error":"Not Found"}` で `404` です。

アドレスの検査が最初に走ります。どちらの許可リストにも入っていないアドレスは接続の時点で `403` になり、`network.monitoring_allow_cidrs` にだけ入っているアドレスは、許可されていないルートではメソッドが誤っていても `403` になります。`405` は認証の検査なしで返され、コマンドとしては計上されません。

### Content-Type

ボディが空でない `POST` のコマンドルートは、メディアタイプが `application/json` の `Content-Type` を要求します。比較は大文字小文字を区別せず、パラメータも付けられるので、`application/json; charset=utf-8` も `Application/JSON` も通ります。ヘッダがない場合を含め、それ以外は `415` です。

```json
{"code":"SYNTAX","error":"Content-Type must be application/json"}
```

検査は認証のあと、ハンドラの前に走り、`415` は失敗したコマンド 1 件として計上されます。ボディが空ならヘッダは不要です。ボディが省略できるルート（`/cache/clear`、`/cache/enable`、`/cache/disable`、`/dump/save`、`/replication/promote`）は空のオブジェクトを送ったときと同じように処理され、ボディが必須のルートは `Invalid JSON body` で `400` です。`GET` ルートはボディと `Content-Type` をまったく見ません。

`Content-Encoding` ヘッダの付いたリクエストも、値やボディの有無にかかわらず、`GET` ルートでも `415` です。サーバーはコンテンツコーディングを復号しません。本文は `{"code":"SYNTAX","error":"Unsupported Media Type"}` で、アドレスの検査とレート制限のあと、認証の前に返され、コマンドルートでは失敗したコマンド 1 件として計上されます。

### クエリ文字列

`GET` のコマンドルートの引数はクエリ文字列で渡します。`POST` ルートの引数は JSON ボディだけで渡します。

- `POST` のコマンドルートは、クエリ文字列があると `400` と `Unknown field: <key>` で拒否します。名指しされるのはリクエスト内で最初のキーです。検査は `415` の検査のあとに走ります。
- `GET` のコマンドルートが受け付けるのは、宣言したキーだけです。`/ctxget` は `ctx`、`/dump/info` と `/dump/verify` は `filepath` です。`/info`、`/config`、`/cache/stats`、`/dump/status`、`/replication/status` はキーを持たず、どのキーも拒否します。
- キーはリクエストの順に検査します。ルートが宣言していないキーは `Unknown field: <key>`、同じ値でも 2 回現れたキーは `Field given more than once: <key>`、必須のパラメータがない、または空なら `Missing query parameter: <name>` です。3 つとも `SYNTAX` クラスです。
- キーと値はパーセントデコードされます。`%` の後ろに 16 進数 2 桁が続かないと `Invalid percent-encoding in query string` です。`+` は `+` のままで、空白にはなりません。
- 監視用のルート（`/health`、`/health/live`、`/health/ready`、`/health/detail`、`/health/primary`、`/metrics`）はクエリ文字列を無視します。

そのため `ctx` と `filepath` はリクエスト行に載り、アクセスログと経路上のすべての中継に記録されます。どちらにも秘密の値を入れないでください。

## ステータスコード

| ステータス | 条件 |
|---|---|
| `200` | 成功 |
| `204` | CORS プリフライト（`OPTIONS`） |
| `400` | JSON の不正、JSON オブジェクトでないボディ、未知のフィールド、フィールドの欠落や型違い、未知・重複・欠落したクエリパラメータ、クエリ文字列の不正、1〜`similarity.max_top_k` の外にある `top_k`（値の大きさを問わない）、浮動小数点の範囲を超える `min_score` やベクトル成分、次元不一致、フィルタの不正、イベントスコアの不正、空または空白や制御文字を含むアイテム ID やコンテキスト ID、スナップショットパスのトラバーサル、1000 要素を超える `events` のバッチ、対応する TCP オプションが拒否する `exclude`・`diversify`・`max_seeds`・`explain`・`events_norm`・`fusion_method`・`explore` の値。HTTP 層が読めないメッセージ（不正なリクエスト行やヘッダ、不正な `Content-Length`、0 でない `Content-Length` と同時の、または最後のコーディングが `chunked` でない `Transfer-Encoding`、欠落・重複・不正な `Host`、解釈できない `Accept`、途中で終わるボディや chunked の区切りを解釈できないボディ）。後者の本文は `{"code":"SYNTAX","error":"Bad Request"}` で、アドレスの検査とレート制限のあと、認証の前に返され、コマンドルートでは失敗したコマンド 1 件として計上される |
| `401` | 対象ルートで資格情報がない（`NOAUTH`）、または誤っている（`WRONGPASS`）。`WWW-Authenticate: Bearer realm="nvecd"` が付く |
| `403` | 送信元アドレスが `network.allow_cidrs` と `network.monitoring_allow_cidrs` のどちらにも入っていない場合（接続の時点で返す）、`network.monitoring_allow_cidrs` にだけ入っているアドレスから `GET /health`、`/health/live`、`/health/ready`、`/health/detail`、`/health/primary`、`/metrics` 以外のルートへのリクエスト、またはハンドラからの権限エラー |
| `404` | 未知のルート、スナップショットや設定ファイルが見つからない。未知のアイテムやコンテキストの検索は `200` と空の結果を返します |
| `409` | 別のスナップショット操作の実行中に行われたスナップショットの保存または読み込み、レプリカでの `/dump/load`、拒否されたレプリケーションのコマンド（`follow refused`、`handover rejected`、実行中の役割の変更、不正な状態、`replication is not enabled`。follow、promote、handover のみ） |
| `410` | `ITEMDEL` で削除したアイテム ID への `VECSET` または `METASET` |
| `405` | 表にあるパスに、そのルートが受け付けないメソッドで到達した（[メソッド](#メソッド)を参照） |
| `413` | リクエストボディが `performance.max_query_bytes` より大きいか、リクエストターゲットが 8192 バイトより長い。本文は `{"code":"TOOLARGE","error":"Request too large"}` |
| `415` | `Content-Type: application/json` のない `POST` のボディ（[Content-Type](#content-type)を参照）、または `Content-Encoding` ヘッダの付いたリクエスト（[Content-Type](#content-type)を参照） |
| `416` | 値を問わず `Range` ヘッダの付いたリクエスト。バイト範囲を返すルートはない。本文は `{"code":"SYNTAX","error":"Range Not Satisfiable"}` で、アドレスの検査とレート制限のあと、認証の前に返され、コマンドルートでは失敗したコマンド 1 件として計上される |
| `422` | 存在するが読み込み・検証・情報取得ができないスナップショットファイル（読めない、壊れている、未対応のバージョン） |
| `429` | レート制限超過。`Retry-After: 1` が付く |
| `500` | その他のハンドラエラー |
| `501` | `chunked` で終わるが、その前に別のコーディングを並べる（`gzip, chunked`）か、複数のヘッダ行に分かれた `Transfer-Encoding`。本文は `{"code":"SYNTAX","error":"Not Implemented"}` で、アドレスの検査とレート制限のあと、認証の前に返され、コマンドルートでは失敗したコマンド 1 件として計上される |
| `502` | `/replication/follow` がプライマリに届かなかった（`cannot connect`） |
| `503` | クラス `LOADING`、`READONLY`、`PERSISTENCE`、`SERVER_BUSY`、`SHUTDOWN` の拒否（[サーバーの状態ごとの拒否](#サーバーの状態ごとの拒否)を参照）。`Retry-After: 1` が付くのは `LOADING`、`READONLY`、`SERVER_BUSY` だけ |
| `504` | `/replication/handover` がタイムアウトしたか、unresolved で終わった |
| `507` | ノードが `memory.limit_mb` に達している間の、データを増やす書き込み（`NOMEMORY`） |

ハンドラのエラーはメッセージ文字列を見るのではなく型付きのエラーコードから対応付けられるため、同じ失敗はどのルートでも同じステータスになります。対応は、アイテムやファイルが見つからない条件が `404`、引数・解析・次元・`top_k`・イベントスコアのエラーが `400`、権限拒否が `403`、並行するスナップショット操作が `409`、`ITEMDEL` で削除したアイテムへの登録系の書き込みが `410`、使えないスナップショットファイルが `422`、WAL の書き込み・ローテーション・未オープンのエラーとシャットダウン中に拒否されたスナップショット操作が `503`、それ以外が `500` です。

JSON として不正なボディは `Invalid JSON body`、JSON としては正しくてもオブジェクトでないボディは `Request body must be a JSON object` です。ルートが受け取らないボディのフィールドは、検索ルートを含むすべてのルートで無視されず、`Unknown field: <name>` で `400` になります。入れ子のオブジェクトのメンバーはドット区切りのパスで名指しされ、たとえば `Unknown field: diversify.x` です。1 つのオブジェクトに同じメンバーが 2 回現れると `Field given more than once: <name>` で、重複したメンバーのドット区切りのパス（`top_k`、`diversify.limit`、`filter.price.gt`、`metadata.zip`）を使い、文書内で最初に重複したものを報告します。`events` の要素の中では、`score` のようにメンバー名だけです。必須のフィールドがなければ `Missing field: <name>` で、入れ子のものはドット区切りのパスを使い、`Missing field: diversify.limit` や `Missing field: explore.ratio` になります。これらの形のエラーは `SYNTAX` クラスで、形は正しく値が不正なフィールドは `ARG` クラスです。

列挙値は HTTP では大文字と小文字を区別します。`"mode":"Vectors"` は未知のモードとして拒否され、TCP の `mode=Vectors` は受け付けられます。`POST /event` の `type` だけは例外で、大文字小文字を区別せずに読みます。真偽値は JSON の真偽値で、TCP が `on`、`yes`、`1` と綴る文字列は受け付けません。

`"mode":"Vectors"` の拒否は次のようになります。

```json
{"code":"ARG","error":"Invalid mode value: Vectors (must be events, vectors or fusion)"}
```

実効モードが無視する検索フィールドは、TCP の規則をフィールド向けの文言にして `400` で拒否されます。`adaptive applies only to mode fusion`、`fusion_method applies only to mode fusion`、`events_norm applies only to mode events or mode fusion` です。`mode` を省略したときの実効モードは `fusion` です。

エラー本文はすべて、`error` と `code` の 2 つのフィールドを持つオブジェクトです。

```json
{"code":"ARG","error":"Invalid mode value: zz (must be events, vectors or fusion)"}
```

`error` は人が読むためのテキストで、トークンを繰り返すことはありません。`code` は下記のトークンのいずれかで、クライアントはテキストではなくこちらで分岐します。例外は `GET /dump/verify` と `GET /health/ready` です。壊れたスナップショットには `422` を返し、本文に `filepath` と `valid` も含まれます。準備のできていないプローブは準備状態のオブジェクトを付けて `503` を返します（後述）。

### エラーコード

トークンの集合は閉じています。TCP では同じトークンが `ERROR <TOKEN> <text>` の行の先頭に付きます（[エラー応答](./protocol.md#エラー応答)を参照）。

| `code` | ステータス | 意味 |
|---|---|---|
| `ARG` | `400` | 値が不正 |
| `SYNTAX` | `400` | リクエストの形が不正。未知のコマンド・オプション・フィールド、引数の数の誤りや必須部分の欠落、重複、効果のないオプション、空のリスト要素、引用符の誤りなど。HTTP では、サーバーが受け付けないメソッド（`405`）、メディアタイプまたはコンテンツコーディング（`415`）、バイト範囲（`416`）、転送コーディング（`501`）も `SYNTAX` で、括弧内のステータスを返す |
| `NOTFOUND` | `404` | 指定したものが存在しない |
| `GONE` | `410` | 恒久的に削除された ID への書き込み |
| `NOAUTH` | `401` | 認証が必要 |
| `WRONGPASS` | `401` | パスワードが違う |
| `NOPERM` | `403` | 許可されていない。ネットワーク ACL、またはサーバーが使ってはならないパス |
| `CONFLICT` | `409` | ノードの現在のレプリケーションの役割と衝突する |
| `SNAPSHOT_BUSY` | `409` | スナップショットの操作がすでに実行中 |
| `CORRUPT` | `422` | 指定したファイル（スナップショット、設定）が使えない |
| `TOOLARGE` | `413` | リクエストがサイズの上限を超えた |
| `RATELIMIT` | `429` | レート制限に達した |
| `LOADING` | `503` | スナップショットを読み込み中 |
| `READONLY` | `503` | 書き込みを一時的に拒否している。レプリカ、役割の変更中、lock モードのスナップショット |
| `PERSISTENCE` | `503` | 永続化に失敗した。再起動まで書き込みを拒否する |
| `NOMEMORY` | `507` | メモリ上限に達した |
| `SERVER_BUSY` | `503` | 接続数またはワーカーの余力が尽きた |
| `SHUTDOWN` | `503` | サーバーがシャットダウン中 |
| `INTERNAL` | `500` | それ以外 |

未知のルートは `NOTFOUND`、不正な形式のリクエストやルートが受け付けないメソッドは `SYNTAX`、ハンドラ内で例外が発生した場合は `INTERNAL` です。

### サーバーの状態ごとの拒否

各状態は 1 つの `code` と 1 つの `error` テキストで拒否されます。TCP の行（[サーバーの状態ごとの拒否](./protocol.md#サーバーの状態ごとの拒否)）と同じです。ステータスと `Retry-After` ヘッダは `code` から決まります。拒否はどれもエラーのステータスで、サーバーはその後に接続を閉じるため、どれにも `Connection: close` が付きます。

| 状態 | ステータス | `code` | `error` | ヘッダ |
|---|---|---|---|---|
| 役割の変更中 | `503` | `READONLY` | `Role change in progress` | `Retry-After: 1`、`Connection: close` |
| レプリカ | `503` | `READONLY` | `Replica; writes go to the primary` | `Retry-After: 1`、`Connection: close` |
| lock モードのスナップショット | `503` | `READONLY` | `Snapshot in progress` | `Retry-After: 1`、`Connection: close` |
| 永続化の失敗 | `503` | `PERSISTENCE` | `Writes are refused until restart` | `Connection: close` |
| メモリ上限 | `507` | `NOMEMORY` | `Memory limit reached; delete data or raise memory.limit_mb` | `Connection: close` |
| スナップショットの読み込みの反映中 | `503` | `LOADING` | `Snapshot load in progress` | `Retry-After: 1`、`Connection: close` |
| シャットダウン | `503` | `SHUTDOWN` | `Server is shutting down` | `Connection: close` |
| レプリカでの `/dump/load` | `409` | `CONFLICT` | `DUMP LOAD is not allowed on a replica` | `Connection: close` |
| `Authorization` ヘッダなし | `401` | `NOAUTH` | `Authentication required` | `WWW-Authenticate: Bearer realm="nvecd"`、`Connection: close` |
| 資格情報の誤り | `401` | `WRONGPASS` | `Invalid password` | `WWW-Authenticate: Bearer realm="nvecd"`、`Connection: close` |
| どちらの許可リストにもないアドレス（接続時） | `403` | `NOPERM` | `Access denied by network.allow_cidrs` | `Connection: close` |
| `network.monitoring_allow_cidrs` にだけあるアドレス（ルートごと） | `403` | `NOPERM` | `Access denied by network.allow_cidrs` | `Connection: close` |
| 接続数の上限 | `503` | `SERVER_BUSY` | `Too many connections (performance.max_connections)` | `Retry-After: 1`、`Connection: close` |
| アドレスごとの接続数の上限 | `503` | `SERVER_BUSY` | `Too many connections from this address (performance.max_connections_per_ip)` | `Retry-After: 1`、`Connection: close` |
| レート制限 | `429` | `RATELIMIT` | `Rate limit exceeded` | `Retry-After: 1`、`Connection: close` |
| スナップショット操作の実行中 | `409` | `SNAPSHOT_BUSY` | `Another snapshot is already in progress` | `Connection: close` |

2 つの `403` の行は、応答を送る時点が違います。`network.allow_cidrs` にも `network.monitoring_allow_cidrs` にも入っていないアドレスには、接続の時点でリクエストを読む前に返し、コマンドとしては計上しません。`network.monitoring_allow_cidrs` にだけ入っているアドレスには、許可された 6 つのルート以外へのリクエストの後に返し、そのルートで失敗したコマンドとして計上します。

`Retry-After: 1` が付くのはクラス `READONLY`、`LOADING`、`SERVER_BUSY`、`RATELIMIT` だけで、それ以外には付きません。`Retry-After` のない `503`（`PERSISTENCE`、`SHUTDOWN`）は再試行してはいけません。`PERSISTENCE` は再起動が必要で、`SHUTDOWN` はこのノードが止まることを表すため、別のノードへ送ります。`503` は両方の種類を含むため、クライアントはステータスではなく `code` フィールドで判断します。

接続数の上限によって、またはアドレスが `network.allow_cidrs` にも `network.monitoring_allow_cidrs` にも入っていないために拒否された接続には、受け付けの時点でリクエストを読む前に、固定の応答を送信の完了を待たずに 1 度だけ書いてから閉じます。`403` には `Retry-After` は付きません。

```text
HTTP/1.1 503 Service Unavailable
Content-Type: application/json
Content-Length: <n>
Retry-After: 1
Connection: close

{"code":"SERVER_BUSY","error":"Too many connections (performance.max_connections)"}
```

相手が読んでいなければ、この応答は失われることがあります。

## 書き込みルート

### `POST /event`

```json
{"ctx": "user_alice", "id": "item1", "type": "ADD", "score": 100, "timestamp": 1730000000}
```

| フィールド | 型 | 必須 | 備考 |
|---|---|---|---|
| `ctx` | 文字列 | はい | コンテキスト ID |
| `id` | 文字列 | はい | アイテム ID |
| `type` | 文字列 | はい | `ADD`、`SET`、`DEL`（大文字小文字を区別しない） |
| `score` | 整数 | `ADD` と `SET` で必須 | 浮動小数点数ではなく整数、範囲 0〜100 |
| `timestamp` | 符号なし整数 | いいえ | epoch 秒。省略時と `0` のときはサーバーの時計。`SET` と `DEL` は、状態のタイムスタンプのほうが新しければそちら |

```json
{"status":"ok"}
```

浮動小数点数の `score` は切り詰められずに拒否されるため、整数という契約が TCP と一致します。

### `POST /events`

```json
{"events": [
  {"ctx": "user_alice", "id": "item1", "type": "ADD", "score": 100},
  {"ctx": "user_alice", "id": "item2", "type": "ADD", "score": 101},
  {"ctx": "user_alice", "id": "item2", "type": "SET", "score": 0, "timestamp": 1730000100}
]}
```

1 回の要求で複数のイベントを送ります。`events` の各要素は `POST /event` のフィールドを取り、オブジェクトでない要素は `results` のその要素のエントリで `Request body must be a JSON object` になります。ボディはそれ以外のトップレベルのフィールドを取りません。

```json
{"accepted":2,"rejected":1,"results":[{"status":"ok"},{"code":"ARG","error":"Score must be in range [0, 100], got 101","status":"error"},{"status":"ok"}],"status":"ok"}
```

外側の形は、要素を 1 件も適用しないうちに検査されます。JSON オブジェクトでないボディ、`events` 以外のトップレベルのフィールドを持つボディ、`events` が欠けている・配列でない・1000 要素を超えるボディは `400` で、イベントは 1 件も適用されません。メッセージは `Missing field: events`、`Field 'events' must be an array`、`events accepts at most 1000 items, got <n>` のいずれかです。空の配列は有効なバッチです。`200` が返り、`accepted` と `rejected` は 0、`results` は空になります。送り手が「送るものがなければ送らない」という分岐を持つ必要はありません。読み込み中、lock モードの保存中、永続化の失敗で固定された状態のサーバーは、ボディを読む前に `503` を返し、この場合も何も適用しません。

この検査を通ると、要素は順に 1 件ずつ適用され、要素の結果にかかわらず応答は `200` です。各要素はちょうど 1 回の `POST /event` にあたり、状態の検査とスナップショットへのアクセスを要素ごとに行い、イベントストアを変更した要素はそれぞれ独立した WAL レコードとして記録されます。`results` は要素ごとに 1 エントリを同じ順序で持ちます。各エントリは `{"status":"ok"}`、または `POST /event` が返したはずのメッセージを持つ `{"code":"<TOKEN>","error":"<message>","status":"error"}` です。そのため、バッチの途中で lock モードの保存や永続化の固定が始まると、残りの要素は 1 件ずつ失敗し、それぞれのエントリにその拒否のメッセージとトークンが入ります（保存なら `READONLY`、永続化の固定なら `PERSISTENCE`）。それより前の要素は適用されたままです。重複除去の窓が捨てたイベントも、状態を何も変えないイベントも、削除済みアイテムへのイベントも `ok` に数えます。失敗した要素があっても後続の要素は止まりません。バッチは不可分ではないため、同時に走る検索がバッチの一部だけ適用された状態を見ることがあります。

レート制限はこの要求を 1 回と数えます。統計は各要素を 1 回の `EVENT` と数えるので、`commandstats` の `event` はバッチの要素数だけ増えます。全体として拒否された要求は、認証情報のないものも含めて、失敗した `EVENT` 1 回と数えます。

### `POST /vecset`

```json
{"id": "item1", "vector": [0.1, 0.2, 0.3, 0.4], "metadata": {"category": "books", "price": 19, "active": true}}
```

| フィールド | 型 | 必須 | 備考 |
|---|---|---|---|
| `id` | 文字列 | はい | アイテム ID |
| `vector` | 数値の配列 | はい | 各要素は有限かつ float の範囲内 |
| `metadata` | オブジェクト | いいえ | 値は文字列、整数、浮動小数点数、真偽値、キーは空不可。符号付き 64 ビットの範囲を超える整数は、TCP が同じ綴りを保存するのと同じく倍精度浮動小数点として保存。省略するとアイテムのメタデータは変わらず、`{}` は消去し、空でないオブジェクトは置き換える |

```json
{"dimension":4,"status":"ok"}
```

`dimension` は保存されたベクトルの長さをそのまま返します。TCP の `VECSET` と違い、このルートは同じリクエストでメタデータを付けられます。

### `POST /vecdel`

```json
{"id": "item1"}
```

```json
{"status":"ok"}
```

ID は JSON ボディだけから読みます。`id` が欠落している場合、または空や空白・制御文字を含む場合は `400`、未知の ID の場合は `200` と `{"status":"ok"}` を返し、WAL には何も書きません。そのため削除は冪等です。アイテムのメタデータは残ります。すべてを削除するのは `POST /itemdel` です。

### `POST /metaset`

```json
{"id": "item1", "metadata": {"category": "books", "price": 19, "active": true}}
```

```json
{"status":"ok"}
```

ここでの `metadata` は構造化された JSON オブジェクトであり、TCP の `METASET` やクライアントライブラリが取る `key:value,key:value` 文字列ではありません。`{"id":"item1","metadata":{}}` は、TCP の `METASET <id>` と同じくアイテムのメタデータを消去します。値が文字列、数値、真偽値のいずれでもなければ `Field 'metadata.<key>' must be a string, number or boolean`、有限でない数値は `Field 'metadata.<key>' must be a finite number` です。JSON の型は保たれるので、`"007"` は文字列として保存されます。`id` が空または空白や制御文字を含む場合は `400` です。アイテムにベクトルは要りません。`ITEMDEL` で削除した `id` は `410` で `Item is deleted: <id>` を返します。

### `POST /itemdel`

```json
{"id": "flange"}
```

```json
{"status":"ok"}
```

TCP の `ITEMDEL` と同じく、アイテムをすべてのストアから恒久的に削除します。何が消え、削除後に各コマンドがその ID をどう扱うかは [protocol.md](./protocol.md) に記載しています。応答は、nvecd が知らなかった ID でも、すでに削除済みの ID でも同じです。`POST /vecdel` と同じく ID は JSON ボディだけから読みます。`id` が欠落している場合、または空や空白・制御文字を含む場合は `400` です。

### `POST /ctxdel`

```json
{"ctx": "user_alice"}
```

```json
{"status":"ok"}
```

TCP の `CTXDEL` と同じく、コンテキストを忘れます。コンテキストの状態が共起と人気に与えた寄与を引き、そのあと状態を消します。応答は、nvecd が知らなかったコンテキストでも、すでに消したコンテキストでも同じです。未知のコンテキストは WAL に書かれないので、繰り返し呼んでも安全です。既知のコンテキストは先に WAL に記録されます。引き算が何を対象にし、何に届かないかは [events-and-co-occurrence.md](./events-and-co-occurrence.md#取り消し) に記載しています。コストはコンテキストの状態数の 2 乗で増えます。`POST /itemdel` と同じく、値は JSON ボディだけから読みます。`ctx` が欠落している場合、または空や空白・制御文字を含む場合は `400` です。

## 読み取りルート

### `GET /ctxget`

```bash
curl 'http://127.0.0.1:8080/ctxget?ctx=user_alice'
```

```json
{"count":2,"ctx":"user_alice","states":[{"id":"item1","score":100,"timestamp":1730000000},{"id":"item2","score":0,"timestamp":1730000100}],"status":"ok"}
```

`CTXGET` の HTTP の形です。コンテキストはクエリパラメータ `ctx` から読み、このルートにボディはありません。サーバーが知らないコンテキストには `200` で `"count":0` と `"states":[]` を返します。`states` は最後に変更された順で、古いものが先です。スコア 0 の状態も載ります。応答には `Cache-Control: no-store` が付くので、サーバーと呼び出し元の間のキャッシュが利用者の履歴を保持することはありません。`ctx` がなければ `Missing query parameter: ctx` で `400` になり、そのほかのクエリの規則は[クエリ文字列](#クエリ文字列)にあります。コンテキストはリクエスト行に載るので、アクセスログや中継のログに残ります。スナップショットの読み込みの反映中は `503` を返します。

## 検索ルート

### `POST /sim`

```json
{"id": "item1", "top_k": 3, "mode": "vectors", "filter": "category:books", "min_score": 0.1,
 "exclude": ["item9"], "diversify": {"field": "author", "limit": 2}, "explain": false}
```

| フィールド | 型 | 必須 | 既定値 |
|---|---|---|---|
| `id` | 文字列 | はい | — |
| `top_k` | 整数 | いいえ | `similarity.default_top_k` |
| `mode` | 文字列 | いいえ | `fusion`（`events`、`vectors`、`fusion` のいずれか） |
| `filter` | 文字列またはオブジェクト | いいえ | フィルタなし |
| `min_score` | 有限の数値 | いいえ | 足切りなし |
| `adaptive` | 真偽値 | いいえ | サーバーの `similarity.adaptive_fusion`。モード `fusion` でのみ指定できる |
| `exclude` | 文字列の配列 | いいえ | 除外なし |
| `diversify` | オブジェクト `{"field": 文字列, "limit": 整数}` | いいえ | 上限なし |
| `explain` | 真偽値 | いいえ | `false` |
| `events_norm` | 文字列 | いいえ | `none`（`none`、`popularity` のいずれか）。モード `events` か `fusion` でのみ指定できる |
| `fusion_method` | 文字列 | いいえ | `linear`（`linear`、`rrf` のいずれか）。モード `fusion` でのみ指定できる |

```json
{"count":1,"mode":"vectors","results":[{"id":"item3","score":0.9333}],"status":"ok"}
```

`count` は `min_score` 適用後の `results` の要素数です。スコアは小数点以下 4 桁に丸められ、これは TCP 面が描画する精度と同じです。

`"explain": true` では、各結果が `explain` オブジェクトを持ちます。中身は TCP の `# EXPLAIN` ブロックがその行に出す成分と同じです。ソースが出さなかった成分はなく、数値の成分はどれも `score` と同じく小数点以下 4 桁に丸められます。

```json
{"id": "item1", "top_k": 1, "mode": "fusion", "explain": true}
```

```json
{"count":1,"mode":"fusion","results":[{"explain":{"event_score":10000.0,"event_score_normalized":1.0,"event_weight":0.4,"vector_score":0.994,"vector_score_normalized":1.0,"vector_weight":0.6},"id":"item7","score":1.0}],"status":"ok"}
```

`top_k` は正で、かつ `similarity.max_top_k` 以下でなければなりません。どちらの違反も、同じ値に対して TCP が返すのと同じメッセージで `400` になり、整数の範囲を超える値は折り返されずに拒否されます。浮動小数点の範囲を超える `min_score` も `400` です。`min_score` を省略するとどの行も削らず、スコアが負の行も返ります。`"min_score":0.0` ならスコアが 0 以上の行を残します。`filter` の文字列は、TCP の `filter=` と同じ文法（`=`、`:`、`!=`、`>`、`<`、`>=`、`<=`、`in(a|b|c)`、`nin(a|b|c)`）と同じ [引用符](./protocol.md#引用符) を使い、[protocol.md](./protocol.md) に記載しています。空白はフィールドや値の一部としてそのまま扱われます。`filter` にはオブジェクトも書けます。詳しくは [型付きフィルタ](#型付きフィルタ) にあります。`exclude`、`diversify`、`explain`、`events_norm`、`fusion_method` は同じ名前の TCP オプションに従います。`explore` は `POST /rec` のフィールドで、ここでは `Unknown field: explore` で `400` になります。`exclude` は配列なので `|` を含む ID もここでは除外でき、空の配列は空の TCP の並びと同じく何も除外せず、リストは 10000 件までです。`diversify` は `field` と `limit` 以外のキーを取らず、ほかのキーは `Unknown field: diversify.<key>` です。JSON の型が違うフィールドは、そのフィールドを名指しするメッセージで `400` になります。メッセージは `Field 'exclude' must be an array of strings`、`Field 'diversify' must be an object`、`Field 'diversify.field' must be a string`、`Missing field: diversify.limit`、`Field 'diversify.limit' must be an integer`、`Field 'explain' must be a boolean`、`Field 'events_norm' must be a string`、`Field 'fusion_method' must be a string` のいずれかです。型は正しくても TCP のオプションが拒否する値には、`diversify limit <n> is out of range (1 to <m>)` や `Invalid fusion_method value: <v> (must be linear or rrf)` のような TCP のメッセージが返ります。空または空白や制御文字を含む `id` は `400` です。nvecd が一度も見ていない `id` や削除済みの `id` は、どのモードでも `200` と `"count":0` を返します。ベクトルを持たない配備では、すべての `/sim` と `/rec` のリクエストに `"mode": "events"` を指定します。

#### 型付きフィルタ

`filter` は文字列かオブジェクトです。オブジェクトの形は型付きの値を運ぶので、数値や真偽値に綴りの規則は要らず、数値に見える文字列も文字列のままです。

たとえば `{"code":"007","price":{"gt":10,"lt":20},"category":{"in":["books","a,b"]}}` は、`code` が文字列 `007`、`price` が 10 より大きく 20 より小さく、`category` が `books` または `a,b` のアイテムに一致します。

- メンバーはメタデータのキーです。直接の値（文字列、数値、真偽値）は等価を意味します。オブジェクトの値は演算子を持ち、すべてが一致する必要があります。演算子は `ne`、`gt`、`ge`、`lt`、`le`、`in`、`nin` です。`in` と `nin` は文字列、数値、真偽値の空でない配列を取ります。
- JSON の型は保たれ、`"007"` は文字列 `007`、`7` は整数の 7 です。キーはメタデータのキーの規則で検証されます。
- メンバーどうしは連言で、1 つのキーに複数の演算子を書いた場合も連言です。
- `"filter":""` と `"filter":{}` はどちらもフィルタなしです。

| エラー | 原因 |
|---|---|
| `Field 'filter' must be a string or an object` | `filter` が数値、真偽値、配列、null |
| `Field 'filter.<key>' has an unknown operator: <op>` | 上の一覧にない演算子名 |
| `Field 'filter.<key>' has no operators` | `{"price":{}}` |
| `Field 'filter.<key>.<op>' must be a non-empty array` | 配列でない、または空の `in`、`nin` |
| `Field 'filter.<key>' must be a string, number or boolean` | null または配列の直接の値 |
| `Field 'filter.<key>.<op>' must be a string, number or boolean` | null、配列、オブジェクトのオペランド、または `in`／`nin` の要素 |
| `Field 'filter.<key>' must be a finite number` ／ `Field 'filter.<key>.<op>' must be a finite number` | 有限でない数値 |

これらはすべて `400` で、コードは `ARG` です。

### `POST /simv`

```json
{"vector": [0.1, 0.2, 0.3, 0.4], "top_k": 3, "filter": "active:true", "min_score": 0.1}
```

| フィールド | 型 | 必須 | 既定値 |
|---|---|---|---|
| `vector` | 数値の配列 | はい | — |
| `top_k` | 整数 | いいえ | `similarity.default_top_k` |
| `filter` | 文字列またはオブジェクト | いいえ | フィルタなし |
| `min_score` | 有限の数値 | いいえ | 足切りなし |
| `exclude` | 文字列の配列 | いいえ | 除外なし |
| `diversify` | オブジェクト `{"field": 文字列, "limit": 整数}` | いいえ | 上限なし |

```json
{"count":2,"dimension":4,"mode":"vectors","results":[{"id":"item1","score":1.0},{"id":"item3","score":0.9333}],"status":"ok"}
```

`dimension` はクエリベクトルの長さをそのまま返します。レスポンスには `"mode":"vectors"` が入ります。リクエストに `mode`、`adaptive`、`explain` はありません。このルートは常にベクトル検索を行い、報告するスコアの内訳もないためです。`events_norm`、`fusion_method`、`explore` は `Unknown field: <name>` で `400` になります。

### `POST /rec`

```json
{"ctx": "carol", "top_k": 10, "mode": "events"}
```

| フィールド | 型 | 必須 | 既定値 |
|---|---|---|---|
| `ctx` | 文字列 | はい | — |
| `top_k` | 整数 | いいえ | `similarity.default_top_k` |
| `mode` | 文字列 | いいえ | `fusion`（`events`、`vectors`、`fusion` のいずれか） |
| `adaptive` | 真偽値 | いいえ | サーバーの `similarity.adaptive_fusion`。モード `fusion` でのみ指定できる |
| `filter` | 文字列またはオブジェクト | いいえ | フィルタなし |
| `min_score` | 有限の数値 | いいえ | 足切りなし |
| `max_seeds` | 整数 | いいえ | すべてのシード（1〜10000） |
| `exclude_seen` | 真偽値 | いいえ | `true` |
| `exclude` | 文字列の配列 | いいえ | 除外なし |
| `diversify` | オブジェクト `{"field": 文字列, "limit": 整数}` | いいえ | 上限なし |
| `explain` | 真偽値 | いいえ | `false` |
| `events_norm` | 文字列 | いいえ | `none`（`none`、`popularity` のいずれか）。モード `events` か `fusion` でのみ指定できる |
| `fusion_method` | 文字列 | いいえ | `linear`（`linear`、`rrf` のいずれか）。モード `fusion` でのみ指定できる |
| `explore` | オブジェクト `{"ratio": 数値, "max_popularity": 数値}` | いいえ | 探索行なし |

```json
{"count":1,"mode":"events","results":[{"id":"flange","score":4750.0}],"status":"ok"}
```

`REC` の HTTP の形です。シードの選び方と重み付けは [protocol.md](./protocol.md) で説明します。未知のコンテキスト、シードのないコンテキスト、候補のない検索は、いずれもエラーではなく `200` と `"count":0` を返します。`"explain": true` では、結果の `explain` オブジェクトに `seeds` も入ります。そのイベントスコアに寄与したシードの配列で、イベント側の寄与がない行には付きません。真偽値でない `exclude_seen` は `Field 'exclude_seen' must be a boolean` です。数値でない `max_seeds` は `Field 'max_seeds' must be an integer`、1〜10000 の範囲外か小数部を持つ数値は `Invalid max_seeds value: <v> (must be between 1 and 10000)` です。ほかのフィールドは `POST /sim` と同じように読みます。空または空白や制御文字を含む `ctx` は `400` です。

`explore` を指定すると、応答に `explored` が加わります。TCP の `# EXPLORE` ブロックが運ぶ探索行で、形は `results` と同じ `id` と `score` です。

```json
{"ctx": "carol", "top_k": 4, "mode": "events", "explore": {"ratio": 0.5, "max_popularity": 0}}
```

```json
{"count":1,"explored":[{"id":"cold1","score":0.61},{"id":"cold2","score":0.58}],"mode":"events","results":[{"id":"flange","score":4750.0}],"status":"ok"}
```

`explored` はリクエストに `explore` があれば必ず付き、埋まった枠がなければ `[]` になります。`explore` がなければ付きません。枠はベクトルを持つアイテムから、シードのベクトルから作るコンテキストのクエリベクトルとの類似度で埋めるため、ベクトルを持たない配備や、ベクトルを持つシードがないコンテキストでは常に `[]` になります。`count` は `results` の要素数のままで、`min_score` は `explored` に適用されません。枠の数え方と埋め方は [protocol.md](./protocol.md) で説明しています。`explore` が取るキーは `ratio` と `max_popularity` だけで、両方とも必須です。オブジェクトでない値は `Field 'explore' must be an object`、キーの欠落は `Missing field: explore.ratio` または `Missing field: explore.max_popularity`、ほかのキーは `Unknown field: explore.<key>`、数値でない値は `Field 'explore.ratio' must be a finite number` または `Field 'explore.max_popularity' must be a finite number` です。double の範囲を超える数値はボディを読めなくするため、ほかの数値フィールドと同じく `Invalid JSON body` になります。範囲外の数値には、`explore ratio 1.5 is out of range (0 to 1)` のように、リクエストに書かれたとおりの数値を含む TCP のメッセージが返ります。

### `POST /top`

```json
{"top_k": 2, "filter": "in_stock:true", "exclude": ["widget"]}
```

| フィールド | 型 | 必須 | 既定値 |
|---|---|---|---|
| `top_k` | 整数 | いいえ | `similarity.default_top_k` |
| `filter` | 文字列またはオブジェクト | いいえ | フィルタなし |
| `exclude` | 文字列の配列 | いいえ | 除外なし |
| `diversify` | オブジェクト `{"field": 文字列, "limit": 整数}` | いいえ | 上限なし |

```json
{"count":1,"mode":"popularity","results":[{"id":"gasket","score":180.0}],"status":"ok"}
```

`TOP` の HTTP の形です。結果はスコアの降順で、同点ならアイテム ID の小さい方が先なので、同じデータなら毎回同じ順序になります。`mode` は常に `"popularity"` です。`mode`、`adaptive`、`min_score`、`events_norm`、`fusion_method`、`explore`、`explain` はこのルートのフィールドではなく、`Unknown field: <name>` で `400` になります。

## 内省ルート

### `GET /info`

```json
{
  "cache": {
    "cache_enabled": true,
    "cache_entries": 0,
    "cache_hit_rate": 0.0,
    "cache_hits": 0,
    "cache_memory_bytes": 0,
    "cache_misses": 0,
    "evictions": 0,
    "total_queries": 0,
    "total_time_saved_ms": 0.0
  },
  "commandstats": {
    "cache": {"calls": 0, "failed": 0},
    "config": {"calls": 0, "failed": 0},
    "ctxdel": {"calls": 0, "failed": 0},
    "ctxget": {"calls": 0, "failed": 0},
    "dump": {"calls": 0, "failed": 0},
    "event": {"calls": 0, "failed": 0},
    "info": {"calls": 1, "failed": 0},
    "itemdel": {"calls": 0, "failed": 0},
    "metaset": {"calls": 0, "failed": 0},
    "other": {"calls": 0, "failed": 0},
    "rec": {"calls": 0, "failed": 0},
    "replication": {"calls": 0, "failed": 0},
    "sim": {"calls": 0, "failed": 0},
    "top": {"calls": 0, "failed": 0},
    "vecdel": {"calls": 0, "failed": 0},
    "vecset": {"calls": 0, "failed": 0}
  },
  "data": {
    "contexts": 0,
    "deleted_item_events_dropped": 0,
    "deleted_items": 0,
    "dimension": 0,
    "metadata_items": 0,
    "total_events": 0,
    "tracked_ids": 0,
    "vectors": 0
  },
  "maintenance": {
    "context_states_evicted": 0,
    "contexts_evicted": 0,
    "cooccurrence_pairs": 0,
    "cooccurrence_sweep_passes": 0,
    "cooccurrence_sweep_removed": 0,
    "decay_last_duration_ms": 0.0,
    "decay_last_timestamp": 0,
    "decay_runs": 0,
    "snapshot_last_duration_ms": 0,
    "snapshot_last_size_bytes": 0
  },
  "memory": {
    "ann_index_bytes": 0,
    "ann_stash_bytes": 0,
    "available_system_memory_bytes": 76718260224,
    "available_system_memory_human": "71.4GB",
    "cooccurrence_bytes": 296,
    "events_bytes": 960,
    "memory_health": "healthy",
    "memory_limit_bytes": 0,
    "memory_limited": false,
    "metadata_bytes": 208,
    "process_rss_bytes": 12189696,
    "process_rss_human": "11.6MB",
    "process_rss_peak_bytes": 12189696,
    "process_rss_peak_human": "11.6MB",
    "system_memory_usage_ratio": 0.4418,
    "total_system_memory_bytes": 137438953472,
    "total_system_memory_human": "128GB",
    "used_memory_bytes": 1880,
    "used_memory_human": "1.84KB",
    "vector_matrix_bytes": 0,
    "vectors_bytes": 416
  },
  "replication": {
    "replicas": [],
    "replication_applied_sequence": 0,
    "replication_config_mismatch": false,
    "replication_connections_refused_acl": 0,
    "replication_connections_refused_limit": 0,
    "replication_full_syncs": 0,
    "replication_handover_state": "none",
    "replication_handshakes_refused": 0,
    "replication_history_id": "",
    "replication_lag_ms": 0,
    "replication_lag_records": 0,
    "replication_last_handover_result": "",
    "replication_link_state": "none",
    "replication_records_skipped": 0,
    "replication_replicas": 0,
    "replication_source": "",
    "role": "primary",
    "wal_durable_sequence": 0,
    "wal_sequence": 0
  },
  "server": {
    "uptime_seconds": 0,
    "version": "0.9.0"
  },
  "stats": {
    "active_connections": 0,
    "busy_workers": 0,
    "connections_closed_response_buffer_limit": 0,
    "connections_refused_acl": 0,
    "connections_refused_limit": 0,
    "connections_refused_per_ip": 0,
    "event_commands": 0,
    "failed_commands": 0,
    "http_active_connections": 1,
    "http_busy_workers": 1,
    "http_connections_received": 1,
    "queued_connections": 0,
    "requests_refused_acl": 0,
    "requests_refused_auth": 0,
    "requests_refused_buffer_limit": 0,
    "requests_refused_busy": 0,
    "requests_refused_rate_limit": 0,
    "sim_commands": 0,
    "total_commands_processed": 1,
    "total_connections_received": 0,
    "vecset_commands": 0,
    "wal_replay_records_skipped": 0
  }
}
```

`server` は `version` と `uptime_seconds` を、`stats` は `# Stats` セクションのカウンタを、`commandstats` は TCP の `INFO` の `# Commandstats` セクションと同じコマンドグループ別の呼び出し数と失敗数を運びます。`memory`、`cache`、`data`、`maintenance`、`replication` は、同名のセクションの行を TCP と同じキー名で持ち、各項目の意味は [protocol.md](./protocol.md) で説明します。フラグは JSON の真偽値、件数・サイズ・比率は数値です。`memory.used_memory_bytes` は 4 つのストアが保持するメモリで、`events_bytes`、`vectors_bytes`、`cooccurrence_bytes`、`metadata_bytes` の合計です。`vector_matrix_bytes` はベクトル行列だけの大きさです。`process_rss*` の行はプロセスのメモリ情報が読める場合にだけ、`*_system_memory*` の行と `system_memory_usage_ratio` はシステムのメモリ情報が読める場合にだけ現れます。`memory.ann_index_bytes`、`ann_stash_bytes`、`memory_limit_bytes`、`memory_limited` は、TCP の `INFO` の同名の行と同じ値です。`cache` の行は常にそろっていて、キャッシュが接続されていなければすべて 0 で、`cache_enabled` は `false` です。`data` はストアの値を持ちます。`total_events` は状態を変えたイベントの数、`tracked_ids` は共起インデックスが把握しているアイテムの数、`metadata_items` はメタデータのマップを保存しているアイテムの数で、`deleted_items` と `deleted_item_events_dropped` は TCP の `INFO` の同名の行と同じ値です。`maintenance` では、`decay_last_duration_ms` は直近の減衰が共起インデックスの排他ロックを握っていた時間、`cooccurrence_pairs` は有向の辺の数、`snapshot_last_size_bytes` と `snapshot_last_duration_ms` は直近に成功したスナップショットの値です（初回の前は 0）。`replication` は `GET /replication/status` の本体から `status` メンバーを除いたもので、`# Replication` セクションのキーを持ち、レプリカごとの行は配列 `replicas` になります。[レプリケーション](./replication.md#監視)を参照してください。`GET /info` に `status` メンバーはありません。

### `GET /config`

```json
{
  "cache": {"enabled": true, "max_memory_mb": 32, "ttl_sec": 3600},
  "network": {"allow_cidrs": ["127.0.0.1/32"], "monitoring_allow_cidrs": []},
  "replication": {"initial_role": "primary", "password": "***"},
  "security": {"auth_enabled": true, "requirepass": "***"},
  "similarity": {"default_top_k": 100, "sample_size": 0}
}
```

本体は稼働中の設定を 1 つの JSON オブジェクトにしたもので、`CONFIG SHOW` が YAML で表示するのと同じツリーです。セクションごとに 1 つのメンバーを持ち、`status` のエンベロープはありません。サンプルは一部のセクションだけに省略しています。`security.requirepass` と `replication.password` は `***` と表示され、`security.auth_enabled` はパスワードが設定されているかどうかを報告します。

### `GET /cache/stats`

```json
{
  "avg_hit_latency_ms": 0.0,
  "avg_miss_latency_ms": 8.329999999999999e-05,
  "cache_enabled": true,
  "cache_entries": 0,
  "cache_hit_rate": 0.0,
  "cache_hits": 0,
  "cache_memory_bytes": 0,
  "cache_memory_mb": 0.0,
  "cache_misses": 10,
  "cache_misses_invalidated": 0,
  "cache_misses_not_found": 10,
  "compression_enabled": true,
  "eviction_batch_size": 10,
  "evictions": 0,
  "max_memory_mb": 32,
  "min_query_cost_ms": 10.0,
  "status": "ok",
  "total_queries": 10,
  "total_time_saved_ms": 0.0,
  "ttl_expirations": 0,
  "ttl_sec": 600
}
```

`ttl_sec` と `min_query_cost_ms` は現在値を反映し、実行時変数 `cache.ttl_sec` と `cache.min_query_cost_ms` で変更できます。キャッシュコントローラが接続されていない場合、このルートは `500` を返します。

キーは TCP の `CACHE STATS` と同じで、`status` の後ろに同じ順で並びます。`cache_enabled` と `compression_enabled` は JSON の真偽値（TCP では `0` と `1`）で、残りは数値です。

## キャッシュ管理

### `POST /cache/clear`

リクエストにフィールドはありません。空のボディか `{}` を送ります。どのフィールドも `Unknown field: <name>` で、JSON オブジェクトでないボディは `Request body must be a JSON object` です。

```json
{"entries_removed":0,"status":"ok"}
```

`entries_removed` は消去前に取得したエントリ数です。

### `POST /cache/enable` と `POST /cache/disable`

どちらもフィールドはありません。空のボディか `{}` を送ります。どのフィールドも `Unknown field: <name>` です。

```json
{"enabled":true,"status":"ok"}
```

```json
{"enabled":false,"status":"ok"}
```

`enable` は `"enabled":true`、`disable` は `"enabled":false` を返します。どちらも実行時変数 `cache.enabled` を設定するため、変更は再度設定するかサーバーを再起動するまで続きます。

## スナップショット管理

### `POST /dump/save`

```json
{"filepath": "nvecd.nvec"}
```

`filepath` は省略できます。ボディが空、またはフィールドがない場合は `snapshot.default_filename` を使います。JSON オブジェクトでないボディや文字列でない `filepath` は `400` です。パスは `snapshot.dir` の内側で解決され、そこから逃げるパスは `400` です。

```json
{"completed":false,"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}
```

`filepath` はサーバーが使った解決済みの絶対パスです。`completed` はファイルの準備ができているかどうかを表します。既定の `snapshot.mode: fork` では、書き込みプロセスの子が生成された時点で応答が返り、ファイルはまだ読めないので `false` です。`snapshot.mode: lock` では、ファイルを書き終えてから応答が返るので `true` です。TCP の `DUMP SAVE` は同じ事実を `DUMP_SAVE_STARTED` と `DUMP_SAVED` で伝えます。

`completed` が `false` のときは、`snapshot.status` が `completed` で `snapshot.filepath` がここで返ったパスになるまで、または `failed`（`error` に理由があります）になるまで `GET /dump/status` を呼びます。そのあと `snapshot.file_size` で公開されたファイルの大きさを読みます。ファイルのコピーや読み込みは、その後に行ってください。`completed` が `true` ならポーリングは不要です。`/dump/status` が報告するのはバックグラウンドの保存だけで、lock モードの保存はそこに現れません。

### `POST /dump/load`

```json
{"filepath": "nvecd.nvec"}
```

`filepath` は必須で、空でない文字列でなければなりません。空の `"filepath":""` は `Missing field: filepath` です。`/dump/verify` と `/dump/info` は代わりにクエリパラメータで受け取ります。

```json
{"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}
```

ファイルが存在しない場合は `404` で、メッセージに元の open 失敗が入ります。`snapshot.dir` から逃げるパスは `400` です。

### `GET /dump/verify`

```bash
curl 'http://127.0.0.1:8080/dump/verify?filepath=nvecd.nvec' -H 'Authorization: Bearer s3cret'
```

`filepath` は `/dump/load` と同じく必須で、空であってはなりません。ない場合や空の場合は `Missing query parameter: filepath` です。パスはクエリ文字列で渡すので、アクセスログや中継のログに残ります。

```json
{"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok","valid":true}
```

存在するが壊れている、または読めないスナップショットには `422` を返し、通常のエラーフィールドに加えて、解決済みのパスと false の `valid` が付きます。

```json
{
  "code": "CORRUPT",
  "error": "Snapshot verification failed for /var/lib/nvecd/snapshots/bad.nvec: ...",
  "filepath": "/var/lib/nvecd/snapshots/bad.nvec",
  "valid": false
}
```

それ以外の失敗（存在しないファイル、`snapshot.dir` の外のパス、パラメータの欠落）は、対応付けられたステータスで、素の `{"code","error"}` オブジェクトを返します。たとえば `NOTFOUND` の `404` です。

### `GET /dump/info`

```bash
curl 'http://127.0.0.1:8080/dump/info?filepath=nvecd.nvec' -H 'Authorization: Bearer s3cret'
```

`filepath` は `/dump/verify` と同じく必須で、空であってはなりません。

```json
{
  "filepath": "/var/lib/nvecd/snapshots/nvecd.nvec",
  "info": {
    "file_size": 465,
    "flags": 16,
    "has_statistics": false,
    "stores": 6,
    "timestamp": 1795872917,
    "version": 3
  },
  "status": "ok"
}
```

`version`、`stores`、`flags`、`file_size`、`timestamp` は数値で、`has_statistics` は真偽値です。`version` はサーバーのバージョンではなくスナップショットファイル形式のバージョンで、`timestamp` はスナップショットを書いた時刻を Unix 秒で表します。`filepath` は、`/dump/save`、`/dump/load`、`/dump/verify` と同じく、ハンドラが読んだ解決済みの絶対パスです。

### `GET /dump/status`

ボディを取りません。`snapshot` が TCP の `DUMP STATUS` ブロックと同じフィールドを、同じ名前で運びます。`snapshot.status` の状態名も同じ小文字です。`pid`、`start_time`、`end_time`、`file_size` は数値です。`start_time` と `end_time` は Unix 秒、`file_size` はバイト数です。

| `snapshot.status` | 追加フィールド |
|---|---|
| `idle` | なし |
| `in_progress` | `filepath`、`pid`、`start_time` |
| `completed` | `filepath`、`start_time`、`end_time`、`file_size` |
| `failed` | `filepath`、`start_time`、`end_time`、`error` |

```json
{"snapshot":{"end_time":1788427643,"file_size":465,"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","start_time":1788427643,"status":"completed"},"status":"ok"}
```

```json
{"snapshot":{"status":"idle"},"status":"ok"}
```

最後に完了したスナップショットのサイズは、`GET /info` の `snapshot_last_size_bytes` と `/metrics` の `nvecd_snapshot_last_size_bytes` にもあります。`snapshot` が表すのはバックグラウンドの書き込みプロセスだけで、fork によるスナップショットはすべてここを通ります。`snapshot.mode: fork` での `/dump/save`、スナップショットスケジューラ、減衰保守のスナップショットがそれです。lock モードの保存はリクエストのスレッドで実行されるため表示されませんが、`snapshot.mode: lock` でもスケジューラと保守のスナップショットは表示されるので、常に `idle` になるわけではありません。最上位の `status` は、リクエスト自体が成功していれば常に `ok` です。

## ヘルスチェック

5 つあり、いずれも資格情報による認証の対象外で、コマンドとしても計上されません。5 つのプローブと `/metrics` の 6 つのルートが、`network.monitoring_allow_cidrs` の許可の対象です。これらには、[メトリクス](#メトリクス)に記載したアドレスの検査が先に適用されます。

`GET /health` — 素朴な生存確認で、リスナーが受け付けるアドレスには `200` を返します。`network.allow_cidrs` の外側かつ `network.monitoring_allow_cidrs` の外側の送信元には、接続の時点でリクエストを読む前に `403` を返すので、どのプローブにも `/metrics` にも届きません。

```json
{"status":"ok","timestamp":1788427653}
```

`GET /health/live` — オーケストレータ向けの liveness プローブで、プロセスが動いている間は常に `200` です。

```json
{"status":"alive","timestamp":1788427653}
```

`GET /health/ready` — readiness プローブです。スナップショットを読み込んでいなければ `200` を返します。

```json
{"loading":false,"status":"ready","timestamp":1788427653}
```

読み込み中は `503` です。

```json
{"loading":true,"reason":"loading","status":"not_ready","timestamp":1788427653}
```

`GET /health/detail` — コンポーネントごとの状態で、常に `200` です。これは `/info` と同じ形ではありません。

```json
{
  "components": {
    "cooccurrence_index": {"status": "ok", "tracked_ids": 2},
    "event_store": {"contexts": 1, "status": "ok", "total_events": 4},
    "metadata_store": {"metadata_items": 1, "status": "ok"},
    "server": {"loading": false, "status": "ready"},
    "vector_store": {"dimension": 4, "status": "ok", "vectors": 1}
  },
  "status": "healthy",
  "timestamp": 1788427653,
  "uptime_seconds": 44
}
```

最上位の `status` はスナップショット読み込み中が `degraded`、それ以外が `healthy` です。`components.server.status` は同じ条件で `loading` または `ready` になります。ストアが接続されていないコンポーネントは `components` から省かれます。各コンポーネントは、ストアの値を `INFO` と同じキー名で持ちます。`event_store` は `contexts` と `total_events`、`vector_store` は `vectors` と `dimension`、`cooccurrence_index` は `tracked_ids`、`metadata_store` は `metadata_items` です。

`GET /health/primary` — 書き込みの振り分け用のプローブです。書き込みを受けるノードでは `200` を返します。

```json
{"status":"primary","timestamp":1788427653}
```

それ以外のノードでは、`reason` に `replica`、`role_change_in_progress`、`durability_failed` のいずれかを入れて `503` を返します。

```json
{"reason":"replica","status":"not_primary","timestamp":1788427653}
```

メモリの上限に達したノードや lock モードで保存しているノードも `200` のままです。書き込みを受けられるのはそのノードだけだからです。書き込み用の仮想 IP やロードバランサーはこのプローブに向けます。[レプリケーション](./replication.md#監視)を参照してください。

## メトリクス

`GET /metrics` は Prometheus のテキスト表現形式を、コンテンツタイプ `text/plain; version=0.0.4; charset=utf-8` で返します。

リクエストは、送信元アドレスが `network.allow_cidrs` に入っていれば受け付けられます。`GET /health`、`/health/live`、`/health/ready`、`/health/detail`、`/health/primary`、`/metrics` では、`network.monitoring_allow_cidrs` に入っているアドレスも受け付けられます。これにより、監視のホストは、検索や読み取りを許されないまま取得できます。リストは既定で空で、その場合は `allow_cidrs` だけが効きます。どちらのリストにも入っていないアドレスには、接続の時点でリクエストを読む前に `403` を返します。`POST /metrics`、末尾にスラッシュを付けたパス、`OPTIONS` はこの 6 つのルートに含まれないので、`monitoring_allow_cidrs` にだけ入っている送信元には `403` を返します。検索・書き込み・内省の各ルートでも同じです。このリストは TCP ポートと Unix ソケットには適用されません。広い範囲を入れると、その範囲のすべてのアドレスにプローブとメトリクスの値が見えます。

```yaml
network:
  allow_cidrs:
    - "10.0.1.0/24"
  monitoring_allow_cidrs:
    - "10.0.9.5/32"
```

```text
# HELP nvecd_commands_total Total commands processed
# TYPE nvecd_commands_total counter
nvecd_commands_total{command="event"} 0
nvecd_commands_total{command="sim"} 0
nvecd_commands_total{command="vecset"} 0
nvecd_commands_total{command="vecdel"} 0
nvecd_commands_total{command="metaset"} 0
nvecd_commands_total{command="itemdel"} 0
nvecd_commands_total{command="ctxdel"} 0
nvecd_commands_total{command="ctxget"} 0
nvecd_commands_total{command="rec"} 0
nvecd_commands_total{command="top"} 0
nvecd_commands_total{command="info"} 0
nvecd_commands_total{command="config"} 0
nvecd_commands_total{command="dump"} 0
nvecd_commands_total{command="cache"} 0
nvecd_commands_total{command="replication"} 0
nvecd_commands_total{command="other"} 0

# HELP nvecd_commands_failed_total Commands that did not succeed
# TYPE nvecd_commands_failed_total counter
nvecd_commands_failed_total{command="event"} 0
nvecd_commands_failed_total{command="sim"} 0
nvecd_commands_failed_total{command="vecset"} 0
nvecd_commands_failed_total{command="vecdel"} 0
nvecd_commands_failed_total{command="metaset"} 0
nvecd_commands_failed_total{command="itemdel"} 0
nvecd_commands_failed_total{command="ctxdel"} 0
nvecd_commands_failed_total{command="ctxget"} 0
nvecd_commands_failed_total{command="rec"} 0
nvecd_commands_failed_total{command="top"} 0
nvecd_commands_failed_total{command="info"} 0
nvecd_commands_failed_total{command="config"} 0
nvecd_commands_failed_total{command="dump"} 0
nvecd_commands_failed_total{command="cache"} 0
nvecd_commands_failed_total{command="replication"} 0
nvecd_commands_failed_total{command="other"} 0

# HELP nvecd_start_time_seconds Unix time the server started
# TYPE nvecd_start_time_seconds gauge
nvecd_start_time_seconds 1788427609

# HELP nvecd_connections_received_total TCP and Unix-socket connections accepted since start
# TYPE nvecd_connections_received_total counter
nvecd_connections_received_total 0

# HELP nvecd_active_connections TCP and Unix-socket connections currently open
# TYPE nvecd_active_connections gauge
nvecd_active_connections 0

# HELP nvecd_http_connections_received_total HTTP connections accepted since start
# TYPE nvecd_http_connections_received_total counter
nvecd_http_connections_received_total 1

# HELP nvecd_http_active_connections HTTP connections currently open
# TYPE nvecd_http_active_connections gauge
nvecd_http_active_connections 1

# HELP nvecd_connections_refused_limit_total TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
# TYPE nvecd_connections_refused_limit_total counter
nvecd_connections_refused_limit_total 0

# HELP nvecd_connections_refused_acl_total TCP and HTTP connections refused at accept because neither network.allow_cidrs nor, on HTTP, network.monitoring_allow_cidrs admits the address
# TYPE nvecd_connections_refused_acl_total counter
nvecd_connections_refused_acl_total 0

# HELP nvecd_connections_refused_per_ip_total TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
# TYPE nvecd_connections_refused_per_ip_total counter
nvecd_connections_refused_per_ip_total 0
# HELP nvecd_connections_closed_response_buffer_limit_total TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or performance.reactor_max_total_buffered_bytes
# TYPE nvecd_connections_closed_response_buffer_limit_total counter
nvecd_connections_closed_response_buffer_limit_total 0
# HELP nvecd_requests_refused_acl_total HTTP requests refused because the allow-list of their route does not admit the address
# TYPE nvecd_requests_refused_acl_total counter
nvecd_requests_refused_acl_total 0
# HELP nvecd_requests_refused_rate_limit_total TCP and HTTP requests that found their rate-limit bucket empty
# TYPE nvecd_requests_refused_rate_limit_total counter
nvecd_requests_refused_rate_limit_total 0
# HELP nvecd_requests_refused_buffer_limit_total TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
# TYPE nvecd_requests_refused_buffer_limit_total counter
nvecd_requests_refused_buffer_limit_total 0
# HELP nvecd_requests_refused_busy_total TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
# TYPE nvecd_requests_refused_busy_total counter
nvecd_requests_refused_busy_total 0
# HELP nvecd_requests_refused_auth_total TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password or a wrong one
# TYPE nvecd_requests_refused_auth_total counter
nvecd_requests_refused_auth_total 0

# HELP nvecd_busy_workers Worker threads serving a TCP or Unix-socket connection
# TYPE nvecd_busy_workers gauge
nvecd_busy_workers 0

# HELP nvecd_queued_connections TCP and Unix-socket connections with requests waiting for a worker thread
# TYPE nvecd_queued_connections gauge
nvecd_queued_connections 0

# HELP nvecd_http_busy_workers HTTP worker threads serving a request
# TYPE nvecd_http_busy_workers gauge
nvecd_http_busy_workers 1

# HELP nvecd_wal_replay_records_skipped_total WAL records startup replay skipped as an intended gap
# TYPE nvecd_wal_replay_records_skipped_total counter
nvecd_wal_replay_records_skipped_total 0

# HELP nvecd_memory_bytes Memory held by the event, vector, co-occurrence and metadata stores in bytes
# TYPE nvecd_memory_bytes gauge
nvecd_memory_bytes 1880

# HELP nvecd_ann_index_bytes Memory held by the ANN index structure
# TYPE nvecd_ann_index_bytes gauge
nvecd_ann_index_bytes 0

# HELP nvecd_ann_stash_bytes Memory held by ANN rows kept for replaced vectors
# TYPE nvecd_ann_stash_bytes gauge
nvecd_ann_stash_bytes 0

# HELP nvecd_memory_limit_bytes Runtime memory limit in bytes (0 = none)
# TYPE nvecd_memory_limit_bytes gauge
nvecd_memory_limit_bytes 0

# HELP nvecd_memory_limited Growing writes are refused at the memory limit (1 = yes)
# TYPE nvecd_memory_limited gauge
nvecd_memory_limited 0

# HELP nvecd_cache_entries Current cache entries
# TYPE nvecd_cache_entries gauge
nvecd_cache_entries 0

# HELP nvecd_cache_memory_bytes Current cache memory usage
# TYPE nvecd_cache_memory_bytes gauge
nvecd_cache_memory_bytes 0

# HELP nvecd_cache_queries_total Total cache queries
# TYPE nvecd_cache_queries_total counter
nvecd_cache_queries_total 0

# HELP nvecd_cache_hits_total Total cache hits
# TYPE nvecd_cache_hits_total counter
nvecd_cache_hits_total 0

# HELP nvecd_cache_misses_total Total cache misses
# TYPE nvecd_cache_misses_total counter
nvecd_cache_misses_total 0

# HELP nvecd_cache_hit_ratio Cache hit ratio (0 to 1)
# TYPE nvecd_cache_hit_ratio gauge
nvecd_cache_hit_ratio 0

# HELP nvecd_contexts Contexts stored
# TYPE nvecd_contexts gauge
nvecd_contexts 0

# HELP nvecd_vectors Vectors stored
# TYPE nvecd_vectors gauge
nvecd_vectors 0

# HELP nvecd_metadata_items Items with a metadata map stored, an emptied one included
# TYPE nvecd_metadata_items gauge
nvecd_metadata_items 0

# HELP nvecd_events_total Events that changed a context's state since start (deduplicated and no-op events excluded)
# TYPE nvecd_events_total counter
nvecd_events_total 0

# HELP nvecd_deleted_items Number of permanently deleted item ids
# TYPE nvecd_deleted_items gauge
nvecd_deleted_items 0

# HELP nvecd_deleted_item_events_dropped_total Events dropped because their item was deleted
# TYPE nvecd_deleted_item_events_dropped_total counter
nvecd_deleted_item_events_dropped_total 0

# HELP nvecd_decay_runs_total Decays applied with events.decay_factor below 1
# TYPE nvecd_decay_runs_total counter
nvecd_decay_runs_total 0

# HELP nvecd_decay_last_duration_seconds Time the newest decay held the co-occurrence index
# TYPE nvecd_decay_last_duration_seconds gauge
nvecd_decay_last_duration_seconds 0

# HELP nvecd_decay_last_timestamp_seconds Unix time of the newest decay (0 = none)
# TYPE nvecd_decay_last_timestamp_seconds gauge
nvecd_decay_last_timestamp_seconds 0

# HELP nvecd_cooccurrence_pairs Stored directed co-occurrence edges
# TYPE nvecd_cooccurrence_pairs gauge
nvecd_cooccurrence_pairs 0

# HELP nvecd_cooccurrence_sweep_passes_total Full passes the background sweep completed
# TYPE nvecd_cooccurrence_sweep_passes_total counter
nvecd_cooccurrence_sweep_passes_total 0

# HELP nvecd_cooccurrence_sweep_removed_total Directed edges the background sweep removed
# TYPE nvecd_cooccurrence_sweep_removed_total counter
nvecd_cooccurrence_sweep_removed_total 0

# HELP nvecd_contexts_evicted_total Contexts evicted by events.max_contexts
# TYPE nvecd_contexts_evicted_total counter
nvecd_contexts_evicted_total 0

# HELP nvecd_context_states_evicted_total Item states dropped by events.context_buffer_size
# TYPE nvecd_context_states_evicted_total counter
nvecd_context_states_evicted_total 0

# HELP nvecd_snapshot_last_size_bytes Size of the newest successful snapshot
# TYPE nvecd_snapshot_last_size_bytes gauge
nvecd_snapshot_last_size_bytes 0

# HELP nvecd_snapshot_last_duration_seconds Time the newest successful snapshot took
# TYPE nvecd_snapshot_last_duration_seconds gauge
nvecd_snapshot_last_duration_seconds 0

# HELP nvecd_replication_role Replication role (1 = primary, 0 = replica)
# TYPE nvecd_replication_role gauge
nvecd_replication_role 1

# HELP nvecd_wal_sequence Last sequence written to the WAL
# TYPE nvecd_wal_sequence gauge
nvecd_wal_sequence 0

# HELP nvecd_wal_durable_sequence Last WAL sequence known to be on disk
# TYPE nvecd_wal_durable_sequence gauge
nvecd_wal_durable_sequence 0

# HELP nvecd_replication_link_up Link to the primary is streaming (1 = yes)
# TYPE nvecd_replication_link_up gauge
nvecd_replication_link_up 0

# HELP nvecd_replication_applied_sequence Last primary sequence this replica applied
# TYPE nvecd_replication_applied_sequence gauge
nvecd_replication_applied_sequence 0

# HELP nvecd_replication_lag_records Records this replica is behind the primary
# TYPE nvecd_replication_lag_records gauge
nvecd_replication_lag_records 0

# HELP nvecd_replication_lag_seconds Seconds since this replica was last caught up
# TYPE nvecd_replication_lag_seconds gauge
nvecd_replication_lag_seconds 0

# HELP nvecd_replication_replicas Replicas connected to this primary
# TYPE nvecd_replication_replicas gauge
nvecd_replication_replicas 0

# HELP nvecd_replication_config_mismatch A replica reports a different events configuration
# TYPE nvecd_replication_config_mismatch gauge
nvecd_replication_config_mismatch 0

# HELP nvecd_replication_records_skipped_total Replicated records skipped for the same reasons startup replay skips them
# TYPE nvecd_replication_records_skipped_total counter
nvecd_replication_records_skipped_total 0

# HELP nvecd_replication_full_syncs_total Full syncs loaded or served since start
# TYPE nvecd_replication_full_syncs_total counter
nvecd_replication_full_syncs_total 0
# HELP nvecd_replication_connections_refused_limit_total Replication-listener connections refused at accept because its 16 connection slots were taken
# TYPE nvecd_replication_connections_refused_limit_total counter
nvecd_replication_connections_refused_limit_total 0
# HELP nvecd_replication_connections_refused_acl_total Replication-listener connections refused at accept because network.allow_cidrs does not admit the address
# TYPE nvecd_replication_connections_refused_acl_total counter
nvecd_replication_connections_refused_acl_total 0
# HELP nvecd_replication_handshakes_refused_total Replication handshakes this node's replication listener answered with a refuse frame
# TYPE nvecd_replication_handshakes_refused_total counter
nvecd_replication_handshakes_refused_total 0

# HELP nvecd_replication_handover_unresolved A handover never got the target's answer (1 = yes)
# TYPE nvecd_replication_handover_unresolved gauge
nvecd_replication_handover_unresolved 0
```

メトリクス名は `nvecd_` に INFO のキーを続けたものです。カウンタは `_total` で終わり、キーの先頭の `total_` はその末尾に移ります。`_ms` で終わるキーは代わりに `_seconds` で終わり、値は秒で出力します。`_timestamp` で終わるキーには `_seconds` が付きます。次の 7 つは例外です。`used_memory_bytes` は `nvecd_memory_bytes`、`total_queries` は `nvecd_cache_queries_total`、`cache_hit_rate` は `nvecd_cache_hit_ratio`、`uptime_seconds` は `nvecd_start_time_seconds`（稼働時間ではなく起動した Unix 時刻）、`role` は `nvecd_replication_role`（プライマリなら 1）、`replication_link_state` は `nvecd_replication_link_up`（`streaming` の間は 1）、`replication_handover_state` は `nvecd_replication_handover_unresolved`（`unresolved` の間は 1）です。`nvecd_commands_total` と `nvecd_commands_failed_total` は `INFO` の `# Commandstats` セクションに対応し、INFO のキーはありません。

| Metric | Type | INFO key | Meaning |
|---|---|---|---|
| `nvecd_commands_total` | counter | — | 処理したコマンドの数。コマンドグループ（`event`、`sim`、`vecset`、`vecdel`、`metaset`、`itemdel`、`ctxdel`、`ctxget`、`rec`、`top`、`info`、`config`、`dump`、`cache`、`replication`、`other`）ごとに 1 系列で、合計が全体と一致します |
| `nvecd_commands_failed_total` | counter | — | 成功しなかったコマンドの数。`command` ラベルは同じです |
| `nvecd_start_time_seconds` | gauge | `uptime_seconds` | サーバーが起動した Unix 時刻（秒） |
| `nvecd_connections_received_total` | counter | `total_connections_received` | 起動以降に受け付けた TCP と Unix ソケットの接続の数 |
| `nvecd_active_connections` | gauge | `active_connections` | 現在開いている TCP と Unix ソケットの接続の数。`http_active_connections` と合わせて `performance.max_connections` の枠を使います |
| `nvecd_http_connections_received_total` | counter | `http_connections_received` | 起動以降に受け付けた HTTP 接続の数 |
| `nvecd_http_active_connections` | gauge | `http_active_connections` | 現在開いている HTTP 接続の数。待機中の keep-alive 接続も含みます。TCP と Unix ソケットの接続と同じ `performance.max_connections` の枠を使います |
| `nvecd_connections_refused_limit_total` | counter | `connections_refused_limit` | `performance.max_connections` に達していたために受け付けの時点で拒否した、TCP・Unix ソケット・HTTP の接続の数 |
| `nvecd_connections_refused_acl_total` | counter | `connections_refused_acl` | `network.allow_cidrs` にも、HTTP では `network.monitoring_allow_cidrs` にもアドレスが入っていないために受け付けの時点で拒否した、TCP・HTTP の接続の数 |
| `nvecd_connections_refused_per_ip_total` | counter | `connections_refused_per_ip` | `performance.max_connections_per_ip` に達していたために受け付けの時点で拒否した、TCP・HTTP の接続の数 |
| `nvecd_connections_closed_response_buffer_limit_total` | counter | `connections_closed_response_buffer_limit` | 応答が接続あたり 16 MiB のレスポンスのバッファか `performance.reactor_max_total_buffered_bytes` に収まらなかったために閉じた、TCP・Unix ソケットの接続の数 |
| `nvecd_requests_refused_acl_total` | counter | `requests_refused_acl` | ルートの許可リストにアドレスが入っていないために拒否した、HTTP のリクエストの数 |
| `nvecd_requests_refused_rate_limit_total` | counter | `requests_refused_rate_limit` | レート制限のバケットが空だった、TCP・HTTP のリクエストの数 |
| `nvecd_requests_refused_buffer_limit_total` | counter | `requests_refused_buffer_limit` | 大きすぎるとして拒否した、TCP・Unix ソケット・HTTP のリクエストの数。`performance.max_query_bytes` を超えたもの、HTTP ではリクエストターゲットが 8192 バイトを超えたもの、TCP と Unix ソケットでは `performance.reactor_max_total_buffered_bytes` を超えたものを数えます |
| `nvecd_requests_refused_busy_total` | counter | `requests_refused_busy` | ワーカープールが受け付けなかったために `SERVER_BUSY` で拒否した、TCP・Unix ソケットのリクエストの数 |
| `nvecd_requests_refused_auth_total` | counter | `requests_refused_auth` | `security.requirepass` が設定されていて、パスワードがないか間違っていたために拒否した、TCP・Unix ソケット・HTTP のリクエストの数 |
| `nvecd_busy_workers` | gauge | `busy_workers` | TCP と Unix ソケットの接続を処理中のワーカースレッドの数 |
| `nvecd_queued_connections` | gauge | `queued_connections` | リクエストがワーカースレッドを待っている TCP と Unix ソケットの接続の数 |
| `nvecd_http_busy_workers` | gauge | `http_busy_workers` | HTTP のリクエストを処理中のワーカースレッドの数。`/metrics` を読んでいるリクエスト自身も含みます。HTTP のリクエストは待ち行列で待たないので、HTTP の飽和はこの数で見ます |
| `nvecd_wal_replay_records_skipped_total` | counter | `wal_replay_records_skipped` | 起動時のリプレイが想定された欠落として読み飛ばした WAL レコードの数 |
| `nvecd_memory_bytes` | gauge | `used_memory_bytes` | イベントストア、ベクトルストア、共起インデックス、メタデータストアの合計で、`used_memory_bytes` と同じ値です。キャッシュと ANN インデックスは含みません |
| `nvecd_ann_index_bytes` | gauge | `ann_index_bytes` | ANN インデックスのメモリ。インデックスが無ければ 0 |
| `nvecd_ann_stash_bytes` | gauge | `ann_stash_bytes` | そのうち、置き換えられたベクトルの古い行を次の再構築まで持っている部分 |
| `nvecd_memory_limit_bytes` | gauge | `memory_limit_bytes` | `memory.limit_mb` をバイトにした値。上限が無ければ 0 |
| `nvecd_memory_limited` | gauge | `memory_limited` | メモリ上限でデータを増やす書き込みを拒否している間は 1 |
| `nvecd_cache_entries` | gauge | `cache_entries` | 現在保持しているエントリの数 |
| `nvecd_cache_memory_bytes` | gauge | `cache_memory_bytes` | キャッシュが使っているメモリ |
| `nvecd_cache_queries_total` | counter | `total_queries` | キャッシュの参照回数 |
| `nvecd_cache_hits_total` | counter | `cache_hits` | キャッシュのヒット数 |
| `nvecd_cache_misses_total` | counter | `cache_misses` | キャッシュのミス数 |
| `nvecd_cache_hit_ratio` | gauge | `cache_hit_rate` | ヒット率（0 から 1） |
| `nvecd_contexts` | gauge | `contexts` | 状態を 1 つ以上持つコンテキストの数 |
| `nvecd_vectors` | gauge | `vectors` | 保存しているベクトルの数 |
| `nvecd_metadata_items` | gauge | `metadata_items` | メタデータのマップを保存しているアイテムの数（空にしたマップも含む） |
| `nvecd_events_total` | counter | `total_events` | 起動以降にコンテキストの状態を変えたイベントの数。重複除去されたイベントと変化のないイベントは数えません |
| `nvecd_deleted_items` | gauge | `deleted_items` | `ITEMDEL` で恒久的に削除したアイテム ID の数 |
| `nvecd_deleted_item_events_dropped_total` | counter | `deleted_item_events_dropped` | アイテムが削除済みだったために捨てたイベントの数 |
| `nvecd_decay_runs_total` | counter | `decay_runs` | 起動以降に `events.decay_factor` を 1 未満にして適用した減衰の回数。停止後の追いつきは 1 回と数え、WAL のリプレイ分を含みます |
| `nvecd_decay_last_duration_seconds` | gauge | `decay_last_duration_ms` | 直近の減衰が共起インデックスを排他的に保持していた時間（秒）。読み取り側が待たされた最長の時間です |
| `nvecd_decay_last_timestamp_seconds` | gauge | `decay_last_timestamp` | 直近の減衰の Unix 時刻。一度も減衰していなければ 0 |
| `nvecd_cooccurrence_pairs` | gauge | `cooccurrence_pairs` | 保存している有向の共起の辺の数。掃除がまだ消していない閾値未満の辺も含みます |
| `nvecd_cooccurrence_sweep_passes_total` | counter | `cooccurrence_sweep_passes` | バックグラウンドの掃除がインデックスを 1 周し終えた回数 |
| `nvecd_cooccurrence_sweep_removed_total` | counter | `cooccurrence_sweep_removed` | バックグラウンドの掃除が消した辺の数 |
| `nvecd_contexts_evicted_total` | counter | `contexts_evicted` | `events.max_contexts` で追い出したコンテキストの数 |
| `nvecd_context_states_evicted_total` | counter | `context_states_evicted` | `events.context_buffer_size` で捨てたアイテムの状態の数 |
| `nvecd_snapshot_last_size_bytes` | gauge | `snapshot_last_size_bytes` | 直近に成功したスナップショットの大きさ。まだ無ければ 0 |
| `nvecd_snapshot_last_duration_seconds` | gauge | `snapshot_last_duration_ms` | そのスナップショットにかかった時間（秒） |
| `nvecd_replication_role` | gauge | `role` | プライマリなら 1、レプリカなら 0 |
| `nvecd_wal_sequence` | gauge | `wal_sequence` | WAL に書いた最後のシーケンス。WAL が無ければ 0 |
| `nvecd_wal_durable_sequence` | gauge | `wal_durable_sequence` | ディスクにあると確認できている最後の WAL シーケンス |
| `nvecd_replication_link_up` | gauge | `replication_link_state` | レプリカのリンクが `streaming` の間は 1 |
| `nvecd_replication_applied_sequence` | gauge | `replication_applied_sequence` | レプリカが適用した最後のレコード |
| `nvecd_replication_lag_records` | gauge | `replication_lag_records` | プライマリが永続化済みで、このレプリカがまだ適用していないレコードの数 |
| `nvecd_replication_lag_seconds` | gauge | `replication_lag_ms` | このレプリカがすべての永続化済みレコードを持っていた最後の時点からの経過秒数 |
| `nvecd_replication_replicas` | gauge | `replication_replicas` | このプライマリに接続しているレプリカの数 |
| `nvecd_replication_config_mismatch` | gauge | `replication_config_mismatch` | 接続中の相手とイベント設定が異なる間は 1 |
| `nvecd_replication_records_skipped_total` | counter | `replication_records_skipped` | 起動時のリプレイが読み飛ばすのと同じ理由で読み飛ばした複製レコードの数 |
| `nvecd_replication_full_syncs_total` | counter | `replication_full_syncs` | 起動以降に受け取った、または送ったフルシンクの数 |
| `nvecd_replication_connections_refused_limit_total` | counter | `replication_connections_refused_limit` | 16 の接続枠が埋まっていたため、レプリケーションのリスナーが受け付けの時点で拒否した接続の数 |
| `nvecd_replication_connections_refused_acl_total` | counter | `replication_connections_refused_acl` | `network.allow_cidrs` が接続元を許可しないため、レプリケーションのリスナーが受け付けの時点で拒否した接続の数 |
| `nvecd_replication_handshakes_refused_total` | counter | `replication_handshakes_refused` | 相手の hello を読んだあと、`refuse` フレームで断ったハンドシェイクの数 |
| `nvecd_replication_handover_unresolved` | gauge | `replication_handover_state` | `replication_handover_state` が `unresolved` の間は 1 |

どのメトリクスも常に現れます。キャッシュの無いノードはキャッシュ系の系列を 0 で報告し、レプリケーションの無いノードは `nvecd_replication_role 1` と、残りの 0 を報告します。[レプリケーション](./replication.md#監視)を参照してください。値は `INFO` の行が持つ値と同じです。

ラベルなしの合計系列はありません。`command` ごとの系列を合計してください（例: `sum(rate(nvecd_commands_total[5m]))`）。

## CORS

CORS ヘッダは `api.http.cors_enabled` が true のときだけ出力されます。`Access-Control-Allow-Origin` の値は `api.http.cors_allow_origin` から取り、空の場合はヘッダ自体を省きます。`null` として送らないのは、`null` がサンドボックス化された iframe や `file://` ページのオリジンを指す名前だからです。残りのヘッダは設定されるため、オリジンを注入するプロキシをサーバーの前段に置く構成も取れます。

```bash
$ curl -i -X OPTIONS http://127.0.0.1:8080/sim -H 'Origin: https://example.com'
HTTP/1.1 204 No Content
Access-Control-Allow-Origin: https://example.com
Access-Control-Allow-Methods: GET, POST, OPTIONS
Access-Control-Allow-Headers: Content-Type, Authorization
Content-Length: 0
```

CORS が無効の場合、既知のパスへの `OPTIONS` は `405` です。[メソッド](#メソッド)を参照してください。

## 実例

メタデータ付きでアイテムを 2 つ登録し、イベントを記録してから検索します。

```bash
curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","vector":[0.1,0.2,0.3,0.4],"metadata":{"category":"books","price":12}}'
# {"dimension":4,"status":"ok"}

curl -X POST http://127.0.0.1:8080/vecset \
  -H 'Content-Type: application/json' \
  -d '{"id":"item2","vector":[0.1,0.2,0.3,0.5],"metadata":{"category":"books","price":30}}'
# {"dimension":4,"status":"ok"}

curl -X POST http://127.0.0.1:8080/event \
  -H 'Content-Type: application/json' \
  -d '{"ctx":"user_alice","id":"item1","type":"ADD","score":100}'
# {"status":"ok"}

curl -X POST http://127.0.0.1:8080/sim \
  -H 'Content-Type: application/json' \
  -d '{"id":"item1","top_k":5,"mode":"vectors","filter":"price>10"}'
# {"count":1,"mode":"vectors","results":[{"id":"item2","score":0.9940}],"status":"ok"}
```

クエリベクトルで検索し、スコアの低い結果を落とします。

```bash
curl -X POST http://127.0.0.1:8080/simv \
  -H 'Content-Type: application/json' \
  -d '{"vector":[0.1,0.2,0.3,0.4],"top_k":5,"min_score":0.99}'
# {"count":2,"dimension":4,"results":[{"id":"item1","score":1.0},{"id":"item2","score":0.994}],"status":"ok"}
```

スナップショットを取り、バックグラウンドの書き込みが終わるまで待ちます。

```bash
curl -X POST http://127.0.0.1:8080/dump/save -H 'Authorization: Bearer s3cret' -H 'Content-Type: application/json' -d '{}'
# {"filepath":"/var/lib/nvecd/snapshots/nvecd.nvec","status":"ok"}

until curl -s -H 'Authorization: Bearer s3cret' http://127.0.0.1:8080/dump/status \
      | grep -q '"status":"completed"'; do sleep 1; done
```

Prometheus のスクレイプ設定は次のようになります。

```yaml
scrape_configs:
  - job_name: nvecd
    static_configs:
      - targets: ["127.0.0.1:8080"]
```
