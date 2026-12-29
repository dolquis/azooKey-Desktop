---
kind: runbook
canonical_for: ["Hyper-V VM 上での TIP 登録・入力確認の実機検証手順", "VM 内の TIP 登録と検証バッチの操作をエージェントへ委任する条件と範囲"]
---

# Hyper-V Win11 VM での TIP 実機検証 runbook

azooKey TIP（`tsf-tip`）と inference-host を Hyper-V の Windows 11 VM 上で実機検証するための手順。
打鍵 → preedit → 候補 → 確定の動線をはじめ、TIP の実機検証全般に使う。

- 進捗・状態の正典は Linear（team `Dev` / Project `azooKey Desktop / Windows IME MVP`）。本 runbook は手順のみを扱い、達成状態は持たない。
- ビルド/登録の標準手順は `README.md`、登録の責務境界は `docs/sideload-packaging-spec.md` を参照。
- VM 構成、3 層の検証フロー、エージェントへの委任の条件と範囲は本書の各節が定める。
  検証資産の一覧と、エージェント（Claude Code / Codex）が VM を操作する前提とリスクは
  [`hyper-v-vm-verification-plan.md`](./hyper-v-vm-verification-plan.md) を参照。
- 層 1 のケースを続けて実行し、中断から再開するバッチランナーの設計は [`../vm-batch-runner-design.md`](../vm-batch-runner-design.md) が定める。

## なぜ VM で検証するか

TIP は全プロセスにロードされる IME であり、machine-wide 登録（HKLM COM + TSF profile）を伴う。
不具合があるとホスト OS の文字入力に波及し得るため、隔離された VM で検証し、チェックポイントで即座に戻せるようにする。
VM を要しない課題を開発機で行う場合の範囲と手順は [`dev-machine-verification.md`](./dev-machine-verification.md) が定める。

## 安全装置（先に押さえる4点）

| ⚠️ | 要点 |
|---|---|
| **基本セッションで検証** | Hyper-V の拡張セッション（VMConnect = RDP ベース）では IME 入力がリダイレクトされ、VM 内 TIP の挙動が正しく見えないことがある。**ファイルコピーは拡張セッション、IME 検証は基本セッション**に切り替えて行う。唯一の例外は候補ウィンドウの位置だけを見る C-005 で、条件は下記「拡張セッションの限定例外（C-005）」が定める。 |
| **検証前にチェックポイント** | 登録で入力が壊れた場合に戻せるよう、**登録の直前にチェックポイントを取得**する。 |
| **VC++ 2015-2022 Redistributable (x64) 必須** | Release 版は `VCRUNTIME140.dll` / `MSVCP140.dll` に依存（`api-ms-win-crt-*` は OS 同梱の UCRT）。`vc_redist.x64.exe` を VM に導入すれば動く。 |
| **MS-IME を残す** | azooKey に切替後に不具合で戻れなくなった場合の保険。標準の Microsoft IME は削除しない。 |

### 拡張セッションの限定例外（C-005）

`compat-test` の C-005（マルチディスプレイ端で候補ウィンドウが画面内にクランプされること。ケース定義の正典は `docs/diagnostics-compat-spec.md` §13.3）に限り、拡張セッションでの実施を認める。

Hyper-V の基本セッションは単一ディスプレイしか持てず、複数モニター構成は拡張セッションの機能である。一方 C-005 の判定材料は候補ウィンドウの表示位置であり、描画側にある。入力経路のリダイレクトが判定を歪める余地は、打鍵結果そのものを判定する他のケースより小さい。

例外はこの 1 ケースに閉じる。同じ拡張セッションで A 系・B 系の打鍵チェックや C-005 以外の compat ケースを実施しない。

**実施前に前提を確認する。** 拡張セッションでは入力がリダイレクトされ、VM 内 TIP の preedit が現れない、または正しく観測できないことがある。その状態では候補ウィンドウも観測できず、C-005 を判定できない。

1. 拡張セッションでメモ帳を開き、azooKey を選択して `nihongo` と打鍵する。
2. 下線付きの preedit が現れることを確認する。
3. preedit が現れない場合は C-005 を `failing-skip` として記録し、実施しない。候補ウィンドウが出ないことを Fail として記録しない。

preedit が出ない状態で得た観測は候補ウィンドウの位置を示さないため、C-005 の合否を表さない。

## VM 構成

本節は検証 VM の構成の正典であり、[`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md)、[`hyper-v-vm-verification-plan.md`](./hyper-v-vm-verification-plan.md)、`scripts/vm-verify-msi.ps1` から参照される。

- **OS**: 配布対象に合わせた Windows 11 の最新 GA ビルド。検証記録に `winver` のビルド番号を残す。
- **世代とリソース**: 第 2 世代、4 vCPU、メモリ 8 GB を起点にする。GGUF を検証する場合はモデルサイズ分を加算する。
- **統合サービス**: PowerShell Direct（`vmicvmsession`）は既定で有効。Guest Service Interface は既定無効だが、`vm-verify-session.ps1 -Prepare` が検証 zip を `Copy-VMFile` で転送するため有効化する。無効のままでは `-Prepare` が非ゼロ終了する。表示名はローカライズされるので、有効化はコンポーネント ID（`6C09BB55-D683-4DA0-8931-C9BF705F6480`）で選ぶ。
- **アカウント**: ローカル管理者を 1 つ用意する（作り方と、使える checkpoint の見分け方は下記「検証用ローカルアカウント」）。ゲスト内自動化（`vm-verify-session.ps1 -Run` と compat runner）を使う VM に限り、自動サインインを設定し、画面ロックとスクリーンセーバーを無効にする（SendInput と UI Automation は対話セッションがロックされていると失敗する）。
- **ランタイム**: `vc_redist.x64.exe`（VC++ 2015-2022 Redistributable x64）を導入したベースラインを作る。
- **checkpoint 運用**: 「クリーン + Redistributable + 上記設定」のベースライン checkpoint を 1 つ維持し、各検証はその上に検証用 checkpoint を取ってから始める。検証後は復元して残骸を持ち越さない。MSI 配布形態を検証する VM では、これとは別に Redistributable 未導入のクリーン checkpoint を維持する（[`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md)「レーン 1」）。ベースラインから始めると、MSI の app-local ランタイム同梱を確かめられない。
- **checkpoint の整理**: 検証の区切りごとに、次の開始点と、人の確認を待つ課題が参照する checkpoint だけを残す。手順は下記「記録と後始末」に従う。
- **セッション種別**: ファイル転送は拡張セッション、IME 検証と打鍵は基本セッション（上記「安全装置」に従う）。C-005 に限る例外は上記「拡張セッションの限定例外（C-005）」が定める。
- **保険**: Microsoft IME を削除しない。

