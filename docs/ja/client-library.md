# クライアントライブラリ

`libnvecdclient` は、管理された接続の上で [TCP プロトコル](./protocol.md)を話す共有ライブラリです。ひとつのバイナリから 2 つの入口を提供します。`Expected<T, Error>` を返す C++ クラスと、FFI バインディングに適した整数の戻り値を持つ C API です。

## インストールされるもの

`make install` はライブラリとヘッダをインストール先の接頭辞の下に配置します。

```text
<prefix>/lib/libnvecdclient.so         （macOS では libnvecdclient.dylib）
<prefix>/include/nvecd/nvecdclient.h
<prefix>/include/nvecd/nvecdclient_c.h
<prefix>/include/nvecd/utils/error.h
<prefix>/include/nvecd/utils/expected.h
<prefix>/lib/cmake/nvecd/nvecdConfig.cmake
<prefix>/lib/cmake/nvecd/nvecdTargets.cmake
```

共有ライブラリの ABI の版（`SOVERSION`）は 2 で、リンカは依存先として `libnvecdclient.so.2`（macOS では `libnvecdclient.2.dylib`）を記録します。版は公開している C の構造体の配置が変わるときに上がり、古いヘッダでビルドしたプログラムは再コンパイルが必要です。

`nvecdclient.h` は自身からの相対で `utils/error.h` を取り込むため、追加すべきインクルードディレクトリは `<prefix>/include/nvecd` であり、ヘッダは名前だけで指定します。

## ライブラリに対してビルドする

CMake であれば、エクスポートされたターゲットが両方を担います。

```cmake
find_package(nvecd CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE nvecd::client)
```

`nvecd::client` は `nvecdclient` ターゲットの別名で、インクルードディレクトリを持ち回るため `target_include_directories` は不要です。

手で書く場合は次のようになります。

