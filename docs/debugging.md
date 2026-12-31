---
kind: policy
canonical_for: ["ビルドの差分（Release / Linux）・ベンチ・手動確認・ログ収集・CI・典型トラブル"]
---

# Windows TSF + Inference Host デバッグ

## Build

ビルドとテストの標準手順の正典は [`README.md`](../README.md)（`windows-debug` preset と
`azookey_check` target）。ここでは README との差分だけを扱う。

Release 構成:

```powershell
cmake --preset windows-release -DAZOOKEY_FETCH_GOOGLETEST=ON
cmake --build --preset windows-release
ctest --preset windows-release --no-tests=error
```

Linux/macOS では `tsf-tip/` 配下は自動スキップ。`core/` `ipc/` `learning/`
`inference-host/` `bench/` のみ単体検証可能。

```bash
cmake --preset linux-debug -DAZOOKEY_FETCH_GOOGLETEST=ON
cmake --build --preset linux-debug
ctest --preset linux-debug --no-tests=error
```

### MSVC のヘッダ変更が増分ビルドへ反映されない場合

Ninja は MSVC の `/showIncludes` 出力からヘッダ依存を記録する。
configure で検出した接頭辞と実ビルドの出力言語が異なると、ヘッダを変更しても
呼出側が再コンパイルされず、ABI の不一致でアクセス違反が起こり得る。
ルート `CMakeLists.txt` は `project()` の前と compiler launcher の両方で
`VSLANG=1033` を指定し、検出とビルドの言語を揃える。

疑わしい場合は、対象 build ディレクトリの `CMakeFiles/rules.ninja` にある
`msvc_deps_prefix` が `Note: including file:` であることを確認する。
`ninja -C build/windows-debug -t deps` で、ヘッダを使うオブジェクトの
`#deps` が 0 なら依存追跡を確認する。ビルドログに英語の include 行が大量に
残る場合も、Ninja が接頭辞を認識していない可能性がある。

接頭辞は CMake のコンパイラ検出結果に保存されるため、通常の再configureだけでは
古い値が残る。異なる言語で生成した build ディレクトリから移行するときは、
README の configure 手順に `-B <新しいbuildディレクトリ>` を加えて検出し直し、
build と CTest にもそのディレクトリを指定する。ヘッダ変更後に呼出側と実装側が
再コンパイルされることを確認する。sccache の全削除だけでは接頭辞の不一致は直らない。

接頭辞が一致しても依存が 0 のままなら、キャッシュされたコンパイラ出力の影響を
切り分けるため、一度だけ `SCCACHE_RECACHE=1` を設定し、対象を clean してから
再ビルドする。環境変数の設定だけでは Ninja が再コンパイルしない場合がある。
検証後は設定を戻し、`-t deps` とヘッダ変更後の再コンパイルを再確認する。
`sccache --zero-stats` は統計のリセットであり、キャッシュの更新にはならない。

依存の件数は正しくても、依存が別の checkout のヘッダーを指すことがある。
sccache は MSVC のキャッシュキーに checkout のパスを含めないため、同じ内容の翻訳単位は
worktree をまたいでヒットする。ヒット時には保存時の `/showIncludes` 出力をそのまま返し、
Ninja はそこに書かれた別 checkout のパスを依存として記録する。
そのヘッダーが消えていれば Ninja は毎回再コンパイルを要求し、残っていればこの checkout の
ヘッダー変更が再コンパイルを起こさない。ヘッダー変更で再コンパイルされた翻訳単位とされなかった
翻訳単位が同じ実行ファイルに混ざると、構造体レイアウトの不一致でアクセス違反が起こり得る。

ルート `CMakeLists.txt` は、launcher が sccache のとき、MSVC の compiler launcher に
`SCCACHE_C_CUSTOM_CACHE_BUSTER=<CMAKE_SOURCE_DIR の SHA1>` を加える。キャッシュキーが
checkout ごとに分かれ、ヒットは同じ checkout 内に限られる。同じ checkout の別 build
ディレクトリ間では、記録されるヘッダーのパスが一致するのでヒットを共有する。
`SCCACHE_DIR` を共有したままでもよい。

この設定より前に生成した build ディレクトリでは、`.ninja_deps` に別 checkout のパスが残っている
ことがある。launcher の変更で compile コマンドが変わるので、再configure 後の最初のビルドで
全翻訳単位が再コンパイルされ、依存も記録し直される。`ninja -C <build> -t deps` に、この checkout
の外にある repository のヘッダーが並ぶかで確認する。`make-vm-verify-package.ps1` はこれを検出して
拒否する。それでも残る場合は、上と同じく `SCCACHE_RECACHE=1` を設定して `--clean-first` で
再ビルドし、設定を戻す。`SCCACHE_BASEDIRS` はキャッシュキーだけを正規化し、返す出力は
書き換えない。checkout 間のヒットが増えるので、この症状には使わない。

## Bench

```powershell
./build/windows-debug/bench/azookey_bench.exe
```

出力例: `p50_ms=... p95_ms=... p99_ms=...`。`azookey_bench_smoke` は
CTest に登録され、p95 が 50ms 以上なら失敗する。

## 手動確認（Windows）