### 検証用ローカルアカウント

ゲスト内自動化に使うアカウントは、Microsoft アカウントではなくローカル管理者 `azkverify` とする。
Microsoft アカウントは PIN でのサインインだけでは PowerShell Direct の認証に通らず、
「Windows Hello サインインのみを許可する」が有効な VM ではサインイン画面にパスワードの選択肢も出ない。

作成は人が行う。

1. ゲストの「ターミナル (管理者)」で作る。パスワードはこの VM だけで使うものを新しく決める。
   入力の再確認は無い。

   ```powershell
   New-LocalUser -Name azkverify -PasswordNeverExpires
   Add-LocalGroupMember -Group Administrators -Member azkverify
   ```

2. サインアウトし、VMConnect の基本セッションで `azkverify` としてサインインする。
3. ホストの SecretManagement に、資格情報を保管する。既にある Secret は上書きしない。

   ```powershell
   Set-Secret -Vault <vault 名> -Name <名前> -Secret (Get-Credential azkverify)
   ```

4. 初回のサインインで開いたスタートや検索の画面を Esc で閉じ、デスクトップを前面にする。
   残っていると対象アプリがフォーカスを取れず、compat の全ケースが `editor-focus-failed` の
   failing-skip になる。
5. サインインしたまま、TIP を登録する前に checkpoint を取る。名前に `azkverify` を含める。
   起動中の checkpoint はサインイン済みの状態を保つので、戻した後のサインインを省ける。

パスワードは英数字だけにする。基本セッションは物理キーの位置で入力を送るため、
ホストが US 配列でゲストが JIS 配列のような組み合わせでは、記号が別の文字になる。

**アカウントの有無は checkpoint ごとに違う。** checkpoint の復元はゲストのユーザーも巻き戻すので、
作成前に取った checkpoint へ戻すと `azkverify` は存在せず、保管した資格情報は使えない。

- 使えるのは、手順 5 の checkpoint とその子孫だけである。戻す前に親子関係を確かめる。

  ```powershell
  Get-VMSnapshot -VMName "<VM名>" | Select-Object Name, ParentSnapshotName, CreationTime
  ```

- 新しい検証は、手順 5 の checkpoint へ戻してから `vm-verify-session.ps1 -Prepare` を実行する。
  `-Prepare` より後にアカウントを作った場合、`-Restore` の既定の復元先にはアカウントが無い。
  `-CheckpointName` で手順 5 の checkpoint を指定する。
- 「資格情報が無効です」が続くときは、戻した checkpoint にアカウントがあるかを先に確かめる。
  認証の失敗を重ねるとアカウントがロックされることがあるので、同じ資格情報で繰り返し試さない。

## 検証フロー（3 層）

本節は `scripts/vm-verify-session.ps1` と [`hyper-v-vm-verification-plan.md`](./hyper-v-vm-verification-plan.md) から参照される。

1 回の検証サイクルを、自動化できる層から人間にしか判断できない層へ 3 層に分ける。

| 層 | 内容 | 実行者 |
|---|---|---|
| **層 1: 自動先行検証** | Release ビルド → `make-vm-verify-package.ps1` → 検証用 checkpoint 取得 → zip 転送 → `verify-bootstrap.ps1 -Json` → `compat_test.exe`（4 target）→ `report.json` とログの回収 → 判定サマリ作成 | エージェント補助可（「エージェントへの委任」） |
| **層 2: 半自動打鍵確認** | 基本セッションでチェックリスト A1〜A8 と B 系を打鍵。ログとスクリーンショットの整理、チェックリスト下書きはエージェントが補助 | 人間 + エージェント |
| **層 3: 人間ゲート** | 候補ウィンドウの見え方、DPI、切替の体感などの視覚判断。チェックリスト確定、Linear への検証メモ、`gate:human-required` の Done 判定。最後に checkpoint 復元 | 人間 |

層 1 で `overallStatus=fail` または `compat_test` の新規 fail が出た場合は、層 2 に進まず修正へ戻る。
層 1 の pass は層 2 と層 3 の合格を意味しない（前段の検証成功を後段の成功に読み替えない）。

## エージェントへの委任

