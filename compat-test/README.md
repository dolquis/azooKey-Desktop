# compat-test — アプリ互換性テストハーネス（M50）

主要 Windows アプリで TSF composition / 候補ウィンドウ位置 / 確定 /
キャンセル / Unicode / 絵文字 / Undo / Redo が壊れないことを半自動で
検証するハーネス。仕様の正典は
[`docs/diagnostics-compat-spec.md` §13](../docs/diagnostics-compat-spec.md)。

> 状態 / 進捗・優先度は Linear（team `Dev` / project *azooKey Desktop /
> Windows IME MVP*）が正典。本 README には進捗を書かない（`AGENTS.md`）。

## ビルドと実行

Windows プリセットで `compat_test` ターゲットをビルドし、対話セッションで
実行する。runner は target JSON に従って自分が起動した新規ウィンドウだけを操作する。
`--output` が既存の非空ディレクトリを指す場合は、古い artifact の混在を避ける
ため実行を拒否する。

```powershell
cmake --build --preset windows-release --target compat_test
.\build\windows-release\compat-test\compat_test.exe --output compat-report
.\build\windows-release\compat-test\compat_test.exe `
  --target .\compat-test\targets\vscode.json `
  --output compat-report-vscode
.\build\windows-release\compat-test\compat_test.exe `
  --target .\compat-test\targets\edge.json `
  --output compat-report-edge
.\build\windows-release\compat-test\compat_test.exe `
  --target .\compat-test\targets\chrome.json `
  --output compat-report-chrome
```

`--cases` と `--skip` で実行するケースを選べる。C-013 は Host を一時停止し、
C-010 は終了するため、手動の打鍵確認後に分けて実行できる。
いずれかだけを選ぶと、前提の C-001 が自動で追加される。選択の規則と `report.json` の
`case_selection` は §13.5 を参照。

```powershell
.\build\windows-release\compat-test\compat_test.exe --skip C-013,C-010 --output compat-report-no-host-fault
.\build\windows-release\compat-test\compat_test.exe --cases C-013 --output compat-report-c013
.\build\windows-release\compat-test\compat_test.exe --cases C-010 --output compat-report-c010
```

`--settle-reads`（既定は無効）を付けると、ケースの UIA 読み取りが「同じ値が 3 回連続する」まで
50 ms 間隔・上限 1.5 秒で再読した値を判定に使う。Chromium のように UIA の値が非同期に
更新されるアプリで、失敗が runner の読み取りによるものかを既定の実行と比べて切り分ける診断用で、
指定しない限り合否判定は変わらない。

Notepad は空の一時テキストファイル、VS Code は拡張機能を無効にした新規ウィンドウと
一時テキストファイル、Edge は InPrivate、Chrome はシークレットの新規ウィンドウと
外部通信を行わない一時 HTML を使う。runner は App Paths も検索するため、
`Code.exe` / `msedge.exe` / `chrome.exe` が `PATH` に無い標準インストールにも対応する。
対象アプリが無い環境では、その target の全ケースが `target-launch-failed` の
`failing-skip` になる。
Edge と Chrome の textarea は UIA ControlType と `aria-label` 由来の Name の両方で特定し、
同じ Edit control type を持つアドレスバーを対象から除外する。

Chromium の textarea は、UIA の TextPattern が本文ではなく `aria-label` 由来の要素名を返し、
UIA の `SetValue` で本文を消すと composition が文書の外（画面左上の別窓）へ出る。Edge と Chrome の
target は `workarounds` の `read_source: "value"` で本文を Value だけから読み（Value が空なら
空として扱い、Value を読めないときだけ TextPattern へ切り替える）、`clear_with_keyboard: true`
で本文を Ctrl+A → Delete だけで消す。どちらも既定（省略時）は従来どおりで、Notepad と
VS Code の判定は変わらない。`read_source` は `"auto"` か `"value"` だけで、
それ以外の値（文字列でない値を含む）は target 定義を無効にする。

Edge の textarea は、UIA の `SetFocus` でフォーカスを置くと、確定した文字だけが入り、変換中の文字が
ページに届かない。Edge の target は `refocus_with_tab: true` で、`SetFocus` の後に Tab →
Shift+Tab で欄を出て戻り、欄にフォーカスが戻ったことを確かめてから打鍵する。欄がフォーカスを
保っている間は、`SetFocus` も Tab も送らない。出て戻れないときは打鍵せず、起動時なら
`editor-focus-failed`、ケースの途中なら `focus-lost` にする。ただし C-009・C-010・C-013 は、欄への復帰や
入力の失敗を、従来どおりそのケースの fail の理由にすることがある。どの段で止まったかは標準エラーに出す。