1. `build/windows-debug/inference-host/azookey_inference_host.exe --pipe` で Host を起動。
   pipe mode では `AZOOKEY_IPC_HANDSHAKE_TOKEN` / `--handshake-token` が
   設定されている場合だけ Handshake token を検証する。手動で token を使う場合は
   `AZOOKEY_IPC_HANDSHAKE_TOKEN=<token>` を Host / TIP の両プロセスに設定する。
   Host 側だけ `--handshake-token <token>` で指定してもよいが、TIP 側には同じ
   環境変数を渡す。
   - `--cpu` / `--backend cpu` を明示すれば CPU バックエンド（既定）。
   - `--mock-dict <path.tsv>` で固定辞書を追加可能。
   - `--learning <path.tsv>` / `--user-dict <path.json>` を指定すると明示パスを
     優先する。未指定時は `%LOCALAPPDATA%\azooKey\data\` 配下を使う。
2. **登録方法は 2 通り**:
   - `regsvr32 build/windows-debug/tsf-tip/azookey_tsf_tip.dll`（**管理者権限が必要**）で
     `DllRegisterServer` が machine-wide COM 登録（HKLM）+ TSF プロファイル登録
     （`RegisterProfile`）+ キーボード / DisplayAttribute / UIElement / Windows アプリ互換
     カテゴリ登録を行う。
   - `scripts/register-dev.ps1` は上記 `regsvr32` 呼び出しに加えて Host EXE の
     Run キー登録（自動起動・HKCU）まで行う。非管理者で起動すると自動で UAC 昇格する。
     開発時の登録は PS1 経由を推奨（MSI の `DllRegisterServer` カスタムアクション、
     MSIX Option A（`pkg/msix/README.md`）のいずれも同じ `regsvr32` 経路を使う）。
3. Notepad でローマ字入力しプレエディット表示を確認（アンダーライン付き）。
4. Space で候補、↑↓ で選択、Enter or 1〜9 で確定、Esc でキャンセル。
5. 候補確定後、同じ reading を再変換し、確定済み候補が上位に来る（学習効果）。
6. Chrome / VSCode / Office でも基本操作確認。

### 開発用登録で読み込むモデル

README の「TIP の登録 / 解除」で `register-dev.ps1` を使う場合、読み込むモデルは `settings.json` の
`model.selectedPath`（[`model-management-spec.md`](model-management-spec.md) §7）または
`register-dev.ps1 -ModelPath` に渡した絶対パスで決まり、`models\zenzai\` 配下の走査に
よる自動選択は行わない。`register-dev.ps1` は登録前に `llama_cpp=1` を確認し、
mock ホストの誤登録を拒否する。`-AllowMockHost` は fallback-only の TIP テスト専用で
`-ModelPath` とは併用できない。実モデルの計測ゲートとバックエンド経路の決定は
[`zenzai-gpu-route.md`](zenzai-gpu-route.md) を参照する。

### ユーザー辞書 CLI ラウンドトリップ

`inference-host` の `userdict` サブコマンドで、ユーザー辞書の追加・一覧・
インポート・エクスポート・削除を Host / TIP なしで確認できる（M9 の検証手順。
CLI の契約と import の重複解決は
[`learning-data-management-spec.md`](learning-data-management-spec.md) §13）。

```powershell
$exe = 'build\windows-debug\inference-host\azookey_inference_host.exe'
$dict = "$env:TEMP\user_dict.json"

# 追加 → 一覧
& $exe --user-dict $dict userdict add --reading azookey --surface azooKey --offline
& $exe --user-dict $dict userdict list --format tsv

# TSV インポート（`reading<TAB>surface<TAB>cid<TAB>mid<TAB>weight`）
& $exe --user-dict $dict userdict import "$env:TEMP\import.tsv"

# エクスポート（`{ "version": 1, "entries": [...] }` 形式の JSON）
& $exe --user-dict $dict userdict export "$env:TEMP\export\user_dict.json"

# 削除 → 一覧で消えたことを確認
& $exe --user-dict $dict userdict remove --reading azookey --surface azooKey --offline
& $exe --user-dict $dict userdict list --format tsv
```

`import` は `imported` / `skipped` の件数を報告し、重複する読み・表層は後勝ちで
置換する。同じ `--user-dict` で Host を起動して `QueryCandidates` を投げると、
ユーザー辞書の語が最優先で返る。

## ログ収集

Release / Debug のどちらも、環境変数で明示的に有効化した場合だけ TIP / Host の
構造化ログを出力する。既定ではファイルを作成しない。

```powershell
# 現在の PowerShell から起動する Host 用
$env:AZOOKEY_LOG = '1'
$env:AZOOKEY_LOG_LEVEL = 'info' # info / warn / error