```bash
c++ -std=c++17 -I /usr/local/include/nvecd main.cpp -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

C のプログラムには C ヘッダだけが必要で、C++ 標準ライブラリのフラグは要りません。

```bash
cc -I /usr/local/include/nvecd main.c -L /usr/local/lib -Wl,-rpath,/usr/local/lib -lnvecdclient -o app
```

ライブラリのビルドには C++17 が必要ですが、C API の利用者は通常の共有ライブラリとしてリンクするだけで、それは不要です。

`-Wl,-rpath,/usr/local/lib` は、実行時にプログラムがライブラリを見つけるための指定です。macOS ではライブラリの install name が `@rpath` 相対になっています。Linux では、インストール後に `sudo ldconfig` を実行すれば同じ効果が得られます。

## 接続する

どちらの API もハンドルごとに接続を 1 本開き、切断するかハンドルを破棄するまで開いたままにします。

```cpp
nvecd::client::ClientConfig config;
config.host = "127.0.0.1";
config.port = 11017;
config.timeout_ms = 5000;
config.recv_buffer_size = 65536;
```

| フィールド | 型 | 既定値 | 意味 |
|---|---|---|---|
| `host` | `std::string` | `"127.0.0.1"` | サーバーのホスト名または IPv4 アドレス |
| `port` | `uint16_t` | `11017` | サーバーのポート |
| `timeout_ms` | `uint32_t` | `5000` | 送受信のタイムアウト |
| `recv_buffer_size` | `uint32_t` | `65536` | 受信バッファのサイズ |
| `unix_socket_path` | `std::string` | `""` | Unix ドメインソケットのパス |
| `readonly_retry_ms` | `uint32_t` | `0` | `READONLY` で拒否された書き込み（レプリカ、役割の切り替え、lock モードのスナップショット）を再試行する時間。0 なら拒否をすぐ返す |

`timeout_ms` と `recv_buffer_size` が 0 の場合は「未設定」として扱われ、C++ クライアントでも C API でも既定値に置き換えられます。

`timeout_ms` は `Save`、`Load`、`Verify` を除くすべてのコマンドの期限です。大きなストアのスナップショットは書き込みや読み込みにクエリよりはるかに長くかかることがあるため、この 3 つは少なくとも 1 時間、`timeout_ms` のほうが長ければその時間だけ応答を待ちます。`nvecd-cli` も `DUMP SAVE`、`DUMP LOAD`、`DUMP VERIFY` に同じ 1 時間の待ちを適用します。

`unix_socket_path` を設定すると転送方式が切り替わり、クライアントはそのソケットに接続して `host` と `port` を無視します。

```cpp
nvecd::client::ClientConfig config;
config.unix_socket_path = "/var/run/nvecd.sock";
```

`NvecdClientConfig_C` には `unix_socket_path` にあたるフィールドがないため、C API は TCP でしか接続できません。Unix ソケットが必要な場合は C++ API を使います。

サーバーが `security.requirepass` を設定している場合、接続後かつ最初の書き込みや管理コマンドの前に `Auth`（または `nvecdclient_auth`）を 1 回呼びます。認証は接続に属するため、再接続したときは呼び直す必要があります。

`readonly_retry_ms` は、プライマリが移る場合に備えるものです（[レプリケーション](./replication.md#役割の切り替え中のクライアント)を参照）。コマンドが `READONLY` クラス（`Replica; writes go to the primary`、`Role change in progress`、`Snapshot in progress`）で拒否されると、クライアントは接続を閉じ、待ち（50 ms から始めて 500 ms まで倍にしていく）、接続し直し、直前に成功した `Auth` と、有効だった場合は `DEBUG ON` を繰り返してから、コマンドを再送します。拒否は何かが適用される前に起きるので、再送で書き込みが二重に適用されることはありません。期限を過ぎるとコマンドは `kClientReadOnly` で失敗し、クライアントは切断されたままになります。メッセージの末尾は `(retried for <n> ms)` で、`<n>` は経過時間をミリ秒の整数で表した値です。

```text
Still refused at the read-only retry deadline: <last failure> (retried for <n> ms)
```

`LOADING` と `PERSISTENCE` を含む、ほかの拒否はすぐ返します。Unix ソケットでは再接続先が同じノードなので、再試行が役に立つのは、そのノードが役割を切り替えている途中の間だけです。`SetReadOnlyRetryMs`（または `nvecdclient_set_readonly_retry_ms`）で、次のコマンドから値を変えられます。

## C++ API

`nvecd::client::NvecdClient` はムーブ構築・ムーブ代入が可能で、コピーはできません。ムーブ元のインスタンスは有効なまま破棄可能です。`IsConnected()` は false を返し、`Disconnect()` は何もせず、すべてのコマンドは譲り渡した実装を参照するのではなく `ErrorCode::kClientNotConnected` を返します。

### ライフサイクル

| シグネチャ | 戻り値 |
|---|---|
| `explicit NvecdClient(ClientConfig config)` | — |
| `Expected<void, Error> Connect()` | 成功、または接続エラー |
| `void Disconnect()` | — |
| `bool IsConnected() const` | ソケットが開いているか |
| `void SetReadOnlyRetryMs(uint32_t ms)` | — |

デストラクタは切断します。

### データコマンド

| シグネチャ | 戻り値 |
|---|---|
| `Expected<void, Error> Event(const std::string& ctx, const std::string& type, const std::string& id, int score = 0) const` | 成功またはエラー |
| `Expected<void, Error> Vecset(const std::string& id, const std::vector<float>& vector) const` | 成功またはエラー |
| `Expected<void, Error> Vecdel(const std::string& id) const` | 成功またはエラー |
| `Expected<void, Error> Metaset(const std::string& id, const std::string& metadata) const` | 成功またはエラー |
| `Expected<void, Error> Itemdel(const std::string& id) const` | 成功またはエラー |
| `Expected<void, Error> Ctxdel(const std::string& ctx) const` | 成功またはエラー |
| `Expected<std::vector<ContextState>, Error> Ctxget(const std::string& ctx) const` | コンテキストのアイテム状態（変更が古い順） |

`Itemdel` は `ITEMDEL` を送り、アイテムをすべてのストアから恒久的に削除します。削除後、サーバーはその ID への `Vecset` と `Metaset` を拒否し、イベントを捨てます。コマンドの説明は [protocol.md](./protocol.md) にあります。

`Ctxdel` は `CTXDEL` を送り、コンテキストが持つアイテムごとの状態を消して、共起と人気に加えたぶんを引きます。サーバーがそのコンテキストを知っていたかどうかにかかわらず成功します。

`Ctxget` は `CTXGET` を送り、コンテキストが持つアイテムごとに `ContextState` を 1 つ、変更が古い順に返します。サーバーが知らないコンテキストでは空の vector になります。

```cpp
struct ContextState {
  std::string id;         // アイテム ID
  int score;              // 状態のスコア（0-100）
  uint64_t timestamp;     // 最後に変更された時刻（秒）
};
```

`type` は大文字の `"ADD"`、`"SET"`、`"DEL"` のいずれかでなければなりません。それ以外はクライアント側で `kClientInvalidArgument` として拒否し、送信しません。`ADD` と `SET` のスコアは 0〜100 に収まる必要があり、これもクライアント側で検査します。`DEL` は `score` を無視し、ワイヤ上のコマンドからも省きます。

`Metaset` が取るのは**文字列の式**であって、構造化されたマップではありません。

```cpp
client.Metaset("item1", "category:books,active:true");
```

これは TCP の `METASET` が受け付ける形であり、HTTP の `/metaset` ルートが受け付ける形ではありません。あちらは `metadata` キーの下に JSON オブジェクトを取ります。HTTP 面から移植したコードは、マップを `key:value,key:value` に変換してからこのメソッドを呼ぶ必要があります。式に空白を含めることはできず、空の式はクライアント側で拒否されます。

すべての文字列引数は、行プロトコルが運べないバイト（NUL、CR、LF）と、コマンドが空白で区切られる位置の空白について検査されます。コンテキスト ID、アイテム ID、ベクトル ID はサーバーの識別子規則に従い、空でなく、空白や制御文字を含まないことが必要です。空の ID は後続の引数をずらしてしまう代わりに、クライアント側で拒否されます。それ以外は何も濾しません。空白の検査はあらゆる空白文字を拒否するため、生の TCP ではトークンの一部として通るメタデータ値やフィルタ内のタブも、クライアント側で拒否されます。

### 検索

```cpp
struct SearchOptions {
  std::string filter;                // メタデータのフィルタ式
  std::optional<float> min_score;    // スコアの下限
  std::optional<bool> adaptive;      // 適応的な統合の切り替え。SIM と REC の統合検索のみ
  std::vector<std::string> exclude;  // 結果から除くアイテム ID
  std::string diversify;             // "<field>:<n>" 形式の値ごとの上限
  bool explain = false;              // スコアの内訳を求める（SIM と REC）
  std::string events_norm;           // "none" または "popularity"（SIM と REC）
  std::string fusion;                // "linear" または "rrf"（SIM と REC）
};