本節は `AGENTS.md`「最優先の安全規則」、[`agent-tooling-setup.md`](./agent-tooling-setup.md)、[`dev-machine-verification.md`](./dev-machine-verification.md)、[`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md)、repo 固有 Skill（`azookey-packaging-release-workflow`、`tsf-tip-development`）、`scripts/vm-verify-session.ps1`、`scripts/vm-verify-msi.ps1` から参照される。

| 任せられる（エージェント） | 人間に残す |
|---|---|
| 検証 zip の生成と鮮度確認 | 委任の対象とする検証 VM の指定と、ゲスト資格情報の用意（[`hyper-v-vm-verification-plan.md`](./hyper-v-vm-verification-plan.md) §6） |
| checkpoint の取得、存在確認、復元、人が承認した対象の削除 | 候補ウィンドウの見え方、DPI、体感などの視覚判断 |
| zip 転送、ログと `report.json` の回収 | チェックリストの確定と合否判定 |
| 検証 VM 内での開発登録（下記の条件を満たす場合） | 検証 VM の外での TIP 登録と、下記の範囲外の操作 |
| バッチの開始と再開、検証 VM 内の User 環境変数の設定（下記の範囲） | 確認待ちの run に `-Run` や再開を行わせるときの run ID の受け渡し |
| `-Json` 結果と report の判定サマリ作成 | `gate:human-required` の Done 判定と Linear への検証メモ |
| チェックリスト下書き、Linear 起票の下書き | 規約改訂の判断 |

`AGENTS.md` は TIP 登録を人間の操作とし、検証専用の Hyper-V VM 内に限ってエージェントへの委任を認める。
VM 内の machine-wide 登録は checkpoint の復元で巻き戻せるためである。
本節は委任の条件と範囲の正典である。

委任の条件は次のとおり。

- 対象は、人間が検証用として指定した、本書「VM 構成」の構成の VM に限る。Hyper-V ホスト、開発機、物理機は対象にしない。開発機で行う実機検証の範囲と手順は [`dev-machine-verification.md`](./dev-machine-verification.md) が定める。
- 登録の前に、復元先の checkpoint（`vm-verify-session.ps1 -Prepare` が取るもの、または本書「VM 構成」のベースライン）が対象 VM にあることを確認する。無ければ登録しない。
- 復元（`-Restore`）は層 3 の人間ゲートが終わってから行い、登録を次の検証へ持ち越さない（本書「検証フロー（3 層）」、[`hyper-v-vm-verification-plan.md`](./hyper-v-vm-verification-plan.md) §6）。層 1 の完了時点では復元しない。人間が確認する登録状態が消えるためである。エージェントが復元するのは、人間が層 3 の完了を伝えた後に限る。バッチの復元にも同じ条件を適用する。
- バッチの run が人の確認待ち（`awaiting_human`、[`../vm-batch-runner-design.md`](../vm-batch-runner-design.md) §5.2）の間、エージェントが `-Run` と再開を実行するのは、人間が run ID を渡したときに限る。

委任の範囲は、開発登録の経路、バッチの開始と再開、検証 VM 内の TIP ログ用の User 環境変数の設定、MSI の導入を挟まない MSI レーンの前後の操作、人が承認した checkpoint の削除に限る。

- 範囲内: 検証 zip を対象とする `vm-verify-session.ps1` の `-Prepare` / `-Run` / `-Restore`、ゲスト内での `verify-bootstrap.ps1`（これが行う VC++ Redistributable の導入を含む）、`register-dev.ps1`、`unregister-dev.ps1` の実行。MSI を渡す `vm-verify-session.ps1` の `-Prepare`（checkpoint の取得と MSI の転送）、`-Collect`（ログの回収）、`-Restore` の実行。MSI の `-Restore` も、人間がレーン 1 の完了を伝えた後に限る。
- 範囲内: バッチ（[`../vm-batch-runner-design.md`](../vm-batch-runner-design.md) が定めるバッチランナー）の開始と再開。検証 VM 内の User 環境変数 `AZOOKEY_LOG` と `AZOOKEY_LOG_LEVEL`（同書 §4.2 の TIP ログの設定）の設定。machine 全体の環境変数と、VM の外の環境変数は含めない。
- 範囲内: 人が対象を名指しで承認した checkpoint の削除。手順は下記「記録と後始末」に従う。承認の無い checkpoint は消さない。
- 範囲外: VM 内であっても、azooKey の MSI / MSIX の導入（`msiexec`）とアンインストール、署名、証明書ストアの変更。これらは人間が実行する。

エージェントの実行結果は先行検証であり、人間ゲートの合格にはならない。
視覚判断、合否判定、Done 判定は、委任の有無にかかわらず人間に残す。

## 成果物の持ち込み方式

**Release ビルドをコピーする方式**を採る。理由:

- Debug ビルド（`windows-debug`）は再頒布不可の Debug CRT（`vcruntime140d.dll` / `msvcp140d.dll` / `ucrtbased.dll`）に依存し、VS 未導入のクリーンな VM では動作しない。
- Release ビルド（`windows-release`）の依存は `VCRUNTIME140.dll` / `MSVCP140.dll` のみで、VC++ Redistributable (x64) で充足できる（配布形態に近い）。
- CMake は CRT を明示設定しておらず既定の動的 `/MD`（Release）/ `/MDd`（Debug）。

Release ビルドでも、`AZOOKEY_LOG=1` を設定すると TIP / Host の JSON Lines ログを取得できる。通常の一次調査ではこの方式を使い、VM 内への開発環境構築は不要である。デバッガ接続や修正後の再ビルドが必要な調査では、末尾の **付録: Debug ビルド + デバッガ方式** を使う。

## ホスト側の準備

```powershell
# リポジトリ直下
cmake --preset windows-release -DAZOOKEY_FETCH_GOOGLETEST=ON
cmake --build --preset windows-release
python dictbuild/build_bundled.py --output build/bundled-dictionaries --cache build/dictionary-sources
python dictbuild/check_bundle.py build/bundled-dictionaries --package pkg/msi/Package.wxs

# VC++ Redistributable を同梱する場合だけ、ローカルの installer を明示する。
.\scripts\make-vm-verify-package.ps1 `
  -Preset windows-release `
  -OutputDirectory .\build\vm-verify-packages `
  -RuntimeInstallerPath C:\path\to\vc_redist.x64.exe `
  -AllowNoModel
```

`make-vm-verify-package.ps1` は preset と CMake cache の build type を照合し、
Ninja dry-run で対象バイナリが最新と確認できた場合だけ zip を生成する。
成果物は `azookey-verify-<commit>-<preset>.zip` と同名の
`.manifest.json` で、zip 内にも `manifest.json` が入る。
出力先は worktree 外、または `.gitignore` 対象の `build/` 配下に置く。
それ以外のリポジトリ内ディレクトリへ出力すると、次回の clean 判定で成果物が
未追跡ファイルとして検出される。

`vc_redist.x64.exe` は自動取得しない。
クリーンな VM へ持ち込む場合は、Microsoft の配布元から別途取得した installer を
`-RuntimeInstallerPath` で明示する。
mock dictionary は `-MockDictionaryPath`、GGUF は `-ModelPath` で追加できる。
上のモデルなしの例では `-AllowNoModel` を明示する。実 GGUF を使う場合は
これを `-ModelPath <GGUF>` に置き換え、llama.cpp 対応 preset をビルドしておく。
生成時に cache の llama.cpp 構成を自動検査する。
生成スクリプトは同じ build directory の `azookey_zenzai_bench.exe` も収集し、
VM 側の bootstrap は manifest から GGUF、bench、mock dictionary を自動検出する。
展開した zip から `register-dev.ps1` を直接実行する場合、bench は Host exe と同じ
ディレクトリから自動で見つかる（`-BenchPath` は不要）。
いずれもローカルファイルだけを収集し、ネットワークには接続しない。
静的辞書2層、lattice_core と `ThirdPartyNotices.txt` は `-BundledDictionaryDirectory`（既定
`build/bundled-dictionaries`）から同梱する。既定ディレクトリが存在しない場合だけ
`-AllowNoDictionary` で省略できる。辞書省略時に実施できないゲートの扱いは
[`human-gate-batch-runbook.md`「セッション前にホスト側で用意するもの」](./human-gate-batch-runbook.md#セッション前にホスト側で用意するもの) に従う。

## 手順

### 操作に共通の条件（lock と未完了の run）

`vm-verify-session.ps1` の `-Prepare` / `-Run` / `-Collect` / `-Restore` は、VM ごとの lock を取り、
VM バッチの未完了の run があれば [`../vm-batch-runner-design.md`](../vm-batch-runner-design.md) §5 と §6 に従う。

- 同じ VM を別のプロセスが操作している間は、どの操作も何もせずに止まる。急いで戻すときは、先にそのプロセスを止める。
- VM と checkpoint の名前にワイルドカード（`*` `?` `[` `]`）は使えない。同じ名前の VM や checkpoint が 2 つ以上あると止まる。
  `-VMId <GUID>` を渡すと、名前が指す VM の ID も照合する。ID は `(Get-VM -Name "<VM名>").Id` で分かる。
  MSI の `-Prepare` では `-VMId` と `-ExpectedSha256` が必須である（[`human-gate-batch-runbook.md`](human-gate-batch-runbook.md)）。
- バッチの run が未完了の VM では、`-Prepare` と `-Collect` は止まる。
- `-Run` は、run が人の確認待ちのときに `-RunId <run ID>` を付けた場合だけ進む。zip はその run のものに限る。
  実行するとその run は再開できなくなる。
- `-Restore` は、run が人の確認待ちのとき、`-RunId <run ID>` か `-DiscardAwaitingRun` を求める。
  復元で、人が確認している登録状態は消える。
- 復元先が run の checkpoint なら run を閉じる。run の開始後に取った checkpoint へ戻した場合は、
  登録が残りうるので run を閉じない。表示される checkpoint の ID へもう一度戻す。
- 未完了の記録が壊れているときは、`-Restore -DiscardAwaitingRun` だけを受け付け、記録のファイルは残す。
  表示されるパスを確かめてから削除する。
- Hyper-V マネージャーなどで戻した後は、`-Restore` をもう一度実行すると未完了の記録が消える。
- lock が権限の不良などで取れないときは、Hyper-V マネージャーで run の checkpoint へ戻せる。

run ID は、バッチの表示と、拒否の表示に出る。エージェントがこれらの指定を付けてよい条件は、
上記「エージェントへの委任」に従う。

### 1. チェックポイントと VM への転送（ホスト側・1 コマンド）

```powershell
# ホスト側。VM は起動しておく。
.\scripts\vm-verify-session.ps1 -Prepare -VMName "<VM名>"
```

チェックポイント取得と zip の転送を通しで行い、転送先の guest パスを出力する。

* **チェックポイント名は自動で決まる**。パッケージの `manifest.json` にある commit と
  preset から `pre-azookey-<preset>-<commit12>` を生成するため、同じパッケージで
  取り直しても同じ名前を指し、別コミットの検証と取り違えない。名前を明示したい場合は
  `-CheckpointName` を渡す。
* パッケージは既定で `build\vm-verify-packages` の最新を選ぶ。明示するなら `-PackagePath`。
* 転送先は既定で `C:\azookey-verify`。変えるなら `-GuestDestination`。
* **同名のチェックポイントが既にある場合は停止する**。前回の検証で VM が汚れている
  可能性があり、その状態を「検証前」として保存すると基準を失うため。`-Restore` で
  戻すか、`Remove-VMSnapshot` で消してからやり直す。

転送は `Copy-VMFile` を使うため、VM 側で **Guest Service Interface** が有効である必要が
ある。無効な場合はスクリプトが有効化コマンドと代替経路を案内して**非ゼロ終了する**
（黙って転送をスキップしない）。

統合サービスの有効・無効と DVD の割り当ては checkpoint ごとに保存される。
Guest Service Interface が無効だった時点の checkpoint へ戻すと、再び無効になる。
有効化した後に、以後の復元先として使う checkpoint を取り直しておく。

起動中に取った checkpoint は、DVD に割り当てたメディアの参照も保存状態に持つ。
参照先の ISO を削除していると、その checkpoint へ戻した後の起動が
「アタッチメントが見つからない」で失敗し、保存状態のままでは DVD を外せない。
現行 VM の保存状態を `Remove-VMSavedState` で破棄し、`Set-VMDvdDrive -Path $null` で
外してから起動する。checkpoint 側の保存状態は残るが、起動は電源断後の起動と同じになる。
DVD を外した状態で checkpoint を取り直しておくと、次からはこの対処が要らない。

### 2. 転送できない場合の代替経路

Guest Service Interface が使えない VM では、手順 1 が停止する。その場合は zip を手で
持ち込む。

* VMConnect を拡張セッションで開き、生成した zip を VM の `C:\azookey-verify\` へコピーする
* または、ホストのフォルダ共有経由でコピーする

いずれの場合も、チェックポイントが取得済みかを
`Get-VMSnapshot -VMName "<VM名>"` で確認する。取得されていなければ手で取る。

### 3. bootstrap と事前確認（VM・対話ユーザーの PowerShell）

転送した zip を guest 側で展開してから実行する。手順 1 の出力も、この後の入力検証を
**基本セッション**で行うことを再掲する（切り替えは対話操作のため自動化しない）。

```powershell
cd C:\azookey-verify
powershell -ExecutionPolicy Bypass -File .\verify-bootstrap.ps1 `
  -CheckpointConfirmed

# 機械可読な結果が必要な場合
powershell -ExecutionPolicy Bypass -File .\verify-bootstrap.ps1 `
  -Json `
  -CheckpointConfirmed
```

- bootstrap は同梱時だけ VC++ Redistributable を
  `/install /quiet /norestart` で導入し、TIP 登録と per-user host pipe を確認する。
- bootstrap 自体は対話ユーザーの通常 PowerShell で実行する。
  VC++ Redistributable と machine-wide TIP 登録が必要な箇所だけ UAC で昇格するため、
  HKCU の自動起動設定と per-user pipe は対話ユーザーに紐づく。
- 期待する DLL が登録済みなら `register-dev.ps1` を再実行しない。
  pipe が存在する場合は、`GetNamedPipeServerProcessId` で serving 中 Host の PID を特定し、
  その実行ファイルパスと SHA-256 を同梱 Host および `manifest.json` の
  `inference-host` と照合する。両方が一致すれば
  既存 Host を再利用し、
  不一致なら既存 supervisor と Host を停止して同梱 Host で再起動する。
  `-Json` の `hostBinary.status` は `reused` / `restarted` / `started` /
  `unverified` / `not_applicable` を返す。実行ファイルパスや hash を取得できない場合は
  黙って再利用せず warning とし、`hostBinary.reason` に理由を記録する。
- manifest に mock dictionary または GGUF が含まれる場合は bootstrap が自動で host
  引数へ渡す。別ファイルを使う場合だけ `-MockDictionaryPath` または `-ModelPath` を
  明示する。
- `overallStatus=fail` は実機検証へ進まない。
  `warning` は checkpoint または DebugView の手動確認が残っている状態である。
- `-CheckpointConfirmed` は checkpoint を作成するオプションではない。
  ホスト側で取得済みと確認した事実だけを bootstrap へ渡す。

#### ホストからの一括実行（`-Run`）

手順 3 と `compat_test.exe` の実行は、ホスト側から 1 コマンドでも実行できる。
パッケージは `make-vm-verify-package.ps1 -IncludeCompat` で生成しておく。

```powershell
# ホスト側。手順 1 の後に実行する。資格情報は対話で入力する。
.\scripts\vm-verify-session.ps1 -Run -VMName "<VM名>"

# SecretManagement に PSCredential として保管した資格情報を使う場合
.\scripts\vm-verify-session.ps1 -Run -VMName "<VM名>" -Credential (Get-Secret -Name "<名前>")
```

- ゲストを変える前に、前の実行がゲストに残っていないこと（`azooKey-vm-verify-*` と `azooKey-vm-batch-*` の
  タスク、`compat_test.exe`、`azookey_diag.exe`、`verify-bootstrap.ps1` か `interactive-runner.ps1` を実行中のプロセス）と、バッチの印を確かめる。
  残っているか、確かめられない場合は、見つけたものを表示して止まる。自動では何も止めない。
  実行が終わるのを待つか、復元する。終わったタスクの登録だけが残っているときは、人がその登録を消す。
  バッチの記録が無いホストで、ゲストに印がある場合も止まる。`-Restore` で戻してから使う。
- 前提は、手順 1 の checkpoint があること、ゲストのコンソール（VMConnect の基本セッション）に
  ローカル管理者がサインインしていてロックされていないこと、資格情報がそのユーザーのものであること。
  いずれかを満たさない場合は理由を出して非ゼロ終了する。
- ゲストのユーザーが Microsoft アカウントの場合、資格情報のユーザー名は `MicrosoftAccount\<メールアドレス>`、
  パスワードはそのアカウントのパスワードである（サインインに使う PIN では認証できない）。
  PIN でしかサインインしていない間は、パスワードが正しくても「資格情報が無効です」になる。
  ローカルアカウントなら `<コンピューター名>\<ユーザー名>` か `.\<ユーザー名>` を使う。
- checkpoint へ戻した直後は、資格情報が正しくても PowerShell Direct が十数秒
  「資格情報が無効です」を返すことがある。少し待ってから接続し直す。
  続く場合は、上記「検証用ローカルアカウント」に従い、その checkpoint にアカウントがあるかを確かめる。
- checkpoint へ戻した結果、コンソールが未サインインやロック画面になることがある。
  サインインは人が VMConnect で行う。
- PowerShell Direct のセッションで zip を展開し、`verify-bootstrap.ps1 -Json -CheckpointConfirmed`
  を実行する。VC++ Redistributable の導入と TIP の machine-wide 登録はここで済む。
  `overallStatus=fail` なら compat へ進まない。
- PowerShell Direct のセッションは Session 0 にあり、そこで起動した Host には対話セッションの
  TIP が接続できない。そのため bootstrap が Session 0 で起動した supervisor と Host を停止する。
- 続いてコンソールユーザーの非昇格スケジュールタスク（LogonType Interactive。パスワードを保存しない）
  で bootstrap を再実行し、Host を対話セッションで起動する。Host がそのセッションにあることを
  確認してから、同梱の `targets/*.json` ごとに `compat_test.exe` を実行する。
- `compat_test.exe` は azooKey を選択しないため、compat の前にコンソールユーザーの日本語の
  入力方式へ azooKey を追加し、既定の入力方式（`Set-WinDefaultInputMethodOverride`）にする。
  既定の変更はサインイン済みのセッションの現在の入力方式を切り替えないため、同じ対話タスクで
  TSF の `ITfInputProcessorProfileMgr::ActivateProfile`（`TF_IPPMF_FORSESSION`）を呼び、
  デスクトップ全体の入力方式を azooKey にする。その後に読み戻した有効なキーボードプロファイルを
  `interactive-status.json` の `activeInputMethod` に記録する。azooKey でなければ compat を実行せず、
  その値を理由に含めて非ゼロ終了する。
  Microsoft IME は削除しない。この設定もチェックポイントの復元で元に戻る。
- compat の前に、同じ対話タスクで `azookey_diag.exe --json` を実行し、`azookey-diag.json` へ保存する。
  C-010 と C-013 は Host を止めるため、compat の後では bootstrap 直後の状態を表さない。
  diag が失敗しても compat は続け、ホスト側に警告を出す。
- 成果物（bootstrap の JSON と警告・エラーのログ、`azookey-diag.json`、`compat-report-<target>/`、
  各 target のログ、`%LOCALAPPDATA%\azooKey\logs`）は `build\vm-verify-results\<パッケージ名>-<UTC 時刻>\` へ回収する。
  回収先は `-ResultsDirectory` で変えられる。
- `compat_test.exe` の fail、report の欠落、タイムアウト（既定 45 分、`-TimeoutMinutes`）は非ゼロ終了にする。
  failing-skip だけの場合は成功として終わるが、各 `report.md` の failing-skip は人が確認する。
- `-CompatCases` と `-CompatSkip` は、target ごとにその target が持つ ID へ絞り、`compat_test.exe` の
  `--cases` / `--skip` へ渡す（`C-001,C-004` のようなカンマ区切りか配列で指定する）。形式が `C-NNN` で
  ない値はゲストへ接続する前に拒否する。どの target にも無い ID と、どの target にも実行するケースが
  残らない選択は、bootstrap の前に拒否する。一部の target にだけ無い ID はその target で落とし、
  実行するケースが残らない target は起動しない。どちらも出力と `interactive-status.json`
  （`droppedCases`、`skippedTargets`）に残る。部分実行の結果は、target ごとの出力に未実行のケースを併記する。
  C-013 は Host を一時停止し、C-010 は終了するため、手順 4 の打鍵確認と組み合わせる
  場合は実行を分ける。どちらかだけの実行では前提の C-001 が自動で追加される。
  分ける順序（Host を停止しないケースの先行実行、打鍵確認、C-013、C-010）と `-Run` のコマンド例、
  表示スケールを変える順序は [`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md)「レーン 2」が正典である。

  C-013 の実行では対話タスクが TIP の info ログを有効にする。それより前から Edge、Chrome、VS Code の
  プロセスが常駐していると、対話タスクで設定した TIP ログ環境変数は既存プロセスに届かない。
  C-013 の結果が `tip-info-log-not-confirmed-for-target` の failing-skip なら、未保存の作業を
  確認して対象アプリの全プロセスを人手で終了し、C-013 を再実行する。

  C-006 はゲストの表示スケール 150% を前提とする（`docs/diagnostics-compat-spec.md` §13.3）。
  表示スケールを変えずに回す場合は、先行実行の `-CompatSkip C-013,C-010` に C-006 も加える。