# TIP を読み込むアプリを含む、新しく起動するプロセス用
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG', '1', 'User')
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG_LEVEL', 'info', 'User')
```

ユーザー環境変数を変更した後は、Host と検証対象アプリを終了して起動し直す。
反映が不明な場合はサインアウトしてからサインインする。出力先は次の 2 ファイルで、
各行は JSON オブジェクト 1 件からなる。

- `%LOCALAPPDATA%\azooKey\logs\tip-YYYYMMDD.jsonl`
- `%LOCALAPPDATA%\azooKey\logs\host-YYYYMMDD.jsonl`

ローテーションと保持の規則、必須フィールド、Release ビルドで出力しない値は
`observability-spec.md` §7.1.1 が正典である。ファイル名の日付は UTC である。
要求を追うときは `trace_id`、`request_id`、記録時刻を使い、MessageType が
記録された行ではその値も照合する。現行の `trace_phase` と `query_latency` には
MessageType がないため、同じ ID の組が複数系統に現れた場合、その行を一意の要求へ
結び付けない。Host の `query_latency` と `latency_ms` を確認する。失敗行の `error_code` は
`observability-spec.md` §7.4 の分類に従う。
取得後は環境変数を削除して、Host と検証対象アプリを再起動する。

```powershell
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG', $null, 'User')
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG_LEVEL', $null, 'User')
```

`ctest` は起動元の `AZOOKEY_LOG*` を試験へ引き継がない（試験が実ユーザーのログへ書かない
ため。`cmake/test-log-environment/`）。試験の構造化ログを見るときは、試験の実行ファイルを
直接起動する。この場合の出力先は上の 2 ファイルと同じである。

Debug ビルドでは、TIP の構造化 JSON レコードを `OutputDebugStringA` でも出力するため、
DebugView または WinDbg で同じフィールドと redaction ポリシー適用後の値を観測できる。
Host の stderr も従来どおり残る。

トレンド語の取得失敗は Host ログの `event=trending_word_fetch` と固定の `reason` で
確認する。取得先未設定は `source_unavailable`、通信・検証・保存失敗は `failed` となる。
各値の契約は `auto-word-registration-spec.md` §5-1 を参照する。
更新の確認は `event=update_check` の `reason` と、`settings.json` と同じディレクトリの
`update-status.json` で確認する。各値の契約は `sideload-packaging-spec.md` §6.1 を参照する。
更新のトーストが出ないときは `event=update_notification` の `reason` と、同じディレクトリの
`update-notification.json`（通知済みの版）を見る。`disabled_by_system` が続くときは、Windows の
通知設定と、スタートメニューのショートカットの AppID（`Get-StartApps`）を確かめる。各値の契約は同 §6.3 を参照する。
更新のダウンロードが進まないときは `event=update_fetch` の `reason` と、`settings.json` と同じ
ディレクトリの `updates\` を見る。契約は同 §6.3「ダウンロード」を参照する。

本文を確認する場合は Debug ビルドに加え、`AZOOKEY_LOG_BODY=1`、非 secure の入力、
`privacy.redactLogs=false`、詳細ログを許可するモードがすべて必要となる。
許可するモードは `normal` / `offline`、または `custom.detailedLogging=true` の
`custom` である。`private` / `secure`、欠落・不正な設定、イベントの policy 省略時は
本文を出力しない。TIP の `conversion_selected` の `reading` / `surface` は候補確定を
要求する直前の policy で判定し、入力 scope が不明、または profile が `private` の場合も
本文を出力しない。確認後は本文ログの opt-in を解除する。
資格情報・パス・ウィンドウタイトルと診断 ZIP は、この opt-in でも redact する。
正典は `observability-spec.md` §7.6。

TIP の COM 境界（`DllGetClassObject`、`DllRegisterServer`、`DllUnregisterServer`、TSF から
呼ばれる `TextService` などのメソッド）と、`HRESULT` を返す内部処理が例外を `HRESULT` に
変換した場合は、
`tip-YYYYMMDD.jsonl` に `event=com_boundary_exception` のレコードが error レベルで 1 行出力される。
`operation` は例外を捕捉した処理名、`exception_kind` は `bad_alloc` / `std_exception` /
`unknown`、`hresult` は呼び出し元へ返した値、`error_code` は `business` である。
同じ `hresult` は ETW の Error イベントにも出力される。例外メッセージは入力本文やパスを
含みうるため記録しない。TIP 登録の失敗を調べる場合は、`regsvr32` を実行する管理者
プロセスにも `AZOOKEY_LOG=1` を設定する。

### キー単位の経路を収集する

最初の打鍵が composition に入らない、といった症状を切り分けるときは、`AZOOKEY_LOG=1` に
加えて `AZOOKEY_LOG_KEYS=1` を設定し、検証対象アプリを起動し直す。TIP は値が厳密に `1` の
ときだけ、`tip-YYYYMMDD.jsonl` に次のレコードを info レベルで書く。
有効化の条件と記録しない値の契約は `observability-spec.md` §7.1.1 が持ち、`key_path` 系の
項目は本節が正典として持つ（同節から参照される）。

```powershell
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG', '1', 'User')
[Environment]::SetEnvironmentVariable('AZOOKEY_LOG_KEYS', '1', 'User')
```

TIP は環境変数を TIP の生成時に読むので、設定より前から動いているプロセスでは記録が出ない。Excel のように、
起動し直しても既存のプロセスへ処理を引き渡すアプリでは、そのアプリのプロセスが 1 つも残っていないことを
`tasklist` で確かめてから、設定の後に開いたシェルかエクスプローラーから起動する。最初の打鍵で
`event=key_path` が出なければ、その打鍵を処理したプロセスは `AZOOKEY_LOG_KEYS` を見ていない。
`AZOOKEY_LOG=1` だけで、TIP は生成時に `event=tip_created` を書く。`process_id`、`thread_id`、
`key_path_logging`（`key_path` 系を書くか）、`state_logging`（`tip_state` を書くか）を持つので、どのプロセスが記録を出さないかをここで確かめる。

- `event=key_path`: `OnTestKeyDown`（`sink=test`）と `OnKeyDown`（`sink=key`）が返した答え。
  `key_class`（`char` / `control`）、`eaten`、`reason`（`input` / `keyboard_disabled` /
  `closed` / `alnum` / `not_handled`）、キーの context が直前に入力した context と同じか
  （`active_context`）、composition の有無、保留中の入力の長さ（`pending_length`）。
- `event=key_path_preedit`: preedit の edit session が同期で走ったか、非同期で待たされたか
  （`mode` = `sync` / `async` / `failed` / `request_failed`）。
- `event=key_path_focus`: document manager の切り替え時、後始末の前後の composition の
  有無と保留中の入力の長さ、入力を切替先へ持ち越したか（`carried`）。持ち越しの規則は
  `docs/tsf-deep-integration-spec.md` §4.3 が持つ。次の項目で、持ち越した理由と持ち越さなかった理由を追う。
  - `focus`: 切替先の document manager が無い（`none`、アプリの外か document の無い窓）、context がまだ無い
    （`no_context`）、context がある（`context`）。
  - `carry`: 持ち越したときは、その種類（`unshown` = どの document にも出ていない入力、
    `shown_first_key` = 表示済みの最初の 1 打を旧 document から取り消した、`carried_on` = 持ち越し中の入力を
    新しい切替先へ持ち越し直した）。`held` は、切替先の document manager が無いので、表示済みの最初の 1 打を
    旧 document に残して次の切替を待ち始めたことを表す（`carried=false`、`composition_after=true`）。
    待ちが次の切替で終わるときは、その切替の `carry` が結果を持つ。その前に上限や打鍵などで確定したときは、
    `key_path_focus` に結果は出ない。それ以外で持ち越さなかったときは、最初に外れた条件（`no_focus` = 切替先の
    document manager が無い、`not_shown` = 表示中の composition が無い（入力が無いときを含む）、
    `busy` = 確定待ちかカッコのペア、`window_closed` = 最初の 1 打から上限を過ぎた（表示済みの入力では、
    2 打目の後と、一度持ち越して表示された後も含む）、`same_document`、
    `shown_other` = 候補窓・予測窓・読みと違うライブ変換などを表示中、`origin_secure` = 旧入力欄自体が secure、
    `focused_drops` = 切替先が持ち越した入力を捨てる、`discard_refused` = 旧 document が同期の取り消しを
    受け付けなかった、`no_origin` = 持ち越し中の入力に戻り先が無い）。secure 中は出さない。
  - `returned`: この切替で、持ち越し中の入力を元の document へ確定したか。secure 中は出さない。
  - `process_id`、`thread_id`: 切り替えを受けたプロセスとスレッド。tip ログは全プロセスが共有するので、
    `tip_created` の同じ値と突き合わせて、どのアプリの切替かを見分ける。
- `event=key_path_context`: context の push / pop。
- `event=key_path_hold`: 動的句読点の Enter の保留（`dynamic-punctuation-spec.md` §7.3）。
  `operation`（`begin` / `kept` / `resolve` / `abort`）と `route`（`enter` / `response` /
  `timer` / `test_key` / `key_down` / `preserved_key` / `lifecycle`）。`kept` は修飾キーの単独押下が
  保留を残したこと、`resolve` の `commit` はその確定が済んだか（`completed`）、アプリが edit session を
  走らせず後の session に残ったか（`pending`）、失敗したか（`failed`）。
- `event=key_path_commit`: 確定の edit session の結果（`mode` = `ran` / `refused` / `queued` /
  `not_run` / `request_failed`、`hr`、`completed`）。`TF_E_SYNCHRONOUS` の `refused` に続く `queued` は、
  代わりに要求した非同期の session（`docs/tsf-deep-integration-spec.md` §2.4.1）。
- `event=key_path_terminated_commit`: アプリが終了した composition の range が空のときの確定
  （`range_empty` は常に `true`）。`action` = `restored`（書き戻した）/ `replaced_kept_text`（range の
  直後に残っていた文字列を置き換えた）/ `discarded`（編集のキーをアプリへ渡した直後の終了で、書き戻さなかった）。`match` は TIP が最後に書いた文字列と range の前後の比較で、
  `after`（直後が一致して置き換えた）/ `before_only`（直前だけが一致した。range が文字列の後端に潰れており、
  書き戻したので二重になりうる）/ `none`（どちらも不一致）/ `probe_failed`（直後を読めなかったか、
  文書の末尾で文字数が足りなかった）/ `no_previous`（最後に書いた文字列が無い）。
- `event=key_path_external_edit`: アプリが composition の文字列を変えたときの扱い
  （`docs/tsf-deep-integration-spec.md` §2.4）。`trigger` = `passthrough_termination`（編集のキーをアプリへ
  渡した直後にアプリが composition を終了した）/ `live_text_changed`（composition が続いたまま文字列が
  変わった）、`range_empty`（そのときの range が空か）、`action` = `discarded`（入力を捨てた）/
  `replaced_kept_text` / `replaced`（残っていた文字列を確定の文字列に置き換えた）/ `kept_app_text`
  （アプリが書いた文字列を残した）。
- `event=key_path_commit_undo`: 確定の取り消し（`docs/commit-undo-spec.md`）の対象を記録しなかった
  （`action=not_recorded`）か、捨てた（`action=dropped`）ときの理由名（`reason`）。`not_recorded` は
  `no_context` / `empty` / `committing` / `composition` / `input_left` / `not_text_edit_context` /
  `surface_unusable` / `read_session_not_run`（確かめる読み取りの session が走らなかった）/
  `caret_not_after_commit`（選択が空でないか、その直前が確定した文字列でない）/ `failed`。`dropped` は
  `other_key` / `selection_changed` / `selection_unread`（確定の後の `OnEndEdit` で選択の変化を読めなかった）/
  `focus` / `context_push` / `context_pop` / `deactivate` / `lifecycle` / `next_composition` / `bracket` /
  `partial_commit` / `reconversion`、Ctrl+Backspace の時点で同 §4.2 の条件 2〜4 を満たさなかったときは
  `other_context` / `keyboard_off` / `input_active` / `candidate_window` / `other_mode` /
  `terminated_composition` / `pending_state`。同期の書き込みを拒否された確定（`key_path_commit` の
  `refused`）は、次のキーか非同期の session で確定し直しても対象を記録せず、このログも出さない。
  一括入力や絵文字検索など、取り消しの対象にしない確定も出さない。そのときは `key_path_commit` を見る。

打鍵した文字、読み、表層、キーコードは出力しない。IME が切れている間、
アプリが入力を無効にした context、secure の入力欄（`privacy.secureApps` など）の打鍵は、
キーごとではなく、フォーカスした文書と理由（`closed` / `alnum` / `keyboard_disabled` /
`secure`）の組ごとに 1 件だけ、`once_per_document=true` で記録する。この記録と secure 中の
`key_path_focus` / `key_path_context` は長さを含まず、secure 中は `key_path_preedit`・
`key_path_hold`・`key_path_commit`・`key_path_terminated_commit`・`key_path_external_edit`・
`key_path_commit_undo` も出さない。キーごとの経路を採るときは、対象アプリを secure の設定から外して再現する。
収集後は `AZOOKEY_LOG_KEYS` も削除する。

### 入力の状態を収集する

1. PowerShell で `$env:AZOOKEY_LOG = '1'` と `$env:AZOOKEY_LOG_STATE = '1'` を設定する。
2. 対象アプリを終了し、同じ PowerShell から起動し直す。TIP のログで対象プロセスの
   `tip_created` に `state_logging=true` があることを確認する。
3. 入力や候補の選択を再現し、`event=tip_state` を読む。収集後は両変数を元に戻し、アプリを起動し直す。

`seq` は TIP ごとの連番で、直前と同じ状態では進まない。1 秒に 20 件を超えて捨てた分も番号は進み、
次の非 secure レコードの `dropped` に件数が載る。secure 中はフォーカスした文書ごとに
`secure=true` と `seq` だけを 1 件書く。この 1 件は上限に含めず、その後の変化では番号も進まない。

`autoSecureInput` が有効で、入力 scope の読み取りに失敗した場合（`session_failed` または
`read_failed`）、ほかの条件で secure と判定できた場合を除き、`tip_state` を書かず、`seq` も
`dropped` も進めない。状態が変わらなかったのか、読み取りに失敗したのかを切り分けるには、
同じ時期の `input_gate` があれば `scope_status` と `get_value_hr`（`GetValue` の戻り値。
`docs/privacy-and-secure-input-spec.md` §4.3）を確認する。`tip_state` の判定だけでは
`input_gate` は出ないため、記録がない場合は原因を特定できない。

上限で捨てた状態は次の記録契機まで出力されない。直前に書いた状態と異なる限り、同じ状態を
繰り返し捨てた分も `dropped` に数える。フォーカス先がなくなるとき（`OnSetFocus(nullptr, prev)`、
`OnUninitDocumentMgr`）は、閉じた状態を示すレコードが残るとは限らない。

`observability-spec.md` §7.6 の本文出力条件を満たさないときは、`preedit_text`、`reading`、
`candidate_text_0`〜`candidate_text_8` が `***redacted***` になる。長さはそれぞれ
`preedit_code_points`、`reading_code_points`、同じ番号の `candidate_code_points_*` で確認する。

### 再変換の候補の確定を収集する

`AZOOKEY_LOG=1` のとき、TIP は再変換の各段階を `event=reconversion` として `stage` と `result`、
`hr`、`count` で記録する。候補 UI での確定はトリガごとに `stage=select_key`（Enter・数字キー）/
`select_click`（候補窓のクリック）となり、`count` は選んだ候補の番号（0 始まり）である。
`result` は次のどれかで、置換の session が待たされた場合は `queued` の後に結果がもう 1 件出る。

- `replaced` / `unchanged`: 置換した / 元と同じ候補で文字列を変えなかった。
- `queued`: アプリが同期ロックを拒み（Word のクリックなど）、置換の session が後に回った。
- `busy`: 待たされた確定の実行前に来た次の確定を無視した。
- `stale_generation`: 待たされた session の実行前に、選択・context の変更や Esc で候補 UI が閉じていた。
  文字列は変えない。
- `failed`: 置換できなかった（`hr` が理由。表層が変わっていれば `TF_E_NOCONVERSION`）。
  候補 UI は開いたまま、強調を Enter が確定する候補へ戻す。

校正ビューの `select` で TIP が選択した範囲の置換（`proofread-view-spec.md` §2.6）では、下の
`stage=proofread_mark` の下線が無ければ、その前に `stage=replace_composition` が出る。同じ範囲での無変換の字種の切り替え、括弧による選択の囲みと置き換え、プロンプト窓の適用でも出る。
`started` の後に `ended` が続けば、composition を始めて終えている（置き換えたかどうかは、候補では
`select_key` / `select_click` の `result`、適用では `event=magic_conversion` の `stage` で分かり、無変換には
結果の記録が無い。括弧の囲みと置き換えは、失敗すると `event=bracket_edit_failed` が出る。書けたときと、別のキーやフォーカスの移動で
途中でやめたときは結果の記録が無く、前の下線の終わりを待って何もしなかったときは `started` も出ない。下線の中を囲まずに終えたときも、記録が無いことがある）。`not_started` は composition を
始められなかったこと、`terminated` は 2 つ目の session の前にアプリが composition を終えたこと、`no_range` と
`end_failed` は composition の範囲の取得と終了に失敗したこと、`not_ended` は composition を終える session を
要求できなかったことを表す（`hr` が理由）。`ended` の後の `failed` では、キャレットが動くので候補 UI は閉じる。

Chromium 系の窓で該当箇所に付ける下線（同 §2.5）は、`stage=proofread_mark` に同じ `result` で出る。`started` の後に
`ended`、`terminated`、`no_range` のどれも無ければ、下線が残っている。候補を選んだときと括弧で囲んだときの `ended` は置き換えの session で出て、その
`stage=replace_composition` は出ない。`not_ended` の後は、次のキーかフォーカスの移動でもう一度終える。
`started` も `not_started` も無ければ、候補を出さない範囲か、対象の窓でないか、前の composition の終わりを
待っている。
`stage=proofread` の `result=host_unavailable` は、Host に届かず候補を待つのをやめたことを表す。下線の表示属性を
付けられなかったときは `event=proofread_mark_display_attribute_failed`（warn）が出て、候補はそのまま出す。

本文・読み・候補の文字列は出力しない。

### 英数・かなの 2 回押しでプロンプト窓が開かないとき

`event=magic_conversion` の `stage` を見る（判定の規則は `legacy-parity-spec.md` §4.1）。

- `key_repeat`: 2 回目を押しっぱなしのキーリピートとみなした。間隔が上限以上か下限未満だったときにも出る。
- `filter_keys`: フィルターキー機能がオンなので、bit 30 の立った押下を数えなかった。
- `repeat_delay_unavailable`: OS の待ち時間、リピートの速さ、フィルターキー機能の状態のどれかを読めず、同じく
  数えなかった。
- 記録が無い: 2 回押しの 1 回目と 2 回目がそろわなかった。1 回目がリピートとみなされたときもこうなる。

### 校正の session を調べる

校正ビュー（`proofread-view-spec.md` §2）で、設定アプリが開かない、「該当箇所を選択」に応答しない、アプリの
画面が止まるときは、`AZOOKEY_LOG=1` の `tip-YYYYMMDD.jsonl` で次を順に見る。`key_path` を除く 4 つの記録は
`session`（TIP ごとの番号）と `process_id` を持ち、合わせて 1 回の押下を追う。入力のスレッドが複数あるアプリでは、
TIP もスレッドごとにあるので番号が重なりうる。session の token と本文は出力しない。

- `event=key_path`（`AZOOKEY_LOG_KEYS=1` も要る。「キー単位の経路を収集する」）: Ctrl+Shift+Space を TIP が
  取ったか。取った押下では `sink=key` が `eaten=true` になる。`sink=test` は、メモ帳や Edge のように
  `OnTestKeyDown` を呼ばないアプリでは出ない。どちらも無ければ、アプリがキーを TIP へ渡していない。押し続けた分は
  `eaten=true` だけで、下の記録は出ない。secure な欄、IME Off、英数、キーボードが無効な文脈では、記録は文書と
  `reason` ごとに、すべてのキーと 2 つの `sink` を合わせて 1 回だけで、キーの種類も持たない。先に押した Ctrl や
  Shift で 1 回を使うと、Ctrl+Shift+Space は 1 回目の押下から出ない。これらの場面でアプリへ渡したかは、
  この記録では確かめられないので、アプリに届いたキーを見る。
- `event=proofread_launch`: 設定アプリの起動。`stage` = `requested`（session を保存し、起動を依頼した）/
  `started`（起動のスレッドが起動の API を呼ぶ）/ `finished`（API が戻った。`hr` がその結果）。
  - `requested` も無い: `proofread_session_token_failed` か `proofread_session_start_failed`（どちらも warn）を見る。
    warn も無ければ、起動を依頼する前の UI スレッドで止まっている。`proofread_captured` / `proofread_blocked` /
    `proofread_unavailable` のどれも無ければ、前の session の終了か本文の読み取りの途中、どれかがあれば読み取りの
    後である。止まっている間にアプリのフルダンプを採り、UI スレッドのスタックを見る。
  - `requested` だけで `started` が無い: 前の起動が戻っていないか、起動の前に session が終わったか、起動の
    スレッドを作れなかった（`proofread_settings_launch_failed` が出る）。COM の初期化に失敗したときも `started` は
    出ないが、`finished` が出る。
  - `started` だけで `finished` が無い: 起動の API が戻っていない。その間の後の押下は起動されない。
- `event=proofread_settings_launch_failed`（warn）: 起動の失敗。ダイアログは出ないので、`hr` で原因を見る。
- `event=proofread_session_end`: session の終わり。`reason` = `replaced`（押し直した）/ `context_pop` /
  `document_uninit`（文書が閉じられた）/ `deactivate`（TIP が無効化された）/ `server_end`（設定アプリが
  切断した、時間切れ、契約外の要求、pipe の入出力の失敗、`proofread_client_rejected`（warn）が 8 回に達した）/
  `launch_failed`。
- `event=proofread_select`: `select` への結果（`result`）。`session_lost` は、TIP がもう持っていない session に
  `select` が届き、設定アプリへ `context_gone` を返したこと。session が終わるときは pipe も切断するので、
  通常は出ない。出たら実装の不整合である。

`requested` と `finished` があるのに画面が止まったままなら、止まっているのは起動の経路ではない。止まっている間に
アプリのフルダンプを採り、UI スレッドのスタックを見る。

### 候補 UI の `pbShow` を収集する

アプリ互換確認では、前述のユーザー環境変数を設定してから検証対象アプリを新しく起動し、
候補一覧を一度表示する。
`tip-YYYYMMDD.jsonl` の `candidate_ui_begin` レコードには、`process_id`、`ui_less`、
`ui_element_mgr_available`、`pb_show_available`、`pb_show`、`tip_draws`、
`ui_element_id` が記録される。
`pb_show_available=true` の場合、`pb_show=false` はアプリ側描画、
`pb_show=true` は TIP 側描画を示す。
`ui_element_mgr_available=false` の場合は `pb_show` と `ui_element_id` が未取得であり、
`tip_draws=true` なら自前ウィンドウへフォールバックしている。
候補文字列と入力本文は記録されない。

候補 UI の開始に失敗した場合は、試行ごとに 1 行出力される
`candidate_ui_begin_failed` レコードの `hresult` を確認する。
TIP が自前描画する候補窓が表示されない場合は、
`candidate_window_render_failed` レコードの `stage` と `hr` を確認する。
記録するフィールドと重複抑止の正典は `docs/observability-spec.md` §7.2 とする。
検証メモには、対象アプリ名、`process_id`、取得日時、`ui_less`、`pb_show`、`tip_draws`、
`ui_element_mgr_available`、`pb_show_available`、`ui_element_id` または `hresult` を転記する。

```powershell
$utcDate = [DateTime]::UtcNow.ToString('yyyyMMdd')
Get-Content "$env:LOCALAPPDATA\azooKey\logs\tip-$utcDate.jsonl" |
  ConvertFrom-Json |
  Where-Object event -Like 'candidate_ui_begin*'