struct RecOptions {
  SearchOptions search;              // 検索の絞り込みと結果の制御
  std::optional<uint32_t> seeds;     // シード数の上限
  std::optional<bool> exclude_seen;  // コンテキスト自身のアイテムを除く
  std::string explore;               // "<ratio>:<max_popularity>" 形式の探索枠
};
```

| シグネチャ |
|---|
| `Expected<SimResponse, Error> Sim(const std::string& id, uint32_t top_k = 10, const std::string& mode = "fusion", const SearchOptions& options = {}) const` |
| `Expected<SimResponse, Error> Simv(const std::vector<float>& vector, uint32_t top_k = 10, const std::string& mode = "vectors", const SearchOptions& options = {}) const` |
| `Expected<SimResponse, Error> Rec(const std::string& ctx, uint32_t top_k = 10, const std::string& mode = "fusion", const RecOptions& options = {}) const` |
| `Expected<SimResponse, Error> Top(uint32_t top_k = 10, const SearchOptions& options = {}) const` |

```cpp
struct SimResultItem { std::string id; float score; };
struct SimResponse {
  std::vector<SimResultItem> results;
  std::string mode;
  std::vector<std::string> explain;  // 結果ごとに 1 行の生の文字列。求めなければ空
  std::vector<SimResultItem> explored;  // REC の探索行。求めなければ空
};
```

`SearchOptions` の未設定フィールドはコマンドから省かれ、サーバーの既定値がそのまま効きます。`filter` は [protocol.md](./protocol.md) に記載した文法を使います。

`Sim` は `mode` が空でなければ `mode=<mode>` を、`options.adaptive` が設定されていれば `adaptive=on|off` を送ります。`Simv` はモードを送りません。ワイヤ上のコマンドにモードがなく、実行できるのはベクトル検索だけだからです。`adaptive=on|off` は設定されていれば送り、サーバーが `kClientServerError` で拒否します。`mode` は空文字列か `"vectors"` でなければならず、`"events"` や `"fusion"` などそれ以外の値は、何も送信せずに `kClientInvalidArgument` で拒否されます。`SimResponse::mode` は常に `"vectors"` です。

空のクエリベクトルはクライアント側で `kClientInvalidArgument` として拒否されます。

`exclude` は `|` でつないだ 1 つの `exclude=` の並びとして、`diversify` は `diversify=` のトークンとしてそのまま送ります。`explain` を立てると、応答の `# EXPLAIN` の行が受け取ったままの形で `SimResponse::explain` に入ります。結果ごとに 1 行で、順序は結果と同じです。クライアントはこの行を解析しません。`Simv` と `Top` も `explain` をそのまま送り、サーバーが `kClientServerError` で拒否します。

`events_norm` と `fusion` は、空でなければ値をそのまま `events_norm=`・`fusion_method=` のトークンとして送ります。クライアントは値が許される値かどうかを確かめません。`Simv` と `Top` もこの 2 つを送り、サーバーが `kClientServerError` で拒否します。値の意味は [統合検索](./fusion.md) と [イベントと共起](./events-and-co-occurrence.md) に書いてあります。空白や制御文字を含む値は、`filter` や `diversify` と同じく、何も送信せずに `kClientInvalidArgument` で拒否されます。

`Rec` はコンテキスト `ctx` に対して `REC` を送ります。`mode` が空でなければ `mode=<mode>` を付け、`max_seeds=` と `exclude_seen=on|off` は対応するフィールドが設定されているときだけ付けます。`explore` が空でなければ `explore=` のトークンとしてそのまま送り、応答の `# EXPLORE` の行は受け取った順に `SimResponse::explored` に入ります。`results` に入るのは主結果の行だけです。`explore` を送らなかったとき、およびサーバーが探索するアイテムを見つけなかったとき、`explored` は空です。履歴のないコンテキストはエラーではなく、空の `results` になります。`Top` は `TOP` を送り、その `SimResponse::mode` は常に `"popularity"` です。`TOP` は `min_score` も `adaptive` も取りません。クライアントは設定されていれば送り、サーバーが `kClientServerError` を返すので、この 2 つは設定しないでください。

### 管理

