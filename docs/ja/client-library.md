# クライアントライブラリ

`libnvecdclient` は、管理された接続の上で [TCP プロトコル](./protocol.md)を話す共有ライブラリです。ひとつのバイナリから 2 つの入口を提供します。`Expected<T>` を返す C++ クラスと、FFI バインディングに適した整数の戻り値を持つ C API です。

## インストールされるもの

`make install` はライブラリとヘッダをインストール先の接頭辞の下に配置します。

```text
<prefix>/lib/libnvecdclient.so         (libnvecdclient.dylib on macOS)
<prefix>/include/nvecd/nvecdclient.h
<prefix>/include/nvecd/nvecdclient_c.h
<prefix>/include/nvecd/client/error.h
<prefix>/include/nvecd/client/export.h
<prefix>/include/nvecd/utils/expected.h
<prefix>/lib/cmake/nvecd/nvecdConfig.cmake
<prefix>/lib/cmake/nvecd/nvecdTargets.cmake
<prefix>/lib/pkgconfig/nvecdclient.pc
```

共有ライブラリの ABI の版（`SOVERSION`）は 3 で、リンカは依存先として `libnvecdclient.so.3`（macOS では `libnvecdclient.3.dylib`）を記録します。`SOVERSION` は、公開している C の構造体か `nvecdclient.h` の C++ の型の形が変わったとき、または宣言された関数のシグネチャが変わったときに上がり、古いヘッダでビルドしたプログラムは再コンパイルが必要です。

ヘッダ同士は `<prefix>/include/nvecd` からの相対で互いを取り込むため、追加すべきインクルードディレクトリは `<prefix>/include` だけで、プログラムは `<nvecd/nvecdclient.h>` または `<nvecd/nvecdclient_c.h>` をインクルードします。

ライブラリはシンボルの可視性を hidden にしてビルドされており、エクスポートされるのは宣言された API、つまり C の関数、`nvecd::client::NvecdClient`、ヘッダのインライン型だけです。マクロ `NVECDCLIENT_VERSION_NUMBER`（`0xMMmmpp` 形式で、`0x000901` は 0.9.1 です）と `NVECDCLIENT_VERSION_STRING` は `nvecd/client/export.h` で定義されます。`nvecdclient_version()` はロードされたライブラリ自身のバージョン文字列を返すため、コンパイル時のヘッダの値と比べられます。

## ライブラリに対してビルドする

CMake であれば、エクスポートされたターゲットが両方を担います。

```cmake
find_package(nvecd 0.8 CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE nvecd::client)
```

`nvecd::client` は `nvecdclient` ターゲットの別名で、インクルードディレクトリも持っているため、`target_include_directories` は不要です。パッケージのバージョンファイルは同じマイナーバージョンだけを受け付ける（`SameMinorVersion`）ので、`0.8` は 0.8.x のどれにも一致します。

pkg-config を使う場合は次のとおりです。

```bash
c++ -std=c++17 main.cpp $(pkg-config --cflags --libs nvecdclient) -Wl,-rpath,/usr/local/lib -o app
```

プレフィックスが pkg-config の既定の検索先にない場合は、`PKG_CONFIG_PATH` に `<prefix>/lib/pkgconfig` を指定してください。

手動でビルドする場合は次のようにします。

```bash
c++ -std=c++17 -I /usr/local/include main.cpp -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

C のプログラムに必要なのは C のヘッダだけで、C++ 標準ライブラリ用のフラグは要りません。

```bash
cc -I /usr/local/include main.c -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

ライブラリのビルドには C++17 が必要です。C API を使う側は通常の共有ライブラリとしてリンクするだけで、C++17 は要りません。

`-Wl,-rpath,/usr/local/lib` は、実行時にプログラムがライブラリを見つけられるようにします。macOS ではインストール名が `@rpath` 相対だからです。Linux では、インストール後に `sudo ldconfig` を実行すれば同じ効果があります。

## 接続する

どちらの API も、ハンドルごとに接続をひとつ開き、ハンドルが切断または破棄されるまで開いたままにします。

```cpp
nvecd::client::ClientConfig config;
config.host = "127.0.0.1";
config.port = 11017;
config.timeout_ms = 5000;
config.recv_buffer_bytes = 65536;
```

| 項目 | 型 | 既定値 | 意味 |
|---|---|---|---|
| `host` | `std::string` | `"127.0.0.1"` | サーバのホスト名または IPv4 アドレス |
| `port` | `uint16_t` | `11017` | サーバのポート |
| `timeout_ms` | `uint32_t` | `5000` | 送受信のタイムアウト |
| `recv_buffer_bytes` | `uint32_t` | `65536` | 受信バッファのバイト数 |
| `unix_socket_path` | `std::string` | `""` | Unix ドメインソケットのパス |
| `readonly_retry_ms` | `uint32_t` | `0` | `READONLY`（レプリカ、役割の変更、lock モードのスナップショット）で拒否されたコマンドを再試行する期間。0 なら拒否をすぐ返します |

`timeout_ms` または `recv_buffer_bytes` が 0 なら「未指定」を意味し、既定値に置き換わります。C++ クライアントと C API のどちらも同じです。

`timeout_ms` は、長時間かかるコマンドを除くすべてのコマンドの期限です。大きなストアのスナップショットや役割の変更はクエリよりはるかに時間がかかることがあるため、`DUMP SAVE`、`DUMP LOAD`、`DUMP VERIFY` と、`STATUS` を除くすべての `REPLICATION` サブコマンドは、応答を 1 時間、`timeout_ms` のほうが長ければその時間だけ待ちます。型付きメソッド（`Save`、`Load`、`DumpVerify`）、`SendCommand` や `nvecdclient_send_command`、`nvecd-cli` のどれで送っても同じです。

`unix_socket_path` を設定すると通信路が切り替わります。クライアントはそのソケットに接続し、`host` と `port` は無視されます。

```cpp
nvecd::client::ClientConfig config;
config.unix_socket_path = "/var/run/nvecd.sock";
```

`NvecdClientConfig_C` にも `unix_socket_path` の欄があり、`NULL` または空文字列なら TCP です。

サーバが `security.requirepass` を設定している場合は、接続後、最初の書き込みコマンドか管理コマンドの前に `Auth`（または `nvecdclient_auth()`）を一度呼びます。認証は接続に属するため、再接続したときは改めて行う必要があります。