次の設定は任意で、省略した target の判定は変わらない。

| 設定 | 意味 |
|---|---|
| `launch.args` と `window.title_contains` の `{run_token}` | 実行ごとの一意な文字列に置き換える |
| `window.process_executable` | ウィンドウを持つ process の実行ファイル名。起動する実行ファイルと違う場合に指定する |
| `window.title_contains` | title にこの文字列を含むウィンドウだけを所有する |
| `workarounds.clear_method: "escape"` | 本文を Esc だけで消す。`clear_with_keyboard` とは併用できない |
| `workarounds.refocus_with_tab: true` | UIA の `SetFocus` の後に Tab → Shift+Tab で欄を出て戻る |

空の値や型の違う値は、target 定義を無効にする。

### 自動化の target を置かないアプリ

| アプリ | 理由 | 確かめ方 |
|---|---|---|
| PowerShell ISE | UIA の構成（script pane と console pane の区別、TextPattern）と、所有の判定に使う window class を実機で測っていない。console pane へ打鍵すると Enter でコマンドが実行される。§13.2 の区分は `best-effort` | 実機で UIA を測ってから target を足す |
| Windows Settings | UWP へ第三者の TIP を読み込ませるには署名が要る（[`docs/msix-packaging-spec.md` §1.7](../docs/msix-packaging-spec.md)）。`ms-settings:` は `launch.executable` で起動できない。ウィンドウは 1 つしか開かないため、利用者が開いていたウィンドウを操作しうる | 署名済みの成果物で人が確かめる |

### 実機で未確認の target

`targets/unverified/` の定義は、実アプリで確かめていない。`vm-verify-session.ps1 -Run` と VM バッチは
`targets/` 直下の定義だけを使うので、この定義を走らせない。検証 zip には入る
（`make-vm-verify-package.ps1 -IncludeCompat` は `targets/` を下の階層まで同梱する）。
実機で確かめた後は、別の変更で `targets/` へ移す。

#### Windows Terminal

`targets/unverified/windows-terminal.json` は、`wt.exe -w new` で新しいウィンドウを開き、入力を変数へ
読み捨てるだけの `cmd` の loop を動かす。shell へは打鍵しない。所有するのは、起動後に増えた
`WindowsTerminal.exe` のウィンドウのうち、title に実行ごとの token を含むものだけである。
打鍵と終了の直前にも title を確かめ、別のタブが前に出ていれば打鍵せず、ウィンドウも閉じない。
タブの title がウィンドウの title に出ない設定では、所有を確かめられず
`new-target-window-not-found` の `failing-skip` になる見込みである。

| ケース | 扱い | 理由 |
|---|---|---|
| C-001、C-004 | 登録する | 確定した文字列と、候補ウィンドウの矩形を見る |
| C-002、C-003、C-012〜C-019 | 登録しない | 変換中の文字を読む。Windows Terminal は変換中の文字を描画の間だけ画面の行へ重ねる実装で、UIA が読むバッファに残らないと考えられる。バッファは空にならないため、`failing-skip` にならず誤った `fail` になるケースがある |
| C-005、C-006 | 登録しない | システムキャレットの矩形が要る。C-004 で矩形を取れると分かれば足す |
| C-007 | 登録しない | TIP を通らない入力で、`pass` にならない |
| C-008、C-011 | 登録しない | Ctrl+Z / Y / A / C / V / L / S の意味がエディターと違う。Ctrl+C は読み捨ての loop を止める |
| C-009 | 登録しない | 読み取った内容を判定しない |
| C-010 | 登録しない | バッファが常に空でないため、誤った `pass` になる |

検証 VM では、人が次の順で流す。

1. 検証 zip を展開し、`verify-bootstrap.ps1 -CheckpointConfirmed` を通す
   （[`docs/handoff/hyper-v-tip-verification.md`](../docs/handoff/hyper-v-tip-verification.md) の手順 3）。
2. 入力方式を azooKey にして、展開先で次を実行する。

   ```powershell
   .\compat_test.exe --target .\targets\unverified\windows-terminal.json --output .\compat-report-windows-terminal
   ```

   実行中は runner が開いたウィンドウを操作しない。タブを足さない。終了時にウィンドウごと閉じるので、
   足したタブも閉じうる。