| シグネチャ | 戻り値 |
|---|---|
| `Expected<void, Error> Auth(const std::string& password) const` | 成功、またはパスワード誤りのエラー。4096 バイトを超えるパスワードは送信前に拒否する |
| `Expected<ServerInfo, Error> Info() const` | 解析済みの `INFO` カウンタ |
| `Expected<std::string, Error> GetConfig() const` | `CONFIG SHOW` の生ブロック |
| `Expected<SaveResult, Error> Save(const std::string& filepath = "") const` | スナップショットのパスと完了状態 |
| `Expected<std::string, Error> Load(const std::string& filepath) const` | 読み込んだパス |
| `Expected<std::string, Error> Verify(const std::string& filepath) const` | 検証の応答 |
| `Expected<std::string, Error> DumpInfo(const std::string& filepath) const` | `DUMP INFO` の生ブロック |
| `Expected<std::string, Error> DumpStatus() const` | `DUMP STATUS` の生ブロック |
| `Expected<std::string, Error> CacheStats() const` | `CACHE STATS` の生ブロック |
| `Expected<void, Error> CacheClear() const` | 成功またはエラー |
| `Expected<void, Error> CacheEnable() const` | 成功またはエラー |
| `Expected<void, Error> CacheDisable() const` | 成功またはエラー |
| `Expected<void, Error> EnableDebug() const` | 成功またはエラー |
| `Expected<void, Error> DisableDebug() const` | 成功またはエラー |
| `Expected<std::string, Error> SendCommand(const std::string& command) const` | 応答の生の行またはブロック |

`ServerInfo` のメンバーは `INFO` のキー名と同じです。

```cpp
struct ServerInfo {
  std::string version;
  uint64_t uptime_seconds;
  uint64_t total_commands_processed;
  uint64_t failed_commands;
  uint64_t total_connections_received;
  uint64_t active_connections;
  uint64_t total_events;   // コンテキストの状態を変えたイベントの数 (重複や変化なしのイベントは含まない)
  uint64_t vectors;        // 保存しているベクトルの数
  uint64_t tracked_ids;    // 共起インデックスが把握している ID の数
  uint64_t contexts;       // 状態を 1 つ以上持つコンテキストの数
  uint64_t deleted_items;                 // 削除済みリストにある ID の数
  uint64_t deleted_item_events_dropped;   // アイテムが削除済みリストにあったために捨てたイベントの数
};
```

`SaveResult` は 2 つの成功応答を区別します。これは 2 通りの言い方ではなく、2 つの異なる永続性の保証です。

```cpp
struct SaveResult {
  std::string filepath;   // サーバーが報告したパス
  bool completed;         // ファイルが完成していて読み込めるとき true
};
```

既定の `snapshot.mode: fork` では `completed` は false で、`filepath` はまだ読めません。存在しないか、以前のスナップショットのままである可能性があります。コピーや読み込みの前に `DumpStatus()` をポーリングして、書き込みの完了を待ちます。`snapshot.mode: lock` では `completed` は true で、`Save` が返った時点でファイルは使えます。

`SendCommand` はクラスがラップしていないコマンド（`SET`、`GET`、`SHOW VARIABLES` など）のための逃げ道です。末尾の CRLF を取り除いた応答を返し、内容の分類はしないため、`ERROR` で始まるかどうかは呼び出し側が判定します。NUL、CR、LF を含むコマンドは、1 バイトも送信されないうちに `kClientInvalidArgument` でクライアント側で拒否されるため、1 回の呼び出しは常にちょうど 1 行のコマンドをワイヤに載せます。

`EnableDebug` と `DisableDebug` は接続のデバッグモードを切り替え、以降の成功したすべての `SIM`、`SIMV`、`REC`、`TOP` の応答に `# DEBUG` ブロックが追加されます。位置は `# EXPLAIN` と `# EXPLORE` のブロックがあればその後ろ、末尾の `END` の前です。型付きの検索メソッドは結果と EXPLAIN の行を返し、DEBUG ブロックは捨てます。そのフィールドを読むには `SendCommand` を使います。

### エラー処理

すべてのメソッドが `nvecd::utils::Expected<T, nvecd::utils::Error>` を返します。文脈依存で `bool` に変換でき、`*result` と `result->` で値に、`result.error()` でエラーに到達します。

```cpp
auto result = client.Sim("item1", 10, "fusion");
if (!result) {
  std::cerr << result.error().message() << '\n';        // 人が読めるテキスト
  std::cerr << static_cast<int>(result.error().code()); // 数値の ErrorCode
  return;
}
for (const auto& item : result->results) {
  std::cout << item.id << ' ' << item.score << '\n';
}
```

`Error::to_string()` は両方をまとめて `[Connection failed (7001)] Connection failed: Connection refused` の形で描画します。

エラーの発生源はコードで 5 つに区別できます。

| 範囲 | 発生源 |
|---|---|
| `kClientInvalidArgument`（7009）、`kClientAlreadyConnected`（7006） | クライアントが何も送らずに呼び出しを拒否した。7006 は接続済みのハンドルへの `Connect` |
| `kClientNotConnected`（7000）、`kClientConnectionFailed`（7001）、`kClientSendFailed`（7002）、`kClientReceiveFailed`（7003）、`kClientTimeout`（7005）、`kClientConnectionClosed`（7008） | 転送層 |
| `kClientServerError`（7010） | サーバーが `ERROR` を返した。メッセージはサーバーのテキスト |
| `kClientProtocolError`（7011） | 応答が期待した形でなかった |
| `kClientReadOnly`（7012） | サーバーが、レプリカとして、役割の切り替え中として、または lock モードのスナップショット中として、`readonly_retry_ms` が尽きるまでコマンドを拒否し続けた。クライアントは切断される |