- `-Run` は TIP 登録を含む。エージェントが実行してよいのは、
  本書「エージェントへの委任」の委任条件を満たす検証 VM に対してだけである。
  結果は層 1 の先行検証であり、手順 4 の基本セッションでの確認と人間ゲートを置き換えない。

### 4. 実機検証（★基本セッションに切替えて）

VMConnect を基本セッションに切替（拡張セッションをオフ）。メモ帳で打鍵する。

確認項目そのものは [`tip-manual-verification-checklist.md`](./tip-manual-verification-checklist.md)
の A（コア動線 A1〜A8）と B（拡張・回帰確認 B1〜B7）が正典であり、本書には再掲しない。
チェックリストを開いて上から実施し、記入したものを対象の課題へコメントする。

詳細ログが必要な場合は、検証前に `AZOOKEY_LOG` と `AZOOKEY_LOG_LEVEL` を設定してから
Host と検証対象アプリを起動し直す。環境変数の設定、出力先、ローテーション、取得後の
削除手順は [`../debugging.md`](../debugging.md)「ログ収集」を参照する。

Windows 11 のメモ帳や Edge は、起動したプロセスの環境変数を引き継がずに起動されることがある。
TIP のログを取るときは、User 環境変数として設定する。設定は対話セッションの中で行い、
変更の通知を explorer に届ける（PowerShell Direct のセッションで設定すると通知が届かない）。
そのうえで対象アプリを全プロセス終了してから起動し直す。Edge はウィンドウを閉じても
バックグラウンドのプロセスが残る。