```

### composition のマウスシンク登録を調べる

メモ帳で一括変換中に注目していない文節をクリックすると composition が確定する場合（D-12）、
ランタイムログを有効にして `tip-YYYYMMDD.jsonl` を確認する。
`composition_mouse_tracker_query_failed` は `QueryInterface` での `ITfMouseTracker` 取得失敗、
`composition_mouse_sink_advise_failed` は `AdviseMouseSink` での登録失敗を示す。
どちらも失敗した呼び出しごとに 1 行出力され、`hresult` で失敗理由を確認できる。

## CI

CI のジョブ一覧は [`test-inventory.md`](./test-inventory.md) の「CTest 以外の自動検査」、
品質ゲートの方針は [`build-ci-spec.md`](./build-ci-spec.md) §4 を参照する。

`.github/workflows/windows.yml` の `windows-build` ジョブの configure / build / CTest を手元で
再現するときは、README の手順と次の点が異なる。WIL を submodule ではなく
`-DAZOOKEY_FETCH_WIL=ON` で取得し、既定 target をビルドしてから `ctest` を直接実行する
（`azookey_check` は使わない）。CI は `tsf-tip/` とそれ以外の 2 つのジョブに分けて流す（`build-ci-spec.md` §4.3）が、
手元では次の手順で両方を流せる。CI の Debug は PDB を作らない（`build-ci-spec.md` §4.7）が、手元では作られる
ままでよい。

```powershell
cmake --preset windows-debug -DAZOOKEY_FETCH_GOOGLETEST=ON -DAZOOKEY_FETCH_WIL=ON
cmake --build --preset windows-debug
ctest --preset windows-debug --no-tests=error
```

## 典型トラブル

- **起動時の backend 選択を調べたい**: `azookey_diag --json` の
  `D-008.details.backend_selection` で Host 起動時の選択元と自動判定理由を確認する。
  電源変更後の実効 backend とは区別し、フィールドの定義は
  [`diagnostics-compat-spec.md`](./diagnostics-compat-spec.md) §12 を参照する。
- **ロード中モデルのプロンプト形式を調べたい**: `azookey_diag --json` の
  `D-008.details.prompt_format`（`zenz-v3` / `kanakanji-edge-v1`）で確認する。モデル未ロードや
  mock runtime では出ない。
- **特定のアプリだけ入力できない**: 対象アプリを前面にして `azookey_diag --json` の
  `D-015` を確認する。ターミナルを前面にしたまま起動するとターミナルが検査対象になるため、
  遅延起動などで診断時に対象アプリを前面にする。`details.reason` が `x86` / `unsupported_architecture` /
  `app_container` なら既知の非対応条件に該当する。`context_unverified` や情報取得不能の
  reason は TSF context の可否を示さないため、`docs/diagnostics-compat-spec.md` §13 の
  互換性テストで確認する。
  診断 JSON にウィンドウタイトルや入力本文は含めない。
- **一括変換を有効にしたのに、打鍵ごとに候補の問い合わせが出る**: その TIP が一括変換を
  無効のまま動いている可能性がある。TIP は一括変換の有無を Handshake の応答でだけ受け取るためである。
  対象アプリの `tip-YYYYMMDD.jsonl` で、最後の `ipc_connected` の `batch_romaji_conversion`
  を見る。設定の保存後に `ipc_host_options_refreshed` が出ていなければ、再 Handshake が
  失敗した（`ipc_handshake_rejected` などを確認する）か、設定ファイルの監視が変更を受け取って
  いない（`tip_settings_watch_unarmed` / `tip_settings_watch_wait_failed` を確認する）。
  出ていて値が `false` なら、Host が古い設定を返している。`ipc_connected` に足した
  `batch_romaji_conversion` / `batch_conversion_ai_cleanup` / `english_supported`（Host の
  capability `english_candidates`）と `ipc_host_options_refreshed` は bool だけで、
  入力本文・トークン・パスを含まない。
- **TIP は動くが候補が遅延**: Host 未起動 / 名前付きパイプ接続失敗を疑う。
  TIP は 250ms から 3000ms までの jitter 付き指数バックオフで再接続を試み続け、Deactivate まで
  諦めない（DEV-168）。接続の状態は TIP の構造化ログ `ipc_connection_state_transition`
  （`from` / `to` / `transition_event` / `process_id`）で対象アプリごとに追える。接続したまま応答が無い Host は
  `ipc_host_deadline_missed` / `ipc_health_timeout` の後に `degraded` への遷移として現れる。Host stderr に `named pipe listening: \\.\pipe\azookey-<SID>`
  （SID 解決に失敗した場合は Debug ビルドに限り `azookey-default`）が出ているか確認。
- **Zenzai・AI・学習が効かなくなった（SafeMode）**: Host が 60 秒以内に 3 回続けて異常終了すると
  SafeMode に入り、ユーザーが解除するまで続く（`docs/host-availability-spec.md` §8.5.3）。
  `azookey_diag` の `fallback_state` が `safe_mode`（D-009）であること、Host ログの
  `safe_mode_entered` / `host_previous_run_crashed` で確認する。クラッシュの原因（直前に変えた
  モデルや backend など）を取り除いたうえで、`%LOCALAPPDATA%\azooKey\config\settings.json` の
  `safeMode.enabled` を `false` にする。Host がそれを読むのは起動時と `UpdateConfig` だけなので、
  サインアウトして入り直すか、設定アプリで任意の設定を保存して `UpdateConfig` を送らせる。
  直前のクラッシュから 60 秒以内に Host を強制終了して再起動すると、それも 1 回と数えて
  再び SafeMode に入ることがある。
- **Full CTest が途中で止まる**: まず `build/agent-logs/*-test-*.log` と
  `build/<preset>/Testing/Temporary/LastTest.log*` を確認し、最後に開始された
  CTest case を特定する。
  TSF/COM 境界の切り分けでは `ctest --test-dir build/windows-debug -N -V -L tsf-com`
  で対象 test command を列挙し、`ctest --test-dir build/windows-debug --show-only=json-v1 -L tsf-com`
  で `TIMEOUT` と `LABELS` を確認する。
  その case を該当 GoogleTest 実行ファイルの `--gtest_filter=<Suite.Test>` で単体実行する。
  さらに `cmake --build --preset <preset> --target <target> -- -n` で対象実行ファイルが
  stale でないか確認する。
  stale の場合は `azookey_check` または対象 target の再ビルド後に CTest をやり直す。
  TSF/COM 系 test が timeout した場合は、残留した
  `tsf_tip_display_attribute_tests.exe` / `tsf_tip_activate_uiless_tests.exe` /
  `tsf_tip_com_smoke_tests.exe` を `Get-Process` で確認し、対象 repo の今回の test run 由来と
  分かるプロセスだけを停止する。
  各 GoogleTest case には CTest `TIMEOUT` が設定されているため、停止は無限待ちではなく
  timeout failure として扱う。
- **候補窓を描いて fake Host を待つ TIP の試験が、間欠的に遅れて打ち切りになる**:
  試験の process が console につながっているかを見る。候補窓を描くと display driver が
  約 20 本の thread を起こす。console につながった process では、thread の開始ごとに
  loader lock を持ったまま console host の応答を待つため、fake Host の thread が進まない。
  TIP の単体試験は stdout と stderr のどちらも console でなければ（CTest は pipe で受ける）
  開始時に console から切り離す。端末から試験の exe を出力の redirect なしで起動すると
  console につながったままになる。stdout と stderr を両方とも pipe かファイルへ送れば
  切り離されるが、その process には Ctrl+C が届かない。
- **`.ninja_lock` が残る**: 関連する `ninja`、`cmake`、`cl`、`link`、`ctest` の
  プロセスを確認し、対象 repo の実行が残っていないと判断するまで削除しない。
- **`CreateProcessAsUserW failed: 5`**: PowerShell や対象ツールが存在しないと断定する前に、
  同じ最小 probe を適切な Windows ホスト実行経路で再確認する。
- **候補が反転する（古い候補が上書きされる）**: `ipc_pending_id_` の比較で
  staleness check しているはず。構造化ログの`event=ipc_stale_query_result`と
  `request_id` / `expected_request_id`を確認する。
- **確定時に空文字が入る**: `shown_candidates_` がスナップショットされる前に
  TSF EditSession が拒否（lock denial）された可能性。
  構造化ログのlifecycle / edit sessionイベントを確認する。
- **`DllRegisterServer` 失敗（`SELFREG_E_CLASS`）**: 多くは **非管理者実行**が原因。
  machine-wide 登録は HKLM と CTF\TIP プロファイルに書くため昇格が必須。管理者
  PowerShell（または自動昇格した `register-dev.ps1`）で再実行する。
- **学習が反映されない**: 学習の保存先は基準パス（未指定時は
  `%LOCALAPPDATA%\azooKey\data\learning.tsv`、`--learning` 指定時はその明示パス）の横の
  `<stem>.v2<ext>` で、DPAPI で暗号化して `.enc` を付ける（既定なら `learning.v2.tsv.enc`）。
  Host は v2 ファイルが無いときだけ基準パスの M7 ファイル（`learning.tsv.enc`）を読む。
  CommitObservation 受信は Host stderr / Dispatcher テストで確認。
- **学習・ユーザー辞書の保存が失敗する**: Host / CLI の stderr に出る
  `persistence error: stage=... category=... code=...` を確認する。
  `category=system` の `atomic-replace` / `code=5` は Windows のアクセス拒否、
  `flush-open` / `code=32` は共有違反を表す。一時的な競合では保存処理が短時間再試行する。
  ただし Host の観測契機・定期・モデルロード前の学習 flush は再試行せず、次の flush へ持ち越す。
  `stat` / `read-open` / `read` はファイルの状態の確認・オープン・読み取りの失敗であり、保存や移行の中の読みでも出る。
  起動時の読み込みがこの行を出したら、
  そのファイルを読めておらず、多くのストアは Host を起動し直すまで保存を止める。
  `dpapi-encrypt` / `dpapi-decrypt` は暗号処理、`lock-create` / `lock-wait` は保存時の排他ロックの失敗を表す。
  重複 Host の検出や設定の読取りのように、ロック競合を想定する経路はこの行を出さない。
  再試行・終了時 flush の境界は `docs/learning-data-management-spec.md` §11.1 を参照する。
  `HostProcessTest` は失敗時に子 CLI ごとの経路・stderr と Host ログを出力する。
  テストには一時ディレクトリ内の合成データだけを使い、実ユーザーデータを渡さない。
- **確定の直後に Host の応答が遅い**: `AZOOKEY_LOG=1` のログで `learning_save_slow` を探し、最も長い段を見る。
  保存が終わらないときは `learning_save_stalled` の `stage` が、その時点の段を示す。待つのは保存を起こした確定、
  同じ接続でその後に届いた要求（同じアプリの次の候補照会など）、保存の終わりを待つ処理（忘却・全削除・import など）である。
  別の接続の要求には応答する。
  条件と項目は `docs/learning-data-management-spec.md` §11.1 が持つ。
- **学習暴走**: `learning_alpha` を下げる（既定 0.8）。学習を消すときは設定アプリの「全削除」
  （`ResetLearningStore`、`store=learning`。`docs/learning-data-management-spec.md` §4.6）を使う。
  かなと英語の学習チャネル、M7 ファイルの全行に加え、訂正を含む露出トレースの本体・付随ファイル・保留分が消える。
  ファイルを手で消す場合は、Host を終了してから
  `%LOCALAPPDATA%\azooKey\data\` の `learning.v2.tsv.enc`、`english_learning.v2.tsv.enc`、
  `reranker_trace.jsonl.enc` とその付随ファイル、および残っている M7 ファイル
  （`learning.tsv.enc`、`english_learning.tsv.enc`）を削除して再起動する。
  トレースの保存先と付随ファイルの定義は [ニューラルリランカー仕様](neural-reranker-spec.md) §6.1 を参照する。
  Host の実行中に消すと、メモリ上の学習や保留中のトレースが次の保存で書き戻される。
- **露出トレースが増えない**。学習タブの opt-in と学習の許可を確認する。構造化ログの
  `reranker_trace_skipped` の `reason` は、許可・応答の失効・描画行の照合などで見送った理由を示す。
  `reranker_trace_storage` の `dpapi_encrypt_failed` は暗号化の失敗、`save_failed` は保存処理の失敗、
  `limit_evicted` は上限による除去を示す。これらのイベントに読み・表記・文脈は含まれない。
- **D-010 の legacy cleanup 待ち**: `details.legacy_retained=true` は v2 と
  `learning.tsv.enc` の併存を表す。v2 が読める場合は warning、読めない場合は error を優先する。
  Host は次の成功した学習保存で cleanup を再試行する。保存時の lock 競合、復号失敗、
  全行検査の失敗、削除権限を確認する。v2 の保存成功は cleanup の成功を保証しない。
  `azookey_diag` / `--repair` は学習ファイルを削除しない。
  cleanup は `learning.tsv.enc` だけを対象とし、平文、`.bak`、`.corrupt-*` は保全する。
  削除後は旧版 Host が移行前の学習を引き継げない。条件の正典は
  `docs/user-learning-enhancement-spec.md` §3.1 を参照する。
- **D-010 の typo ストアの作り直し**: `details.typo_store_rebuilt=true` は、その起動で typo の v2 ストアを
  破損から作り直したことを表す。壊れたファイルは `typo_learning.v2.db.enc.corrupt-<epoch>` として残り、
  学習は残っている v1 のファイルから移し直すか、空から始め直す（`docs/typo-correction-learning-spec.md` §12.8）。
  `azookey_diag --repair` が行う修復は無い。