サーバー側のエラーでは接続は使えるままです。転送層のエラーではそうならず、クライアントは自分で切断します。応答の受信中に見つかったプロトコルエラー、つまり応答が完結する前にサーバーが接続を閉じた場合と、応答が 64 MiB の上限を超えた場合も切断します。次の応答がストリームのどこから始まるかが分からなくなるためです。

### 完全な例

```cpp
#include <iostream>
#include <vector>

#include <nvecdclient.h>

int main() {
  nvecd::client::ClientConfig config;
  config.host = "127.0.0.1";
  config.port = 11017;

  nvecd::client::NvecdClient client(config);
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
  client.Metaset("item1", "category:books,active:true");
  client.Event("user_alice", "ADD", "item1", 90);

  nvecd::client::SearchOptions options;
  options.filter = "category:books";
  options.min_score = 0.5F;
  auto results = client.Sim("item1", 5, "vectors", options);
  if (!results) {
    std::cerr << results.error().message() << '\n';
    return 1;
  }
  for (const auto& item : results->results) {
    std::cout << item.id << ' ' << item.score << '\n';
  }
  return 0;
}
```

## C API

`nvecdclient_c.h` は同じ実装を不透明な `NvecdClient_C*` の背後に包みます。FFI バインディングが使うのはこの面です。

すべての関数は成功で `0`、失敗で `-1` を返します。例外は `nvecdclient_save`（`1` も返します）と、後述の問い合わせ関数および解放関数です。境界を越えて例外が飛ぶことはありません。想定外の例外はラッパーで捕捉され、同じ失敗コードに変換されます。

### ライフサイクル

```c
NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config);
void           nvecdclient_destroy(NvecdClient_C* client);
int            nvecdclient_connect(NvecdClient_C* client);
void           nvecdclient_disconnect(NvecdClient_C* client);
int            nvecdclient_is_connected(const NvecdClient_C* client);
int            nvecdclient_set_readonly_retry_ms(NvecdClient_C* client, uint32_t ms);
```

```c
typedef struct {
  const char* host;
  uint16_t    port;
  uint32_t    timeout_ms;
  uint32_t    recv_buffer_size;
} NvecdClientConfig_C;
```

`nvecdclient_create` は `config` が `NULL` の場合と確保に失敗した場合に `NULL` を返します。各フィールドは `NULL` またはゼロのとき既定値（`"127.0.0.1"`、`11017`、`5000`、`65536`）にフォールバックします。構造体はコピーされるため、呼び出し側はすぐに解放できます。`nvecdclient_is_connected` は `1` または `0` を返します。

接続はハンドルが所有し、`nvecdclient_destroy` が切断して解放します。どの関数も `NULL` を渡されるとクラッシュせずに失敗コードを返し、`nvecdclient_destroy(NULL)` は何もしません。

### データコマンド

```c
int nvecdclient_event(NvecdClient_C* client, const char* ctx, const char* type,
                      const char* id, int score);
int nvecdclient_vecset(NvecdClient_C* client, const char* id,
                       const float* vector, size_t dimension);
int nvecdclient_vecdel(NvecdClient_C* client, const char* id);
int nvecdclient_metaset(NvecdClient_C* client, const char* id, const char* metadata);
int nvecdclient_itemdel(NvecdClient_C* client, const char* id);
int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx);
int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result);
```

`type` は `"ADD"`、`"SET"`、`"DEL"` のいずれかで、`"DEL"` では `score` は無視されます。`vector` は `dimension` 個の float を指し、呼び出しが返る前にコピーされます。

`metadata` は C++ の `Metaset` と同じ文字列の式（`"category:books,active:true"`）であって、JSON ではありません。HTTP の `/metaset` のオブジェクト引数を模したバインディングは、先に平坦化する必要があります。

`nvecdclient_itemdel` は `ITEMDEL` を送り、サーバーがその ID を知っていたかどうかにかかわらず `0` を返します。

`nvecdclient_ctxdel` は `CTXDEL` を送り、サーバーがそのコンテキストを知っていたかどうかにかかわらず `0` を返します。

`nvecdclient_ctxget` は `CTXGET` を送り、`*result` にコンテキストの状態を変更が古い順に入れます。サーバーが知らないコンテキストでは `count == 0`、`states == NULL` になります。結果の解放には `nvecdclient_free_context_states` を使います。この関数が各 `id`、`states` 配列、構造体自身を解放します。

```c
typedef struct {
  char* id;            /* アイテム ID */
  int score;           /* 状態のスコア（0-100） */
  uint64_t timestamp;  /* 最後に変更された時刻（秒） */
} NvecdContextState_C;

typedef struct {
  NvecdContextState_C* states;  /* count が 0 のとき NULL */
  size_t count;
} NvecdContextStates_C;
```

### 検索

