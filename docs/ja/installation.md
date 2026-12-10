# インストール

このページでは、nvecd をパッケージやコンテナイメージからインストールする手順、ソースからビルドする手順、サーバーの起動方法、およびビルドや起動に失敗したときの切り分け方を説明します。

## 対応プラットフォーム

nvecd は Linux と macOS の x86_64 および 64 ビット ARM でビルドして動作します。I/O リアクタが `epoll` または `kqueue` を使うため POSIX 系のシステムが前提であり、Windows 向けのビルドはありません。

継続的インテグレーションがビルドとテストを行うのは Ubuntu だけです。macOS は対応プラットフォームであり、ビルド設定にも macOS 固有の記述がありますが、自動実行されるジョブはないため、macOS でのリグレッションはその環境でビルドした人が見つけることになります。

## パッケージからインストールする

[GitHub](https://github.com/libraz/nvecd/releases) の各リリースページには、Enterprise Linux 9 と 10 向けの RPM パッケージ（`x86_64`、`aarch64`）と、Ubuntu 22.04 と 24.04 向けの DEB パッケージ（`amd64`、`arm64`）、およびそのすべてを対象とする `SHA256SUMS` ファイルを置いています。

| ディストリビューション | ファイル名 |
|---|---|
| Enterprise Linux 9、10 | `nvecd-<version>-1.el<N>.<arch>.rpm` |
| Ubuntu 22.04（`jammy`）、24.04（`noble`） | `nvecd_<version>-1.<codename>_<arch>.deb` |

`<arch>` は、RPM の名前では `x86_64` か `aarch64`、DEB の名前では `amd64` か `arm64` です。各ファイルは `https://github.com/libraz/nvecd/releases/download/v<version>/<ファイル名>` で公開しており、`dnf` は RPM をこのアドレスから直接インストールできます。

```bash
sudo dnf install https://github.com/libraz/nvecd/releases/download/v0.9.1/nvecd-0.9.1-1.el9.x86_64.rpm
```

`apt` は URL を指定してインストールできないため、DEB はダウンロードして `SHA256SUMS` と照合してからインストールします。

```bash
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.1/nvecd_0.9.1-1.noble_amd64.deb
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.1/SHA256SUMS
sha256sum --check --ignore-missing SHA256SUMS
sudo apt install ./nvecd_0.9.1-1.noble_amd64.deb
```

RPM をインストールする前に `SHA256SUMS` と照合するには、同じようにダウンロードしてから `sudo dnf install ./<ファイル名>` でローカルのファイルをインストールします。パッケージは次のファイルをインストールします。

| パス | 内容 |
|---|---|
| `/usr/bin/nvecd`、`/usr/bin/nvecd-cli` | サーバーと CLI |
| `/usr/lib/systemd/system/nvecd.service` | サービスユニット。`ExecStart` は `/usr/bin/nvecd` を指します |
| `/etc/nvecd/config.yaml.example` | 注釈付きの設定例 |
| `/etc/nvecd/config-schema.json` | サーバーが設定を検証するスキーマ |

パッケージはさらに、ユーザーとグループ `nvecd`、モード `0750` のディレクトリ `/var/lib/nvecd`、モード `0700` の `/var/lib/nvecd/snapshots` と `/var/lib/nvecd/wal` を作成し、すべて `nvecd` の所有にします。載せるのはサーバーと CLI だけです。クライアントライブラリ、そのヘッダ、CMake と pkg-config のファイルが必要な場合は、ソースからビルドしてインストールします。

パッケージが `/etc/nvecd/config.yaml` を作成することはなく、サービスを有効化、起動、再起動することもありません。ユニットは `-c /etc/nvecd/config.yaml` を付けてサーバーを起動し、このファイルが無いとサーバーは終了します。設定例を所定の場所にコピーし、コピーの方を編集してから、サービスを有効にします。

```bash
sudo cp /etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
sudo systemctl enable --now nvecd
```

アップグレードでは `/etc/nvecd/config.yaml.example` と `/etc/nvecd/config-schema.json` が新しいバージョンのファイルに置き換わり、`/etc/nvecd/config.yaml` には触れません。2 つのどちらかを編集していた場合、RPM は編集済みのファイルを `.rpmsave` として残し、DEB はどちらを残すかを尋ねます。動作中のサービスは、再起動するまで古いバイナリのまま動き続けます。パッケージを削除するとサービスが停止し、バイナリとユニットは消えますが、`nvecd` ユーザーと `/var/lib/nvecd` 以下のすべてが残るため、スナップショットと先行書き込みログのセグメントは失われません。DEB では、`/etc/nvecd` の 2 つのファイルもパッケージを purge するまで残ります。

ソースから nvecd をインストールしたホストでは、先に `make uninstall` を実行してください。実行しないと `/usr/local/bin` と `/usr/bin` にバイナリが 2 つ並び、`PATH` で先に見つかる方が動きます。

## コンテナイメージ

イメージは `linux/amd64` と `linux/arm64` 向けに `ghcr.io/libraz/nvecd` として公開しています。リリースごとに `X.Y.Z` と `X.Y` のタグを付け、`latest` は公開済みのうち最も高いバージョンを指します。バージョンが 0.x のあいだはメジャーだけのタグはありません。イメージはユーザー `nvecd`（uid 1000）で動き、`/etc/nvecd/config.yaml` を指定してサーバーを起動します。

イメージは設定のために環境変数を読みません。設定はファイルで行います。既定のファイルはイメージに同梱されたもので、設定しているキーは 4 つです。

| キー | 値 | 理由 |
|---|---|---|
| `api.tcp.bind` | `0.0.0.0` | 公開したポートからサーバーに届くようにします |
| `api.http.bind` | `0.0.0.0` | 公開したポートから HTTP API に届くようにします |
| `api.http.enabled` | `true` | ヘルスチェックが HTTP API を呼びます |
| `network.monitoring_allow_cidrs` | `127.0.0.1/32` | ヘルスチェックはループバックから接続します |

`network.allow_cidrs` は既定のループバックのみのままなので、コンテナの外のクライアントは、`network.allow_cidrs` を設定した構成を `/etc/nvecd/config.yaml` にマウントするまで拒否されます。次の内容を `config.yaml` として保存し、範囲はクライアントが接続してくるネットワークに置き換えてください。

```yaml
api:
  tcp:
    bind: "0.0.0.0"
  http:
    enabled: true
    bind: "0.0.0.0"
network:
  allow_cidrs:
    - "10.0.0.0/8"
    - "172.16.0.0/12"
    - "192.168.0.0/16"
  monitoring_allow_cidrs:
    - "127.0.0.1/32"
```

そのファイルと、データ用の名前付きボリュームを指定してコンテナを起動します。

```bash
docker run -d --name nvecd \
  -p 11017:11017 -p 8080:8080 \
  -v "$PWD/config.yaml:/etc/nvecd/config.yaml:ro" \
  -v nvecd-data:/var/lib/nvecd \
  ghcr.io/libraz/nvecd:0.9.1
```

イメージが公開するポートは `11017` と `8080` です。レプリケーション用のポートは既定では公開しません。

- **パスワード。** `-e NVECD_SECURITY_REQUIREPASS=<value>` と `-e NVECD_REPLICATION_PASSWORD=<value>` は、サーバー自身が読むため、コンテナの外と同じように使えます。
- **データボリューム。** `/var/lib/nvecd` にマウントした名前付きボリュームは、イメージが設定した所有者を引き継ぎます。バインドマウントは uid 1000 の所有で、グループとその他に書き込み権限がない必要があり、満たさないとサーバーは起動時に終了します。
- **ヘルスチェック。** イメージはループバックから、ポート `8080` の HTTP API を確認します。差し替えた設定で HTTP を無効にした場合、ポートを変えた場合、`network.allow_cidrs` と `network.monitoring_allow_cidrs` のどちらにもループバックがない場合は、コンテナが unhealthy になります。その場合は `--health-cmd` に合う確認コマンドを渡すか、`--no-healthcheck` を指定してください。HTTP のリスナーが開くのは、起動時の復旧でスナップショットを読み込み WAL を再生し終えたあとです。そのためイメージは確認に 5 分の開始猶予を設けており、確認が一度通った時点で猶予は終わります。復旧がそれより長くかかると、終わるまでコンテナは unhealthy になります。猶予は `--health-start-period` で延ばせます。確認の接続も、ほかの接続と同じく `performance.max_connections` に数えられます。上限に達しているあいだは確認に `503` が返り、接続が 1 本閉じるまでコンテナは unhealthy になります。
- **CLI。** `docker exec -it nvecd nvecd-cli` を実行します。
- **引数。** イメージ名の後ろの引数はサーバーに渡るため、`docker run ghcr.io/libraz/nvecd:0.9.1 --version` はサーバーのバージョンを表示します。

## コンパイラと CMake の要件

- CMake 3.15 以上。
- C++17 対応コンパイラ、すなわち GCC 9 以上または Clang 10 以上。ビルドは GCC と Clang だけが受け付けるフラグを設定するため、これ以外のコンパイラは想定していません。
- zlib の開発ヘッダ。`find_package(ZLIB REQUIRED)` で探索します。
- pthreads の実装。`find_package(Threads REQUIRED)` で探索します。
- Python 3 インタープリター。テストをビルドする場合、つまり既定の設定では、configure 時点で必須です。見つからないと configure が失敗します。
- 任意で `readline`。見つかると `nvecd-cli` にタブ補完と履歴が入り、見つからなければその機能なしでビルドされます。

ここに挙げたバージョンがプロジェクト全体の互換性の下限であり、他のページでは繰り返しません。

## 同梱される依存ライブラリ

7 つの依存ライブラリを CMake の `FetchContent` が configure 時に取得し、プロジェクトの一部としてビルドします。事前にインストールしておくものはありませんが、クリーンなツリーの最初の configure ではネットワーク接続が必要です。

| 依存ライブラリ | 用途 |
|---|---|
| yaml-cpp | YAML 設定ファイルの解析 |
| GoogleTest | テストスイート。`BUILD_TESTS` が有効なときだけ取得します |
| spdlog | サーバーのログ出力 |
| lz4 | キャッシュした検索結果の圧縮 |
| nlohmann/json | HTTP API の JSON リクエストと応答 |
| cpp-httplib | HTTP サーバー |
| json-schema-validator | 埋め込みスキーマによる設定の検証 |

いずれも変更されないタグまたはコミットに固定してあるため、クリーンビルドは常に同じソースに解決されます。macOS では Homebrew のプレフィックスを `find_package` と `find_library` のためだけに `CMAKE_PREFIX_PATH` へ追加し、インクルードパスには意図的に加えません。Homebrew 側にこれらのライブラリが入っていても、固定したバージョンを覆い隠すことはありません。

## システムパッケージ

### Debian と Ubuntu

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake git python3 zlib1g-dev
```

CLI の行編集と、フォーマットおよび lint のターゲットを使う場合は次も入れます。

```bash
sudo apt-get install -y libreadline-dev clang-format clang-tidy
```

### macOS

Xcode コマンドラインツールを入れてから、ビルドツールを入れます。

```bash
xcode-select --install
brew install cmake
```

上と同じ用途で必要になるものは次のとおりです。

```bash
brew install readline llvm
```

`clang-format` と `clang-tidy` はコマンドラインツールではなく `llvm` の formula に含まれ、その formula は既定では `PATH` にリンクされません。

## make でビルドする

`Makefile` は CMake のラッパーです。`build/` へ configure したうえで、検出したコア数だけ並列にビルドします。

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make
```

このラッパーはビルドタイプを渡しませんが、ビルドタイプの指定がない configure は `Release` を選ぶため、素の `make` で最適化されたビルドができます。デバッグ用のビルドでは、configure の段階でビルドタイプを指定してください。

```bash
make CMAKE_OPTIONS="-DCMAKE_BUILD_TYPE=Debug" configure
make
```

`CMAKE_OPTIONS` を読むのは `configure` ターゲットだけです。`build/` に CMake のキャッシュができた後の `make` はそれを再利用します。`BUILD_TESTS` とインストール先プレフィックスはコマンドラインか環境変数で指定したときだけ CMake に渡されるため（`make PREFIX=/opt/nvecd install`、`make BUILD_TESTS=OFF configure`）、configure 時に選んだ値は保たれます。それ以外のオプションを変えるには `configure` をやり直します。

## CMake を直接使ってビルドする

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

どちらの方法で configure した場合も、実行ファイルは `build/bin/`、ライブラリは `build/lib/` に出力されます。

## ビルドタイプ

| ビルドタイプ | 追加されるフラグ |
|---|---|
| `Debug` | `-g -O0 -fno-omit-frame-pointer` |
| `Release` | `-O3 -DNDEBUG` |
| `RelWithDebInfo` | そのタイプに対する CMake の既定値 |
| （未指定） | `Release` として扱われます |

どのビルドにも `-Wall -Wextra -Wpedantic` と、後述する `NVECD_PORTABLE_BUILD` が決めるアーキテクチャフラグが付きます。さらに nvecd 自身のターゲットでは `-Wswitch` をエラーに格上げしてあるため、列挙子を追加するとその値について判断しているすべての switch でビルドが止まります。

## CMake オプション

| オプション | 既定値 | 効果 |
|---|---|---|
| `BUILD_TESTS` | `ON` | テスト実行ファイルをビルドし、GoogleTest を取得し、Python 3 インタープリターを必須にします |
| `ENABLE_ASAN` | `OFF` | `-fsanitize=address -fno-omit-frame-pointer` を追加します |
| `ENABLE_TSAN` | `OFF` | `-fsanitize=thread` を追加します |
| `ENABLE_COVERAGE` | `OFF` | `--coverage -O0 -g` を追加し、`coverage` と `coverage-clean` ターゲットを定義します |
| `NVECD_PORTABLE_BUILD` | 無効 | ビルドホストへの最適化ではなくベースラインのアーキテクチャを選びます |

`NVECD_PORTABLE_BUILD` はアーキテクチャフラグを決めます。無効のままだと `-march=native` が付き、コンパイルしたマシンに合わせて最適化されるため、より古い CPU では不正命令で落ちる可能性があります。有効にすると x86_64 では `-march=x86-64`、64 ビット ARM では `-march=armv8-a` が付き、同じアーキテクチャファミリーならどこでも動きます。ビルドホストと実行ホストが同じマシンでない場合は有効にしてください。継続的インテグレーションはこれを有効にしてビルドしています。

上の 4 つと違い、`NVECD_PORTABLE_BUILD` は CMake の `option()` で宣言されていません。キャッシュエントリもヘルプテキストもなく、`cmake -LH` の出力にも現れないため、存在を知らせるものが何もありません。明示的に指定してください。

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DNVECD_PORTABLE_BUILD=ON
```

サニタイザーは排他です。`ENABLE_ASAN` と `ENABLE_TSAN` を両方有効にしたビルドはリンクできません。

バージョンは、環境変数 `NVECD_VERSION` が設定されていればその値です。なければ `git describe --tags --abbrev=0` が返すタグから先頭の `v` を除いたもの、タグが見つからなければ `CMakeLists.txt` に記録された既定値になります。この 1 つの値がプロジェクトのバージョンであり、バイナリ（`--version`、`INFO`、`GET /info`）に埋め込まれ、クライアントライブラリと CMake パッケージのバージョンにもなります。

## 生成される成果物

ビルドが完了すると 3 つのものができます。

- `build/bin/nvecd` — サーバー。
- `build/bin/nvecd-cli` — TCP プロトコル用の対話式および単発実行クライアント。
- Linux では `build/lib/libnvecdclient.so`、macOS では `build/lib/libnvecdclient.dylib` — 共有クライアントライブラリ。詳細は [クライアントライブラリ](./client-library.md) を参照してください。

## インストール

### 既定のプレフィックスへ

```bash
make
sudo make install
```

既定のプレフィックスは `/usr/local` です。インストールされるファイルは次のとおりです。

| パス | 内容 |
|---|---|
| `bin/nvecd`、`bin/nvecd-cli` | サーバーと CLI |
| `lib/libnvecdclient.*` | 共有クライアントライブラリ |
| `include/nvecd/` | `nvecdclient.h`、`nvecdclient_c.h`、および `client/error.h`、`client/export.h`、`utils/expected.h` |
| `lib/cmake/nvecd/` | `nvecd::client` ターゲットをエクスポートする CMake パッケージ |
| `lib/pkgconfig/nvecdclient.pc` | クライアントライブラリの pkg-config ファイル |
| `etc/nvecd/config.yaml.example` | 注釈付きの設定例（サンプルとしてインストールされます） |
| `etc/nvecd/config-schema.json` | サーバーが設定を検証するスキーマ |
| `share/doc/nvecd/` | `README.md` と `docs/` ツリー（`en`、`ja`、`images`）。相対リンクが解決できる配置です |

サーバーは設定ファイルを探しません。パスを指定せずに起動すると、組み込みの既定値で動き、ローカルのクライアントだけを受け付けます（`network.allow_cidrs` の既定値は `127.0.0.1/32` です）。インストールが `/etc/nvecd/config.yaml` を作成・削除することはないため、編集した設定は再インストールやアンインストールの後も残ります。サンプルを所定の場所にコピーし、コピーの方を編集して、`-c /etc/nvecd/config.yaml` を付けてサーバーを起動してください。

```bash
sudo mkdir -p /etc/nvecd
sudo cp /usr/local/etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
```

CMake プロジェクトからは次のようにインストール済みのクライアントライブラリを使います。

```cmake
find_package(nvecd 0.8 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE nvecd::client)
```

Linux ではインストール後に `sudo ldconfig` を実行し、動的リンカーが `/usr/local/lib` の `libnvecdclient.so` を見つけられるようにします。macOS ではライブラリのインストール名が `@rpath` 相対のため、CMake ターゲットを使わず手動でリンクするプログラムは、リンクコマンドに `-Wl,-rpath,/usr/local/lib` を加えないとロードできません。コマンド例は[クライアントライブラリ](./client-library.md)を参照してください。

### 別のプレフィックスへ

```bash
make PREFIX=/opt/nvecd install
```

CMake を直接使う場合は次のようにします。

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/nvecd
cmake --build build --parallel
sudo cmake --install build
```

`Makefile` は `PREFIX` を configure の段階で `CMAKE_INSTALL_PREFIX` として渡すため、`install` の行で指定するとツリーが再 configure されます。

### アンインストール

```bash
sudo make uninstall
```

これは CMake のターゲットを直接呼ぶのと同じです。

```bash
sudo cmake --build build --target nvecd-uninstall
```

削除はビルドディレクトリの `install_manifest.txt` を読むため、そのビルドがインストールしたものだけを正確に取り除きます。クリーンしてしまったビルドツリーからは、以前のインストールをアンインストールできません。

## インストールの確認

```bash
nvecd --version
nvecd --help
```

前者はバイナリのバージョンと 1 行の説明を、後者は受け付けるオプションを表示します。

サーバーを起動せずに設定ファイルを検証するには次のようにします。

```bash
nvecd --config-test -c /etc/nvecd/config.yaml
```

ファイルが解析および検証を通れば終了ステータスは 0 です。成功時には `Configuration file is valid`、空行、`CONFIG SHOW` と同じ形式の設定全体（秘密の値は `***`）が表示されるので、編集が反映されたかを確認する最短の方法になります。読み込みや検証に失敗したファイルは終了ステータス 1 で終了します。

## サーバーの起動

サーバーは設定ファイルを `-c`／`--config`／`--config=<file>` で受け取るほか、位置引数としても受け取ります。

```bash
nvecd -c /etc/nvecd/config.yaml
```

| オプション | 意味 |
|---|---|
| `-c <file>`、`--config <file>`、`--config=<file>` | 設定ファイルのパス |
| `-t`、`--config-test` | ファイルを検証し、設定を表示して終了します |
| `--standby` | 接続先のないレプリカとして起動します（[レプリケーション](./replication.md) を参照） |
| `-h`、`--help` | 使い方を表示して終了します |
| `-v`、`--version` | バージョン情報を表示して終了します |

設定ファイルなしで起動した場合はコンパイル時の既定値で動作します。`network.allow_cidrs` の既定値はファイルの有無によらず `127.0.0.1/32` なので、誤って起動したサーバーがネットワークから到達可能にはなりません。コンテナ内のサーバーや別ホストのクライアントが接続できるのは、`network.allow_cidrs` にそのクライアントの範囲を載せた後です。設定項目の一覧は [設定](./configuration.md) を参照してください。

使い方の誤り（未知のオプション、パスの欠落、2 つ目の設定ファイル）は、stderr に `nvecd: <reason> (see nvecd --help)` を出力して終了ステータス 2 で終了します。サーバーの起動中に起きた失敗は、stderr に `Error: <message>` を出力して終了ステータス 1 で終了します。

2 つの設定は環境変数から与えられるため、秘密の値を設定ファイルに置かずに済みます。`NVECD_SECURITY_REQUIREPASS` は `security.requirepass` を、`NVECD_REPLICATION_PASSWORD` は `replication.password` を上書きします。変数が未設定または空のときはファイルの値のままで、起動ログに出力されるのは変数の名前だけで、値は出力されません。それ以外のオプションはすべて設定ファイルで指定します。`SIGINT` と `SIGTERM` は正常終了を要求します。設定を再読み込みするシグナルはないため、実行時に変更できる変数以外の設定変更には再起動が必要です。

### CLI の認証

`security.requirepass` を設定している場合、`nvecd-cli` にはパスワードが必要です。渡し方は 2 通りあり、どちらもパスワードをプロセスの引数リストに載せません。引数リストは同じマシンのどのユーザーからも読めるためです。

```bash
chmod 600 /path/to/nvecd-password
nvecd-cli --password-file /path/to/nvecd-password INFO
```

パスワードファイルは CLI を実行するユーザーが所有する通常ファイルで、グループとその他の権限がないことが条件です。それ以外は CLI が拒否し、シンボリックリンクもたどりません。

`--password-env` は読み取る変数名を指定するものであり、固定の変数名を読むわけではありません。

```bash
export NVECD_PASSWORD='replace-me'
nvecd-cli --password-env NVECD_PASSWORD INFO
```

この 2 つは排他です。復帰改行や改行を含むパスワードは、行指向のプロトコルでは扱えないため拒否されます。

## systemd での運用

サーバーはフォアグラウンドで動作し `SIGTERM` で停止するため、単純なサービスユニットで足ります。リポジトリには `support/systemd/nvecd.service` として同梱しています。`/etc/systemd/system/` にコピーし、パスを環境に合わせてください。

```text
[Unit]
Description=nvecd vector search engine
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=nvecd
Group=nvecd
ExecStart=/usr/local/bin/nvecd -c /etc/nvecd/config.yaml
Restart=on-failure
RestartSec=5

NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=strict
ProtectHome=true
ReadWritePaths=/var/lib/nvecd

[Install]
WantedBy=multi-user.target
```

パッケージ版のユニットは `ExecStart` に `/usr/bin/nvecd` を使います。

`ReadWritePaths` には `snapshot.dir` と、先行書き込みログを有効にしている場合は `wal.dir` を含める必要があります。サーバーは起動時にどちらも作成しますが、`ProtectSystem=strict` のもとでこれらのパスが欠けていると作成できず、`Error: snapshot.dir <path>: Read-only file system`（`wal.dir` でも同様）を出力して終了します。

パスワードを設定ファイルに置きたくない場合は、`NVECD_SECURITY_REQUIREPASS` と `NVECD_REPLICATION_PASSWORD` を `Environment=` の行で、または root だけが読める `EnvironmentFile=` のファイルで与えます。

ログをジャーナルに集めるには `logging.file` を空文字列にして標準出力に出し、機械可読な形式が必要なら `logging.json` を `true` にします。

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now nvecd
journalctl -u nvecd -f
```

## ファイル権限と専用ユーザー

自分のデータだけを所有する非特権アカウントでサーバーを動かします。

```bash
sudo useradd --system --shell /usr/sbin/nologin --home-dir /var/lib/nvecd nvecd
sudo mkdir -p /var/lib/nvecd/snapshots /var/lib/nvecd/wal
sudo chown -R nvecd:nvecd /var/lib/nvecd
sudo chmod 700 /var/lib/nvecd/snapshots /var/lib/nvecd/wal
```

設定ファイルは `security.requirepass` を平文で保持するため、サービスアカウントだけが読めるようにします。

```bash
sudo chown root:nvecd /etc/nvecd/config.yaml
sudo chmod 640 /etc/nvecd/config.yaml
```

サーバーはスナップショットと先行書き込みログのセグメントを自身のアカウントで書き込み、`fork` モードのスナップショットは fork した子プロセスが書き込みます。したがって両方のディレクトリは、起動時だけでなくプロセスが動いている間ずっとそのアカウントから書き込み可能である必要があります。

## トラブルシューティング

**最初の configure が依存ライブラリの取得で失敗する。** `FetchContent` は configure 時に固定した依存ライブラリを clone します。プロキシ配下や外向きのネットワークがない環境では、コンパイルが始まる前に configure が失敗します。接続できるマシンで一度 configure するか、Git のリモートに到達できるようにしてください。

**Python インタープリターが見つからず configure が失敗する。** テストツリーが必須としており、テストは既定で有効です。Python 3 を入れるか、テストが不要なら `-DBUILD_TESTS=OFF` を指定して configure してください。

**別のマシンでバイナリが不正命令で落ちる。** `NVECD_PORTABLE_BUILD` なしのビルドはビルドホスト向けに `-march=native` でコンパイルされています。`-DNVECD_PORTABLE_BUILD=ON` で再ビルドしてください。

**`nvecd-cli` でタブ補完が効かない。** CLI を configure した時点で `readline` が見つかっていません。インストールしてから configure をやり直してください。探索結果はキャッシュされるため、再ビルドだけでは反映されません。

**サーバーが bind できずに終了する。** 別のプロセスがポートを掴んでいます。TCP の受け口かレプリケーションの受け口が bind できないと、起動が止まります。HTTP の受け口か Unix ソケットが bind できない場合は `listener_start_failed` としてログに記録され、サーバーは起動できた受け口で動作を続けます。HTTP のポートが応答しないときは、この行を探してください。`lsof -i :11017` でポートを確認し、そのプロセスを止めるか、`api.tcp.port`、`api.http.port`、`replication.listen.port` を変更してください。

**サーバーは起動するがすべての接続を拒否する。** `network.allow_cidrs` の既定値は `127.0.0.1/32` で、明示的な空のリストはすべてを拒否します。別ホストのクライアントや、サーバーが動くコンテナの外のクライアントは、そのネットワークを明示的に列挙する必要があり、`api.tcp.bind` と `api.http.bind` もそのクライアントが到達できるアドレスにしてください。

**スナップショットや先行書き込みログの書き込みが権限エラーになる。** `snapshot.dir` と `wal.dir` が指すディレクトリは、サーバーを動かすアカウントが所有し、グループやその他のユーザーから書き込めない状態である必要があります（[永続化](./persistence.md) を参照）。サーバーは存在しない `snapshot.dir`（先行書き込みログが有効なら `wal.dir` も）を親ごとモード `0700` で作成しますが、権限のない場所にはどちらも作成できず、その場合は `Error: <key> <path>: Permission denied` を出力して起動を中止します。
