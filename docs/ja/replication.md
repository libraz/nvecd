# レプリケーション

プライマリの nvecd ノードは、先行書き込みログ（WAL）を 1 台以上のレプリカへ流します。各レプリカは同じレコードを同じ順に適用し、自分の WAL とスナップショットを持ち、読み取りを自分の複製から返します。書き込みを受けるのはプライマリだけです。このページでは、組の構成、レプリカの追いつき方、プライマリの役割を計画的に移す手順と障害時に移す手順、運用中に見るべき値を扱います。

![クライアントの書き込みと読み取りを受けるプライマリが、レプリケーション用ポートで 2 台のレプリカへ WAL を流している構成](../images/replication-topology-ja.svg)

## 仕組み

レプリケーションに加わるノードは、ベクトル本体を含めた WAL を有効にします。レプリカは WAL からデータを組み立て直すためです。プライマリは、クライアント向けの TCP・HTTP ポートとは別に、レプリケーション専用のリスナーを開きます。レプリカはそこへ接続して自分が持つ履歴を伝え、プライマリは次の 3 通りのいずれかで応じます。

- **継続。** レプリカの位置がまだプライマリの履歴の上にあり、その後のレコードがディスクに残っています。プライマリは次のレコードから流します。
- **全体同期。** レプリカが何も持っていないか、必要なレコードがすでに切り詰められています。プライマリがスナップショットを送り、レプリカがそれを取り込んでから、スナップショットのチェックポイントの後ろから流し始めます。
- **拒否。** パスワードが違う、プライマリの知らない履歴を持っている、位置がプライマリの履歴の終わりを越えている、などの理由で、レプリカはそのままではこのプライマリに付けません。レプリカは再試行を続け、理由を報告します。

流し始めた後、プライマリは各レコードを自分の WAL で永続化してから送ります。レプリカはそれを自分の WAL に追記してストアに適用し、到達した位置を確認応答（ACK）として返します。どちらの側も `replication.timeout_ms`（既定 10000、1000 から 600000）の 4 分の 1 ごとに少なくとも 1 フレームを送り、タイムアウトの間まったくフレームが届かないリンクは切断して接続し直します。

レプリケーションは非同期です。クライアントへの書き込みの応答は、プライマリが適用した時点で返り、どのレプリカも待ちません。プライマリが応答したもののどのレプリカにも届いていなかった書き込みは、プライマリが失われてレプリカを昇格させると失われます。後述の計画的なハンドオーバーでは何も失われません。書き込みを止め、移行先がすべてのレコードを持つのを待ってから役割を移すためです。

レプリカは自分では減衰の保守を実行しません。プライマリの減衰は他の変更と同じく WAL に書かれるので、レプリカの共起スコアはプライマリと同じ値になります。

## プライマリとレプリカの構成

どちらのノードにも、ベクトル本体を含めた WAL が要ります。レプリケーションのリスナーも両方で開きます。プライマリはレプリカを受け入れるために必要です。レプリカは、ハンドオーバーの後に元のプライマリをレプリカとして受け入れるために必要で、ハンドオーバーは移行先をこのリスナーのポートで探します。

```yaml
wal:
  enabled: true
  include_vectors: true
  dir: /var/lib/nvecd/wal

network:
  allow_cidrs: ["10.0.0.0/24"]   # クライアントと他のノード

replication:
  initial_role: primary          # 2 台目では replica
  password: "change-me"          # すべてのノードで同じ値
  listen:
    enabled: true
    bind: 10.0.0.11              # このノード自身のアドレス
    port: 11019
```

`replication.listen.bind` の既定は `127.0.0.1` で、他のノードからは届きません。リスナーが受け入れるのは `network.allow_cidrs` に含まれる接続元だけで、一覧が空なら何も受け入れないので、他のノードのアドレスを含めておきます。

`initial_role` を読むのは初回起動時、つまり `<wal.dir>/replication.state` がまだ無い間だけです。それ以降は状態ファイルが役割を決め、役割は後述の `REPLICATION` コマンドでしか変わりません。`listen.enabled` が true のとき、`initial_role` を明示し、WAL の 2 つの設定をどちらも true にしていなければ、起動時に `config_load_failed` の行を出して設定が拒否されます。

```text
{"time":"<time>","level":"error","event":"config_load_failed","path":"/etc/nvecd/config.yaml","error":"replication.initial_role must be set when replication.listen.enabled is true"}
{"time":"<time>","level":"error","event":"config_load_failed","path":"/etc/nvecd/config.yaml","error":"replication.listen.enabled requires wal.enabled and wal.include_vectors to be true"}
```

`wal.dir` はノード自身が作ります。作れないときは `Error: wal.dir <dir>: <reason>` を出し、終了ステータス 1 で起動が止まります。

両方のノードを起動したら、レプリカをプライマリに向けます。

```bash
nvecd-cli -h 10.0.0.12 REPLICATION FOLLOW 10.0.0.11 11019
```

```text
OK REPLICATION_FOLLOWING source=10.0.0.11:11019 sync=fullsync
```

`sync` は、役割を変える前に送った問い合わせへのプライマリの答えです。空のレプリカなら `fullsync`、すでにプライマリの履歴の上にあるレプリカなら `continue` になります。空のレプリカに `DISCARD` は要りません。接続先は状態ファイルに保存されるので、再起動したレプリカは自分で接続し直します。問い合わせが失敗したときは何も変わらず、コマンドが理由を返します。