```c
typedef struct {
  const char* filter;      /* NULL または "" = フィルタなし */
  float       min_score;
  int         has_min_score;
  int         adaptive;
  int         has_adaptive;
  const char* exclude;     /* NULL または "" = なし。それ以外は '|' でつないだ ID */
  const char* diversify;   /* NULL または "" = なし。それ以外は "<field>:<n>" */
  int         explain;     /* 非ゼロでスコアの内訳を求める */
  const char* events_norm; /* NULL または "" = サーバーの既定値。"none" または "popularity" */
  const char* fusion;      /* NULL または "" = サーバーの既定値。"linear" または "rrf" */
} NvecdSearchOptions_C;

typedef struct {
  NvecdSearchOptions_C search;
  uint32_t             seeds;
  int                  has_seeds;
  int                  exclude_seen;
  int                  has_exclude_seen;
  const char*          explore;  /* NULL または "" = なし。それ以外は "<ratio>:<max_popularity>" */
} NvecdRecOptions_C;

typedef struct { char* id; float score; } NvecdSimResultItem_C;

typedef struct {
  NvecdSimResultItem_C* results;
  size_t                count;
  char*                 mode;
  char**                explain;  /* count 行の生の文字列。求めなければ NULL */
  NvecdSimResultItem_C* explored;        /* 探索行。1 行もなければ NULL */
  size_t                explored_count;
} NvecdSimResponse_C;

int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k,
                    const char* mode, NvecdSimResponse_C** result);
int nvecdclient_sim_ex(NvecdClient_C* client, const char* id, uint32_t top_k,
                       const char* mode, const NvecdSearchOptions_C* options,
                       NvecdSimResponse_C** result);
int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension,
                     uint32_t top_k, const char* mode, NvecdSimResponse_C** result);
int nvecdclient_simv_ex(NvecdClient_C* client, const float* vector, size_t dimension,
                        uint32_t top_k, const char* mode,
                        const NvecdSearchOptions_C* options,
                        NvecdSimResponse_C** result);
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k,
                    const char* mode, const NvecdRecOptions_C* options,
                    NvecdSimResponse_C** result);
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k,
                    const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);
```

`mode` が `NULL` の場合、`sim` 系の 2 関数では `"fusion"`、`simv` 系の 2 関数では `"vectors"` になります。`_ex` 系は絞り込みを加えます。`options` は `NULL` でもよく、`min_score` と `adaptive` はそれぞれの `has_` が非ゼロのときにだけ読まれます。`adaptive` は `has_adaptive` が非ゼロならどの関数からもワイヤに送られます。効果があるのは `sim_ex` と `nvecdclient_rec` で、`SIMV` と `TOP` はサーバーが `kClientServerError` で拒否します。

`nvecdclient_rec` は `NULL` の `mode` を `"fusion"`、`NULL` の `options` をサーバーの既定値として扱います。`seeds` と `exclude_seen` は、それぞれの `has_` が非ゼロのときにだけ読まれます。`nvecdclient_top` は検索関数と同じオプション構造体を取り、`mode` を `"popularity"` として返します。`explain` を求めた場合、`explain` は結果ごとに 1 つの文字列を持ち、求めなかった場合は `NULL` です。

`events_norm`・`fusion`・`explore` は、`NULL` でも空でもないときにだけ送ります。そのため、0 で初期化したオプション構造体は、これらの欄が加わる前と同じコマンドになります。扱いは上の C++ の規則と同じで、値はクライアント側では確かめず、`SIMV` と `TOP` は `events_norm` と `fusion` を拒否します。`explored` は `# EXPLORE` ブロックの `explored_count` 行を持ちます。ブロックが無いときや空のときは `NULL` で、`explored_count == 0` です。

`NvecdRecOptions_C` は先頭のメンバとして `NvecdSearchOptions_C` を値で埋め込んでいます。そのため検索の構造体に加わった 2 つの欄の分だけ、`seeds` 以降のすべての欄の位置が動きます。ライブラリの `SOVERSION` が 2 なのはこのためです。以前のヘッダでコンパイルしたプログラムが渡す構造体を、ライブラリは違う位置で読んでしまいます。

成功時、`*result` にはヒープ上に確保された応答が入り、その所有権は呼び出し側にあります。解放には `nvecdclient_free_sim_response` を使います。この 1 回の呼び出しで各 `id`、`results` 配列、`mode`、そして応答自身が解放されるため、メンバを個別に解放すると二重解放になります。`explain` の各行と `explored` の行もこの呼び出しで解放されます。失敗時、`*result` は `NULL` になります。

### 管理

```c
int nvecdclient_auth(NvecdClient_C* client, const char* password);
int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info);
int nvecdclient_get_config(NvecdClient_C* client, char** config_str);
int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path);
int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path);
int nvecdclient_verify(NvecdClient_C* client, const char* filepath, char** result_str);
int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str);
int nvecdclient_dump_status(NvecdClient_C* client, char** status_str);
int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str);
int nvecdclient_cache_clear(NvecdClient_C* client);
int nvecdclient_cache_enable(NvecdClient_C* client);
int nvecdclient_cache_disable(NvecdClient_C* client);
int nvecdclient_debug_on(NvecdClient_C* client);
int nvecdclient_debug_off(NvecdClient_C* client);
```