3. 起動と所有が成り立つこと、実行前から開いていたウィンドウに触れないこと、打鍵した文字が
   コマンドとして実行されないことを確かめ、ケースごとの結果と reason code を記録する。
   所有を確かめられなかった場合や閉じなかった場合は、読み捨ての loop のウィンドウが残るので、人が閉じる。

azooKey TIP の登録と選択は machine-wide 設定を含むため、runner は行わない。
実行前に利用者が登録・選択を完了する。対話セッション、対象アプリ、UI Automation
のいずれかを利用できない場合は、silent skip せず `failing-skip` として報告する。

### Scenario モード

```powershell
.\build\windows-release\compat-test\compat_test.exe --scenario 'n i h o n g o Space Enter' --expect '日本語' --target .\compat-test\targets\notepad.json --output compat-report-scenario
```

`--scenario` と `--expect` をそれぞれ 1 回指定する。空文字列を期待する場合も `--expect ''`
を渡す（空の引数をネイティブコマンドに渡せる PowerShell 7.3 以降を使用する）。
`--target` の既定は Notepad、`--output` の既定はカレントディレクトリ配下の時刻付きレポート
ディレクトリで、どちらも通常実行と共通。対象は一時文書を使う target に限る。
`--cases`、`--skip`、`--settle-reads` との併用や不正なキー列は終了コード `64` で拒否する。

キーは空白で区切り、大文字小文字を区別しない。英字と数字のほか、
`Space`、`Enter`、`Esc`（`Escape`）、`Tab`、`Backspace`、`Delete`、`Insert`、
`Home`、`End`、`Left`、`Right`、`Up`、`Down`、`PageUp`、`PageDown`、
`Convert`、`NonConvert`、`Kanji`、`F1`〜`F12` を使用できる。
`VK_BA` のように `VK_` に続けて 2 桁の 16 進数（`08`〜`FE`）で仮想キーを指定できる。
`Ctrl+Shift+Left` のように `Ctrl`、`Shift`、`Alt` を前置でき、同じ修飾キーの重複は拒否する。
各キーは Windows の仮想キーとして送る。確定文字列を確認する場合は `Enter` などの確定操作を
キー列に含める。検証には合成入力を使い、クリップボードからの貼り付けや文書の保存を
行う操作は避ける。

runner はエディターを空にしてからキー列を 1 度だけ送り、UIA の読み取り値全体を期待値と
完全一致で照合する。通常ケースと同じ UIA 読み取り規則で、末尾の CR / LF は読み取り値から除く。
最大 2 秒間、50 ms 間隔を目安に再読し、3 回連続の一致で合格とする。
終了コードは一致が `0`、不一致が `1`、起動・フォーカス・入力・読取を確認できなければ
`2`（`failing-skip`）、runner の初期化やレポート保存の失敗は `70`。

`report.json` は通常のレポートと同じ形で、`results` と `case_selection.executed` に
`scenario` 1 件を載せる。結果には次の項目を追加する。

| 項目 | 内容 |
|---|---|
| `actual` / `expected` | 常に `***redacted***` |
| `actual_available` | UIA の照合値を取得できたか |
| `actual_code_points` / `expected_code_points` | コードポイント数。読取不能時の `actual_code_points` は `null` |
| `tip_events` | 打鍵直前から照合終了までに対象ウィンドウの PID で観測した関連 TIP イベント名。初出順で重複を除く |

TIP イベントの収集には対象アプリの TIP ログを有効にする（`AZOOKEY_LOG=1`、
`AZOOKEY_LOG_LEVEL=info`）。収集対象は `input_gate`、`candidate_ui_begin`、
`candidate_ui_begin_failed`、`conversion_selected`、`key_path_commit`、
`key_path_terminated_commit`。ログを取得できない場合は空配列で、ログは文字列の照合結果に影響しない。

runner は対象欄の secure 判定を取得できないため、本文はメモリ内でだけ照合する。
不一致時はコードポイント数を手がかりにし、対象アプリで再現して画面上の結果を確認する。
観測は補助証拠とし、Human Gate の判定は `docs/handoff/dev-machine-verification.md` §4.1 に従う。

## ディレクトリ構成

本節はディレクトリ構成の正典で、§13.4 から参照される。

