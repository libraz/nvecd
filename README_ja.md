# nvecd

[![CI](https://img.shields.io/github/actions/workflow/status/libraz/nvecd/ci.yml?branch=main&label=CI)](https://github.com/libraz/nvecd/actions)
[![Version](https://img.shields.io/github/v/release/libraz/nvecd?label=version)](https://github.com/libraz/nvecd/releases)
[![codecov](https://codecov.io/gh/libraz/nvecd/branch/main/graph/badge.svg)](https://codecov.io/gh/libraz/nvecd)
[![License](https://img.shields.io/badge/license-MIT-blue)](https://github.com/libraz/nvecd/blob/main/LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue?logo=c%2B%2B)](https://en.cppreference.com/w/cpp/17)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20macOS-lightgrey)](https://github.com/libraz/nvecd)
[![Docker](https://img.shields.io/badge/docker-ghcr.io-2496ed?logo=docker&logoColor=white)](https://github.com/libraz/nvecd/pkgs/container/nvecd)

**nvecd は「一緒に扱われたもの」と「内容が近いもの」の両方に、1 つのインメモリサーバーで答えます。** 同じアイテムについて、与えられたベクトルと、どのアイテムが一緒に扱われたかという記録の 2 つを保持し、検索にはどちらか一方でも、両方を 1 つの順位に混ぜても答えます。Linux と macOS で 1 プロセスとして動きます。ベクトルは保存して検索するだけで、生成はしません。

📖 **[ドキュメント](docs/ja/introduction.md)** &nbsp;·&nbsp; **[はじめての操作](docs/ja/getting-started.md)** &nbsp;·&nbsp; **[ユースケース](docs/ja/use-cases/index.md)**

> nvecd は 1.0 到達前です。ワイヤプロトコルと設定キーはバージョン間で変わることがあります。セキュリティ上の問題は、公開の issue ではなく GitHub の非公開アドバイザリからお知らせください。

![イベントとベクトルを別々に保持し、検索時に統合する](docs/images/overview-ja.svg)

## できること

- **イベントからの共起** — 一緒に扱われたものでアイテムを順位づけます。最初のイベントから機能し、埋め込みモデルも学習の工程も要りません。[イベントと共起](docs/ja/events-and-co-occurrence.md)
- **ベクトル検索** — 保存済みのアイテムやクエリベクトルに近いアイテムを探します。ベクトルは任意で、あとから足せます。[ベクトル検索](docs/ja/vector-search.md)
- **統合検索** — 2 つの順位を 1 回の検索で混ぜます。配分は固定値にも、アイテムごとのデータ量に追随させることもできます。新しいアイテムは主にベクトルで、十分に観測されたアイテムは主に行動で順位づけられます。[統合検索](docs/ja/fusion.md)
- **推薦と人気順** — `REC` はコンテキストの最近のイベントから推薦し、`TOP` は人気でアイテムを並べます。[レコメンド](docs/ja/use-cases/recommendations.md) · [リアルタイムフィード](docs/ja/use-cases/real-time-feed.md)
- **減衰と削除** — イベントには時刻が伴い、古い結びつきは薄れていきます。`CTXDEL` はコンテキストを忘れてその寄与を取り消し、`ITEMDEL` はアイテムをすべてのストアから消します。[イベントと共起](docs/ja/events-and-co-occurrence.md)
- **絞り込みと多様化** — 結果をアイテムのメタデータで絞り込み、メタデータの値ごとに件数の上限を設け、スコアの下限で切り落とします。[TCP プロトコル](docs/ja/protocol.md)
- **永続化とレプリケーション** — スナップショットと先行書き込みログで再起動から復旧でき、レプリカは全体の複製から読み取りに応答します。[永続化](docs/ja/persistence.md) · [レプリケーション](docs/ja/replication.md)
- **インターフェース** — TCP のテキストプロトコル、HTTP の JSON API、C++ と C のクライアントライブラリ、`nvecd-cli` があります。[TCP プロトコル](docs/ja/protocol.md) · [HTTP API](docs/ja/http-api.md) · [クライアントライブラリ](docs/ja/client-library.md)

## インストール

各[リリース](https://github.com/libraz/nvecd/releases)には、`x86_64` と `aarch64` 向けの RPM パッケージ（Enterprise Linux 9 と 10）と DEB パッケージ（Ubuntu 22.04 と 24.04）を添付しています。別のディストリビューションのリリースでは、ファイル名の `el9` か `noble` を置き換えます。ARM では、RPM の名前の `x86_64` を `aarch64` に、DEB の名前の `amd64` を `arm64` に置き換えます。nvecd の別のバージョンでは、URL の `v0.9.0` とファイル名の `0.9.0` を置き換えます。パッケージを `SHA256SUMS` と照合する手順は[インストール](docs/ja/installation.md#パッケージからインストールする)にあります。

```bash
# Enterprise Linux 9、x86_64
sudo dnf install https://github.com/libraz/nvecd/releases/download/v0.9.0/nvecd-0.9.0-1.el9.x86_64.rpm
# Ubuntu 24.04、amd64
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.0/nvecd_0.9.0-1.noble_amd64.deb
sudo apt install ./nvecd_0.9.0-1.noble_amd64.deb

sudo cp /etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
sudo systemctl enable --now nvecd
```

コンテナイメージは `linux/amd64` と `linux/arm64` 向けの `ghcr.io/libraz/nvecd` です。`0.0.0.0` で待ち受けますが、`network.allow_cidrs` を設定した構成をマウントするまで、受け付けるのはループバックのクライアントだけです。

```bash
docker run -d -p 11017:11017 -v "$PWD/config.yaml:/etc/nvecd/config.yaml:ro" -v nvecd-data:/var/lib/nvecd ghcr.io/libraz/nvecd:0.9.0
```

ソースからビルドするには、C++17 コンパイラ（GCC 9 以降または Clang 10 以降）、CMake 3.15 以降、zlib の開発用ファイルが必要です。テストをビルドする場合（既定）は Python 3 のインタプリタも必要です。それ以外の依存ライブラリは configure 時に取得します。

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make                 # build/bin/nvecd、build/bin/nvecd-cli、build/lib/libnvecdclient を生成
sudo make install    # 任意: /usr/local 以下にインストール
```

パッケージが置くファイル、イメージの既定設定とボリューム、インストール先、サービスとしての起動は[インストール](docs/ja/installation.md)で扱っています。

## はじめに

```bash
# 設定例のスナップショット保存先は /var/lib/nvecd なので、書き込める場所に変える。
sed 's|/var/lib/nvecd/snapshots|/tmp/nvecd-data|' examples/config.yaml > /tmp/nvecd.yaml
./build/bin/nvecd -c /tmp/nvecd.yaml         # 127.0.0.1:11017 で待ち受け
```

```bash
# 一緒に扱われたものを記録する。ベクトルは使わない。
./build/bin/nvecd-cli -p 11017 EVENT alice ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT alice ADD gasket 80
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD flange 95

./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=events
# (2 results)
# 1) flange (score: 9500.0000)
# 2) gasket (score: 8000.0000)

# 同じアイテムにベクトルを与えると、内容による類似も使えるようになる。
./build/bin/nvecd-cli -p 11017 VECSET widget 0.10 0.20 0.30 0.40
./build/bin/nvecd-cli -p 11017 VECSET gasket 0.15 0.18 0.32 0.41

./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion
# (2 results)
# 1) gasket (score: 0.5972)
# 2) flange (score: 0.4000)

./build/bin/nvecd-cli -p 11017 SIMV 10 0.5 0.3 0.2 0.1          # クエリベクトルに近いもの
# (2 results)
# 1) gasket (score: 0.6569)
# 2) widget (score: 0.6139)
```

3 つ目のクエリが 1 つ目の答えを並べ替えているのは、`gasket` がベクトルを得て、`flange` にはベクトルがないからです。[はじめての操作](docs/ja/getting-started.md)ではもう少し長い操作を順にたどり、それぞれのスコアを説明しています。

## ソースからビルド

```bash
make              # configure とビルドを行い、build/ に出力
make test         # ビルドしてから CTest を実行
make e2e-test     # ビルドしたサーバーに対する Python の end-to-end テスト
make format       # clang-format を適用
```

`make` は既定で Release をビルドするため、`make test` は最適化したビルドに対してテストを実行します。アサーションを有効にしたツリーは `make CMAKE_OPTIONS="-DCMAKE_BUILD_TYPE=Debug" configure` で作れます。ビルドオプションは[インストール](docs/ja/installation.md)に、テストの階層は[開発](docs/ja/development.md)にまとめています。

## ドキュメント

ドキュメントは [`docs/ja`](docs/ja/introduction.md) にあります。英語版は `docs/en` です。

- **学ぶ** — [はじめに](docs/ja/introduction.md) · [はじめての操作](docs/ja/getting-started.md) · [イベントと共起](docs/ja/events-and-co-occurrence.md) · [ベクトル検索](docs/ja/vector-search.md) · [統合検索](docs/ja/fusion.md)
- **ガイド** — [レコメンド](docs/ja/use-cases/recommendations.md) · [EC サイト](docs/ja/use-cases/e-commerce.md) · [リアルタイムフィード](docs/ja/use-cases/real-time-feed.md) · [意味検索](docs/ja/use-cases/semantic-search.md) · [クエリキャッシュ](docs/ja/caching.md) · [永続化](docs/ja/persistence.md) · [レプリケーション](docs/ja/replication.md)
- **リファレンス** — [TCP プロトコル](docs/ja/protocol.md) · [HTTP API](docs/ja/http-api.md) · [クライアントライブラリ](docs/ja/client-library.md) · [設定](docs/ja/configuration.md) · [アーキテクチャ](docs/ja/architecture.md) · [ベンチマーク](docs/ja/benchmarks.md)

## 含まないもの（Non-goals）

- **埋め込みは作りません。** nvecd はベクトルを保存して検索するだけです。アイテムのエンコードは手元のモデルで行い、その結果を `VECSET` で送ってください。
- **書き込めるノードは 1 台です。** データセットは 1 プロセスのメモリに載ります。[レプリカ](docs/ja/replication.md)は全体の複製から読み取りに応答できますが、書き込みを受けるのはプライマリだけです。シャーディングとノードをまたぐ検索はありません。
- **メモリ常駐です。** スナップショットと先行書き込みログによって再起動から復旧できますが、ディスクから読みながら応答することはありません。メモリに載らない規模は対象外です。
- **モデルのサービングは行いません。** 順位づけは 2 つのスコア列の重み付き統合であって、推論ではありません。

## ライセンス

[MIT](LICENSE)