3 通りの結果を持つ関数は `nvecdclient_save` だけです。

| 戻り値 | 意味 |
|---|---|
| `0` | スナップショットは完成しており読み込める |
| `1` | バックグラウンドの書き込みが始まった。ファイルはまだ使えない |
| `-1` | 保存に失敗した |

`*saved_path` は成功の 2 コードのどちらでも書き込まれます。`1` は、ファイルに触れる前に `nvecdclient_dump_status` をポーリングすることを意味します。`!= 0` を失敗として扱うと fork モードでの成功した保存を取りこぼし、`>= 0` を「ファイルが使える」と解釈するとバックアップスクリプトにまだ存在しないパスを渡すことになります。

`nvecdclient_save` の `filepath` は `NULL` でもよく、その場合はサーバーの設定済みの既定ファイル名を使います。`load`、`verify`、`dump_info` では必須です。

ハンドルが `NULL` でない呼び出しが `-1` を返したときは、引数検査の失敗を含め、必ずその呼び出しを説明するメッセージが `nvecdclient_get_last_error` に残ります。出力パラメータ（`*result`、`*info`、`*saved_path` などの文字列出力）は、失敗のたびに `NULL` に設定されます。

### 所有権

| 生成する関数 | 解放に使う関数 |
|---|---|
| `nvecdclient_create` | `nvecdclient_destroy` |
| `nvecdclient_sim`、`nvecdclient_sim_ex`、`nvecdclient_simv`、`nvecdclient_simv_ex`、`nvecdclient_rec`、`nvecdclient_top` | `nvecdclient_free_sim_response` |
| `nvecdclient_ctxget` | `nvecdclient_free_context_states` |
| `nvecdclient_info` | `nvecdclient_free_server_info` |
| `nvecdclient_get_config`、`nvecdclient_save`、`nvecdclient_load`、`nvecdclient_verify`、`nvecdclient_dump_info`、`nvecdclient_dump_status`、`nvecdclient_cache_stats` | `nvecdclient_free_string` |
| `nvecdclient_get_last_error` | 解放しない |

```c
void nvecdclient_free_sim_response(NvecdSimResponse_C* result);
void nvecdclient_free_context_states(NvecdContextStates_C* result);
void nvecdclient_free_server_info(NvecdServerInfo_C* info);
void nvecdclient_free_string(char* str);
```

4 つとも `NULL` を受け付け、その場合は何もしません。`nvecdclient_free_server_info` は `version` 文字列と構造体を解放します。

### エラー処理

```c
const char* nvecdclient_get_last_error(const NvecdClient_C* client);
```

この関数はクライアントハンドルを引数に取ります。引数なしで呼ぶこと、あるいは FFI 層にシグネチャを宣言しないことが、誤ったメモリを読む最もよくある原因です。

返されるバッファは呼び出したスレッドに属し、そのスレッドが次にこの関数を呼ぶまで有効です。同じハンドルを使う他のスレッドがこれを無効化することはありません。解放してはならず、次の呼び出しより長く保持する必要があるならコピーします。`NULL` ハンドルを渡した場合は `"Invalid client handle"` を返します。メッセージは `Error::to_string()` の描画なので、コードも運びます。

```text
[Connection failed (7001)] Connection failed: Connection refused
```

メッセージが記録されるのは失敗したときだけなので、`-1` の直後に読みます。

### 完全な例

```c
#include <stdio.h>
#include <nvecdclient_c.h>

int main(void) {
  NvecdClientConfig_C config = {0};
  config.host = "127.0.0.1";
  config.port = 11017;

  NvecdClient_C* client = nvecdclient_create(&config);
  if (client == NULL) {
    fprintf(stderr, "client creation failed\n");
    return 1;
  }

  if (nvecdclient_connect(client) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
    nvecdclient_destroy(client);
    return 1;
  }

  const float vector[4] = {0.1f, 0.2f, 0.3f, 0.4f};
  if (nvecdclient_vecset(client, "item1", vector, 4) != 0) {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }
  nvecdclient_metaset(client, "item1", "category:books,active:true");

  NvecdSearchOptions_C options = {0};
  options.filter = "category:books";
  options.min_score = 0.5f;
  options.has_min_score = 1;

  NvecdSimResponse_C* result = NULL;
  if (nvecdclient_sim_ex(client, "item1", 5, "vectors", &options, &result) == 0) {
    for (size_t i = 0; i < result->count; ++i) {
      printf("%s %f\n", result->results[i].id, result->results[i].score);
    }
    nvecdclient_free_sim_response(result);
  } else {
    fprintf(stderr, "%s\n", nvecdclient_get_last_error(client));
  }

  nvecdclient_disconnect(client);
  nvecdclient_destroy(client);
  return 0;
}
```

## スレッド安全性

どちらの API でも、ひとつのハンドルを複数のスレッドから同時に使えます。ハンドル上のコマンドは内部で直列化され、C のハンドルのエラー領域は同期されているため、破損したメモリや解放済みのエラーメッセージを観測する呼び出しはありません。