```
compat-test/
├── CMakeLists.txt              # runner / cases を配線する compat_test ターゲット
├── m3_display_attribute_checklist.md  # 手動チェックリスト（下記）
├── m5_uiless_pbshow_checklist.md      # 手動チェックリスト（下記）
├── msix_install_uninstall.ps1  # MSIX の install / update / rollback / uninstall smoke
├── runner/                     # 各 .cpp に同名の .h を持つ
│   ├── CompatRunner.cpp        # UI Automation + SendInput
│   ├── CaseSelection.cpp       # --cases / --skip の選択と C-001 前提の追加
│   ├── CaseSupport.cpp         # 物理 screen 座標の共通判定
│   ├── ClipboardIsolation.cpp  # C-011 の退避・固定データ置換・復元
│   ├── EditorFocus.cpp         # Tab と Shift+Tab で欄を出て戻る順序と確認（refocus_with_tab）
│   ├── ReadObservation.cpp     # 本文を持たない UIA 読み取り診断と、本文の取得元の選択（read_source）
│   ├── Scenario.cpp            # 引数解析、scenario の照合と TIP イベント名の抽出
│   ├── ScreenshotCapture.cpp   # 矩形だけを描く WIC PNG
│   ├── TargetConfigLoader.cpp  # target JSON の読込と実行ファイルの解決
│   ├── WindowOwnership.cpp     # runner が所有するウィンドウ・tab の判定
│   ├── CompatTypes.h
│   └── ReportWriter.cpp
├── cases/
│   ├── C001_basic_input.cpp
│   ├── C002_backspace.cpp
│   ├── C003_escape.cpp
│   ├── C004_candidate_position.cpp
│   ├── C005_monitor_clamp.cpp
│   ├── C006_dpi_scaling.cpp
│   ├── C007_surrogate_pair.cpp
│   ├── C008_undo_redo.cpp
│   ├── C009_focus_transition.cpp
│   ├── C010_host_recovery.cpp
│   ├── C011_shortcut_routing.cpp
│   ├── C012_romanization.cpp
│   ├── C013_host_hang.cpp
│   ├── C014_extra_romaji.cpp
│   ├── C015_candidate_keys.cpp
│   ├── C016_fast_input.cpp
│   ├── C017_control_backspace.cpp
│   ├── C018_live_conversion.cpp
│   ├── C019_prediction_window.cpp
│   ├── HostHangWatchdogClient.cpp
│   ├── HostHangWatchdogClient.h
│   ├── HostHangWatchdogMain.cpp
│   ├── HostHangWatchdog.h
│   └── HostProcessSupport.h
├── targets/
│   ├── notepad.json
│   ├── edge.json
│   ├── chrome.json
│   ├── vscode.json
│   └── unverified/             # 実機で未確認の定義（-Run と VM バッチは使わない）
│       └── windows-terminal.json
└── tests/
    └── compat_test_unit_tests.cpp  # ハーネスの単体テスト（内容は docs/test-inventory.md）
```

各 `targets/*.json` は AppId / window class / 自動化レベル
（`full` / `best-effort` / `manual`）を定義する（§13.2）。

## 出力

出力ディレクトリのレイアウト、`report.md` / `report.json` の形式、スクリーンショットの扱いは
§13.5 が正典である。

テストケース一覧と CI 連携は §13.3 / §13.6 を参照。
Notepad、VS Code、Edge、Chrome では target 定義に登録されたケースを実行する。環境条件を満たせず自動判定できないケースも
silent skip せず `failing-skip` としてレポートへ残す。終了コードは
全件 pass が `0`、fail を含む場合が `1`、fail は無いが failing-skip を含む場合が `2`。
C-002〜C-010、C-012〜C-019 は、英数入力でも成立する誤 pass を避けるため、C-001 の変換成功で
azooKey の基準動作を確認できた場合だけ実行する。
C-014 / C-016 はライブ変換 OFF、C-018 は ON の設定で判定し、反対の設定や設定を読めない環境は
`failing-skip` とする。単一の report で両設定の結果を pass として扱わない。

C-007 の自動操作は、サロゲートペアを一括した `SendInput` で注入し、対象アプリが
UTF-16 のペアを壊さず保持することまで確認する。この入力は TSF を通らないため、
azooKey の候補から絵文字を確定したことを表す pass にはせず、
`surrogate-pair-tip-path-unverified` の `failing-skip` とする。TIP 経由の確認は
`gate:human-required` の実機検証で補完する。