ホストのキーボードとゲストの配列が違う場合（ホストが US 配列、ゲストが JIS 配列など）、
基本セッションは物理キーの位置で入力を送るため、`@`、括弧、引用符などの記号が別の文字として届く。
記号の入力を伴う確認は、ゲストと同じ配列のキーボードで行うか、ゲストの対話セッションで
仮想キーを合成して行い、どちらで行ったかを記録する。ホストに無いキー（変換、半角/全角）も同じ扱いにする。

> ⚠️ **変換能力の前提**: 検証パッケージを `make-vm-verify-package.ps1` の
> `-AllowNoModel` を明示して GGUF / mock dictionary を指定しなくても、同梱辞書2層は
> Host が読み込み、候補へ合流する。`static_dictionary_load` の両層のロード結果を記録する。
> `-AllowNoDictionary` で辞書も省略した場合は、`SimpleConverter` の組込辞書
> （わたし / にほん / とうきょう 等＋学習語）へのフォールバックとなり、辞書外の語は漢字に変換されない。
> 判定の扱いは tip-manual-verification-checklist.md の同じ注記
> （コア A5 は組込辞書語、辞書外語は任意の A5-opt）に従う。実 GGUF モデルの登録手順は
> `README.md`、計測ゲートは `docs/zenzai-gpu-route.md`「計測ゲート」を参照。