`readonly_retry_ms` は、プライマリが移る場面に備えるものです。詳細は[レプリケーション](./replication.md#役割の切り替え中のクライアント)を参照してください。この値は `ClientConfig` または `NvecdClientConfig_C` でだけ、クライアントを作る前に設定し、動作中のクライアントは値を保持し続けます。`READONLY` クラスで拒否されたコマンド（`Replica; writes go to the primary`、`Role change in progress`、`Snapshot in progress`）に対して、クライアントは接続を閉じ、待ち（50 ms から始めて 500 ms まで倍にします）、再接続し、直前に成功した `Auth` と、有効だった場合は `DEBUG ON` を繰り返してから、コマンドを再送します。拒否は何かが適用される前に返るため、再送で書き込みが二重に適用されることはありません。期限を過ぎるとコマンドは `ErrorCode::kReadOnly` で失敗し、クライアントは切断されたままになります。メッセージは、サーバの文面に ` (retried for <n> ms)` を続けたもので、`<n>` は経過時間をミリ秒の整数で表した値です。

```text
Replica; writes go to the primary (retried for 2000 ms)
```

再試行の対象は `READONLY` だけです。`LOADING` と `PERSISTENCE` を含むそのほかの拒否は、すぐ返します。Unix ソケットでは再接続しても同じノードに届くため、再試行が役に立つのは、そのノードが役割を変えている間だけです。

## C++ API

`nvecd::client::NvecdClient` はムーブ構築とムーブ代入ができ、コピーはできません。ムーブ後のインスタンスも有効で破棄できる状態にとどまります。`IsConnected()` は false を返し、`Disconnect()` は何もせず、すべてのコマンドは手放した実装を参照せずに `ErrorCode::kNotConnected` を返します。

すべてのコマンドは `Expected<T>` を返します。これは `client/error.h` で宣言された `nvecd::utils::Expected<T, Error>` の別名です。`Expected<void>` は値を持たない結果です。

### ライフサイクル

| シグネチャ | 戻り値 |
|---|---|
| `explicit NvecdClient(ClientConfig config)` | — |
| `Expected<void> Connect()` | 成功、または接続エラー |
| `void Disconnect()` | — |
| `bool IsConnected() const` | ソケットが開いているか |

デストラクタは切断します。

`Disconnect()` と `nvecdclient_disconnect()` はコマンドと同じく直列化されます。実行中の呼び出しが終わるまで待ち、その呼び出しを中断できません。待つ時間は、上の長時間かかるコマンドなら最大 1 時間、読み取り専用の再試行中なら最大 `readonly_retry_ms` です。

### イベントとメタデータ

| シグネチャ | 戻り値 |
|---|---|
| `Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, int score, const EventOptions& options = {}) const` | 成功またはエラー |
| `Expected<void> Event(const std::string& ctx, EventType type, const std::string& id, const EventOptions& options = {}) const` | 成功またはエラー |
| `Expected<void> Vecset(const std::string& id, const std::vector<float>& vector) const` | 成功またはエラー |
| `Expected<void> Vecdel(const std::string& id) const` | 成功またはエラー |
| `Expected<void> Metaset(const std::string& id, const Metadata& metadata) const` | 成功またはエラー |
| `Expected<void> Itemdel(const std::string& id) const` | 成功またはエラー |
| `Expected<void> Ctxdel(const std::string& ctx) const` | 成功またはエラー |
| `Expected<std::vector<ContextState>> Ctxget(const std::string& ctx) const` | コンテキストのアイテム状態（変化が古い順） |

`EventType` は `kAdd`、`kSet`、`kDel` のいずれかです。`kAdd` と `kSet` はスコアつきのオーバーロードを使い、スコアは 0〜100 の範囲でなければなりません。`kDel` はスコアのない 3 引数のオーバーロードを使います。種別に合わないオーバーロードを使うと、`ErrorCode::kInvalidClientArgument` とサーバの引数個数の文面（`EVENT ADD requires 4-5 arguments: ...`、`EVENT DEL requires 3-4 arguments: ...`）でローカルに拒否されます。`EventOptions::timestamp` はイベントの時刻を秒で指定します。未設定か `0` ならサーバが刻印し、`SET` と `DEL` にはアイテムの状態より古い時刻は付きません。

```cpp
client.Event("user_alice", EventType::kAdd, "item1", 90);
client.Event("user_alice", EventType::kDel, "item1");
EventOptions event_options;
event_options.timestamp = 1700000000;
client.Event("user_alice", EventType::kSet, "item2", 40, event_options);
```

`Metaset` はアイテムのメタデータのマップ全体を置き換えます。`Metadata` は `std::map<std::string, MetadataValue>` で、`MetadataValue` は `std::string`、`int64_t`、`double`、`bool` のいずれかを保持し、どれになるかは引数の型で決まります。文字列（文字列リテラルを含む）は文字列、`bool` は真偽値、`int64_t` に収まる整数型は整数（64 ビットの符号なし整数はコンパイルできません）、浮動小数点型は double になります。`value()` は保持している `std::variant` を返します。クライアントは文字列の値を引用符で囲み、整数と double は裸のまま送ります（double は往復しても変わらない精度で送ります）。真偽値は `true` か `false` を裸で送ります。`"007"` のような文字列は文字列のままで、先頭の 0 も保たれます。空のマップは消去の形です。`METASET <id>` を送ってアイテムのメタデータを取り除くもので、エラーではありません。アイテムにベクトルは要りません。

```cpp
nvecd::client::Metadata metadata;
metadata["category"] = "books";
metadata["year"] = 2024;
metadata["rating"] = 4.5;
metadata["active"] = true;
client.Metaset("item1", metadata);
client.Metaset("item1", {});  // clear
```

このマップは、TCP の `METASET` の形であり、HTTP の `/metaset` ルートが受け取る `metadata` オブジェクトの形でもあります。

`Vecdel` は `VECDEL` を送り、ベクトルとその ANN エントリを削除します。アイテムのメタデータとイベントは残り、ベクトルのないアイテムでも成功します。

`Itemdel` は `ITEMDEL` を送り、アイテムをすべてのストアから恒久的に削除します。以後、サーバはその ID への `Vecset` と `Metaset` を拒否し、そのイベントを捨てます。コマンドの説明は [protocol.md](./protocol.md) にあります。

`Ctxdel` は `CTXDEL` を送り、コンテキストのアイテムごとの状態を取り除いて、共起と人気度に加えた分を差し引きます。サーバがそのコンテキストを知っていたかどうかにかかわらず成功します。コストはコンテキストの状態数の 2 乗に比例して増えます。

`Ctxget` は `CTXGET` を送り、コンテキストが持つアイテムごとに `ContextState` をひとつ、変化が古い順に返します。未知のコンテキストは空のベクタになります。

```cpp
struct ContextState {
  std::string id;         // item ID
  int score;              // state score, 0-100; 0 = seen without a signal, as a DEL leaves it
  uint64_t timestamp;     // time of the last change, seconds
};
```

コンテキスト、アイテム、ベクトルの ID はサーバの識別子の規則に従います。空でなく、空白と制御文字を含んではいけません。そのため、不正な ID は、後ろの引数が黙ってずれるのではなく、`kInvalidClientArgument` でローカルに拒否されます。すべての文字列引数は、行プロトコルが運べないバイト（NUL、CR、LF）についても検査されます。

### 検索

| シグネチャ | 戻り値 |
|---|---|
| `Expected<SearchResponse> Sim(const std::string& id, uint32_t top_k, SearchMode mode, const SimOptions& options = {}) const` | アイテム `id` に似た行 |
| `Expected<SearchResponse> Simv(const std::vector<float>& vector, uint32_t top_k, const SimvOptions& options = {}) const` | クエリベクトルに似た行 |
| `Expected<SearchResponse> Rec(const std::string& ctx, uint32_t top_k, SearchMode mode, const RecOptions& options = {}) const` | コンテキストの履歴からの推薦 |
| `Expected<SearchResponse> Top(uint32_t top_k, const FilterOptions& options = {}) const` | 人気の高いアイテム |

`top_k` はすべての検索で必須で、既定値はありません。`Sim` と `Rec` は `SearchMode`（`kEvents`、`kVectors`、`kFusion`）を受け取り、常に `mode=` を送ります。`Simv` と `Top` は受け取りません。ベクトル検索と人気度検索には、順位づけの方法がひとつしかないからです。空のクエリベクトルは `kInvalidClientArgument` でローカルに拒否されます。

オプションの型は互いを拡張しているため、各欄はサーバが受け付けるコマンドにだけ存在します。

| 型 | 追加するもの | 使うコマンド |
|---|---|---|
| `FilterOptions` | `filter`、`exclude`、`diversify` | `Top` と、以下すべて |
| `SimvOptions`（`FilterOptions` を拡張） | `min_score` | `Simv` と、以下すべて |
| `SimOptions`（`SimvOptions` を拡張） | `adaptive`、`explain`、`events_norm`、`fusion_method` | `Sim` と、以下すべて |
| `RecOptions`（`SimOptions` を拡張） | `max_seeds`、`exclude_seen`、`explore` | `Rec` |

`filter` はメタデータのフィルタ式で、書いたとおりに送られるため、中の値の引用は自分で行ってください。文法は [protocol.md](./protocol.md) にあります。`exclude` の各要素はアイテム ID で、引用が必要なときはクライアントが引用します。`diversify` は `Diversify{field, limit}` で、`field` の値ごとに残す結果を制限します。`min_score` は、それを下回るスコアの行を落とします。`explain` は行ごとのスコアの内訳を要求します。`events_norm` は `EventsNorm::kNone` か `kPopularity`、`fusion_method` は `FusionMethod::kLinear` か `kRrf` を取ります。値の意味は[フュージョン](./fusion.md)と[イベントと共起](./events-and-co-occurrence.md)にあります。`explore` は `Explore{ratio, max_popularity}` です。未設定の省略可能な欄はコマンドから省かれ、サーバの既定値が有効なままになります。`max_seeds` は、スコアが正のコンテキストのアイテムを新しい順に取り、その数だけをシードにします。未設定ならすべてを使います。`exclude_seen` は、コンテキストが持つアイテムをスコア 0 のものも含めてすべて結果から除きます。未設定ならオンです。

`adaptive` と `fusion_method` が効くのは `SearchMode::kFusion` のときだけで、`events_norm` が効くのは `kEvents` か `kFusion` のときだけです。それ以外の組み合わせは、`kInvalidClientArgument` とサーバの文面でローカルに拒否されます。文面は `adaptive= applies only to mode=fusion`、`events_norm= applies only to mode=events or mode=fusion`、`fusion_method= applies only to mode=fusion` です。

```cpp
SimOptions options;
options.filter = "category:books";
options.exclude = {"item9", "item12"};
options.min_score = 0.5F;
options.explain = true;
auto found = client.Sim("item1", 10, SearchMode::kFusion, options);
```

すべての検索は `SearchResponse` を返します。

| メンバー | 内容 |
|---|---|
| `results` | `SearchResultItem` の行（`id`、`score`）。スコアの高い順です。履歴のないコンテキストはエラーではなく、空の `results` になります |
| `explain` | `explain` を要求したときは行ごとに `Explain` をひとつ、それ以外は空 |
| `explored` | `explore` を要求し、サーバが探索するものを見つけたときの `# EXPLORE` ブロックの `SearchResultItem` の行。それ以外は空です。`results` には主の行だけが入ります |
| `debug` | `std::optional<DebugInfo>`。デバッグモードが有効な間だけ設定されます |

`Explain` は、行の `id`、省略可能な成分の `event_score`、`event_score_normalized`、`vector_score`、`vector_score_normalized`（その行にない成分は未設定）、`event_weight`、`vector_weight`、行につながった `seeds` を持ちます。`DebugInfo` は `mode`、`query_time_us`、`candidates`、`results` を持ちます。

`EnableDebug` と `DisableDebug` は接続のデバッグモードを切り替えます。有効な間は、以降に成功するすべての `SIM`、`SIMV`、`REC`、`TOP` の応答に、`# EXPLAIN` と `# EXPLORE` のブロックの後、閉じの `END` の前へ `# DEBUG` ブロックが加わります。クライアントはこれを `SearchResponse::debug` に解析します。

### 管理

| シグネチャ | 戻り値 |
|---|---|
| `Expected<void> Auth(const std::string& password) const` | 成功、またはパスワードが違うときのエラー。4096 バイトを超えるパスワードは、何も送らずに拒否されます |
| `Expected<ServerInfo> Info() const` | 解析済みの `INFO` の行 |
| `Expected<std::string> GetConfig() const` | `CONFIG SHOW` のブロックそのまま |
| `Expected<SaveResult> Save(const std::string& filepath = "") const` | スナップショットのパスと完了の状態 |
| `Expected<std::string> Load(const std::string& filepath) const` | 読み込んだパス |
| `Expected<void> DumpVerify(const std::string& filepath) const` | 成功、またはファイルが使えないときの `kCorrupt` |
| `Expected<std::string> DumpInfo(const std::string& filepath) const` | `DUMP INFO` のブロックそのまま |
| `Expected<std::string> DumpStatus() const` | `DUMP STATUS` のブロックそのまま |
| `Expected<nvecd::client::DumpStatus> GetDumpStatus() const` | 解析済みの `DUMP STATUS` の応答 |
| `Expected<std::string> CacheStats() const` | `CACHE STATS` のブロックそのまま |
| `Expected<CacheStatistics> GetCacheStatistics() const` | 解析済みの `CACHE STATS` の応答 |
| `Expected<void> CacheClear() const` | 成功またはエラー |
| `Expected<void> CacheEnable() const` | 成功またはエラー |
| `Expected<void> CacheDisable() const` | 成功またはエラー |
| `Expected<void> EnableDebug() const` | 成功またはエラー |
| `Expected<void> DisableDebug() const` | 成功またはエラー |
| `Expected<std::string> SendCommand(const std::string& command) const` | 応答の行またはブロックそのまま |

`ServerInfo` は、`# Cache` 節を除く `INFO` の行ごとに、キーと同じ名前のメンバーを持ちます（キャッシュの行は `GetCacheStatistics()` で読みます）。

```cpp
struct ServerInfo {
  std::string version;
  uint64_t uptime_seconds;
  uint64_t total_commands_processed;
  uint64_t failed_commands;
  uint64_t total_connections_received;   // TCP and Unix-socket connections accepted since start
  uint64_t active_connections;           // TCP and Unix-socket connections open now
  uint64_t total_events;   // events that changed a context's state, not deduplicated or no-op ones
  uint64_t vectors;        // vectors stored
  uint64_t tracked_ids;    // distinct co-occurrence IDs
  uint64_t contexts;       // distinct event contexts
  uint64_t deleted_items;                 // number of IDs on the deleted list
  uint64_t deleted_item_events_dropped;   // number of events dropped because their item was on the deleted list
  uint64_t http_connections_received;     // HTTP connections accepted since start
  uint64_t http_active_connections;       // HTTP connections open now
  uint64_t connections_refused_limit;     // TCP, Unix-socket and HTTP connections refused at accept because performance.max_connections was reached
  uint64_t connections_refused_acl;       // TCP and HTTP connections refused at accept by network.allow_cidrs (or, on HTTP, network.monitoring_allow_cidrs)
  uint64_t connections_refused_per_ip;    // TCP and HTTP connections refused at accept because performance.max_connections_per_ip was reached
  uint64_t busy_workers;                  // worker threads serving a TCP or Unix-socket connection
  uint64_t queued_connections;            // TCP and Unix-socket connections with requests waiting for a worker
  uint64_t http_busy_workers;             // HTTP worker threads serving a request
  uint64_t event_commands;                // EVENT commands since start
  uint64_t sim_commands;                  // SIM and SIMV commands since start
  uint64_t vecset_commands;               // VECSET commands since start
  uint64_t wal_replay_records_skipped;    // WAL records startup replay skipped as an intended gap
  uint64_t dimension;                     // dimension of the stored vectors

  // # Memory
  uint64_t used_memory_bytes;             // event, vector, co-occurrence and metadata stores
  std::string used_memory_human;          // used_memory_bytes as text, e.g. 1.63KB
  uint64_t vector_matrix_bytes;
  uint64_t events_bytes;
  uint64_t vectors_bytes;
  uint64_t cooccurrence_bytes;
  uint64_t ann_index_bytes;
  uint64_t ann_stash_bytes;
  uint64_t memory_limit_bytes;            // 0 = no limit
  bool memory_limited;                    // growing writes are refused at the limit
  MemoryHealth memory_health;
  std::optional<uint64_t> process_rss_bytes;
  std::optional<std::string> process_rss_human;
  std::optional<uint64_t> process_rss_peak_bytes;
  std::optional<std::string> process_rss_peak_human;
  std::optional<uint64_t> total_system_memory_bytes;
  std::optional<std::string> total_system_memory_human;
  std::optional<uint64_t> available_system_memory_bytes;
  std::optional<std::string> available_system_memory_human;
  std::optional<double> system_memory_usage_ratio;

  // # Maintenance
  uint64_t decay_runs;
  double decay_last_duration_ms;
  uint64_t decay_last_timestamp;          // 0 = no decay yet
  uint64_t cooccurrence_pairs;
  uint64_t cooccurrence_sweep_passes;
  uint64_t cooccurrence_sweep_removed;
  uint64_t contexts_evicted;
  uint64_t context_states_evicted;
  uint64_t snapshot_last_size_bytes;
  uint64_t snapshot_last_duration_ms;

  // # Replication
  ReplicationRole role;
  std::string replication_history_id;     // empty without persistent replication state
  uint64_t wal_sequence;
  uint64_t wal_durable_sequence;
  std::string replication_source;         // host:port of the primary, empty when none
  std::string replication_link_state;     // e.g. streaming, refused_<code>
  uint64_t replication_applied_sequence;
  uint64_t replication_lag_records;
  uint64_t replication_lag_ms;
  uint64_t replication_replicas;
  bool replication_config_mismatch;
  uint64_t replication_records_skipped;
  uint64_t replication_full_syncs;
  uint64_t replication_connections_refused_limit;
  uint64_t replication_connections_refused_acl;
  uint64_t replication_handshakes_refused;
  HandoverState replication_handover_state;
  std::string replication_last_handover_result;  // empty until a handover ran
  uint64_t connections_closed_response_buffer_limit;  // TCP and Unix-socket connections closed because a reply did not fit the 16 MiB per-connection response buffer or performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_acl;  // HTTP requests refused because the allow-list of their route does not admit the address
  uint64_t requests_refused_rate_limit;  // TCP and HTTP requests that found their rate-limit bucket empty
  uint64_t requests_refused_buffer_limit;  // TCP, Unix-socket and HTTP requests refused as too large: longer than performance.max_query_bytes, an HTTP request target over 8192 bytes, or on TCP and Unix sockets past performance.reactor_max_total_buffered_bytes
  uint64_t requests_refused_busy;  // TCP and Unix-socket requests refused with SERVER_BUSY because the worker pool did not accept them
  uint64_t requests_refused_auth;  // TCP, Unix-socket and HTTP requests refused because security.requirepass is set and the request carried no password or a wrong one
  uint64_t metadata_bytes;  // metadata store; part of used_memory_bytes
  uint64_t metadata_items;  // items with a metadata map stored, an emptied one included
};
```

`NvecdServerInfo_C` は、`struct_size` の後に同じメンバーを同じ順で持ちます。`bool` のメンバーは `int` で、型を持つ 3 つの行は下の C の列挙型を使い、欠けることがある数の後ろには `has_<name>` があります。空いている接続の数は、`performance.max_connections` から `active_connections` と `http_active_connections` を引いた数です。上限は、`GetConfig()` が返すテキストの `performance.max_connections` です。

`INFO` から欠けることがある行は 9 つです。サーバが自分のプロセスの値を読めないときは `process_*` の 4 行が、システムの値を読めないときは `*system_memory*` の 5 行が欠けます。`system_memory_usage_ratio` は、合計が 0 と読めたときにも欠けます。C++ ではこれらのメンバーは `std::optional` で、欠けたときは `std::nullopt` のままです。C では、5 つの数のそれぞれの後ろに `int has_<name>` があり、行が欠けたときは `0` です。4 つのテキストは `NULL` になります。C のほかのテキストのメンバーは値の複製で、サーバが空の値を送ったとき（たとえばプライマリの `replication_source`）は `""` です。したがって `NULL` は常に行が欠けたことを表します。

値の集合が決まっている 3 つの行は型を持ちます。`role` は `ReplicationRole`（`kPrimary`、`kReplica`）、`replication_handover_state` は `HandoverState`（`kNone`、`kInProgress`、`kUnresolved`）、`memory_health` は `MemoryHealth`（`kHealthy`、`kWarning`、`kCritical`、`kUnknown`）です。C では `NvecdReplicationRole_C`（`NVECDCLIENT_ROLE_PRIMARY`、`NVECDCLIENT_ROLE_REPLICA`）、`NvecdHandoverState_C`（`NVECDCLIENT_HANDOVER_NONE`、`NVECDCLIENT_HANDOVER_IN_PROGRESS`、`NVECDCLIENT_HANDOVER_UNRESOLVED`）、`NvecdMemoryHealth_C`（`NVECDCLIENT_MEMORY_HEALTHY`、`NVECDCLIENT_MEMORY_WARNING`、`NVECDCLIENT_MEMORY_CRITICAL`、`NVECDCLIENT_MEMORY_UNKNOWN`）です。`replication_link_state` と `replication_last_handover_result` は、値が `refused_<code>` や `failed: <message>` のような詳細を含むため、テキストのままです。

値がメンバーの型として読めないとき、`Info()` は `kProtocolError` で失敗します。数として読めない値、`0` と `1` 以外のフラグ、集合にない語がこれに当たります。コメントの行とクライアントが知らないキーは読み飛ばすので、新しいサーバが足した行で古いクライアントが壊れることはありません。

`DumpStatus` と `CacheStats` は、応答のテキストを受け取ったまま返します。`GetDumpStatus` が返す `DumpStatus` の `status` は `DumpState`（`kIdle`、`kInProgress`、`kCompleted`、`kFailed`）で、ほかのメンバー（`filepath`、`pid`、`start_time`、`end_time`、`file_size`、`error`）は応答のキーです。`filepath` と `error` は `std::optional<std::string>` で、その状態が報告しないときは値を持ちません。数は `0` のままです。`GetCacheStatistics` が返す `CacheStatistics` のメンバーは `CACHE STATS` のキー（`cache_enabled`、`cache_hits`、`cache_hit_rate` など）で、0/1 の値は `bool` になります。

`SaveResult` は 2 つの成功応答を区別します。両者は耐久性の保証が異なります。

```cpp
struct SaveResult {
  std::string filepath;   // path the server reported
  bool completed;         // true when the file is already complete and loadable
};
```

既定の `snapshot.mode: fork` では、`completed` は false で、`filepath` はまだ読めません。存在しないか、前のスナップショットのままの場合があります。コピーや読み込みの前に、`GetDumpStatus()` を繰り返し呼んで `status` が `DumpState::kCompleted` になるのを待ってください。`snapshot.mode: lock` では `completed` は true で、`Save` が返った時点でファイルは使えます。

`SendCommand` は、クラスが包んでいないコマンド（`SET`、`GET`、`SHOW VARIABLES` など）のための抜け道です。末尾の CRLF を除いた応答を返し、`ERROR` の応答はほかと同じく `Error` として返ります。NUL、CR、LF を含むコマンドは、1 バイトも送らずに `kInvalidClientArgument` でローカルに拒否されるため、1 回の呼び出しは必ずコマンド行ひとつだけを通信路に載せます。

### エラー処理

すべてのメソッドは `nvecd::client::Expected<T>` を返します。これは `bool` に文脈的に変換でき、`*result` と `result->` で値に、`result.error()` で `Error` に届きます。`Error` は `code()`（`nvecd::client::ErrorCode`）、`message()`、`context()` を持ちます。

```cpp
auto result = client.Sim("item1", 10, SearchMode::kFusion);
if (!result) {
  std::cerr << result.error().message() << '\n';  // human-readable text
  if (result.error().code() == nvecd::client::ErrorCode::kNotFound) {
    // the item is unknown
  }
  return;
}
for (const auto& item : result->results) {
  std::cout << item.id << ' ' << item.score << '\n';
}
```

分岐には `code()` を使い、メッセージの文面では分岐しないでください。まずクライアント側のコードです。

| コード | 値 | 意味 |
|---|---|---|
| `kNotConnected` | 7000 | 接続が開いていない |
| `kConnectionFailed` | 7001 | 接続を確立できなかった |
| `kSendFailed` | 7002 | コマンドの送信に失敗した |
| `kReceiveFailed` | 7003 | 応答の受信に失敗した |
| `kTimeout` | 7005 | `timeout_ms` 以内に応答がなかった |
| `kAlreadyConnected` | 7006 | 開いている接続に `Connect` を呼んだ |
| `kConnectionClosed` | 7008 | サーバが接続を閉じた |
| `kInvalidClientArgument` | 7009 | 何も送る前にローカルで拒否した |
| `kProtocolError` | 7011 | 応答が想定した形ではなかった |

7000〜7099 はクライアント自身が発行するコードです。7100〜7118 はサーバのエラークラスで、`ERROR <TOKEN> <text>` の行のトークンごとにひとつあり、`message()` はトークンの後ろの文面です。

| コード | 値 | サーバのトークン |
|---|---|---|
| `kArg` | 7100 | `ARG` |
| `kSyntax` | 7101 | `SYNTAX` |
| `kNotFound` | 7102 | `NOTFOUND` |
| `kGone` | 7103 | `GONE` |
| `kNoAuth` | 7104 | `NOAUTH` |
| `kWrongPass` | 7105 | `WRONGPASS` |
| `kNoPerm` | 7106 | `NOPERM` |
| `kConflict` | 7107 | `CONFLICT` |
| `kSnapshotBusy` | 7108 | `SNAPSHOT_BUSY` |
| `kCorrupt` | 7109 | `CORRUPT` |
| `kTooLarge` | 7110 | `TOOLARGE` |
| `kRateLimit` | 7111 | `RATELIMIT` |
| `kLoading` | 7112 | `LOADING` |
| `kReadOnly` | 7113 | `READONLY` |
| `kPersistence` | 7114 | `PERSISTENCE` |
| `kNoMemory` | 7115 | `NOMEMORY` |
| `kServerBusy` | 7116 | `SERVER_BUSY` |
| `kShutdown` | 7117 | `SHUTDOWN` |
| `kInternal` | 7118 | `INTERNAL` |

7199 の `kUnknownServerError` は、このクライアントの版が知らないトークンです。`message()` はトークンを先頭の語として保ち、`context()` はトークンだけを持つため、新しいサーバのクラスも見分けられます。各トークンの意味は[プロトコル](./protocol.md)にあります。

サーバ側のエラーでは接続は使い続けられます。通信路のエラーでは使えなくなり、クライアントは自分で切断します。応答がまだ届いている途中で見つかるプロトコルエラー、つまり応答が完結する前にサーバが閉じた場合や、応答が 64 MiB の上限を超えた場合も、次の応答がストリームのどこから始まるかが分からなくなるため、切断されます。

### 完全な例

```cpp
#include <iostream>
#include <vector>

#include <nvecd/nvecdclient.h>

int main() {
  using namespace nvecd::client;

  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient client(config);
  auto connected = client.Connect();
  if (!connected) {
    std::cerr << connected.error().message() << '\n';
    return 1;
  }
  if (auto authed = client.Auth("s3cret"); !authed) {
    std::cerr << authed.error().message() << '\n';
    return 1;
  }

  const std::vector<float> vector = {0.1F, 0.2F, 0.3F, 0.4F};
  if (auto stored = client.Vecset("item1", vector); !stored) {
    std::cerr << stored.error().message() << '\n';
    return 1;
  }
  Metadata metadata;
  metadata["category"] = "books";
  metadata["active"] = true;
  if (auto tagged = client.Metaset("item1", metadata); !tagged) {
    std::cerr << tagged.error().message() << '\n';
  }
  if (auto event = client.Event("user_alice", EventType::kAdd, "item1", 90); !event) {
    std::cerr << event.error().message() << '\n';
  }

  SimOptions options;
  options.filter = "category:books";
  options.min_score = 0.5F;
  auto results = client.Sim("item1", 5, SearchMode::kVectors, options);
  if (!results) {
    std::cerr << results.error().message() << '\n';
    return 1;
  }
  for (const auto& item : results->results) {
    std::cout << item.id << ' ' << item.score << '\n';
  }

  auto info = client.Info();
  if (info) {
    std::cout << info->total_commands_processed << " commands processed\n";
  }
  return 0;
}
```

## C API

`nvecdclient_c.h` は、不透明な `NvecdClient_C*` の背後で同じ実装を包みます。FFI バインディングが使う面です。

コマンドを送るすべての関数は、成功なら `0`、失敗なら `-1` を返します。どの関数も境界を越えて例外を投げません。想定外の例外はラッパーで捕捉され、同じ失敗コードに変換されます。

### ライフサイクルと設定

```c
void           nvecdclient_config_init(NvecdClientConfig_C* config);
NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);
void           nvecdclient_destroy(NvecdClient_C* client);
int            nvecdclient_connect(NvecdClient_C* client);
void           nvecdclient_disconnect(NvecdClient_C* client);
int            nvecdclient_is_connected(const NvecdClient_C* client);
```

```c
typedef struct NvecdClientConfig_C {
  size_t      struct_size;
  const char* host;
  uint16_t    port;
  uint32_t    timeout_ms;
  uint32_t    recv_buffer_bytes;
  const char* unix_socket_path;
  uint32_t    readonly_retry_ms;
} NvecdClientConfig_C;
```

必ず `nvecdclient_config_init()` から始めてください。`struct_size` と既定値（`"127.0.0.1"`、`11017`、`5000`、`65536`、Unix ソケットなし、READONLY の再試行なし）をすべて設定するので、その後は変えたい欄だけを代入します。`nvecdclient_create()` は、`config` が `NULL` のとき、`struct_size` が `0` か最初に公開された配置より小さいとき、割り当てに失敗したときに `NULL` を返します。構造体はコピーされるので、呼び出し側はすぐに解放してかまいません。`nvecdclient_is_connected()` は `1` か `0` を返します。

ハンドルが接続を所有します。`nvecdclient_destroy()` は切断して解放し、すべてのスレッドのエラーの枠も解放します。どの関数に `NULL` を渡してもクラッシュせずに失敗コードを返し、`nvecdclient_destroy(NULL)` は何もしません。

### バージョンつきの構造体

呼び出し側が渡す構造体（設定とオプションの構造体）はすべて `struct_size` で始まり、対応する `*_init` 関数がこれを設定します。欄は末尾に追加されるだけです。ライブラリは呼び出し側の構造体を `struct_size` までしか読まず、それより後ろの欄には既定値を与えるため、古いヘッダでビルドしたプログラムは新しいライブラリでもそのまま動きます。`struct_size` が `0` か、最初に公開された配置より小さい場合は拒否されます。`nvecdclient_create()` は `NULL` を、そのほかの関数は `-1` と `NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT` を返します。大きい場合は受け入れ、超過分は無視します。ライブラリが確保する構造体（`NvecdSearchResponse_C`、`NvecdContextStates_C`、`NvecdServerInfo_C`、`NvecdDumpStatus_C`、`NvecdCacheStatistics_C`）には、ライブラリが作った配置の大きさが入ります。配列の要素の構造体（結果の行、explain の行、メタデータの組）に `struct_size` はなく、配置は固定です。

### データコマンド

```c
int nvecdclient_event(NvecdClient_C* client, const char* ctx, NvecdEventType_C type,
                      const char* id, int score, const NvecdEventOptions_C* options);
int nvecdclient_vecset(NvecdClient_C* client, const char* id,
                       const float* vector, size_t dimension);
int nvecdclient_vecdel(NvecdClient_C* client, const char* id);
int nvecdclient_metaset(NvecdClient_C* client, const char* id,
                        const NvecdMetadataPair_C* pairs, size_t count);
int nvecdclient_itemdel(NvecdClient_C* client, const char* id);
int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);
int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);
```

`type` は `NVECDCLIENT_EVENT_ADD`、`NVECDCLIENT_EVENT_SET`、`NVECDCLIENT_EVENT_DEL` のいずれかです。`DEL` はスコアを取らず、0 でない `score` を渡すと、サーバの引数個数の文面で拒否されます。`options` は `NULL` でもかまいません。使う場合は `nvecdclient_event_options_init()` で初期化し、`timestamp`（秒）と `has_timestamp` を設定します。`vector` は `dimension` 個の float を指し、呼び出しが返るまでにコピーされます。

`nvecdclient_metaset()` は `NvecdMetadataPair_C` の配列を受け取ります。各要素は `key`、`value`、`is_string` です。`is_string` が 0 でなければ値は文字列として引用符つきで送られます。0 なら裸のまま送られ、サーバが綴りから型を決めます（`42`、`4.5`、`true`）。空であるか、空白か二重引用符を含む裸の値は、`NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT` でローカルに拒否されます。`pairs` が `NULL` で `count` が `0` なら、アイテムのメタデータを消去します。

`nvecdclient_itemdel()` は `ITEMDEL` を送り、サーバがその ID を知っていたかどうかにかかわらず `0` を返します。`nvecdclient_ctxdel()` は `CTXDEL` を送り、サーバがそのコンテキストを知っていたかどうかにかかわらず `0` を返します。

`nvecdclient_ctxget()` は `*result` にコンテキストの状態を、変化が古い順に入れます。未知のコンテキストは `count == 0` かつ `states == NULL` になります。結果は `nvecdclient_free_context_states()` で解放します。この関数は各 `id`、`states` 配列、構造体そのものを解放します。

```c
typedef struct NvecdContextState_C {
  char* id;            /* item ID */
  int score;           /* state score, 0-100; 0 = seen without a signal, as a DEL leaves it */
  uint64_t timestamp;  /* time of the last change, seconds */
} NvecdContextState_C;

typedef struct NvecdContextStates_C {
  size_t struct_size;
  NvecdContextState_C* states;  /* NULL when count is 0 */
  size_t count;
} NvecdContextStates_C;
```

### 検索

```c
int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k, NvecdSearchMode_C mode,
                    const NvecdSimOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k,
                     const NvecdSimvOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, NvecdSearchMode_C mode,
                    const NvecdRecOptions_C* options, NvecdSearchResponse_C** result);
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k,
                    const NvecdFilterOptions_C* options, NvecdSearchResponse_C** result);
```

コマンドごとに関数がひとつあります。`top_k` は必須です。`mode` は `NVECDCLIENT_MODE_EVENTS`、`NVECDCLIENT_MODE_VECTORS`、`NVECDCLIENT_MODE_FUSION` のいずれかで、受け取るのは `nvecdclient_sim()` と `nvecdclient_rec()` だけです。`options` は `NULL` にでき、その場合はサーバの既定値になります。

オプションの構造体は C++ の型に対応し、それぞれ専用の関数で初期化します。`nvecdclient_filter_options_init()`（`nvecdclient_top()` 用の `NvecdFilterOptions_C`）、`nvecdclient_simv_options_init()`（`NvecdSimvOptions_C`）、`nvecdclient_sim_options_init()`（`NvecdSimOptions_C`）、`nvecdclient_rec_options_init()`（`NvecdRecOptions_C`）です。各構造体は直前の構造体の欄を同じ順で繰り返してから自分の欄を加えるので、C++ の規則がそのまま当てはまります。同じ欄が同じコマンドにだけ存在し、同じ組み合わせが `NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT` とサーバの文面で拒否されます。

省略可能な欄は、対になる `has_` の欄が 0 でないときだけ送られます。`has_diversify`、`has_min_score`、`has_adaptive`、`has_events_norm`、`has_fusion_method`、`has_max_seeds`、`has_exclude_seen`、`has_explore` です（イベントのオプションでは `has_timestamp`）。`explain` は単なるフラグです。`filter` は `NULL` か `""` で指定なしになり、書いたとおりに送られます。`exclude` は `exclude_count` 個のアイテム ID の配列で、引用が必要なものはクライアントが引用します。`diversify_field` と `diversify_limit` は `has_diversify` に、`explore_ratio` と `explore_max_popularity` は `has_explore` に属します。`events_norm` は `NVECDCLIENT_EVENTS_NORM_NONE` か `NVECDCLIENT_EVENTS_NORM_POPULARITY`、`fusion_method` は `NVECDCLIENT_FUSION_LINEAR` か `NVECDCLIENT_FUSION_RRF` を取ります。

成功すると、`*result` には呼び出し側が所有するヒープ上の `NvecdSearchResponse_C` が入ります。

| 欄 | 内容 |
|---|---|
| `results`、`count` | `NvecdSearchResultItem_C` の行（`id`、`score`）。スコアの高い順で、`count` が 0 なら `NULL` |
| `explain`、`explain_count` | `explain` を要求したときの `NvecdExplain_C` の行。それ以外は `NULL` |
| `explored`、`explored_count` | `# EXPLORE` の行。ないときは `NULL` |
| `has_debug`、`debug_mode`、`debug_query_time_us`、`debug_candidates`、`debug_results` | `# DEBUG` ブロック。`debug_*` の欄が有効なのは `has_debug` が 0 でないときだけです |

`NvecdExplain_C` は `id`、`event_weight`、`vector_weight`、`seed_count` つきの `seeds` 配列、省略可能な 4 つの成分 `event_score`、`event_score_normalized`、`vector_score`、`vector_score_normalized` を持ちます。成分が有効なのは、対応する `has_` の欄が 0 でないときだけです。

応答は `nvecdclient_free_search_response()` で解放します。入れ子になったすべての配列と文字列、応答自身を一度に解放するため、メンバーを個別に解放すると二重解放になります。失敗したときは `*result` が `NULL` になります。

### 管理

```c
int nvecdclient_auth(NvecdClient_C* client, const char* password);
int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);
int nvecdclient_get_config(NvecdClient_C* client, char** config_str);
int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path, int* completed);
int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);
int nvecdclient_dump_verify(NvecdClient_C* client, const char* filepath);
int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);
int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);
int nvecdclient_get_dump_status(NvecdClient_C* client, NvecdDumpStatus_C** status);
int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);
int nvecdclient_get_cache_statistics(NvecdClient_C* client, NvecdCacheStatistics_C** statistics);
int nvecdclient_cache_clear(NvecdClient_C* client);
int nvecdclient_cache_enable(NvecdClient_C* client);
int nvecdclient_cache_disable(NvecdClient_C* client);
int nvecdclient_debug_on(NvecdClient_C* client);
int nvecdclient_debug_off(NvecdClient_C* client);
int nvecdclient_send_command(NvecdClient_C* client, const char* command, char** reply);
```

これらはすべて `0` か `-1` を返します。`nvecdclient_save()` は、スナップショットが使えるかどうかを `*completed` で伝えます。`1` ならファイルは完結していて読み込めます（lock モード）。`0` なら書き込みプロセスがまだ動いています（fork モード）。この場合は、ファイルに触れる前に `nvecdclient_get_dump_status()` を繰り返し呼び、`status` が `NVECDCLIENT_DUMP_COMPLETED` になるのを待ちます。`*saved_path` はどちらの結果でも書き込まれます。`nvecdclient_save()` の `filepath` は `NULL` か `""` にでき、その場合はサーバに設定された既定の名前が使われます。`load`、`dump_verify`、`dump_info` では必須です。`nvecdclient_dump_verify()` は、ファイルが使えないとき `NVECDCLIENT_ERR_CORRUPT` で失敗します。`nvecdclient_info()` は、値がメンバーの型として読めないとき `NVECDCLIENT_ERR_PROTOCOL_ERROR` で失敗します。

`nvecdclient_dump_status()` と `nvecdclient_cache_stats()` は応答のテキストを返します。`nvecdclient_get_dump_status()` と `nvecdclient_get_cache_statistics()` は、解析済みの `NvecdDumpStatus_C` と `NvecdCacheStatistics_C` を返し、そのメンバーは応答のキーです。`NvecdDumpStatus_C` の `status` は `NvecdDumpState_C`（`NVECDCLIENT_DUMP_IDLE`、`NVECDCLIENT_DUMP_IN_PROGRESS`、`NVECDCLIENT_DUMP_COMPLETED`、`NVECDCLIENT_DUMP_FAILED`）で、その状態が報告しないキーは `0` で、`filepath` と `error` は `NULL` です。空の `error` が報告されたときは `""` になります。`nvecdclient_send_command()` は生のコマンド行をひとつ送ります。`ERROR` の応答はほかのコマンドと同じく失敗になります。

出力引数（`*result`、`*info`、`*saved_path` などのポインタの出力）は、失敗するたびに `NULL` になります。

### 所有権

| 生成する関数 | 解放に使う関数 |
|---|---|
| `nvecdclient_create` | `nvecdclient_destroy` |
| `nvecdclient_sim`、`nvecdclient_simv`、`nvecdclient_rec`、`nvecdclient_top` | `nvecdclient_free_search_response` |
| `nvecdclient_ctxget` | `nvecdclient_free_context_states` |
| `nvecdclient_info` | `nvecdclient_free_server_info` |
| `nvecdclient_get_dump_status` | `nvecdclient_free_dump_status` |
| `nvecdclient_get_cache_statistics` | `nvecdclient_free_cache_statistics` |
| `nvecdclient_get_config`、`nvecdclient_save`、`nvecdclient_load`、`nvecdclient_dump_info`、`nvecdclient_dump_status`、`nvecdclient_cache_stats`、`nvecdclient_send_command` | `nvecdclient_free_string` |
| `nvecdclient_get_last_error` | 解放しない |

解放する関数はすべて `NULL` を受け付け、その場合は何もしません。

### エラー処理

```c
int         nvecdclient_get_last_error_code(const NvecdClient_C* client);
const char* nvecdclient_get_last_error(const NvecdClient_C* client);
```

`-1` が返った後、`nvecdclient_get_last_error_code()` は `NVECDCLIENT_ERR_*` の定数を、`nvecdclient_get_last_error()` はそのメッセージを返します。定数は `nvecd::client::ErrorCode` と同じ数値を持ちます（`NVECDCLIENT_ERR_NOT_CONNECTED` は 7000、`NVECDCLIENT_ERR_READ_ONLY` は 7113、`NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR` は 7199 というように、C++ の表のコードごとにひとつあります）。成功した後のコードは `NVECDCLIENT_OK`（0）で、メッセージは空です。

エラーの枠はハンドルと呼び出したスレッドごとに保持されるため、あるスレッドでの失敗が、別のスレッドが読む内容を上書きすることはありません。どちらの関数もクライアントのハンドルを引数に取ります。引数なしで呼んだり、FFI 層にシグネチャを宣言しなかったりすると、間違ったメモリを読むことになりがちです。メッセージのバッファは呼び出したスレッドのもので、そのスレッドがハンドルに対して次に呼び出すまで有効です。解放してはいけません。次の呼び出しより長く保つ必要があるときはコピーしてください。コードとメッセージは `-1` が返った直後に読みます。

### 完全な例

```c
#include <stdio.h>
#include <nvecd/nvecdclient_c.h>

int main(void) {
  NvecdClientConfig_C config;
  nvecdclient_config_init(&config);
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient_C* client = nvecdclient_create(&config);
  if (client == NULL) {
    fprintf(stderr, "client creation failed\n");
    return 1;
  }

  if (nvecdclient_connect(client) != 0) {
    fprintf(stderr, "%d %s\n", nvecdclient_get_last_error_code(client),
            nvecdclient_get_last_error(client));
    nvecdclient_destroy(client);
    return 1;
  }

  const float vector[4] = {0.1f, 0.2f, 0.3f, 0.4f};
  if (nvecdclient_vecset(client, "item1", vector, 4) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  const NvecdMetadataPair_C pairs[] = {
      {"category", "books", 1},
      {"active", "true", 0},
  };
  nvecdclient_metaset(client, "item1", pairs, 2);

  NvecdSimOptions_C options;
  nvecdclient_sim_options_init(&options);
  options.filter = "category:books";
  options.min_score = 0.5f;
  options.has_min_score = 1;

  NvecdSearchResponse_C* result = NULL;
  if (nvecdclient_sim(client, "item1", 5, NVECDCLIENT_MODE_VECTORS, &options, &result) == 0) {
    for (size_t i = 0; i < result->count; ++i) {
      printf("%s %f\n", result->results[i].id, result->results[i].score);
    }
    nvecdclient_free_search_response(result);
  } else {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
  return 0;
}
```

## スレッド安全性

ひとつのハンドルは、どちらの API でも複数のスレッドから同時に使えます。ハンドル上のコマンドは内部で直列化され、C のハンドルは呼び出したスレッドごとにエラーの枠をひとつ持つため、壊れたメッセージや解放済みのメッセージを読むことはありません。

直列化は並列実行ではありません。遅いコマンドは、後ろに並んだコマンドを遅らせます。スレッドをまたいだスループットは、ひとつのハンドルを共有することではなく、それぞれ独自の接続を持つ複数のハンドルから得られます。

ハンドルの生成と破棄は同期されません。`nvecdclient_destroy` が実行されるとき、実行中の呼び出しがあってはなりません。C++ 側でも、オブジェクトがムーブ元になる間や破棄される間に、実行中の呼び出しがあってはなりません。

## 接続の再利用

接続には TCP のハンドシェイクが必要で、`security.requirepass` が設定されていれば `AUTH` の往復も加わります。リクエストをまたいで開いたままのハンドルはどちらも再び払わずに済むため、リクエストごとに接続する代わりに、長く保持するハンドル、またはその小さなプールを土台にします。

`IsConnected()` が報告するのはローカルのソケットの状態であり、到達可能かどうかではありません。直前のコマンド以降に消えたサーバは、次のコマンドが通信路のエラーで失敗することで分かります。再接続は、同じハンドルで `Connect()` を呼び直し、サーバが要求するなら続けて `Auth` を呼ぶことです。

通信路の失敗はハンドルを切断するので、再試行のループはコマンドを再試行する前に `Connect()` を呼びます。サーバ側の `ERROR` では接続は使い続けられ、再接続は不要です。

## ctypes による Python バインディング

C API は `ctypes` から直接呼び出せます。使うすべての関数に `argtypes` と `restype` を宣言することは、64 ビット環境では省けません。宣言しないと `ctypes` は戻り値を `int` とみなし、ポインタが切り詰められます。

下の `Structure` の定義は C の構造体を同じ順で 1 欄ずつ写したもので、ライブラリと突き合わせる仕組みはありません。例のように、ライブラリは版つきの名前で読み込んでください。違う ABI の版のライブラリしかインストールされていないとき、古い定義のまま呼び出すのではなく、読み込みが失敗します。ライブラリを新しい `SOVERSION` に上げるときは、`Structure` の定義と名前を一緒に直してください。設定は手で組み立てず `nvecdclient_config_init()` で作ると、`struct_size` が常に正しくなります。

```python
import ctypes

lib = ctypes.CDLL("/usr/local/lib/libnvecdclient.so.3")  # libnvecdclient.3.dylib on macOS

NVECDCLIENT_MODE_VECTORS = 1


class NvecdClientConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_size_t),
        ("host", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("timeout_ms", ctypes.c_uint32),
        ("recv_buffer_bytes", ctypes.c_uint32),
        ("unix_socket_path", ctypes.c_char_p),
        ("readonly_retry_ms", ctypes.c_uint32),
    ]


class NvecdSearchResultItem(ctypes.Structure):
    _fields_ = [("id", ctypes.c_char_p), ("score", ctypes.c_float)]


class NvecdSearchResponse(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_size_t),
        ("results", ctypes.POINTER(NvecdSearchResultItem)),
        ("count", ctypes.c_size_t),
        ("explain", ctypes.c_void_p),
        ("explain_count", ctypes.c_size_t),
        ("explored", ctypes.POINTER(NvecdSearchResultItem)),
        ("explored_count", ctypes.c_size_t),
        ("has_debug", ctypes.c_int),
        ("debug_mode", ctypes.c_char_p),
        ("debug_query_time_us", ctypes.c_uint64),
        ("debug_candidates", ctypes.c_uint64),
        ("debug_results", ctypes.c_uint64),
    ]


class NvecdMetadataPair(ctypes.Structure):
    _fields_ = [
        ("key", ctypes.c_char_p),
        ("value", ctypes.c_char_p),
        ("is_string", ctypes.c_int),
    ]


lib.nvecdclient_config_init.argtypes = [ctypes.POINTER(NvecdClientConfig)]
lib.nvecdclient_config_init.restype = None
lib.nvecdclient_create.restype = ctypes.c_void_p
lib.nvecdclient_create.argtypes = [ctypes.POINTER(NvecdClientConfig)]
lib.nvecdclient_destroy.argtypes = [ctypes.c_void_p]
lib.nvecdclient_destroy.restype = None
lib.nvecdclient_connect.argtypes = [ctypes.c_void_p]
lib.nvecdclient_disconnect.argtypes = [ctypes.c_void_p]
lib.nvecdclient_disconnect.restype = None
lib.nvecdclient_auth.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
lib.nvecdclient_vecset.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_float), ctypes.c_size_t
]
lib.nvecdclient_metaset.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(NvecdMetadataPair), ctypes.c_size_t
]
lib.nvecdclient_sim.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_int,
    ctypes.c_void_p,  # NULL: no options
    ctypes.POINTER(ctypes.POINTER(NvecdSearchResponse)),
]
lib.nvecdclient_free_search_response.argtypes = [ctypes.POINTER(NvecdSearchResponse)]
lib.nvecdclient_free_search_response.restype = None
lib.nvecdclient_get_last_error.argtypes = [ctypes.c_void_p]
lib.nvecdclient_get_last_error.restype = ctypes.c_char_p
lib.nvecdclient_get_last_error_code.argtypes = [ctypes.c_void_p]

config = NvecdClientConfig()
lib.nvecdclient_config_init(ctypes.byref(config))
config.host = b"127.0.0.1"
config.port = 11017
client = lib.nvecdclient_create(ctypes.byref(config))
if not client:
    raise SystemExit("client creation failed")


def fail():
    code = lib.nvecdclient_get_last_error_code(client)
    raise SystemExit(f"{code} {lib.nvecdclient_get_last_error(client).decode()}")


if lib.nvecdclient_connect(client) != 0:
    fail()
if lib.nvecdclient_auth(client, b"s3cret") != 0:
    fail()

vector = (ctypes.c_float * 4)(0.1, 0.2, 0.3, 0.4)
if lib.nvecdclient_vecset(client, b"item1", vector, 4) != 0:
    fail()
pairs = (NvecdMetadataPair * 2)(
    NvecdMetadataPair(b"category", b"books", 1),
    NvecdMetadataPair(b"active", b"true", 0),
)
if lib.nvecdclient_metaset(client, b"item1", pairs, 2) != 0:
    fail()

response = ctypes.POINTER(NvecdSearchResponse)()
if lib.nvecdclient_sim(client, b"item1", 5, NVECDCLIENT_MODE_VECTORS, None, ctypes.byref(response)) != 0:
    fail()
results = response.contents.results
for i in range(response.contents.count):
    print(results[i].id.decode(), results[i].score)
lib.nvecdclient_free_search_response(response)

lib.nvecdclient_disconnect(client)
lib.nvecdclient_destroy(client)
```

`nvecdclient_get_last_error` はハンドルを引数に取り、`restype` は `c_char_p` でなければなりません。どちらも書き忘れやすく、書き忘れるとエラーにならず間違った答えが返ります。`is_string` を `0` にして渡したメタデータの値は裸のまま送られるため、空であったり、空白や二重引用符を含んだりしてはいけません。

ほかの FFI 層でも規則は同じです。すべてのシグネチャを宣言し、所有権の表に従い、失敗の直後に `nvecdclient_get_last_error_code(handle)` と `nvecdclient_get_last_error(handle)` を読みます。バインディングが何を宣言すべきかは、ヘッダが基準です。