直列化は並列とは違います。遅いコマンドは後ろに並んだコマンドを待たせます。スレッドをまたいだスループットは、ひとつのハンドルを共有することではなく、それぞれが自分の接続を持つ複数のハンドルから得られます。

ハンドルの生成と破棄は同期されません。`nvecdclient_destroy` の実行中に進行中の呼び出しがあってはならず、C++ 側でもオブジェクトのムーブ元になる間や破棄の間に進行中の呼び出しがあってはなりません。

## 接続の再利用

接続には TCP のハンドシェイクが要り、`security.requirepass` が設定されている場合は `AUTH` の往復も要ります。リクエストをまたいで開いたままのハンドルはそのどちらも払い直さないため、リクエストごとに接続するのではなく、寿命の長いハンドル（あるいはその小さなプール）を土台にします。

`IsConnected()` が報告するのはローカルのソケット状態であって到達性ではありません。前回のコマンド以降に消えたサーバーは、次のコマンドが転送層のエラーで失敗することで判明します。再接続は同じハンドルで `Connect()` を呼び直し、サーバーが要求するなら `Auth` を続けます。

転送層の失敗はハンドルを切断するため、再試行のループはコマンドを再送する前に `Connect()` を呼びます。サーバー側の `ERROR` は接続を使える状態に保つので、再接続は不要です。

## ctypes による Python バインディング

C API は `ctypes` から直接呼び出せます。使うすべての関数について `argtypes` と `restype` を宣言することは、64 ビット環境では任意ではありません。宣言しないと `ctypes` は戻り値を `int` と仮定してポインタを切り詰めます。

下の `Structure` の定義は C の構造体を同じ順で 1 欄ずつ写したもので、ライブラリと突き合わせる仕組みはありません。例のように、ライブラリは版つきの名前で読み込んでください。違う ABI の版のライブラリしかインストールされていないとき、古い定義のまま呼び出すのではなく、読み込みが失敗します。ライブラリを新しい `SOVERSION` に上げるときは、`Structure` の定義と名前を一緒に直してください。

```python
import ctypes

lib = ctypes.CDLL("/usr/local/lib/libnvecdclient.so.2")  # macOS では libnvecdclient.2.dylib


class NvecdClientConfig(ctypes.Structure):
    _fields_ = [
        ("host", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("timeout_ms", ctypes.c_uint32),
        ("recv_buffer_size", ctypes.c_uint32),
    ]


class NvecdSimResultItem(ctypes.Structure):
    _fields_ = [("id", ctypes.c_char_p), ("score", ctypes.c_float)]


class NvecdSimResponse(ctypes.Structure):
    _fields_ = [
        ("results", ctypes.POINTER(NvecdSimResultItem)),
        ("count", ctypes.c_size_t),
        ("mode", ctypes.c_char_p),
        ("explain", ctypes.POINTER(ctypes.c_char_p)),
        ("explored", ctypes.POINTER(NvecdSimResultItem)),
        ("explored_count", ctypes.c_size_t),
    ]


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
lib.nvecdclient_metaset.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
lib.nvecdclient_sim.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_char_p,
    ctypes.POINTER(ctypes.POINTER(NvecdSimResponse)),
]
lib.nvecdclient_free_sim_response.argtypes = [ctypes.POINTER(NvecdSimResponse)]
lib.nvecdclient_free_sim_response.restype = None
lib.nvecdclient_get_last_error.argtypes = [ctypes.c_void_p]
lib.nvecdclient_get_last_error.restype = ctypes.c_char_p

config = NvecdClientConfig(
    host=b"127.0.0.1", port=11017, timeout_ms=5000, recv_buffer_size=65536
)
client = lib.nvecdclient_create(ctypes.byref(config))
if not client:
    raise SystemExit("client creation failed")

if lib.nvecdclient_connect(client) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
if lib.nvecdclient_auth(client, b"s3cret") != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())

vector = (ctypes.c_float * 4)(0.1, 0.2, 0.3, 0.4)
if lib.nvecdclient_vecset(client, b"item1", vector, 4) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
lib.nvecdclient_metaset(client, b"item1", b"category:books,active:true")

response = ctypes.POINTER(NvecdSimResponse)()
if lib.nvecdclient_sim(client, b"item1", 5, b"vectors", ctypes.byref(response)) != 0:
    raise SystemExit(lib.nvecdclient_get_last_error(client).decode())
for i in range(response.contents.count):
    item = response.contents.results[i]
    print(item.id.decode(), item.score)
lib.nvecdclient_free_sim_response(response)

lib.nvecdclient_disconnect(client)
lib.nvecdclient_destroy(client)
```

`nvecdclient_get_last_error` はハンドルを引数に取り、その `restype` は `c_char_p` でなければなりません。どちらも書き落としやすく、どちらもエラーにならずに誤った答えを返します。メタデータの引数は `dict` ではなく平坦な `key:value,key:value` のバイト列です。

他の FFI 層でも規則は同じです。すべてのシグネチャを宣言し、所有権の表に従い、失敗の直後に `nvecdclient_get_last_error(handle)` を読みます。バインディングが何を宣言すべきかの基準はヘッダです。
