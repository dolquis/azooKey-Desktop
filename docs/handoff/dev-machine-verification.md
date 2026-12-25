---
kind: runbook
canonical_for: ["実機検証を VM と開発機のどちらで行うかの判定基準", "開発機での前提・手順・後始末"]
---

# 実機検証の環境振り分けと開発機での実施手順

`gate:human-required` の実機検証を、checkpoint で巻き戻せる Hyper-V VM で行うか、Windows の開発機（普段使いの物理機）で行うかを決める基準と、開発機で行うときの前提・手順・後始末を定める。

- VM での手順の正典は [`hyper-v-tip-verification.md`](./hyper-v-tip-verification.md)、VM セッションでの一括消化は [`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md) であり、本書はそれらを再掲しない。
- どの課題をどちらで行うかは、Linear のラベル `env:vm` / `env:dev-machine` が正典である。ラベルの定義は [`../linear-conventions.md`](../linear-conventions.md) §13 にある。本書は判定基準だけを持ち、課題ごとの割り当てと状態を持たない。
- 進捗と合否の正典は Linear の各課題である。

## 1. 振り分けの原則

迷ったら VM で行う。
開発機は checkpoint で戻せないため、壊したときに戻す手段が登録解除と手作業の片付けしかない。
VM なら失敗しても復元で済む。
開発機を選ぶのは、課題のすべての手順が §2 のどれにも当たらない場合に限る。

課題に、実施環境についての人の判断が記録されていれば、それに従う。

1 つの課題の中に VM を要する手順が 1 つでもあれば、その課題全体を `env:vm` とする。
開発機でできる手順だけを先に済ませたい場合は、課題を分割してから行う（分割の規格は [`../linear-conventions.md`](../linear-conventions.md) §7.1）。

実機検証でない人間ゲート（方針判断、リリース操作、GitHub 設定、別ハードウェアでの計測）にはどちらのラベルも付けない。

## 2. VM で行う条件

次のどれかに当たる手順を含む課題は `env:vm` とする。

| 記号 | 条件 | 理由 |
|---|---|---|
| V1 | TIP の COM / TSF 登録を、通常の登録と解除以外の方法で変える（失敗注入、部分登録、ロールバック、残骸の確認） | HKLM に途中状態が残ったときに、登録解除で戻る保証がない |
| V2 | MSI / MSIX の導入、修復、アップグレード、アンインストールを行う。またはクリーン OS や VC++ Redistributable 未導入を前提とする | machine-wide に配置と登録を行い、再起動を要求しうる。クリーン前提は開発機では作れない |
| V3 | OS 全体の診断・検証機構を設定する（Application Verifier と Image File Execution Options、ETW manifest の登録、WPR の採取） | 解除し忘れると、以後の開発機のすべてのプロセスが影響を受ける |
| V4 | OS ユーザーの追加、別ユーザーでのサインイン、ログオン経路の観測を行う | 開発機のアカウント構成を変える |
| V5 | 学習データ、ユーザー辞書、資格情報を不可逆に変える（平文ストアから DPAPI 形式への移行、破損させた fixture の配置、手動で解除するまで残る SafeMode の誘発） | 開発機の実データは checkpoint で戻せない |
| V6 | `compat_test.exe` による自動打鍵（SendInput）を走らせる | 実行中は対話セッションを占有し、開発機で開いている別のウィンドウへ打鍵が届きうる |

## 3. 開発機で行える条件

§2 のどれにも当たらず、次の範囲に収まる課題は `env:dev-machine` としてよい。

- TIP の登録は、人が `register-dev.ps1` で行う開発登録だけを使う。
- 操作は、打鍵と目視、設定アプリでの保存、`settings.json` の可逆な書き換え、azooKey の Host と supervisor の停止・一時停止・再起動、`AZOOKEY_LOG` のログと `azookey_diag.exe` の出力の採取にとどまる。ETW の採取は V3 に当たる。
- 表示スケールの変更と再サインイン、マルチディスプレイ、物理 JIS キーボード、VS Code や Office での確認を含んでよい。これらは開発機のほうが条件をそろえやすい。
- TIP を登録しない Windows CLI / コンソールの検証は、合成データを別のデータルートに置いて実データと分けるなら、開発機で行ってよい。この場合 §5 の手順 1・2 と §6 の手順 1・2 は要らない。

## 4. 開発機での前提

`AGENTS.md`「最優先の安全規則」のとおり、エージェントが TIP を登録してよいのは検証専用の VM 内だけである（[`hyper-v-tip-verification.md`](./hyper-v-tip-verification.md)「エージェントへの委任」）。
開発機では、登録、解除、Host の停止などの操作はすべて人が実行する。
エージェントが受け持つのは、ログの整理、結果の照合、検証メモの下書きである。
エージェントが Computer Use や windows-mcp で打鍵するのは、§4.1 の条件を満たす許可制の例外に限る。

始める前に次をそろえる。

1. **Microsoft IME を残す。** azooKey で入力できなくなったときの戻り先になる。
2. **秘密情報を azooKey で入力しない。** secure 入力の抑止そのものを確かめる課題でも、実在しないダミーの文字列だけを使う。パスワードや API キーは Microsoft IME か直接入力で入れる。
3. **成果物を Release 構成にそろえる。** [`hyper-v-tip-verification.md`](./hyper-v-tip-verification.md)「ホスト側の準備」と同じ手順で検証 zip を作り、開発機の作業ディレクトリへ展開する。課題が求める commit から作り、検証メモに commit を記録する。
4. **既存の登録を確かめる。** 普段の開発で `build\` 配下の TIP を登録している場合は、`unregister-dev.ps1` で先に解除する。2 つの登録を重ねると、どちらの DLL が効いているか判別できない（[`parallel-worktree-runbook.md`](./parallel-worktree-runbook.md)）。
5. **ユーザーデータを退避する。** `%LOCALAPPDATA%\azooKey` があれば、フォルダごと別の場所へコピーする。展開した検証 zip の `learning-data-snapshot.ps1 -Label before` で、開始時の状態も記録しておく。記録は作業ディレクトリの `learning-data-snapshots.json` に追記されるので、§6 でも同じディレクトリから実行する。

### 4.1 エージェントによる打鍵（許可制）

ユーザーが対象のセッションと時間を明示して許可した場合に限り、エージェントが Computer Use か windows-mcp でキーを送ってよい。許可が無いときは V6 と同じく VM で行う。TIP の登録・解除と Host の停止は、この場合も人が行う。

条件:

- 打鍵の間、ユーザーは同じ対話セッションを操作しない（セッションを占有する）。
- 打鍵の前に、対象ウィンドウの入力方式が azooKey であることを確かめる。`Alt+` + バッククォートなどを送った後に別の IME へ切り替わることがある。新しいメモ帳のウィンドウは入力モードが OFF で始まることがあるので、これも確かめる。
- 秘密情報を入力しない（§4 の 2）。

Computer Use の制約:

| 対象 | 扱い |
|---|---|
| Edge など read tier のブラウザ、VS Code など click tier の IDE | 打鍵できない。確認は人が行う |
| 変換キー、半角/全角キー | 送れない。IME のオン・オフと、変換キー経由の再変換は人が確かめる |
| `key` の指定 | US 配列の意味で送られる（`shift+9` が `(`）。JIS の物理キーとは対応しないので、JIS キーの確認は人が行う |

合否への使い方:

- この方法の観測は補助証拠であり、Human Gate の合否にそのまま使わない。
- 合否に使えるのは、TIP のログ（`candidate_ui_begin` など）で TSF 経路への到達が分かり、かつ打鍵の結果を機械で照合できる項目だけである。
- 目視が要る項目、上の制約に当たる項目は、人が判定する。
- 検証メモには、エージェントが打鍵した項目に「エージェントの観測」と明記する。

#### windows-mcp を使う場合

windows-mcp は [`../../.mcp.json`](../../.mcp.json) に定義した MCP サーバーである（導入は [`agent-tooling-setup.md`](./agent-tooling-setup.md)「ホスト側の前提」）。
条件と合否への使い方は上と同じである。
JIS の物理キーの確認は、人が判定する。
以下は windows-mcp 0.8.5 の実装と、メモ帳 11.2609.11.0（Windows 11 build 26300）での 2026-12-25 の実測（DEV-2427）に基づく。

Computer Use の制約の表のうち tier の制限は windows-mcp には無く、キーは最前面のウィンドウへ届く。
このため、送る直前ごとに次を確かめる。

1. `Snapshot` の Focused Window が、打鍵の対象のウィンドウであること。
2. 対象を前面に保ったまま `azookey_diag.exe --preflight --json` を実行し、`host.status` が `ok` であること（[`../diagnostics-compat-spec.md`](../diagnostics-compat-spec.md) §12.3）。`ime_open` と全体の `status` は条件にしない。実測したメモ帳では、ひらがなで入力できる状態でも、どちらも `ng` だった。
3. `Snapshot` のタスクバーの「トレイ入力インジケーター」の名前に、選択中の入力方式名が azooKey と出ていること。`--preflight` の `tip_active` は CLI では常に `unknown` なので、この名前で補う。
4. 同じ名前の入力モードが、試すモードであること。名前は「トレイ入力インジケーター azooKey: ひらがな」の形で、英数キーで「半角英数」、半角/全角キーで「直接入力」に変わる。

キーの送り方:

| ツール | 送られ方 | IME を通るか |
|---|---|---|
| `Type` | 指定の座標をクリックしてから、各文字を Unicode 文字の注入（`VK_PACKET`）で送る。制御文字を含まない 20 文字以上はクリップボード経由の貼り付けに切り替わる | 通らない。`nihongo` は英字のまま入り、TIP のログに打鍵の記録（`key_path`）が出ない |
| `Shortcut` の修飾なしの 1 文字（`n` など） | `Type` と同じく `VK_PACKET` で送る | 通らない。結果は `Type` と同じ |
| `Shortcut` の名前付きキー（`space`、`enter`、`kanji`、`convert` など）と修飾キー付きの文字 | 仮想キーで送る | 通る。`space` で変換、`enter` で確定、`shift+n` で「ん」の composition になる。`kanji` と `convert` は未実測 |

ローマ字を 1 文字ずつ送る打鍵は `Type` でも `Shortcut` でも IME を通らないので、読みの入力に windows-mcp を使わない。使えるのは、別の手段で作った composition に名前付きキーを送る操作と、`Snapshot`・`WaitFor` による観測である。
貼り付けに切り替わる長さの文字列は送らない。クリップボードの内容を貼り付ける作りで、キーの打鍵にならない。

観測の範囲:

| 手段 | 見えるもの | 見えないもの |
|---|---|---|
| `Snapshot` | 最前面と開いているウィンドウの名前、UI Automation の要素とその値、タスクバーの入力インジケーターの名前 | 候補ウィンドウの中身と選択位置（UI Automation の Provider を持たない。[`../native-ui-spec.md`](../native-ui-spec.md) §5.2） |
| `WaitFor` | UI Automation の木に現れる文字列、最前面のウィンドウ、フォーカス | 同上 |

対象アプリの本文に未確定の文字列が現れるかは、アプリの実装による。メモ帳では現れ、`Snapshot` の値と `WaitFor` の `text_exists` のどちらでも、未確定の文字列と変換中の文字列を読めた。`Screenshot` の画像には候補ウィンドウが写るが、機械で照合できる観測としては扱わない。

観測を照合する手段:

- 打鍵の前: `azookey_diag.exe --preflight --json`（上の 2）。
- TSF 経路への到達: TIP のログの `candidate_ui_begin` などのイベント（[`../debugging.md`](../debugging.md)「候補 UI の `pbShow` を収集する」）。`AZOOKEY_LOG=1` を設定してから対象を新しく起動した場合に限り出る。ログに候補と本文の文字列は出ない。
- 確定文字列の照合: `compat_test.exe --scenario`（[`../../compat-test/README.md`](../../compat-test/README.md)「Scenario モード」）。キー列を仮想キーで送り、UI Automation の読み取り値を期待値と完全一致で照合し、観測した TIP イベント名を返す。runner による自動打鍵なので §2 の V6 に当たり、VM で行う。

## 5. 開発機での手順

1. 人が、展開した検証 zip で `register-dev.ps1 -TipDllPath .\azookey_tsf_tip.dll -HostExePath .\azookey_inference_host.exe` を実行する。実モデルを使う課題では `-ModelPath` も渡す。llama.cpp の preflight に使う `azookey_zenzai_bench.exe` は、Host exe と同じディレクトリ（検証 zip の配置）を先に探し、無ければ build ツリーの `bench\` を探す。どちらにも無ければ探したパスをすべて出して失敗するので、別の場所にあるときは `-BenchPath` で渡す。
2. 展開した zip の `azookey_diag.exe --json` で D-001〜D-003 を確認する。`error` があれば打鍵に進まない。
3. 課題の確認手順に従って操作する。ログを採る場合は [`../debugging.md`](../debugging.md)「ログ収集」に従う。打鍵と目視の観点は [`tip-manual-verification-checklist.md`](./tip-manual-verification-checklist.md) を使う。
4. 次のどれかが起きたら直ちに中止し、Microsoft IME に切り替えてから §6 の後始末を行う。
   - 対象アプリ以外の入力が乱れる。
   - アプリが固まって入力を受け付けない。
   - Explorer やログオン画面に影響が出る。

   その課題は `env:vm` に付け替え、起きた事実を課題に記録する。

### 5.1 ブラウザの IME 入力テストページ

Edge と Chrome をそれぞれ開き、`Ctrl+O` でチェックアウト内の
[`compat-test/browser/index.html`](../../compat-test/browser/index.html) を選ぶ。
`file://` のまま使える。ビルド、ローカルサーバー、ネット接続は不要。

1. ページの対応表で元 Issue と対象欄を確認する。試験文字列、設定、期待結果は元 Issue の指定に従う。
2. 通常欄・複数行欄・編集可能領域は、初期値のボタンで入力と選択範囲を準備する。欄 A と B の間は `Tab` / `Shift+Tab` やマウスで移動できる。ウィンドウ切替の試験では、元 Issue が指定する実アプリを別途開く。
3. まず診断をオフにして人が打鍵する。イベント順の確認が必要なときだけ診断をオンにし、観測をリセットして試す。`password` 欄ではダミーの文字列を使い、画面で挙動を確認する。
4. アドレスバー、VS Code、スタート検索、別プロセスへの移動、登録解除、物理配列、Microsoft IME との比較は、元 Issue の条件をそろえて実機で行う。

DEV-2369 と各元 Issue の Human Gate は人が実機で判定する。
合否と根拠は元 Issue のコメントに残し、不合格は別 Issue に切り出す。

## 6. 後始末

1. 人が、展開した zip の `unregister-dev.ps1 -TipDllPath .\azookey_tsf_tip.dll` で解除する。スクリプトは昇格前に、TIP DLL と同じディレクトリの `azookey_ime_switch.exe` でセッションを別の入力方式へ切り替える（無いときは警告して解除を続ける）。azooKey を選択中のアプリを開いたまま解除してよい。スクリプトは既定では常駐中の Host を止めない。Host も止めるときは `-StopHost` を付ける（同じ Windows セッションの `azookey_inference_host` だけを終了する）。`register-dev.ps1 -ModelPath` は Host が pipe を提供中だと already serving で止まるので、再登録の前にも `-StopHost` で解除する。
2. `azookey_diag.exe --json` で登録の残骸が無いことを確かめる。
3. `learning-data-snapshot.ps1 -Label after` を記録し、`-From before -To after` で学習データの変化を見る。
4. 課題の手順が書き込んだユーザーデータは、§4 で退避したコピーから元に戻す。普段の開発で使う登録があれば、元のとおり登録し直す。

## 7. 記録

検証メモの環境欄には「開発機（物理）」と書き、VM での結果と区別する。
OS のビルド番号、検証 zip の commit、azooKey と Microsoft IME 以外に入っている IME も書く。
メモの様式は [`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md) Part C を使う。
ユーザー名を含むローカルの絶対パス、入力した本文、秘密情報は書かない。