C-011 はクリップボードの全 format を実行前に即時複製してから固定のテストデータへ
置き換え、ショートカットの判定後に元の内容を復元する。復元後は複製時のformatと、
比較可能な `HGLOBAL` データのsize、hashが一致することを確認する。退避できない環境は
`failing-skip`、復元失敗は `fail` とし、元の内容をレポート、ログ、スクリーンショットへ
出力しない。

C-010 は正規の PowerShell supervisor が起動したHostだけを対象とし、再起動後の
per-user named pipeへ接続できるまで復帰とは判定しない。runnerによる代替Host起動は
行わず、再起動できない場合は `host-recovery-failed` とする。再接続待ちが他のケースへ
波及しないよう、どの target も C-013、C-010 の順に最後に実行する。

C-013 は同じ supervisor 配下の Host を一時停止し、停止中のかな入力とアプリ応答、
同一 Host 再開後の漢字変換を確認する。TIP の `Degraded` → `Ready` は構造化ログでも
照合するため、実行前に `AZOOKEY_LOG=1` と `AZOOKEY_LOG_LEVEL=info` を設定して
対象アプリを起動し直す。既存の Edge / Chrome / VS Code プロセスへ新しいウィンドウが委譲されると、
環境変数はそのプロセスに届かない。対象 PID の遷移ログが無い場合、runner が起動した
プロセス自身なら `tip-transition-not-observed` で fail、既存プロセスへの委譲などで
ログ設定を確認できなければ `tip-info-log-not-confirmed-for-target` で failing-skip とする。
ログを取得できない、または遷移を対象アプリへ帰属できない場合は pass にしない。
`compat_host_hang_watchdog.exe` を `compat_test.exe` と同じ
ディレクトリに置く。監視プロセスは runner の異常終了か 8 秒の期限でも Host を再開する。
期限で再開できても C-013 は `host-identity-changed-or-hang-expired` で fail にする。
Host に fault injection 用の起動引数は追加しない。

## Optional CI

`.github/workflows/compat.yml` の起動条件、artifact の構成、ジョブの成功が表す範囲（M50 の互換性 pass を
表さないこと）は §13.6 が正典である。

## 手動チェックリスト

runner 実装前でも実機で確認できる手動チェックリストを同居させる。

- [`m3_display_attribute_checklist.md`](m3_display_attribute_checklist.md) —
  M3 の DisplayAttribute / CompositionSink のアプリ別描画差（D-01〜D-12。M23 の文節ごとの属性と preedit クリックを含む）。
  M50 のハーネス実装後は追加ケースとして取り込む。
- [`m5_uiless_pbshow_checklist.md`](m5_uiless_pbshow_checklist.md) —
  M5 の候補 UI の両立方式（`BeginUIElement` の `pbShow` による描画責務の切替）のアプリ別確認。

Office（Word / Excel / Outlook）は runner の対象にせず、
[`docs/handoff/office-compat-checklist.md`](../docs/handoff/office-compat-checklist.md) で確かめる。

## 観測性との整合

ログ・成果物は `docs/observability-spec.md` §7.6 の redaction ポリシーに
従う。レポートには固定の reason code だけを書き、失敗ログは reason code と
本文を含まない診断値（下記）だけを書く。観測した入力本文・候補本文はどちらにも書かない。
失敗スクリーンショットは元の画面ピクセルを取得せず、
対象アプリと候補ウィンドウの矩形だけを空の画像へ安全な枠線で描く。

`failure.log` には、UIA 読み取りの診断として `read[N]` 行も書く。1 行は
読み取りの段階（`judge` / `settle` / `post-failure`）、直前の入力（`ascii:<文字数>`、`vk:0x..` など）、
取得元（`value` / `text`）、入力からの経過 ms、期待入力との関係の列挙ラベル
（`absent` / `empty` / `typed-ascii` / `other`）、UTF-16 長、文字種ごとの個数、
直前の同じ取得元の読み取りからの変化の有無だけを持つ。
失敗したケースでは、矩形とスクリーンショットの採取のあとで Value と Text を
0 / 250 / 250 / 500 ms 間隔（合計約 1 秒）で読み直して追記する。判定結果と成果物の採取時点は変えない
が、既定でも失敗したケース 1 件ごとに実行が約 1 秒延びる。`--settle-reads` では再読の回数と安定したかを `settle_summary` に書く。