| 応答 | 意味 |
|---|---|
| `ERROR INTERNAL cannot connect: <detail>` | プライマリのレプリケーション用ポートが応答しなかった |
| `ERROR CONFLICT follow refused: <code>` | プライマリがこのレプリカを拒否した。コードは[リンクが失敗したとき](#リンクが失敗したとき)に一覧がある |
| `ERROR ARG cannot follow self` | 指定したアドレスがこのノード自身のリスナーだった |
| `ERROR CONFLICT cannot change role: <reason>` | このノードが今は役割を変えられない。`durability failed`、`snapshot in progress`（`lock` モードの `DUMP SAVE` が実行中）、`loading`（`DUMP LOAD` が実行中）のいずれか。または状態ファイルを書けなかった。役割の変更中にシャットダウンが始まった場合は、代わりに `ERROR SHUTDOWN Server is shutting down` を返す |

プライマリに `FOLLOW` を送ると、そのプライマリ自身のレプリカは切断されます。それらは、それぞれをプライマリに向けるまで `not_primary` で拒否されます。

一度も同期を終えていないレプリカは、返せるデータを持っていません。最初の全体同期を取り込むまでは `loading` を報告します。`GET /health/ready` は 503 を返し、TCP の検索は `ERROR LOADING Snapshot load in progress` で拒否されます。HTTP の `/sim`、`/simv`、`/rec`、`/top`、`/ctxget` は、`{"code":"LOADING","error":"Snapshot load in progress"}` とともに 503 を返し、`Retry-After: 1` が付きます。

### 書き込みを受けてはならないノードの起動

`--standby` を付けると、状態ファイルの内容にかかわらず、接続先を持たないレプリカとしてノードが起動します。

```bash
nvecd --standby /etc/nvecd/config.yaml
```

状態ファイルの履歴は残し、接続先と未完了のハンドオーバーを消します。ノードは書き込みを受けません。`PROMOTE` か、このノードへのハンドオーバーで昇格するまではレプリカのままで、`REPLICATION FOLLOW` はフォローするプライマリを与えます。障害を起こしたプライマリを、古い履歴のまま書き込みを受けさせずに戻すときに使います（[計画外のフェイルオーバー](#計画外のフェイルオーバー)を参照）。リスナーと同じ WAL の設定が必要で、無いときは `Error: --standby requires wal.enabled and wal.include_vectors to be true` で起動が止まります。

### WAL があってリスナーのないノード

WAL とベクトル本体を有効にし、`replication.listen.enabled` を false にしたノードも、すべての `REPLICATION` コマンドを受け付け、プライマリを `FOLLOW` できます。自分ではレプリカを受け入れず、レプリカのための WAL も残さないので、そこでは `replication.wal_retain_mb` は効きません。このノードが一度も誰もフォローしていないプライマリである間は、レプリケーションの状態をメモリ上に持ち、状態ファイルを書かず、`replication_history_id` は空です。最初の `FOLLOW` で状態ファイルが書かれます。

WAL が無効なノードや、`wal.include_vectors` が false のノードはレプリケーションできません。`REPLICATION STATUS` は成功し、`INFO` と同じくリンクもレプリカの行も無いプライマリとして報告します。`FOLLOW`、`PROMOTE`、`HANDOVER` は `ERROR CONFLICT replication is not enabled` を返します。

## 継続と全体同期

![再接続したレプリカは、次のレコードがプライマリの WAL に残っていればそこから継続し、残っていなければプライマリがスナップショットを送ってそのチェックポイントから流す](../images/replication-catch-up-ja.svg)

再起動やネットワークの切断から戻ったレプリカは、次のレコードがプライマリの WAL セグメントにまだ残っていれば、止まったところから継続します。残っていなければ全体同期になります。継続できる期間は、プライマリの 2 つの設定で決まります。

- **`replication.wal_retain_mb`**（既定 1024）は、スナップショットのチェックポイントを過ぎた WAL をこの量だけディスクに残します。少しの間離れていたレプリカは、スナップショットを受け取らずに継続できます。効くのは `listen.enabled` が true のときだけです。最新のセグメントは削除されません。
- **`replication.max_lag_mb`**（既定 4096、0 = 無制限）は、接続中の 1 台のレプリカが切り詰めを引き止めてよい WAL の量の上限です。これ以上遅れたレプリカは切断され、再接続したときに継続するか全体同期を受けます。

どちらも実行時に `SET` で変更できます。全体同期では、最新のスナップショット以降に書かれた WAL が十分に少なければ（`max_lag_mb` の半分以下、`max_lag_mb` が 0 なら `wal_retain_mb` 以下）、そのスナップショットを使います。そうでないときや、使えるスナップショットが無いときは、プライマリが先に新しいスナップショットを取ります。

全体同期はレプリカのデータセット全体を置き換えます。レプリカはスナップショットを自分のスナップショットディレクトリの一時ファイルに受け取り、検証します。すでにデータを持つレプリカは、その間も手元のデータを返し続けます。取り込みでは、レプリカは同期が必要な状態だと記録し、現在のデータセットと WAL を捨ててから、スナップショットを読み込みます。取り込みが始まった時点からレプリカは `loading` になって読み取りに応じず、以前のデータはもうありません。空のレプリカと、前回の同期を終えられなかったレプリカは、転送の始めから `loading` です。取り込みに失敗したレプリカはデータを持たず、後の全体同期が成功するまで `loading` のままです。

### 履歴と DISCARD

昇格のたびに新しい履歴 ID が始まり、どのノードの状態ファイルにも、その履歴が始まったシーケンスとともに記録されます。レプリカがプライマリから継続できるのは、レプリカの最後の履歴をプライマリが知っていて、レプリカの位置がその履歴の終わりを越えていないときだけです。次の 2 つは拒否されます。

- `unknown_history`: プライマリが一度も持ったことのない履歴のデータをレプリカが持っている。たとえば、単独でプライマリだったノード。
- `diverged`: プライマリがその履歴を離れた位置より後で、レプリカが書き込みを受けていた。たとえば、レプリカが昇格した後も書き込みを受け続けた元のプライマリ。

`REPLICATION FOLLOW <host> <port> DISCARD` は、どちらも全体同期に変えます。レプリカ自身のデータは捨てられ、プライマリのデータに置き換わります。DISCARD は、それを付けた 1 回の `FOLLOW` に対する同意です。レプリカがプライマリの履歴を引き継いだ時点、つまり継続が受け入れられたときか全体同期のインストールが終わったときに消えます。それより前の再接続には DISCARD が付いたままです。それより後の再接続で見つかった食い違いは、運用者がもう一度 `DISCARD` を付けるまで拒否されます。

プライマリでの `DUMP LOAD` はデータを置き換え、新しい履歴を始めます。接続中のレプリカは切断され、再接続は `FOLLOW ... DISCARD` を受けるまで `unknown_history` で拒否されます。レプリカでの `DUMP LOAD` は `ERROR CONFLICT DUMP LOAD is not allowed on a replica` で拒否されます。`FOLLOW`、`PROMOTE`、`HANDOVER` のいずれかが実行中の間、プライマリでの `DUMP LOAD` は `ERROR READONLY Role change in progress` で拒否されます。ファイルを読んでいる途中で役割の変更が始まったときは `ERROR CONFLICT Role change in progress` で拒否されます。

プライマリと異なる次元のベクトルを持つレプリカは `dimension` で拒否されます。空のレプリカは、設定上の次元が何であっても比較されません。

## 計画的なハンドオーバー

![プライマリが書き込みを止め、移行先が最終シーケンスを確認応答するまで待ち、移行先に昇格を求めてからそれをフォローする。拒否の時間は最長で timeout_ms に 1 秒を足した長さ](../images/replication-handover-ja.svg)

`REPLICATION HANDOVER <host> <port> <timeout_ms>` は、確認応答済みの書き込みを失わずに、プライマリの役割をレプリカの 1 台へ移します。現在のプライマリに送ります。`<host> <port>` は移行先を、プライマリから見た接続元のアドレスと、移行先自身のレプリケーション用リスナーのポートで指定します。移行先は IPv4 で接続していて、ちょうどそのポートでリスナーを開いている必要があります。

1. プライマリが移行先を streaming と表示しているのを確かめます。そうなる前の `HANDOVER` は拒否されます。`<host>` と `<port>` はこの行から取ります。ポートは表示のまま、ホストは表示のアドレスに解決される名前かアドレスを使います。

   ```bash
   nvecd-cli -h 10.0.0.11 REPLICATION STATUS
   ```

   ```text
   replica0: addr=10.0.0.12:11019,state=streaming,acked_sequence=48211,lag_records=0,lag_ms=0
   ```

2. プライマリにハンドオーバーを送ります。

   ```bash
   nvecd-cli -h 10.0.0.11 REPLICATION HANDOVER 10.0.0.12 11019 5000
   ```

   ```text
   OK REPLICATION_HANDED_OVER final_sequence=48230 primary=10.0.0.12:11019 follow_blocked=false
   ```

   元のプライマリは書き込みの受け付けを止め、処理中の書き込みが終わるのを待ち、WAL を永続化して、最後のシーケンスを `final_sequence` として記録します。移行先がそのシーケンスを確認応答するまで最長 `timeout_ms` 待ちます。それから自分を移行先のレプリカとして記録し、`timeout_ms` の残りを期限として移行先に昇格を求めます。成功すると元のプライマリは移行先をフォローし、拒否されるとプライマリとして記録し直します。`OK` を返す前に、元のプライマリは新しいプライマリへ問い合わせを送るので、応答が最長で `replication.timeout_ms` 遅れることがあります。

3. クライアントの通信を移します。`GET /health/primary` で振り分ける仮想 IP やプロキシは自動で追従します。それ以外は、ここで向け先を変えます。

4. 他のレプリカを新しいプライマリに向けます。ハンドオーバーが成功すると、元のプライマリの他のレプリカはすべて切断され、それぞれに `FOLLOW` を送るまで `not_primary` で拒否されます。

   ```bash
   nvecd-cli -h 10.0.0.13 REPLICATION FOLLOW 10.0.0.12 11019
   ```

元のプライマリへの書き込みは、手順 2 から結果が決まるまで、最長で `timeout_ms` に 1 秒を足した間、`ERROR READONLY Role change in progress` で拒否されます。その後は `ERROR READONLY Replica; writes go to the primary` で拒否されます。どちらも再送できます（[役割の切り替え中のクライアント](#役割の切り替え中のクライアント)を参照）。

`OK` 以外の応答は次のいずれかです。

| 応答 | その後の状態 | 対処 |
|---|---|---|
| `ERROR CONFLICT handover target is not a streaming replica` | 変化なし。プライマリのまま | `REPLICATION STATUS` で移行先の行を確かめる。`state=streaming` で、ポートが `<port>` と等しく、`<host>` がそのアドレスに解決される必要がある |
| `ERROR INTERNAL handover timed out; still primary` | プライマリのまま。書き込みを再開する | 移行先が `timeout_ms` の間に `final_sequence` へ届かなかった。`lag_records` を確かめ、長いタイムアウトでやり直す |
| `ERROR CONFLICT handover rejected: <code>; still primary` | プライマリのまま。書き込みを再開する | 移行先が拒否した（`not_following`、`position_mismatch`、`loading`、`durability_failed`、`window_exceeded`）。移行先を直し、再び `state=streaming` になるのを待ってやり直す |
| `ERROR CONFLICT handover failed: <reason>; still primary` | プライマリのままだが、再起動まで書き込みは `PERSISTENCE Writes are refused until restart` で拒否され、`/health/primary` は `durability_failed` を報告する | WAL の同期か状態ファイルの書き込みに失敗した。ディスクを直し、再起動してからやり直す |
| `ERROR INTERNAL handover unresolved; this node is now a replica` | 移行先のレプリカ。`replication_handover_state: unresolved` | 下記を参照 |
| `ERROR CONFLICT Role change in progress` | 変化なし | 別の `REPLICATION` コマンドが実行中。終わってからやり直す |
| `ERROR CONFLICT not primary` | 変化なし | `HANDOVER` をレプリカに送った。プライマリに送る |
| `ERROR CONFLICT cannot change role: <reason>` | 変化なし | `durability failed`、`snapshot in progress`（`lock` モードの `DUMP SAVE` が実行中）、`loading`（`DUMP LOAD` が実行中）のいずれか。終わってからやり直す。`durability failed` は再起動が要る。役割の変更中にシャットダウンが始まった場合は `ERROR SHUTDOWN Server is shutting down` を返す |
| `ERROR ARG Invalid host: <v> (must be 1 to 255 printable ASCII bytes)`、`ERROR ARG Invalid port: <v> (must be 1 to 65535)`、`ERROR ARG Invalid timeout_ms: <v> (must be 1 to 600000)` | 変化なし | 引数が範囲外。文言は拒否した値をそのまま含む |
| `ERROR CONFLICT replication is not enabled` | 変化なし | ベクトル本体を含む WAL が無いノードでの `FOLLOW`、`PROMOTE`、`HANDOVER` |

**unresolved** は、移行先に昇格を求めたものの、時間内に答えが返らなかった状態です。元のプライマリはすでに移行先のレプリカになっていて、フォローを試み続けます。場合は 2 つです。

- 移行先がプライマリになった。元のプライマリのリンクが `streaming` に達し、unresolved は自動で消えます。移行先で `REPLICATION STATUS` を実行し、`role: primary` を確かめます。
- 移行先がプライマリにならなかった。プライマリのノードがありません。どちらかを意図して昇格させます。移行先では `REPLICATION PROMOTE`、元のプライマリでは `REPLICATION PROMOTE FORCE` です。元のプライマリでの単なる `PROMOTE` は `ERROR CONFLICT handover unresolved; promote <host>:<port> or use FORCE` で拒否されます。すでに役割を引き継いだかもしれない移行先と並んで、元のプライマリが 2 台目のプライマリになるのを防ぐためです。`FORCE` は、移行先がプライマリではなく、これからもならないと確かめてから使います。

新しいプライマリが、元のプライマリではフォローできない新しいバージョンで動いているとき、応答に `follow_blocked=true` が付きます。そうでなければ `follow_blocked=false` です。ハンドオーバー自体は成功しています。フォローするには、元のプライマリを更新します。

元のプライマリの `REPLICATION STATUS` は、結果を `replication_last_handover_result` で報告します。たとえば `ok final_sequence=48230 primary=10.0.0.12:11019 follow_blocked=false`、`timed_out`、`not_streaming_replica`、`rejected: position_mismatch`、`failed: <detail>`、`unresolved` です。

## 計画外のフェイルオーバー

![プライマリが失われ、レプリカを昇格させて新しい履歴を始める。元のプライマリは後で --standby で起動して新しいプライマリをフォローし、新しいプライマリが受け取らなかった書き込みは捨てる](../images/replication-failover-ja.svg)

プライマリが失われたら、次の手順で進めます。

1. 元のプライマリがプライマリとして戻らないようにします。状態ファイルはプライマリのままなので、サービスマネージャーが再起動すると、古い履歴のまま書き込みを受ける状態に戻ります。自動再起動を止めるか、`--standby` で起動するようにユニットを変えます。

2. 昇格させるレプリカを選びます。各レプリカの `REPLICATION STATUS` で `replication_applied_sequence` が最も大きいものです。他のレプリカを昇格させると失う書き込みが増え、昇格したレプリカより先まで適用していたレプリカは、フォローするときに `diverged` で拒否されます。

3. 昇格させます。

   ```bash
   nvecd-cli -h 10.0.0.12 REPLICATION PROMOTE
   ```

   ```text
   OK REPLICATION_PROMOTED replication_history_id=4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e first_sequence=48212
   ```

   レプリカはリンクを止め、WAL を永続化して、最後に適用したレコードの次から新しい履歴を始めます。そのレコードより後に元のプライマリが応答した書き込みは、新しいプライマリにはありません。

4. 他のレプリカを `REPLICATION FOLLOW 10.0.0.12 11019` で新しいプライマリに向けます。新しいプライマリの `first_sequence` の 1 つ前より先まで適用していたレプリカは `ERROR CONFLICT follow refused: diverged` で拒否されます。`FOLLOW ... DISCARD` はそれらのレコードを捨てて全体同期を受けます。

レプリカが全体同期を受け取っている間や取り込んでいる間、また同期を終えられなかった後は、完全なデータセットを持っていないので、`PROMOTE` は `ERROR CONFLICT cannot promote: loading` で拒否されます。プライマリでは `ERROR CONFLICT already primary`、`FOLLOW` の項で挙げた理由では `ERROR CONFLICT cannot change role: <reason>`、WAL の同期か状態ファイルの書き込みに失敗したときは `ERROR CONFLICT cannot promote: <reason>` で拒否されます。例外は、一度も同期しておらず履歴も持たないレプリカです。この場合 `PROMOTE` は空のデータセットで `first_sequence=1` のプライマリにします。設定を変えずに新しいノードをプライマリとして始める方法がこれです。

**プライマリが 2 台になることは防げません。** 元のプライマリがまだ動いていてクライアントから届く状態でレプリカを昇格させると、両方が書き込みを受け、統合できない 2 つの履歴ができます。昇格させる前に、元のプライマリが止まっているか、クライアントから切り離されていることを確かめます。元のプライマリがまだ生きているなら、ハンドオーバーを使います。

元のプライマリをレプリカとして戻すには、書き込みを受けないように `--standby` で起動し、新しいプライマリに向けます。

```bash
nvecd --standby /etc/nvecd/config.yaml
nvecd-cli -h 10.0.0.11 REPLICATION FOLLOW 10.0.0.12 11019
```

新しいプライマリが昇格したレコードより後に、元のプライマリが書き込みを受けていなければ、`DISCARD` なしで受け入れられます。新しいプライマリが次のレコードをまだ持っていれば継続し、持っていなければ全体同期（`sync=fullsync`）を受けます。受けていれば、その書き込みは元のプライマリにしか無いので、`ERROR CONFLICT follow refused: diverged` で拒否されます。`DISCARD` を付けてやり直すと、それらを捨てて全体同期を受けます。

```bash
nvecd-cli -h 10.0.0.11 REPLICATION FOLLOW 10.0.0.12 11019 DISCARD
```

## 役割の切り替え中のクライアント

受けられないノードに届いた書き込みは、何も適用される前に拒否されます。拒否された書き込みは、そのまま再送できます。

| 拒否 | 条件 | HTTP |
|---|---|---|
| `READONLY Replica; writes go to the primary` | ノードがレプリカである | 503、`Retry-After: 1` |
| `READONLY Role change in progress` | このノードで `FOLLOW`、`PROMOTE`、`HANDOVER` のいずれかが実行中 | 503、`Retry-After: 1` |
| `DUMP LOAD is not allowed on a replica` | レプリカでの `DUMP LOAD` | 409 |

TCP では、拒否は `ERROR <TOKEN> <text>` で返ります。拒否されたコマンドや状態は `CONFLICT`（別の役割の変更と衝突した場合は `ERROR CONFLICT cannot change role: <reason>`）、役割の変更中に始まったシャットダウンは `SHUTDOWN`、`Invalid host`・`Invalid port`・`Invalid timeout_ms` と `cannot follow self` は `ARG`、`cannot connect`・`handover timed out`・`handover unresolved` は `INTERNAL` です。レプリカでも、読み取り、`DUMP SAVE`、`REPLICATION STATUS` は処理されます。

`READONLY Replica` で拒否した後、レプリカは接続を閉じます。TCP でも HTTP の keep-alive でも同じです。そのため、仮想 IP やプライマリに追従するプロキシの後ろにいるクライアントは、次の接続で新しいプライマリに届きます。Unix ソケットを使うクライアントは同じノードに接続し直し、そのノードはレプリカのままなので、運用者が向け先を変えるまで拒否され続けます。

C++ と C のクライアントが再試行するのは `READONLY` クラスの拒否だけです。レプリカ、役割の変更、lock モードのスナップショットがこれに当たります。クライアント設定の `readonly_retry_ms` が 0 より大きいときに再試行します（既定は 0 で、拒否をすぐ返します）。クライアントは切断し、50 ms から始めて 500 ms まで倍にしていく間隔で待ち、接続し直し、直前の `AUTH` と `DEBUG ON` を繰り返してから、コマンドを再送します。`LOADING`、`PERSISTENCE` とそのほかの拒否はすぐ返します。期限を過ぎると呼び出しは `ErrorCode::kReadOnly`（C API では `NVECDCLIENT_ERR_READ_ONLY`）で失敗し、メッセージはサーバの文面に ` (retried for <n> ms)` を続けたものになります。`<n>` は経過時間をミリ秒の整数で表した値です。[クライアントライブラリ](./client-library.md)を参照してください。

## 監視

`REPLICATION STATUS`（TCP）と `GET /replication/status`（HTTP）は、ノードのレプリケーションの状態を報告します。`INFO` の `# Replication` セクションにも同じキーが載ります。

```text
OK REPLICATION_STATUS

# Replication
role: replica
replication_history_id: 4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e
wal_sequence: 48230
wal_durable_sequence: 48230
replication_source: 10.0.0.11:11019
replication_link_state: streaming
replication_applied_sequence: 48230
replication_lag_records: 0
replication_lag_ms: 0
replication_replicas: 0
replication_config_mismatch: 0
replication_records_skipped: 0
replication_full_syncs: 1
replication_connections_refused_limit: 0
replication_connections_refused_acl: 0
replication_handshakes_refused: 0
replication_handover_state: none
replication_last_handover_result: 
END
```

| キー | 意味 |
|---|---|
| `role` | `primary` か `replica` |
| `replication_history_id` | 現在の履歴。16 進 32 文字。WAL だけのプライマリが状態をメモリ上に持っている間は空 |
| `replication_source` | レプリカがフォローしているプライマリ。`host:port` |
| `replication_link_state` | レプリカのリンク。[リンクが失敗したとき](#リンクが失敗したとき)を参照。プライマリでは `none` |
| `replication_applied_sequence` | レプリカが最後に適用したレコード |
| `replication_lag_records` | プライマリが永続化したが、このレプリカがまだ適用していないレコードの数 |
| `replication_lag_ms` | プライマリが報告した永続化済みのレコードをこのレプリカが最後にすべて持っていた時点からのミリ秒。追いついて流れている間は 0 |
| `replication_replicas` | このプライマリに接続しているレプリカの数 |
| `replication_config_mismatch` | 接続中の相手とイベント設定が異なる間は 1 |
| `replication_records_skipped` | 起動時の再生がレコードを飛ばすのと同じ理由で飛ばした、複製されたレコードの数 |
| `replication_full_syncs` | プロセスの起動以降に受けた（レプリカ）か、送った（プライマリ）全体同期の数。ハンドオーバーでは増えない |
| `replication_connections_refused_limit` | 16 の接続枠が埋まっていたため、レプリケーションのリスナーが受け付けの時点でコード `capacity` で拒否した接続の数 |
| `replication_connections_refused_acl` | `network.allow_cidrs` が接続元を許可しないため、レプリケーションのリスナーが受け付けの時点でコード `acl` で拒否した接続の数 |
| `replication_handshakes_refused` | 相手の hello を読んだあと、レプリケーションのリスナーが `refuse` フレームで断ったハンドシェイクの数。`acl` と `capacity` 以外のすべての拒否のコードが対象（下の拒否のコードを参照）。受け付けの時点で拒否した接続はここに数えない |
| `replication_handover_state` | `none`、`in_progress`、`unresolved` のいずれか |
| `replication_last_handover_result` | このノードでの最後の `HANDOVER`。一度も実行していなければ空 |

プライマリは、接続中のレプリカごとに 1 行を足します。

```text
replica0: addr=10.0.0.12:11019,state=streaming,acked_sequence=48230,lag_records=0,lag_ms=0
```

`addr` はレプリカのアドレスと、そのレプリカ自身のレプリケーション用リスナーのポートです。リスナーが無ければポートは `0` です。`state` は、全体同期を送っている間は `syncing`、レコードが流れ始めると `streaming` です。プライマリが新しいスナップショットを取るのを待っているレプリカは、まだ一覧に載らず、`replication_replicas` にも数えられません。

遅延は各ノード自身の単調時計で測り、ノード間で時計を比べることはありません。レプリカの `replication_lag_ms` はリンクが切れている間も増え続けるので、どれだけ遅れているかだけでなく、どれだけの間遅れているかも示します。プライマリでは、各レプリカの `lag_ms` は、そのレプリカが永続化済みのレコードをすべて確認応答した最後の時点から数えます。

`/metrics` エンドポイントは、同じ状態を `nvecd_replication_role`（1 = プライマリ）、`nvecd_replication_link_up`（streaming の間は 1）、`nvecd_replication_lag_records`、`nvecd_replication_lag_seconds`、`nvecd_replication_applied_sequence`、`nvecd_replication_replicas`、`nvecd_replication_config_mismatch`、`nvecd_replication_handover_unresolved`、`nvecd_replication_records_skipped_total`、`nvecd_replication_full_syncs_total`、`nvecd_replication_connections_refused_limit_total`、`nvecd_replication_connections_refused_acl_total`、`nvecd_replication_handshakes_refused_total` として出し、あわせて `nvecd_wal_sequence` と `nvecd_wal_durable_sequence` も出します。[HTTP API](./http-api.md) を参照してください。

振り分けには 2 つのヘルスエンドポイントを使います。

- `GET /health/primary` は、書き込みを受けているノードでは 200 を返し、それ以外では `reason` に `replica`、`role_change_in_progress`、`durability_failed` のいずれかを入れて 503 を返します。書き込み用の仮想 IP やロードバランサーはこれに向けます。
- `GET /health/ready` は、ノードが `loading` の間は 503 を返します。全体同期を取り込んでいるレプリカも含みます。データを持つレプリカは、全体同期の転送中は 200 を返し、取り込みが始まるまで以前のデータを返します。

### イベント設定は一致させる

複製されたイベントのレコードは、レプリカ自身の `events` 設定で適用されます。ノード間でこの設定が異なると、同じレコードから異なる共起スコアができます。ノードは、レコードの適用結果を変える設定の指紋を比べます。対象は `context_buffer_size`、`max_contexts`、`retract_on_evict`、`max_neighbors_per_item`、`min_support`、`temporal_cooccurrence`、`temporal_half_life_sec`、`negative_signals`、`negative_weight` です。違っていてもレプリケーションは止まりません。両方のノードが `replication_config_mismatch` をログに出し、`replication_config_mismatch: 1` と報告します。プライマリでは、そのレプリカが切断すると消えます。レプリカでは、再接続で設定が一致したとき、またはフォローをやめたときに消えます。

指紋は、ビルドがイベントに適用する規則も含みます。状態とコンテキストが場所を空ける順序、スコア 0 のイベントが場所を空けさせないこと、状態より古い `SET` や `DEL` が何も変えないことです。違う規則を適用する 2 つのビルドは不一致を報告します。指紋が違う間に適用したレコードによって、コンテキストの中身が両側で食い違うことがあります。そのようなレプリカは次の手順で同期し直します。

1. レプリカを止めます。
2. `replication.state` を含む `wal.dir` と、`snapshot.dir` を空にします。
3. `--standby` を付けて起動します。状態ファイルがないと役割は再び `initial_role` で決まるので、`--standby` で空のノードが書き込みを受けないようにします。
4. そのノードで `REPLICATION FOLLOW <host> <port>` を実行します。データも履歴も持たないノードは全体同期を受け、応答に `sync=fullsync` が出ます。

## リンクが失敗したとき

レプリカの `replication_link_state` は次のいずれかです。

| 状態 | 意味 | レプリカが次にすること |
|---|---|---|
| `connecting` | 接続先へ接続している | ハンドシェイク |
| `syncing` | 全体同期を受け取り、取り込んでいる | 取り込んだら流し始める |
| `streaming` | レコードを適用している | — |
| `disconnected` | 接続が切れたか、開けなかった | 1 秒後に接続し直す。間隔は 30 秒まで延びる |
| `refused_<code>` | プライマリがハンドシェイクを拒否した。または受け付け時に接続を拒否した（`acl`、`capacity`） | 同じ間隔で接続し直し、原因が直るまで拒否され続ける |
| `failed_snapshot_verify` | 受け取った全体同期のスナップショットが整合性検査に通らなかった | 捨てて、30 秒後に新しい全体同期を求める |
| `failed_snapshot_load` | 検証済みのスナップショットを取り込めなかった | データを持たず `loading` のまま、30 秒後に新しい全体同期を求める |
| `failed_durability` | 自分の WAL か状態ファイルに書けなかったか、レコードを適用できなかった | リンクを止め、再起動まで書き込みを拒否する。[永続化](./persistence.md)を参照 |
| `none` | 接続先が無い。プライマリか、`--standby` で起動したレプリカ | — |

拒否のコードは、`auth`（`replication.password` が違う）、`not_primary`（接続先自身がレプリカ）、`busy`（接続先が役割を変えている途中）、`version`（2 つのビルドに共通する WAL・スナップショット・プロトコルのバージョンが無い）、`dimension`、`unknown_history`、`diverged`、`self`（アドレスがレプリカ自身のリスナー。`FOLLOW` では `ERROR ARG cannot follow self` として報告する）、`malformed`（プライマリがレプリカのハンドシェイクを解読できなかった）、`acl`（レプリカのアドレスがプライマリの `network.allow_cidrs` の外）、`capacity`（プライマリの接続の枠を使い切った）です。プライマリのレプリケーションリスナーは、`acl` と `capacity` を接続の受け付け時に、待たずに 1 度だけ送ってから接続を閉じます。レプリカは失敗を報告する前にそのフレームを読むため、状態は `refused_acl` または `refused_capacity` になります。フレームを読む前にプライマリが接続を閉じた場合は、拒否ではなく接続の失敗（`disconnected`）として表れます。`dimension`、`unknown_history`、`diverged` は[履歴と DISCARD](#履歴と-discard) で説明しています。

最後の全体同期を終えられなかったレプリカは、再起動後に `loading` で始まり、途中のデータを捨てて、最初から同期し直します。

## セキュリティ

`replication.password` はノードごとに 1 つの値です。プライマリとしては、空でない限り、接続してくるレプリカにこの値を求めます。レプリカとしては、フォローするプライマリにこの値を送ります。組になるすべてのノードに同じ値を設定します。環境変数 `NVECD_REPLICATION_PASSWORD` はファイルの値を上書きするため、パスワードを設定ファイルに書かずに済みます。変数が未設定または空のときはファイルの値のままで、ログに出力されるのは変数の名前だけで、値は出力されません。

パスワードとすべてのレコードは平文で流れます。レプリケーション用ポートに TLS はありません。プライベートネットワークの中か、トンネルの中に置きます。

レプリケーションのリスナーは、クライアント用ポートと同じ `network.allow_cidrs` で接続元を許可し、一覧が空なら何も許可しません。`network.monitoring_allow_cidrs` は適用されません。一覧に無い接続元には、コード `acl` の `refuse` フレームを待たずに 1 度だけ送ってから閉じ、`connection_rejected_acl` としてログに出します（拒否をどの頻度でログに出すかは [性能](./performance.md#info) を参照してください）。接続の枠を超えた接続元には、同じ方法で `capacity` を送ります。リスナーは、クライアントの接続数の上限とは別に最大 16 接続（`capacity` が報告する枠）を受け付け、`replication.timeout_ms` の間にハンドシェイクを送らない接続元を切断します。受け付けの時点での 2 種類の拒否は `replication_connections_refused_acl` と `replication_connections_refused_limit` に、相手の hello を読んだあとに断ったハンドシェイクは `replication_handshakes_refused` に数えます。

`REPLICATION FOLLOW`、`PROMOTE`、`HANDOVER` は管理コマンドです。`security.requirepass` を設定していると、TCP では `AUTH`、HTTP では認証情報が要ります。`REPLICATION STATUS` は読み取りコマンドです。

## HTTP

| ルート | ボディ | 応答 |
|---|---|---|
| `GET /replication/status` | — | 状態のキーを JSON で返し、`{addr, state, acked_sequence, lag_records, lag_ms}` の配列 `replicas` を含む |
| `POST /replication/follow` | `{"host": "...", "port": 11019, "discard": false}` | `{"source":{"host":"10.0.0.11","port":11019},"status":"ok","sync":"continue"}` |
| `POST /replication/promote` | `{"force": false}` か空 | `{"first_sequence":48212,"replication_history_id":"4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e","status":"ok"}` |
| `POST /replication/handover` | `{"host": "...", "port": 11019, "timeout_ms": 5000}` | `{"final_sequence":48230,"follow_blocked":false,"primary":{"host":"10.0.0.12","port":11019},"status":"ok"}` |

`sync` は `continue` か `fullsync` です。`follow_blocked` はハンドオーバーの応答に必ず含まれ、このノードが新しいプライマリのバージョンをフォローできないときに `true` になります。

`GET /replication/status` は `"status":"ok"` と、`GET /info` の `replication` と同じキーを返し、レプリケーションの無いノードでも `200` を返します。

```json
{"replicas":[{"acked_sequence":48230,"addr":"10.0.0.12:11019","lag_ms":0,"lag_records":0,"state":"streaming"}],"replication_applied_sequence":0,"replication_config_mismatch":false,"replication_connections_refused_acl":0,"replication_connections_refused_limit":0,"replication_full_syncs":0,"replication_handover_state":"none","replication_handshakes_refused":0,"replication_history_id":"4f1c9a0e7b2d4c6f8a1e3b5d7c9f0a2e","replication_lag_ms":0,"replication_lag_records":0,"replication_last_handover_result":"","replication_link_state":"none","replication_records_skipped":0,"replication_replicas":1,"replication_source":"","role":"primary","status":"ok","wal_durable_sequence":48230,"wal_sequence":48230}
```

エラーは TCP と同じ文言で `{"code":"<TOKEN>","error":"<text>"}` を返します。拒否と不正な状態（follow、promote、handover での `replication is not enabled` を含む）は 409 の `CONFLICT`、`cannot connect` は 502 の `INTERNAL`、`cannot follow self` と不正な引数は 400 の `ARG`、`handover timed out` と `handover unresolved` は 504 の `INTERNAL` です。不正な引数のエラーには JSON のメンバーが書かれたとおりの値が入り、文字列のポート `"80"` は `Invalid port: "80" (must be 1 to 65535)` になります。[HTTP API](./http-api.md) を参照してください。

## 制約と対象外のこと

- **プライマリは 1 台。** すべての書き込みはプライマリへ送ります。マルチプライマリのモードも、競合の解決もありません。
- **非同期のみ。** 同期モードはありません。
- **自動フェイルオーバーは無い。** nvecd はプライマリを選出せず、障害も検知しません。昇格は運用者のコマンドで行います。[計画外のフェイルオーバー](#計画外のフェイルオーバー)を参照してください。
- **多段のレプリケーションは無い。** レプリカがフォローするのはプライマリで、別のレプリカではありません。
- **ハンドオーバーの移行先は IPv4。** `HANDOVER` は移行先を IPv4 アドレスで照合します。
- **暗号化は無い。** [セキュリティ](#セキュリティ)を参照してください。
- **メモリの上限はノードごと。** `memory.limit_mb` は、設定したノードでデータを増やす書き込みを拒否します。レプリカは自分の上限にかかわらず複製されたレコードを適用するので、レプリカにはプライマリ以上のメモリを用意します。書き込みを拒否しているプライマリは `NOMEMORY Memory limit reached; delete data or raise memory.limit_mb` を返します。[性能](./performance.md#メモリのサイジング)を参照してください。