### 5. 記録と後始末

本節は検証 VM の後始末の正典であり、[`tip-manual-verification-checklist.md`](./tip-manual-verification-checklist.md)「後始末」、
[`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md)「中止条件と後始末」、本書の付録から参照される。

- **記録**: `winver` で OS ビルドを控え、手順・結果・スクショを**対象の課題にコメント**する。
- **後始末（どちらか）**:
  - クリーンに戻す（推奨）: チェックポイントに復元
    ```powershell
    # ホスト側。手順 1 と同じ規則でチェックポイント名を解決する。
    .\scripts\vm-verify-session.ps1 -Restore -VMName "<VM名>"
    ```
    対象のチェックポイントが存在しない場合は、名前を表示して非ゼロ終了する。
    別名で取った場合は `-CheckpointName` を渡す。
    バッチの run が人の確認待ちなら、`-RunId <run ID>` を付ける（「操作に共通の条件」）。
  - スクリプトで解除（バッチの run には使えない。印が残るので、バッチの後始末は復元に限る）:
    ```powershell
    Stop-Process -Name azookey_inference_host -Force -ErrorAction SilentlyContinue
    powershell -ExecutionPolicy Bypass -File .\unregister-dev.ps1 -TipDllPath .\azookey_tsf_tip.dll
    ```
    `unregister-dev.ps1` は HKCU の host 自動起動解除 + `regsvr32 /u`（`DllUnregisterServer`）+ HKLM CLSID / `CTF\TIP`（native / WOW6432Node 両方）の残骸削除を行う。

- **checkpoint の整理**: 検証の区切りで、次の順に行う。
  1. `Get-VMSnapshot` の一覧と親子関係を、課題のコメントと検証の記録に照らし、残すものを決める。
     残すのは、MSI 用のクリーンな状態、サインイン済みで TIP 未登録の基準、続ける版の登録済みの状態、
     人の確認を待つ課題が名指しする状態である。
  2. 作業中の状態を退避した checkpoint は、中に固有のファイルが無いかを確かめてから消す。
     Microsoft アカウントでサインインした状態には、OneDrive の個人のファイルが同期されていることがある。
     その状態で起動すると同期も動くので、`Disconnect-VMNetworkAdapter` で通信を切ってから起動する。
     中を確かめられないとき、個人のファイルがあるときは、消す前に人へ確認する。
  3. `Remove-VMSnapshot` で 1 つずつ名指しで消す。子孫ごと消すオプションは使わない。
     子孫がある checkpoint を消すと差分は子へ統合され、その時点へ戻る手段だけが無くなる。
     枝の末端の checkpoint を消すと、その差分も失われ、元に戻せない。
  4. 残した checkpoint の一覧を確かめ、消した名前を参照する記録を直す。

## VM バッチ（`vm-batch.ps1`）

機械で判定できるケースを続けて実行し、途中で止まっても続きから再開するときは `scripts/vm-batch.ps1` を使う。
動作の定義は [`../vm-batch-runner-design.md`](../vm-batch-runner-design.md) が正典である。
エージェントが実行できる条件は、上記「エージェントへの委任」に従う。結果は層 1 の先行検証で、Human Gate の合否にはしない。

### 前提

- ホストの PowerShell を管理者として開く。
- 検証 zip と、作ったときに控えた SHA-256 がある。`compat` か `scenario` のケースを流す場合は、`make-vm-verify-package.ps1 -IncludeCompat` で作る。
- VM は run の checkpoint を直接の親にして起動し、ローカル管理者が基本セッションでサインインしている。TIP は未登録とする。
- 計画の JSON がある。キーは設計書 §3.2 と `scripts/vm-batch-plan.ps1` が、使えるケース ID と期待値は `scripts/vm-batch-catalog.ps1` が定める。

### 計画の例

計画の書き方の例である。`issues`、`gates`、`machine_ref` は実施する課題と VM に合わせて書き換える。

```json
{
  "schema_version": 1,
  "target": "notepad",
  "issues": ["DEV-2604"],
  "requirements": ["M50"],
  "gates": ["DEV-2604"],
  "machine_ref": "vm-reference-1",
  "cases": [
    { "id": "diag", "kind": "diag", "time_limit_seconds": 300, "side_effects": [], "fixture": null },
    {
      "id": "scenario.nihongo", "kind": "scenario", "time_limit_seconds": 300, "side_effects": [], "fixture": null,
      "keys": "n i h o n g o Space Enter", "expected": "日本語", "tip_events": ["conversion_selected"]
    },
    { "id": "C-001", "kind": "compat", "time_limit_seconds": 300, "side_effects": [], "fixture": null },
    { "id": "C-002", "kind": "compat", "time_limit_seconds": 300, "side_effects": [], "fixture": null },
    { "id": "human.candidate-window", "kind": "human", "time_limit_seconds": 300, "side_effects": [], "fixture": null }
  ]
}
```

### 開始、再開、復元

```powershell
# 開始。資格情報は対話で入力する。-Credential で PSCredential を渡すこともできる。
.\scripts\vm-batch.ps1 -Start -VMName "<VM名>" -VMId <GUID> -CheckpointName "<checkpoint 名>" `
  -PackagePath <zip> -PackageSha256 <SHA-256> -PlanPath <plan.json>

# 再開。開始と同じ指定に run ID を足す。
.\scripts\vm-batch.ps1 -Resume -RunId <run ID> -VMName "<VM名>" -VMId <GUID> -CheckpointName "<checkpoint 名>" `
  -PackagePath <zip> -PackageSha256 <SHA-256> -PlanPath <plan.json>

# 復元。人が層 3 の完了を伝えた後に実行する。
.\scripts\vm-batch.ps1 -Restore -VMName "<VM名>" -VMId <GUID> -RunId <run ID>
```

- 開始と再開は、人の確認待ちに入ると `awaiting-human` を返して終わる。それ以外の結果はエラーになり、理由を表示する。
  準備や開始前の確認に失敗して残りのケースが `blocked` になった場合も `awaiting-human` になるので、ケースの状態を確かめる。
- ケースの成果物は `build\vm-verify-results\<run ID>\` に置く。記録は `%ProgramData%\azookey-vm-verify\` の下に置き、共有しない。
- 人の確認待ちの間は TIP が登録されたままである。`scenario` を含む計画では TIP ログの設定も残り、打鍵した内容がログに入る。
- 共有用の証跡 JSON は、復元の後に `scripts/vm-batch-export-evidence.ps1` で作る（設計書 §8.4）。

### 止まったとき

- 再開と復元に使う run ID は、開始したときの `Run <run ID>` の表示にある。表示が残っていないときは、同じ VM で
  `-Start` を実行すると、拒否の表示に出る。
- 実行中に `Ctrl+C` を押すと、実行中のケースを `interrupted` にして人の確認待ちに入り、この run がゲストで起動したものを止める。止められないという表示が出たら、そのケースの上限時間まで打鍵が続きうるので、VM の画面を見る。止める処理が戻らないときはプロセスを終了する。記録と段階は、その前に書き終えている。この run が起動したと示せないプロセスとタスクは、止めずに表示するので、VM の画面で確かめる。
- ウィンドウを閉じる、プロセスを終了するといった止め方では、記録は実行中のまま残る。`-Resume` で続けるか、`-Restore` で戻す。
- ゲストが応答しないと、セッションの作成、ゲストの関数の呼び出し、ファイルの転送が戻らないことがある。`Ctrl+C` で止まらなければプロセスを終了し、VM の状態を確かめてから再開か復元をする。
- `timeout` の後は、対象アプリの一時文書が開いたまま残ることが多い。ゲストで閉じてから再開する。
- 準備の途中で止まった run は再開できない。復元して新しい run を始める。

## トラブルシュート

| 症状 | 原因・対処 |
|---|---|
| azooKey が言語一覧に出ない | `azookey_diag.exe --json` で D-001〜D-003 を確認する。`error` の場合は管理者 PowerShell で `azookey_diag.exe --repair` を実行する。`permission_denied` は非昇格で実行した状態、互換 DLL が見つからない場合は `register-dev.ps1 -TipDllPath <path>` または MSIX 修復が必要な状態を示す。`--repair` は AppContainer ACL を付与しないため、UWP または Microsoft Store アプリを検証する前に `register-dev.ps1 -TipDllPath <path>` を実行する。 |
| preedit は出るが候補が出ない | host 未起動。`Get-Process azookey_inference_host` → 無ければ手動 `--pipe` 起動（付録の手順 3）。 |
| `logs/` が作成されない、または診断 ZIP にログがない | `azookey_diag.exe --json` で D-013 を確認する。`error` の場合は `azookey_diag.exe --repair` で `%LOCALAPPDATA%\azooKey\logs\` を作成し、再診断結果を確認する。 |
| 入力が変・日本語に切替わらない | 拡張セッションのままになっている可能性 → 基本セッションへ（手順 4）。 |
| PowerShell Direct から実行した CLI が `failed to connect to running host` を返す | PowerShell Direct のセッションは Session 0 にあり、対話セッションで動く Host の per-user pipe に接続できない。Host 経由の操作は、コンソールユーザーのスケジュールタスク（LogonType Interactive）から実行する。 |
| UI Automation で Edge のウィンドウとツールバーは見えるが、ページの中の要素が見つからない | ゲストの画面が消灯していると、Edge がページの中身を UI Automation に出さないことがある。対話セッションでマウスを少し動かす入力を送って画面を起こし、やり直す。 |
| 同じ版の TIP なのに、試した結果が回ごとに変わる | 時間切れで止まった前の回のプロセス（試験用アプリ、測定スクリプト）が残り、同じファイルや対象を触っている可能性がある。自分が起動したプロセスの残りを確かめてから測り直す。 |
| 異常系で対象アプリが固まる | CommitObservation の応答待ちは期限付きであり（`tsf-tip/src/TextService.cpp` の `WaitForIpcResponseOrStop`）、再送は `kMaxCommitObservationSendAttempts` で打ち切る。Host の強制終了や無応答で対象アプリが固まった場合は、[`windows-diagnostics-playbook.md`](./windows-diagnostics-playbook.md)「Hang の再現と採取」で dump を採取し、対象の課題へ記録する。 |

## 付録: Debug ビルド + デバッガ方式（VM に開発環境がある場合）

VM に開発環境（VS2022・CMake・Ninja・Windows SDK・git）が揃っている場合は、リポジトリを取得して
**Debug ビルド**を行い、デバッガ接続や修正後の再ビルドを VM 内で繰り返せる。
Release の opt-in ファイルログで不足する場合に使う。

### ログの出力先

TIP / Host の出力先、環境変数、Debug ビルドでの `OutputDebugStringA` 併用、Host の
stderr は [`../debugging.md`](../debugging.md)「ログ収集」が正典。本方式で増えるのは、
host をコンソールで起動して stderr をその場で読めることと、DebugView で TIP の
イベントを流し見できることの 2 点である。

TIP のイベント例: `ipc_connected` / `ipc_handshake_rejected` /
`ipc_query_timeout` / `ipc_worker_stopped`。

### 手順

0. 検証前にチェックポイント取得。コマンドは **"Developer PowerShell for VS 2022"** から実行（`cl` / `ninja` / `cmake` が PATH に乗る）。

1. Git 取得（private リポジトリなら `gh auth login` か PAT で認証）:
   ```powershell
   cd C:\dev
   git clone https://github.com/dolquis/azooKey-Desktop.git
   cd azooKey-Desktop
   git checkout <検証したいブランチ>
   ```

2. Debug ビルド（Debug CRT は VS が供給するため Redist 不要）:
   ```powershell
   cmake --preset windows-debug -DAZOOKEY_FETCH_GOOGLETEST=ON
   cmake --build --preset windows-debug
   ```

3. host を**コンソールで**起動（ログを見るため。このウィンドウは閉じない）:
   ```powershell
   .\build\windows-debug\inference-host\azookey_inference_host.exe --pipe --backend cpu
   # 永続ログも欲しい場合: ... --pipe --backend cpu 2> host.log
   ```

4. TIP 登録（別の管理者 PowerShell）:
   ```powershell
   cd C:\dev\azooKey-Desktop
   .\scripts\register-dev.ps1
   ```
   - **Debug 方式は `register-dev.ps1` の既定パスがそのまま `build\windows-debug\…` を指す**ため、`-TipDllPath` / `-HostExePath` の明示は不要（Release 方式と対照的）。
   - 手順3で host を先に起動済みなら、`register-dev.ps1` は per-user pipe を probe して既起動を検知し、二重起動しない。

5. TIP ログを DebugView でキャプチャ:
   - VM に [DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview) を入れ、**管理者で起動 → Capture → "Capture Global Win32"**（TIP は各アプリのプロセス内で動くため Global 推奨）。
   - フィルタに `[azooKey TIP]`。

6. 検証（★基本セッション）: [`tip-manual-verification-checklist.md`](./tip-manual-verification-checklist.md) を実施し、DebugView（TIP）とコンソール（host）を突き合わせて IPC 往復を確認。

7. 後始末: 本編の手順 5「記録と後始末」に従う。スクリプトで解除する場合、Debug 方式では `.\scripts\unregister-dev.ps1` を `-TipDllPath` なしで実行する。

### Release 方式との使い分け

| | Debug + 開発環境 | Release + zip コピー |
|---|---|---|
| TIP / Host ファイルログ | opt-inで出る | opt-inで出る |
| DebugView | TIPイベントが出る | 出ない |
| host stderr | 出る | 出る |
| デバッガ・再ビルド | 回しやすい | ホスト再ビルド要 |
| 開発環境 | 必要 | 不要（Redist のみ） |
| 向き | デバッガを使う調査 | 配布形態の動作確認と一次調査 |

`OutputDebugString` はファイルに残らない。永続ログは `AZOOKEY_LOG=1` で取得する。

## 技術根拠（確認済み）

- Release 成果物の実依存（`dumpbin /dependents`）: `VCRUNTIME140.dll`, `MSVCP140.dll`, `api-ms-win-crt-*`, `ole32`, `KERNEL32`, `USER32`。Debug CRT（`*d.dll`）依存なし。
- `windows-release` ビルド・`ctest`（登録 smoke は管理者権限が要るため skip）はホストで緑を確認済み。
- TIP CLSID: `{71EE04FA-B35D-4EB8-87A1-582D44A9A58C}`。
