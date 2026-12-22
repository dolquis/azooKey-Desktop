# azooKey-Desktop Windows ポート: 開発計画・マイルストーンロードマップ

本書は Windows 版 azooKey-Desktop の**唯一の開発計画ドキュメント**。
v1.0 までの実行計画（Phase 1〜4）と、v1.0 以降のマイルストーン定義
（Phase 5〜7・追加機能）・受け入れ条件・依存関係を一本化して
管理する。前提となる方針・構成は以下を参照:

- `docs/windows-port-asset-audit.md`: 既存 macOS 資産の流用可否棚卸し
- `docs/windows-tsf-host-architecture.md`: TSF TIP + Inference Host 分離設計

本書はそれらを前提に、「何をどの順で」「何をもって完了とするか」を定める。

> **状態・進捗の正典は Linear。** 各マイルストーンの進捗・状態・優先度・担当は Linear
> （team `Dev` / project「azooKey Desktop / Windows IME MVP」）を正典とする。本書は構造・
> マイルストーン定義・依存関係・受け入れ条件の「定義」・リスクの正典であり、
> 完了状態（✅/🚧/⚠️）・進捗・残りの作業は持たない。運用は `docs/linear-conventions.md` を参照。

各マイルストーンの受け入れ条件の文言は本書が正典である。各 spec の受け入れ条件節は本書の該当 M を
指すリンクだけを持つ。測定方法とテスト名は、各 M の「参照仕様」に挙げた spec と
`docs/test-inventory.md` が持つ。

## 全体目標

- **MVP**: Windows 10/11 上で TSF 経由のローマ字入力 → かな漢字変換 → 確定までの
  最小フローが動作する IME。未署名 MSI の評価配布であり、一般利用者向けの正式リリースではない
  （`docs/sideload-packaging-spec.md` §0.1）。
- **v1.0**: MVP に TIP バイナリ署名（M29）を加えた正式リリース。署名は入力対象にかかわらず
  v1.0 のリリースゲートである（同 §0.1）。
- **配布形態**: MVP は未署名 MSI（**per-machine・要昇格**。TIP 登録が HKLM `DllRegisterServer` のため）、MS Store は MSIX（ユーザースコープ・MS 再署名）。配布方針は `docs/sideload-packaging-spec.md` §0。
- **コア方針**: TIP (in-proc COM DLL) はキー処理と UI のみ担当し、推論・学習は
  Named Pipe 経由で `inference-host` (per-user 常駐 EXE) に委譲する。
- **開発方針**: **変換品質**と**個人の癖に合わせた変換**を改善する。判断の基準は、候補の選び直しや打ち直しが減り、意図した表記で確定できるかどうかである。
  - 共通の評価では、日常文・同音異義語・日英混在・専門語を分ける。モデルがある場合とない場合のそれぞれで、第一候補、誤補正、修正操作、応答時間を比べる。打鍵の欠落や重複は、平均値とは分けて扱う。
  - 個人ごとの評価では、本人が選んだ表記が再び出るかと、別の文脈で不要な学習が働かないかを確かめる。履歴を使うかどうかは本人の選択に委ね、履歴は端末内で扱う。個人の入力を共通の評価データに混ぜない。
  - 新しい機能の提案には、改善したい入力例、変更前との比較方法、悪化させてはいけない例を添える。二つの目標への寄与を説明できない機能拡張は見送る。入力の信頼性、アクセシビリティ、プライバシーの確保は前提とする。

## ソース構成

| ディレクトリ        | 役割                                                     | 概要（構成・主な実装単位）                   |
|---------------------|----------------------------------------------------------|---------------------------------------------|
| `core/`             | OS 非依存の変換コア（C++）                               | `RomajiKanaConverter` / `SimpleConverter` / `IConverter`（tests あり） |
| `ipc/`              | Named Pipe 上の JSON + length-prefix プロトコル          | `MessageType` 定義・主要 Payload・Named Pipe（tests あり） |
| `learning/`         | 頻度 + 時間減衰の再ランキング永続化                      | `LearningStore` / `Reranker` / `UserDictionary`（tests あり） |
| `inference-host/`   | 常駐 EXE。モデル推論・候補生成・学習集約                 | `InferenceEngine` / `Dispatcher` / `RequestScheduler` / `main.cpp`。モデルロード境界は M8 で扱う |
| `tsf-tip/`          | TIP 本体 (COM DLL)                                       | COM 登録・Composition・候補 UI・確定・Cancel（M1〜M10 の範囲） |
| `bench/`            | パフォーマンス計測                                       | `azookey_bench` / `azookey_zenzai_bench` / `azookey_nll_bench` と変換品質評価 |
| `settings/`         | 設定の JSON Schema と既定値サンプル                      | `mvp-settings.schema.json` / `model-catalog.schema.json`（TIP・Host・設定アプリの共通正典）/ `default-model-catalog.json`（Host にビルド時に埋め込む既定の model catalog） |
| `settings-app/`     | WinUI 3 設定アプリ（MSBuild ビルド）                     | `SettingsDocument` / `SettingsIpcClient` / `LaunchArguments`（tests あり） |
| `diagnostics/`      | 登録・pipe・ログの診断ツール                             | `azookey_diagnostics` ライブラリと `azookey_diag` CLI（tests あり） |
| `compat-test/`      | アプリ互換性テストハーネス                               | `compat_test` ランナーと `compat-test/cases/` の C 番号のケース（tests あり） |
| `dictbuild/`        | オフライン辞書ビルダ（Python）と辞書ランタイムのテスト   | `dictbuild.py` と `dictionary_tests`。配布物には非同梱 |
| `pkg/`              | MSI / MSIX パッケージング資産                            | WiX 定義・AppxManifest・パッケージ生成スクリプト |
| `scripts/`          | 開発・検証・文書検査のスクリプト                         | TIP 登録/解除・診断・VM 検証パッケージ生成の PowerShell と、文書・テスト一覧の Python 検査 |
| `legacy/Core/` (Swift) | macOS 版の仕様参照源                                  | 移植対象ではなく仕様参照のみ（`legacy/` に保全・未保守） |

## マイルストーン

依存関係は、全マイルストーンを 1 つにまとめた図を「Phase 5〜7 の依存関係と実行順」に置く
（矢印は「→ が前提」。M 番号順がそのまま実行順を意味するわけではない）。各 M の前提は各節の
「前提」が正典で、図はそれを写した参考図である。図と「前提」が食い違うときは「前提」に従う（DEV-1970）。
章と M 番号の対応は次のとおり。

| 章 | M |
|---|---|
| マイルストーン（MVP） | M0〜M12 |
| Phase 5: レガシー parity 復元 | M13〜M19 |
| Phase 6: Windows 特化 | M20〜M27 |
| Phase 7: 配布・パッケージング | M28〜M34 |
| 追加機能マイルストーン | M35 / M36（M36-A・M36-B）/ M48 / M58〜M64 / M66 / M67 / M68 / M69 / M70 / M72 / M73 / M75 |
| 開発基盤・品質強化トラック | M37〜M44 / M47 / M50 / M51 |
| プライバシー / モデル管理 / 学習データ UI トラック | M45 / M46 / M49 |
| 変換品質トラック | M52〜M57 / M65 / M71 / M74 |

### M0: 廃止資産の削除

- **目的**: 旧 `ime-tsf/` ディレクトリを削除し、現行の `tsf-tip/` のみが
  ビルド対象になっている状態を明示化。
- **前提**: なし
- **変更対象**: `ime-tsf/` 8 ファイルを削除。
- **受け入れ条件**:
  - `ime-tsf` への参照がリポジトリ全体に残らない
  - ルート `CMakeLists.txt` のサブディレクトリが現行構成と一致

### M1: IPC ハンドシェイク疎通

- **目的**: TIP と Host 間で Named Pipe を確立し `Handshake` + `Ping` が
  往復するところまで到達。
- **前提**: M0
- **変更対象**: `ipc/`, `inference-host/src/main.cpp`, `tsf-tip/src/TextService.cpp`
- **受け入れ条件**:
  - `ipc/tests` に Handshake/Ping のラウンドトリップ単体テストが通る
  - TIP 側 NamedPipeClient（TIP-client 経路）のテストが CTest に統合される
- **補足**:
  - **実装範囲**:
    - Named Pipe サーバ (Host) / クライアント (TIP) 実装（DACL・長さプリフィックスフレーミング）
    - `Handshake(version, capabilities)` と `Ping`/`Health` のメッセージ実装
    - バージョン不一致時の切断ポリシー

### M2: TIP 登録と最小キーボード活性化

- **目的**: Windows 側に TIP として登録され、IME バーから選択でき、
  キーイベントが TIP に届く。
- **前提**: M1
- **変更対象**: `tsf-tip/src/DllMain.cpp`、`scripts/register-dev.ps1`、`scripts/unregister-dev.ps1`
- **受け入れ条件**:
  - 開発機にビルド成果物をインストールして言語切替で azooKey が選べる
  - キー押下が `ITfKeyEventSink::OnKeyDown` まで到達することをログで確認できる
  - `regsvr32` 単体（管理者）で CLSID + TSF プロファイル + キーボードカテゴリが登録されること
- **補足**:
  - **実装範囲**:
    - `regsvr32` / インストーラ向けの自己登録ロジック（machine-wide HKLM CLSID + `RegisterProfile` による TSF プロファイル + キーボード / UIElement カテゴリ + Lang `0x0411`、管理者権限が必要）
    - 言語バー有効化
    - `ITfKeyEventSink` 接続（`ActivateEx` で `ITfKeystrokeMgr::AdviseKeyEventSink` /
      `ITfSource::AdviseSink`、`Deactivate` で対応する Unadvise）

### M3: Composition / Preedit 表示

- **目的**: ローマ字キー入力が preedit としてアプリ側 (例: メモ帳) に
  表示され、Backspace で削除でき、ESC で破棄できる。
- **前提**: M2
- **変更対象**: `tsf-tip/src/TextService.cpp` 内の EditSession 周り。
- **受け入れ条件**:
  - 「ka」「ki」等の入力で「か」「き」がアンダーライン付きで表示される
  - ESC で composition がクリアされる
  - Backspace で 1 文字戻る
  - 代表アプリでの描画差が `compat-test/m3_display_attribute_checklist.md` の
    合格条件を満たす（実機確認が要るため実走は人間ゲート）
- **参照仕様**: `docs/tsf-deep-integration-spec.md` §5.6（M3 の単一属性と M23 の
  複合属性の対応・fallback）、`compat-test/m3_display_attribute_checklist.md`
  （アプリ互換チェックリスト）
- **補足**:
  - **実装範囲**:
    - `ITfCompositionSink` / `ITfComposition` の保持
    - `RequestEditSession` 経由でのテキスト挿入・置換（`GUID_PROP_ATTRIBUTE` でアンダーライン、
      caret 位置を `ITfContextView::GetTextExt` でキャッシュ）
    - ローマ字 → かな変換テーブル（小書きっ・ん・長音対応）
    - `EnumDisplayAttributeInfo` / `GetDisplayAttributeInfo`（`GUID_TFCAT_DISPLAYATTRIBUTEPROVIDER` 登録）

### M4: モック候補生成（Host 経由）

- **目的**: Host 側に固定テーブルベースの簡易変換を実装し、
  `QueryCandidates` の往復が成立する。
- **前提**: M3
- **変更対象**: `inference-host/src/InferenceEngine.cpp`,
  `inference-host/src/RequestScheduler.cpp`, `tsf-tip/src/TextService.cpp`, `ipc/`
- **受け入れ条件**:
  - `inference-host/tests` で固定 kana → 期待候補リストが返る
  - TIP 側で `OnKeyDown` から `QueryCandidatesRequest` を `NamedPipeClient` 経由で送信し、候補リストが Host から受信される
- **補足**:
  - **実装範囲**:
    - `QueryCandidates(request_id, kana, context)` の Host 実装（`atomic<bool>* cancel` 対応）
    - 固定テーブル or 簡易 N-best（`core/src/SimpleConverter.cpp`: 固定辞書 + TSV ロード + prefix fallback + `Learn()`）
    - `request_id` 追跡と古い ID の破棄（`RequestScheduler`）
  - **設計メモ**: 「bigram context bonus」は `SimpleConverter.cpp` のデータ駆動の静的
    bigram ボーナス表（組み込みシード + TSV ロード）で扱う。これは CPU fallback の
    de-stub であり、本格的な統計的/辞書ベース bigram スコアリングは M52/M53 で対応する。

### M5: 候補 UI 表示

- **目的**: Space キーで候補ウィンドウが表示され、↑/↓ で選択、Enter で確定。
- **前提**: M4
- **変更対象**: `tsf-tip/` 内の Candidate UI（`tsf-tip/src/CandidateWindow.cpp`）
- **受け入れ条件**:
  - 「nihongo」入力 → Space で「日本語」等の候補が出る
  - 矢印キーで選択移動、Enter で確定、ESC でキャンセル
  - UI-less / アプリ描画ホスト（`pbShow==FALSE` を返すアプリ）で TIP が
    activate され、自前 HWND が出ず OS/アプリ UI に候補が乗る（実機確認は
    `compat-test/m5_uiless_pbshow_checklist.md` の `gate:human-required` チェックリスト）
  - Win11 スタート検索では TIP が activate され入力できること（統合インライン検索の
    **統合表示は M21 スコープ**。検索統合 API `ITfIntegratableCandidateListUIElement`
    + `ITfFnSearchCandidateProvider` を要するため M5 は統合表示なしの劣化モードまで。
    `docs/tsf-deep-integration-spec.md` §2.7）
- **補足**:
  - **実装範囲**:
    - `CandidateWindow` クラス（自前 WS_POPUP HWND）を新規追加
    - キャレット位置追従（`ITfContextView::GetTextExt` でキャッシュ）
    - Space で候補表示/次候補へ巡回、↑/↓ で上下移動、1〜9 で直接選択
    - マウス左クリックで即時確定
    - Host 候補リストをリアルタイムで差し替え
    - UI-less mode 最小契約（`CandidateUiCoordinator`・UI-less フラグ検出
      （`ITfThreadMgrEx::GetActiveFlags`）・`GUID_TFCAT_TIPCAP_UIELEMENTENABLED`
      登録（候補公開との一体登録制約はこのカテゴリのみに適用）・`BeginUIElement` 動線）。詳細は
      `docs/tsf-deep-integration-spec.md` §2.0・§2.8〜§2.11

### M6: Commit と Observation

- **目的**: 確定動作で composition が commit され、学習用 observation が
  Host に通知される。
- **前提**: M5
- **変更対象**: `tsf-tip/`, `inference-host/`, `learning/`
- **受け入れ条件**:
  - 確定時にアプリへ最終テキストが入る
  - `learning.tsv` に observation 行が増える
- **補足**:
  - **実装範囲**:
    - `CommitObservation(reading, chosen, shown, timestamp_ms)` 送信（候補確定時: Enter/数字/クリック）
    - Host 側で `learning/src/LearningStore.cpp` に書き込み（重み累積 + 時間減衰 + TSV 永続化）

### M7: 学習による再ランキング

- **目的**: M6 で記録した observation を `Reranker` が読み、次回以降の
  候補順位に反映する。
- **前提**: M4
- **変更対象**: `learning/src/Reranker.cpp`, `inference-host/`
- **受け入れ条件**:
  - 単体テスト: 同一 context で複数回確定した候補が上位に来る
  - 手動: 同じ語を 3 回確定後、4 回目に第一候補で出る
- **補足**:
  - **実装範囲**:
    - `Reranker::Apply(reading, candidates, now_epoch_sec)`（`LearningStore::Score` の
      時間減衰を加算して `stable_sort`。減衰式は `docs/user-learning-enhancement-spec.md` §14.4）
    - `InferenceEngine::QueryCandidates` のパイプラインへ組み込み

### M8: Zenzai モデルのロード

- **目的**: `inference-host` が gguf モデルを optional にロードでき、
  CPU/CUDA 切替が configure 可能。
- **前提**: M4
- **変更対象**: `inference-host/`（`InferenceEngine::LoadModel` 本実装、
  `ZenzaiModelConverter` の GGUF ロード境界と llama.cpp 接続点、モデル状態の保持・解放 API）、
  `core/include/azookey/core/IConverter.h`（Zenzai 実装が嵌まることの確認）、
  `bench/`、`CMakeLists.txt`（`AZOOKEY_BACKEND`）、`inference-host/tests/`、
  `docs/zenzai-gpu-route.md`（実装結果と整合させる）
- **受け入れ条件**:
  - Zenzai GGUF（上流 `Miwa-Keita/zenz-v3.2-small-gguf`）配置時に `LoadModel` 成功
  - 未配置時も Host が落ちず、固定テーブル候補が動く
  - `cpu` を要求したロードは CPU で動く。ggml-cuda をリンクしないビルドで `cuda` を要求したロードは
    CPU へ降格して成功する（降格と Health の扱いは `docs/zenzai-inference-spec.md` §7.4）。
    GPU/CPU 切替の条件をこの形にした経緯は
    [`docs/decisions/2026-08-04-cuda-real-link-cancellation.md`](../docs/decisions/2026-08-04-cuda-real-link-cancellation.md)
- **補足**:
  - **実装範囲**:
    - `LoadModel(path, options)` の実装（空 path は `SimpleConverter` fallback、
      GGUF path は `ZenzaiModelConverter` で magic/version 検証 → `model_loaded`）
    - llama.cpp C-API を `ZenzaiModelConverter` に接続し GGUF から実候補を生成
    - `AZOOKEY_BACKEND=cpu|cuda` CMake オプション（M37 の `CMakePresets.json` の
      `cacheVariables` 化を含む）。CUDA 要求の CPU への降格と Health の扱いは
      `docs/zenzai-inference-spec.md` §7.4 に従う
    - モデル未配置時はモックにフォールバック
    - Zenzai ロード時間・推論 p50/p95 を `bench/` で計測
  - **設計メモ**: バックエンド別実装（CPU/CUDA 等）は `core::IConverter` 実装
    として `SimpleConverter` と差し替える方式で吸収する。第三者レビューが
    提案した別系統の `IModelRuntime` 抽象は `IConverter` と二重抽象になるため
    新設しない（`docs/build-ci-spec.md` §11.3）。
    `InferenceEngine` の reranker・user_dict 経由パイプラインと
    `ipc/src/Payloads.cpp` の `LoadModelRequest`/`LoadModelResponse`（`--backend cuda|cpu`
    をリクエストで指定する設計）は既存実装をそのまま再利用する。
  - **llama.cpp 連携**: 推論エンジンは llama.cpp C API（R1）とし、CPU backend を既定とする。
    アクセラレータの採否は `docs/copilot-pc-backend-spec.md` §4.3、計測ゲートは
    `docs/zenzai-gpu-route.md` が持つ。選定の経緯は
    [`docs/decisions/2026-05-20-zenzai-engine-route.md`](../docs/decisions/2026-05-20-zenzai-engine-route.md) と
    [`docs/decisions/2026-05-20-model-load-and-userdict-cli.md`](../docs/decisions/2026-05-20-model-load-and-userdict-cli.md)。
  - **`LoadModel` 境界**: `LoadModelRequest(path, backend, n_gpu_layers)` を
    `InferenceEngine::LoadModel` に渡し、`model_loaded` / `last_error` を
    `Handshake` / `Health` で観測できる状態とする。

### M9: ユーザー辞書

- **目的**: ユーザー登録語の追加・削除がランタイムで反映される。
- **前提**: M6
- **変更対象**: `learning/`, `inference-host/`
- **受け入れ条件**:
  - 設定 UI（M11 で繋ぐ）から語を追加し、即座に候補に出る
- **補足**:
  - **実装範囲**:
    - `AddUserWord` / `RemoveUserWord` メッセージ実装（`Dispatcher` から
      `InferenceEngine` 経由で同期・永続化まで）
    - 永続化フォーマット定義（`UserDictionary`: JSON `{version, entries: [{word, ruby, cid, mid, value}]}`）
    - `InferenceEngine::QueryCandidates` が `user_dict_->Lookup` を最優先で返す統合
    - 設定 UI（M11）と、`inference-host` の IPC 経由で `AddUserWord` / `RemoveUserWord` を呼ぶ
      ユーザー辞書 CLI から呼べる経路。設定アプリへの統合は M11 が持つ（経緯は
      [`docs/decisions/2026-05-20-model-load-and-userdict-cli.md`](../docs/decisions/2026-05-20-model-load-and-userdict-cli.md)）
  - **検証手順**: ユーザー辞書 CLI のラウンドトリップ（`userdict add` / `list` /
    `import` / `export` / `remove`）は `docs/debugging.md`「ユーザー辞書 CLI ラウンドトリップ」。

### M10: Cancel とライブ変換同期

- **目的**: 入力中の高速タイピングで、古い推論結果が UI に上書きしない。
- **前提**: M5
- **変更対象**: `tsf-tip/`, `inference-host/`
- **受け入れ条件**:
  - 単体テスト: 200ms 内に 10 リクエストが発行される条件を模擬し、最新応答だけが
    UI 反映対象になる（wall clock には依存しない）
  - `MarkLatest` / `IsLatest` の並行テストを ThreadSanitizer 付きで実行し、race を検出しない
  - 確定時の Cancel、stale 応答破棄、例外時 cleanup の回帰テストが緑
  - 手動: 早打ちしても候補が逆転しない
- **補足**:
  - **実装範囲**:
    - `Cancel(request_id)` 送信と Host 側の早期中断。`InferenceEngine` は変換前後、
      Zenzai は生成トークンごと、および `llama_decode` の abort callback で
      `atomic<bool>* cancel` を確認する
    - TIP 側で最新 `request_id` のみ候補キャッシュと EditSession 通知へ進めるガード
      （staleness check で候補逆転を防止）
    - `CommitSelected` は queued / in-flight `QueryCandidates` の `Cancel` を先にキューへ入れ、
      request ID を無効化してから同期 EditSession を要求する。確定に成功した場合だけ
      `CommitObservation` を後続送信する
    - `CommitPreeditAsIs` も queued / in-flight `QueryCandidates` の `Cancel` と request ID の
      無効化を同期 EditSession より先に行う
    - Host は request の追跡開始直後に RAII cleanup を設定し、変換の return と例外の
      どちらでも active cancellation state を回収する

### M11: 設定 UI とパッケージング

- **目的**: ユーザーが Zenzai ON/OFF、辞書管理、デバイス選択を行える
  最小設定アプリと、配布可能なインストーラ。
- **前提**: M6
- **変更対象**: `settings-app/`、`pkg/` 配下
- **受け入れ条件**:
  - クリーンな Win11 VM でインストール → IME 選択 → 入力 → 確定が動く
  - アンインストールでレジストリ・ファイルが残らない
- **参照仕様**: `docs/sideload-packaging-spec.md` §0・§4、`docs/settings-app-spec.md` §3
- **補足**:
  - **実装範囲**:
    - 設定アプリ (TIP/Host とは別プロセス)。v1.0 設定 UI の最小機能セット（露出キー
      `model.enabled`/`model.backendPreference`〔`auto`/`cpu` 縮小〕/`model.selectedPath`/`logLevel`
      と、学習ペインでのユーザー辞書の追加・削除、「ログ出力先を開く」ボタン）および v1.0 / v1.x 境界は
      `docs/settings-app-spec.md` §3.7 を正典とする
    - 設定の永続化・反映に必要な**最小 IPC / 設定ストアを本マイルストーンで導入**:
      `ipc/src/Payloads.cpp` の `UpdateConfig`（`docs/settings-app-spec.md` §3.3）と
      `inference-host` 側 SettingsStore 最小実装（settings.json 読込 / default 補完 / 反映）。Zenzai ON/OFF・ユーザー辞書の変更が Host に反映されるところまでを M11 の
      スコープとする（M30 はこの最小層の上に UI を本格化する）。
    - 共有ユーザーデータの writer 責務は
      `docs/learning-data-management-spec.md` §14 を正典とする。
      設定アプリの保存経路は atomic replace と共有ファイルロックの契約を満たし、`user_dict.json` は
      直接開かず CLI probe または Host への IPC を経由する。Host 側の quarantine rename との
      競合解消は保存 UI の前提となる。
    - 配布は未署名 WiX MSI（MVP 既定、`docs/sideload-packaging-spec.md` §0）。
      MSIX は MS Store 経由の別チャネル（M28）
    - TIP 登録はインストーラのカスタムアクションで HKLM `DllRegisterServer` を呼ぶ
      **per-machine・要昇格**の経路とし、アンインストール時に自動解除する
    - `ITfFnConfigure` からの設定アプリ起動は別プロセス EXE の非同期起動
      （`docs/settings-app-spec.md` §3.5、正典は `docs/tsf-deep-integration-spec.md` §6）
  - **UI フレームワーク決定**: **WinUI 3（C++/WinRT）**。根拠は
    既存 C++/WinRT スタックとの親和性・Fluent / Mica 標準対応・配布形態
    （MSI self-contained / Store MSIX 両対応）整合の 3 点。WPF（.NET 9+）/ Tauri は
    代替案とする。実機での配布サイズ・初回起動・IPC 連携行数の確証は
    `gate:human-required` とする。詳細は `docs/settings-app-spec.md` §3.0、選定の経緯は
    [`docs/decisions/2026-06-settings-app-ui-framework.md`](../docs/decisions/2026-06-settings-app-ui-framework.md)。
    本ロードマップ内で WinUI 3 採用に言及する箇所（リスク章・M30）は本節を参照する。
  - **設計メモ**: 設定 UI が読み書きするユーザーデータの保存先は M39 で確定
    する `%LOCALAPPDATA%\azooKey\` レイアウトに合わせる。先行して M37〜M39
    を完了しておくとパッケージング側の手戻りが減る。M30（WinUI 3 設定アプリ）とは
    UI フレームワークを揃え、後続の作り直しを避ける。

### M12: 配布リリースと CI

- **目的**: GitHub Release から MVP リリースを提供。MVP は **未署名 MSI**（配布方針は spec §0）。
- **前提**: M11
- **変更対象**: `.github/workflows/`, `pkg/`
- **受け入れ条件**:
  - main への merge で CI が緑（テストが個別 exe 実行で全件 pass）
  - タグ push で未署名 MSI が Draft Release に上がる
- **参照仕様**: `docs/sideload-packaging-spec.md` §0・§4
- **補足**:
  - **実装範囲**:
    - Windows ランナーでのビルド + 単体テスト（windows-2022 + msvc-dev-cmd + Ninja、
      Debug / Release matrix を preset 経由で configure → build → CTest）
    - MSI 生成（M11 で `pkg/` 構成決定後）。MVP の MSI は未署名の評価配布とし、TIP バイナリ署名は
      v1.0 のリリースゲートとして M29 で扱う（spec §0.1）。
    - リリースタグ push → アーティファクト自動公開
    - submodule 配信ポリシーの確定
  - **設計メモ**: M38（CI 品質ゲート拡張）で整備済みの Debug/Release matrix・
    preset 利用・Linux 補助ジョブ・bench smoke を前提に、M12 では MSI 生成・Release
    公開ステップを足す（MSI の署名は MVP 対象外。TIP バイナリ署名は M29、spec §0.1）。

## 横断的な作業

- **テスト**: 各マイルストーンで `*/tests/` 配下に最低 1 件の単体テストを
  追加する。Windows 依存のないものは Linux/macOS CI でも回す。
  現存テストの一覧は `docs/test-inventory.md`（正典の宣言は本書「テスト体系」章）、テストの欠落は Linear で追跡する。
- **ログ**: TIP/Host とも構造化ログ（JSON Lines）を `%LOCALAPPDATA%\azooKey\logs\`
  に出す。実体は `core/src/RuntimeLogger.cpp` で、環境変数 `AZOOKEY_LOG=1` のとき
  コンポーネント別の `.jsonl` へ書く（M41 構造化ログと可観測性）。
  ログスキーマ・相関 ID・エラーコード体系は `docs/observability-spec.md`
  §7 を正典とする。
- **ドキュメント**: 各マイルストーン完了時に `docs/windows-tsf-host-architecture.md`
  を実装に合わせて更新する。

## テスト体系

テストフレームワーク、CTest に登録されているテストの一覧、CTest 以外の自動検査は
[`docs/test-inventory.md`](../docs/test-inventory.md) を正典とする。各 M の受け入れ条件を
確かめる測定方法とテスト名は、各 M の「参照仕様」と同文書が持つ。自動検査で確かめられない
部分（テストの欠落）は Linear の課題として追跡し、本書には書かない。

## リスクと不確実性

未決の設計判断:

- 推論 Worker プロセス分離（Broker/Worker, **MVP後**）: inference-host は
  `Dispatcher`/`InferenceEngine`/`SettingsStore` を同一プロセスに同居させるため、
  モデル runtime（llama.cpp/ggml/将来 NPU）起因のクラッシュ blast radius が大きい。
  Broker（設定・辞書・IPC 認証・Worker 監視）/ Worker（モデル runtime）へ分離する
  方向を将来投資として定義する。v1.0 の必須範囲外。分離の設計は `request_id` を軸とした
  Cancel/staleness/sequencing の E2E を前提とする。詳細は
  `docs/host-availability-spec.md` §8.6、設計スパイクは Linear で追跡。

候補 UI（M5）の実装方式（`ITfCandidateListUIElement` と自前 HWND の両立）と設定アプリ（M11）の
UI フレームワークは決まっている。前者は M5 と `docs/tsf-deep-integration-spec.md` §2.8〜§2.11、
後者は M11「UI フレームワーク決定」が持つ。選定の経緯は
[`docs/decisions/2026-06-11-candidate-ui-coexistence.md`](../docs/decisions/2026-06-11-candidate-ui-coexistence.md) と
[`docs/decisions/2026-06-settings-app-ui-framework.md`](../docs/decisions/2026-06-settings-app-ui-framework.md)。

v1.0 リリースに向けたリスクと対応:

| リスク | 影響 | 対応 |
|---|---|---|
| llama.cpp 連携 (M8) | 配布サイズ・初回起動時間に直結 | llama.cpp C API + CPU backend を既定とする（M8）。`bench/` で計測し、計測ゲートは `docs/zenzai-gpu-route.md` |
| CUDA SDK の配布制約 | 配布物のサイズ膨張・GPU なし PC でのフォールバック品質 | バックエンドは optional payload とし、CPU を既定にする（CUDA の採否の正典は `docs/copilot-pc-backend-spec.md` §4.3） |
| TIP の machine-wide 登録 (M11 / M28) | アンインストール後にレジストリが残る | `DllRegisterServer` は machine-wide (HKLM) 登録とする。MSI はアンインストール時に自動解除し（M11）、MSIX は経路ごとの登録が残骸なく消えることを VM テストで確認する（M28） |
| 設定 UI フレームワーク (M11) | 配布サイズ・依存ランタイム | WinUI 3（C++/WinRT）。決定内容と実機確証の Human Gate は M11「UI フレームワーク決定」 |
| 署名証明書の調達 (M29) | TIP バイナリ署名は入力対象と独立した v1.0 のリリースゲート（spec §0.1）。MVP の未署名 MSI は評価配布に限る | 調達経路は spec §2.0（経路 B）。MS Store は Microsoft の再署名で有料証明書不要（spec §0） |
| Host 停止・無応答時の入力停止 (M42) | 入力中に候補更新が止まり UX が劣化 | 接続状態機械 + exponential backoff 再接続、無応答時は TIP 内のかな・カタカナ候補による劣化モードへ（`docs/host-availability-spec.md` §8） |
| IPC 観測性不足による遅延切り分け困難 (M41) | TIP/Pipe/Host のどこが遅いか特定できず最適化が滞る | 構造化ログ（相関 ID・フェーズ別 `latency_ms`）とエラーコード体系を導入（同 §7） |
| 自前 JSON パーサの IPC 境界堅牢性 (M40) | malformed 入力でのクラッシュ・未定義動作 | ネスト深度/最大長制限・fuzz テスト・Named Pipe 強化。外部ライブラリ移行は v1.0 の範囲では行わず自前パーサを維持する（同 §6.2, §11.2.1。再評価条件も同節） |
| 学習永続化の書き込み増幅・無制限増大 | 確定時レイテンシ増加、SSD 書き込み増、学習 TSV 肥大化 | `LearningStore` は N 件/T 秒デバウンス、明示 flush、保存失敗ログ、上限件数 + weight 閾値 GC で抑制。burst 先頭の同期 flush は T 秒のレート制限を課し、追加書き込みを 1 burst あたり最大 1 回に抑える（`docs/learning-data-management-spec.md` §11.2） |
| 品質 KPI | 改善効果を定量評価できない | レイテンシ・復旧時間・CI 成功率・永続化破損率の目標値を `docs/build-ci-spec.md` §10 で定める |

## スコープ外

本ロードマップ（Windows 版）の対象外:

- macOS 版 v1.0（`legacy/` 配下に保全）
- `legacy/segment-edit-upstream.md` の上流計画の残り。変換した文を複数の文節に分けて並べ、注目する文節を
  移す編集と、確定した文節へ戻る編集である。候補選択中の先頭文節の伸縮と部分確定は M66 が扱う
- `legacy/Core/Sources/Core/InputUtils/InputState.swift` の FIXME（macOS 側）<!-- lint:allow status -->
- Linux 版（コミュニティフォーク `fcitx5-hazkey` で対応）

## v1.0 までの実行計画（Phase 1〜4）

ロードマップの依存図とは別に、MVP（未署名 MSI の評価配布）までの実行順を 4 フェーズで管理する。
v1.0（正式リリース）のリリースゲートは、Phase 4 の検証ゲートに M29 の TIP バイナリ署名の
受け入れ条件を加えたものとする（`docs/sideload-packaging-spec.md` §0.1）。本章は Phase と対象マイルストーン・検証ゲートの索引で
あり、目的・変更対象・実装範囲・受け入れ条件の定義は各 M 節が持つ。各マイルストーンの
進捗・状態の正典は **Linear**（project「azooKey Desktop / Windows IME MVP」）。
macOS 版は本計画の対象外（「スコープ外」参照）。

| Phase | スコープ | 対象 M | 検証ゲート |
|---|---|---|---|
| Phase 1 | TIP 基盤完成 | M1〜M4 | 実機 IME でローマ字を打鍵し、Host から候補を取得して候補ウィンドウへ表示する |
| Phase 2 | 候補選択と確定動線 | M5 / M6 / M10 | 候補選択・確定・観測送信・早打ち耐性（in-flight cancel + staleness）。実機確認は M2 の受け入れ条件（`ITfKeyEventSink::OnKeyDown` 到達）を前提とする |
| Phase 3 | 実 Zenzai と辞書 UI のつなぎ込み | M8 / M9 | M8 / M9 の受け入れ条件を満たす。ビルド・CTest・ユーザー辞書 CLI ラウンドトリップ・実機 Win11 VM での TIP 登録と Zenzai 候補確認・GPU 要求時の CPU 降格・`bench/` の p50/p95 の手順は `README.md`（GGUF 配置と `-ModelPath` 登録）、`docs/debugging.md`（ビルド・手動確認・ユーザー辞書 CLI）、`docs/zenzai-gpu-route.md`（Zenzai ベンチと計測ゲート） |
| Phase 4 | 配布可能化 — MVP（評価配布）のゲート | M11 / M12 | クリーン Win11 VM で MSI インストール → IME 選択 → 入力 → 確定 → アンインストールでクリーン状態に戻る。CI 緑、タグ push で未署名 MSI が評価配布として自動公開。入力対象は Win32 デスクトップアプリかつ x64 プロセスに限る（`docs/sideload-packaging-spec.md` §0.1） |

## Phase 5〜7 の依存関係と実行順

Phase 5/6/7 は主題別のグルーピングであり、M 番号順がそのまま実行順を
意味するわけではない。各マイルストーンの「前提」欄に基づくと、以下の
独立トラックを並行で進められる。

```
【MVP（Phase 1〜4）】
M0 ─→ M1 ─→ M2 ─→ M3 ─→ M4 ─┬─→ M5 ─┬─→ M6 ─┬─→ M9
                            │       │       └─→ M11 ─→ M12
                            │       └─→ M10
                            ├─→ M7
                            └─→ M8

【TIP parity トラック】
Phase 4 完了 ─→ M13 ─┬─→ M14 ─┐
                     ├─→ M15 ─┴─→ M19 ─→ M26
                     ├─→ M16
                     ├─→ M17
                     ├─→ M18
                     ├─→ M61-A ─→ M61-B（M48 にも依存）
                     ├─→ M64（M22・M60 にも依存）
                     ├─→ M66（M23・M64 にも依存。ラティス経路の先頭文節の候補は M65 にも依存）
                     ├─→ M68（M19・M21・M26 にも依存）
                     └─→ M69（M22・M54・M66 にも依存）
Phase 5 完了 ─→ M20 ─→ M23
Phase 5 完了 ─→ M21 ─→ M22 ─→ M64

【推論バックエンド トラック】（M8 のみに依存。Phase 5 と並行可）
M8 完了 ─→ M24 ─┬─→ M25
                └─→ M27

【設定・配信トラック】
Phase 5 完了 ─→ M30（Phase 6 と並行可。M36-A の承認 UI 前提）
Phase 5 完了 ─→ M34（Phase 6 と並行可）
Phase 4（M11/M12 = MVP 未署名 MSI 構築・公開）─→ M32（自動更新 + 初回モデル取得）
Phase 4 ＋ M29（TIP バイナリ署名）─→ v1.0 正式リリース ─→ M32 の WinGet 公開
Phase 6 完了 ─→ M28（Store MSIX。並行準備。MVP 直接配布の前提ではない）
Phase 6 完了 ─→ M33
（M29 = 自前コード署名。TIP バイナリ署名は v1.0 のリリースゲート（spec §0.1）。スタンドアロン MSIX 署名の扱いは M29 節）
（M31 = 廃止。LTSC を含む配布は spec §4 の MSI 経路で扱う）

【追加機能トラック】
M6 完了 ─→ M35（Phase 4 後に並行可能な独立トラック）
M6 完了 ─→ M36-A ─→ M36-B（M32 完了も前提）
M46 / promptPrefixByApp ─→ M48  （セーフ入力 + 既存 promptPrefix → アプリ別プロファイル）
M46 / M48 / M21 / M22 / M59 / M61 ─→ M67  （入力 scope の判定 + プロファイル + 英数モード + 自動句読点 + カッコ補完 → 入力欄の種類による切替）
M6 / M13 / M14 ─→ M58-A ─→ M58-B（M20 も前提）
                       └─→ M58-C（M16 / M24 / M46 も前提）
M13 / M14 ─→ M59
M13 / M17 / M22 / M30 ─→ M70 ─→ M75
M5 / M6 ─→ M60
M5 / M6 / M13 ─→ M62-A ─→ M62-B
                       ├─→ M62-C ─→ M62-D
                       └─→ M62-E
M60 / M14 / M8 / M52 ─→ M63
M23 / M46 / M64 / M66 / M69 ─→ M72  （確定の edit session + secure + 字種指定確定 + 部分確定 + 確定の取り消し → 確定した文字列の読み）
M62-D / M68 ─→ M73  （注記付きの候補窓 + 候補窓の幅の規則 → 同音異義語の注記）

【開発基盤・品質強化トラック】（Phase 5〜7 に依存しない独立トラック）
M37 ─┬─→ M38 ─→ M50
     └─→ M43
M39 ─→ M41 ─┬─→ M42 ─→ M47
            ├─→ M44        （M40 も前提。観測性 → 診断ウィザード）
            └─→ M51        （観測性 → trace 拡張。M44 とは独立）
M40（独立）

【プライバシー / モデル管理 / 学習データ UI トラック】
（Phase 5/6/7 の既存 M に依存する付加機能。M48 は追加機能トラック側）
M7 ─→ M46                （学習 → セーフ入力モード）
M8  / M30 ─→ M45         （Zenzai ロード境界 + 設定アプリ → モデル管理 UI）
M30 / M34 ─→ M49         （設定アプリ + DPAPI → 学習データ可視化）

【変換品質トラック】（Phase 5〜7 と独立。bench / 学習 / 辞書を発展）
bench / M7 / M9 ─→ M52
                  ├─→ M53     （辞書・固有名詞・新語強化。M36-A 統合が必須、neologd optional pack は別 follow-up）
                  ├─→ M54     （ユーザー学習強化、M7 発展。M34 も前提）
                  └─→ M55     （打ち間違え学習統合）
M36-A ─→ M53                  （AutoWordStore の移行元として必須）
M36-B / M32（DL 基盤）⇢ M53    （neologd_lexicon optional pack の取り込みは別 follow-up が M36-B/M32 の HttpDownloader+SHA256 を再利用。M36-B 単体は trending→AutoWordStore で別経路。spec §14.10。未完了時は当該 pack 無効）
M35 ─→ M55                    （TypoCorrectionStore（v1）を TypoLearningStore（v2）と統合エンジンへ昇格）
M46 ─→ M55                    （secure 中の補正・学習抑止契約）
M53 ─→ M55                    （Dictionary-Constrained Correction が辞書層を要する）
M52 + M53 + M54 + M55 ─→ M56  （Tiny Neural Reranker。4 つ全てを前提）
M56 + M24 ─→ M57              （ModernBERT-Ja 候補スコアリング。M24 は R2 の EP の経路。CPU EP の計測ゲートに合格すれば M24 を要しない）
M52 + M53 ─→ M65              （モデル非経由のラティス変換。.azdic 物理層とベンチの上に載る）
M9 / M30 / M49 ─→ M71-A ─→ M71-B（ユーザー辞書の品詞の保存と他 IME の辞書の取り込み → 活用形の展開。M71-B は M65 にも依存）
M46 + M48 + M52 + M54 ─→ M74  （個人回帰ベンチ。学習ストアを読み取り専用で読み、端末内だけで測る）
```

### 推奨実行順（依存関係に基づく最適化）

M 番号は通し連番だが、各 M の「前提」から決まる順序では以下を並行できる。spec から参照される
ため M 番号・Phase グルーピングは変更しない。

- **推論バックエンド トラック（M24 / M25 / M27）** — M24 の前提は M8 だけで、
  Phase 5（レガシー parity）に依存しない。Phase 6 への配置は主題分類であり、
  Phase 5 と並行できる。
- **M30（WinUI 3 設定アプリ）と M34（DPAPI 暗号化）** — 前提は Phase 5 の完了だけで、
  M28 / M29 にも Phase 6 にも依存しない。M36-A の承認 UI は M30 に、M49 は M30 / M34 に依存する。
- **M35 / M36-A** — 前提は M6 だけで、Phase 5〜7 と並行できる。詳細は
  「追加機能マイルストーン」章。
- **開発基盤・品質強化トラック（M37〜M43）** — Phase 5〜7 に依存しない。M37（ビルド再現性）・
  M39（永続化）・M40（IPC/JSON 堅牢化）は前提を持たず、M38（CI 拡張）・M43（WIL）は M37 を、
  M41（ログ）は M39 を、M42（Host 再接続）は M41 を前提とする。M44（診断）・M47（復旧 UX）・
  M50（互換性テスト）・M51（trace）はそれぞれ M40 と M41 / M42 / M38 / M41 を前提とする延長である。
  詳細は「開発基盤・品質強化トラック」章と、各節の移動先 spec（入口は `docs/dev-infrastructure-spec.md`）。
- **プライバシー / モデル管理 / 学習データ UI トラック（M45/M46/M49）** —
  Phase 5/6/7 の既存 M に依存する付加機能。M46（セーフ入力）は M7、M45（モデル管理 UI）は
  M8 / M30、M49（学習データ可視化）は M30 / M34 を前提とする。M16 と M46 の順序のリスクは M16 節。
- **追加機能トラック（M35/M36/M48）** — M48（アプリ別プロファイル）は
  既存 `promptPrefixByApp` の発展として M46 を前提とし、本トラック
  に属する。詳細は「追加機能マイルストーン」章および
  `docs/app-profile-spec.md`。
- **自動カッコペアリング（M61）は M13 のみに依存する無 IPC・Host 非依存の独立
  トラック** — M61-A（コア）は M13（InputState）を前提とし、Phase 5 の他の M と並行できる。
  M61-B（TSV 外部化・per-app 互換）は M61-A + M48 を前提とする。推論
  バックエンド・TSF 深耕・パッケージングに依存しない。詳細は
  `docs/bracket-pairing-spec.md`。
- **入力方式（M70 / M75）** — M70 の前提は M13・M17・M22・M30 で、推論バックエンドと辞書に依存しない。M75（US 配列の
  かな入力）は M70 を前提とする。詳細は M70 節・M75 節と `docs/input-style-spec.md`。
- **入力拡張（M58〜M60 / M62〜M64 / M66 / M67 / M68 / M69 / M72 / M73）** — 前提は各 M 節の「前提」が持つ。M58（一括変換）は M6 / M13 / M14、
  M58-B は M20、M58-C は M16 / M24 / M46 を前提とする。M59（動的句読点）は M13 / M14、M60（インライン英単語候補）は
  M5 / M6、M62（候補リライター）は M5 / M6 / M13 を前提とし、M62-A は辞書・推論・IPC に依存しない。M63（日英混在の自動変換）は
  M60 の実機確認・M14・M8・M52、M64（字種指定確定）は M13・M22・M60、M66（文節の伸縮と部分確定）は M13・M23・M64、M68（候補窓のページ送り）は
  M13・M19・M21・M26、M69（確定の取り消し）は M13・M22・M54・M66 を前提とする。M67（入力欄の種類による切替）は M46・M48・M21・M22・M59・M61 を前提とする。M72（確定した文字列の読みのプロパティ）は
  M23・M46・M64・M66・M69、M73（同音異義語の注記）は M62-D・M68 を前提とする。詳細は
  「追加機能マイルストーン」章と各 `docs/*-spec.md`。
- **変換品質トラック（M52〜M57）は主に Phase 5〜7 と独立した新トラック** —
  M7（学習）・M9（ユーザー辞書）・既存 `bench/` を前提に、M52（評価ベンチ）
  → M53（辞書）/ M54（学習強化）/ M55（打ち間違え統合）並行 → M56（Tiny
  Reranker） → M57（ModernBERT スコアリング）の順に依存する。M55 は M35 を、
  M53 は **M36-A** を必須前提として `AutoWordStore` を多層
  DictionaryStore に統合する。**`neologd_lexicon` 任意 pack の取り込みは
  M53 v1 の必須前提ではなく別 follow-up**（M36-B/M32 の `HttpDownloader`+SHA256
  基盤を再利用するが、専用 pack 形式 + DictionaryStore ローダを要する別作業。
  M36-B 単体の trending→AutoWordStore とは別経路。spec §14.10。未完了時は当該
  pack を無効として M53 v1 を受け入れる）。
  M74（個人回帰ベンチ）は M46・M48・M52・M54 を前提とする。
  詳細は「変換品質トラック（M52〜M57）」章と各 `docs/*-spec.md`。

## Phase 5: レガシー parity 復元（M13〜M19）

> Phase 4 完了後に着手。**正典仕様**は `docs/legacy-parity-spec.md`。
> リッチ化の横断テーマ（X-1〜X-4）の各項は、`docs/rich-features-spec.md` の転送表が移動先の spec を示す。

### M13: 入力パイプライン（UserAction / InputState / ClientAction）

- **目的**: 旧 macOS 版の入力状態機械を C++ に移植し、TIP の `OnKeyDown` から
  「UserAction → InputState 遷移 → ClientAction → TSF 操作」の一貫した
  パイプラインを構築する。
- **前提**: M0〜M12（Phase 1〜4）完了。
- **変更対象**: `core/include/azookey/core/UserAction.h`、
  `core/include/azookey/core/InputState.h`、
  `core/src/InputState.cpp`、`tsf-tip/src/TextService.cpp`、
  `core/src/UserActionMap.cpp`。
- **受け入れ条件**:
  - `core/tests/input_state_test.cpp` が全状態 × 全 UserAction の遷移を網羅
  - `tsf-tip/tests/keymap_test.cpp` で VK 全エントリのマッピングを検証
  - 既存の M3〜M10 挙動が回帰しない（候補往復・確定・staleness）
- **参照仕様**: `docs/legacy-parity-spec.md` §1
  - 実装範囲の正典: 仕様書 §1（UserAction enum、InputState 遷移表、ClientAction→TSF 対応表、VK → UserAction マッピング）の全項目

### M14: ライブ変換

- **目的**: `settings.liveConversion=true` のとき、Composing 中は候補ウィンドウ
  ではなく Preedit に最良候補を常時表示する。
- **前提**: M13 完了。
- **変更対象**: `ipc/src/Payloads.cpp`（`QueryLiveConversion` 追加）、
  `inference-host/src/InferenceEngine.cpp`、`tsf-tip/src/TextService.cpp`。
- **受け入れ条件**:
  - 軽量推論で 30ms 以下の応答（`bench/rich_features_bench.cpp`）
  - Esc で composition がクリア、Backspace で 1 文字戻る
  - 高速タイピングで preedit が逆転しない
- **参照仕様**: `docs/legacy-parity-spec.md` §2、`docs/copilot-pc-backend-spec.md` §11（X-1-2・X-1-3）
  - 実装範囲の正典: 仕様書 §2（IPC、シーケンス、キャンセル経路、staleness）
- **補足**:
  - **横断**: 仕様完了後に X-1-1（信頼度 4 段階 DisplayAttribute）を追加実装する。

### M15: 予測候補ウィンドウ

- **目的**: 入力中常時、composition の下に予測候補（Word モード）を候補窓の予測モードで表示。
- **前提**: M13 完了。
- **変更対象**: `tsf-tip/src/CandidateWindow.cpp`（予測モード）、`ipc/src/Payloads.cpp`
  （`QueryPredictions` Payload 本実装）、`inference-host/src/Dispatcher.cpp`、
  `learning/src/LearningStore.cpp`（学習由来の予測供給を足す場合。
  `docs/user-learning-enhancement-spec.md` §14）。
- **受け入れ条件**:
  - composition の text extent の左下の下に置き、下が溢れたら上へ反転し、作業領域の内側に収める
    （`docs/legacy-parity-spec.md` §3.2）
  - Tab で第一候補受理、Esc で閉鎖
  - 1 秒キャッシュで連続呼び出し抑制
- **参照仕様**: `docs/legacy-parity-spec.md` §3（§3.8・§3.9 は X-2-1〜X-2-3）、
  `docs/user-learning-enhancement-spec.md` §14（学習由来の予測供給）
- **補足**:
  - **実装範囲**: 仕様書 §3（配置アルゴリズム、キャッシュ、操作、設定）。
    学習履歴を予測の供給源に足す場合は
    `docs/user-learning-enhancement-spec.md` §14（reading-keyed 二層化・前方一致
    lookup 契約・区分連結での供給・§14.6.1 の受理動作）を併せて実装範囲とする。
    この供給は M15 本体の受け入れ条件には含めず、独立に着手できる。
  - **横断**: 仕様完了後に X-2-2/X-2-3（`leftSideContext` の段落文脈、ラベル付き候補）。

### M16: Magic Conversion / Replace Suggestion

- **目的**: 英数キーダブルタップで選択テキストの英訳、かなキーダブルタップで選択テキストの和訳
  （同じプロンプト窓を初期プロンプトだけ変えて開く。`docs/legacy-parity-spec.md` §4.1）。
- **前提**: M13 完了。
- **変更対象**: `tsf-tip/src/TextService.cpp`（ダブルタップ検出）、
  `tsf-tip/src/PromptDialog.cpp`、`ipc/src/Payloads.cpp`
  （`TransformSelectedText`）、`inference-host/src/AiBackend.cpp`。
- **受け入れ条件**:
  - 英数 / かな双方のダブルタップでプロンプト窓が開き、利用者が送った指示が `TransformSelectedText`
    （`mode=free` と利用者の指示）で Host へ届く。開いただけでは送らない
  - OpenAI 互換エンドポイントで `gpt-4o-mini` の応答（`free` の system プロンプトと利用者の指示による変換）が
    窓に表示される
  - [適用] で、選択の範囲が窓を開いたときの文字列のままのときだけ、結果がその範囲に置換される
  - secure の入力先では選択を読まず、Host へも送らない（窓は案内だけを出す）
  - 外部 AI の同意だけが欠けるときは、選択を読まず送信もせずに、設定で OpenAI への送信をオンにする案内の窓を出す
    （`docs/ai-backend-spec.md` §7.5）
  - M16 / M58-C / X-3-3 / X-3-6 が Host 側で同一の `AiBackend::Transform` を通り、別 backend 実装に
    分岐しない（4 つの `AiTask` の正規化。Host 側の単体テストは `inference-host/tests/ai_backend_test.cpp`）
  - プライバシー判定が secure（AI 候補生成不可）を返すとき、`AiBackend::Transform` が外部送信せず
    `BlockedBySecure` で早期 return する。TIP 側の抑止に依存しない
  - モック HTTP で、401 / 403 / 429 / 5xx / timeout / parse が `AiErrorClass`（`docs/ai-backend-spec.md` §7.2）に
    分類され、再試行対象（429 / 5xx / 一時的な Network）だけがバックオフ再試行される
  - `aiBackend=none` で M58-C が `neural` へ落ち、X-3-3 が Lint を実行しない
  - API キーは `dpapi:` prefix の有無で復号と平文を分け、平文でも動作する（同 §9）
  - AI の POST 経路が共通 WinHTTP 基盤（同 §6.1）を使い、M32 の GET + SHA256 と基盤を共有する
- **参照仕様**: `docs/ai-backend-spec.md`（AiBackend 契約・正典。§4.3 は X-3-3）、
  `docs/legacy-parity-spec.md` §4
  - 実装範囲の正典: 仕様書 §4（トリガ、選択取得、プロンプト UI、IPC、OpenAI 呼び出し、 結果反映）
- **補足**:
  - **リスク**: M46（プライバシーゲート / セーフ入力モード）は M16 の hard prerequisite では
    ない。M46 より先に M16 を入れると、M46 の secure 抑止契約が無いまま OpenAI 呼び出しが走り、
    secure アプリでもテキストが外部へ送られる。詳細は
    `docs/privacy-and-secure-input-spec.md` §1 を参照。
  - **横断**: 仕様完了後に X-3-3（Post-Commit Lint）を本マイルストーン末尾に
    追加実装する（同じ AiBackend 経路を流用）。
  - **AiBackend 契約（正典は `docs/ai-backend-spec.md`）**:
    - M16 / M58-C / X-3-3 は別 IPC メッセージだが Host 側 `AiBackend::Transform` に集約。
    - **HTTP 経路**: M16 は共通 WinHTTP 基盤を最小導入し、M32 はその基盤上に
      GET+SHA256 ダウンロードを実装する（M16 は M32 に依存しない。§6 / §13）。
    - **API キー**: `dpapi:` prefix 規約で保存（§9）。M16 は M34 を前提にしない。M34 の暗号化が
      無い構成ではキーを平文で保存し、README で注意喚起する。
    - **secure ゲート**: `AiBackend` 入口で プライバシー判定を強制チェック（§8、M46 連携）。
    - **結果と mode**: プロンプト窓の結果は単一の `result` とし、`mode` は 4 値のまま拡張 mode を置かない。
      legacy の複数案と target-marker 辞書は Replace Suggestion（Ctrl+S）のもので、M16 の範囲外（§14.1）。

### M17: カスタムローマ字テーブル

- **目的**: TSV のカスタムテーブルでローマ字→かな変換を差し替え可能にする。
- **前提**: M13 完了。
- **変更対象**: `core/src/RomajiKanaConverter.cpp`、
  `core/src/CustomRomajiLoader.cpp`、`tsf-tip/src/TextService.cpp`、
  `tsf-tip/src/TipLocalSettings.cpp`（`ReadDirectoryChangesW` 監視）。
- **受け入れ条件**:
  - `%LOCALAPPDATA%\azooKey\custom-romaji.tsv` から読み込んで変換に反映
  - TSV を保存すると次の入力からテーブルが入れ替わる
  - 不正行は warning ログでスキップ
- **参照仕様**: `docs/legacy-parity-spec.md` §5、`docs/typo-correction-learning-spec.md` §12.4.6（X-3-1）
  - 実装範囲の正典: 仕様書 §5（TSV フォーマット、配置、ホットリロード、内蔵 テーブルとの関係）
- **補足**:
  - **横断**: 仕様完了後に X-3-1（FuzzyMatch）を `RomajiKanaConverter` に追加。

### M18: Unicode 入力 / 学習忘却 / デバッグウィンドウ

- **目的**: 3 つの周辺機能（M18-1〜M18-3）をまとめて実装。
- **前提**: M13 完了。
- **変更対象**: `core/src/InputState.cpp`（Unicode 入力状態）、`learning/src/LearningStore.cpp`
  （Forget API 追加）、`tsf-tip/src/DebugLogBuffer.cpp` と `tsf-tip/src/DebugWindow.cpp`、
  `tsf-tip/src/TextService.cpp`（キーと `ClientAction` の配線）。
- **受け入れ条件**: M18-1〜M18-3 の各節。
- **参照仕様**: `docs/legacy-parity-spec.md` §6〜§8

#### M18-1: Unicode 入力

- **受け入れ条件**:
  - Ctrl+Shift+U → `30A1` Enter で「ァ」が入る、範囲外は beep
- **参照仕様**: `docs/legacy-parity-spec.md` §6（Ctrl+Shift+U、hex バッファ、サロゲートペア生成）

#### M18-2: 学習忘却

- **受け入れ条件**:
  - Ctrl+Shift+Backspace で直近 commit の weight が 0 化
- **参照仕様**: `docs/legacy-parity-spec.md` §7（Forget、直近 commit の忘却、永続化）

#### M18-3: デバッグウィンドウ

- **受け入れ条件**:
  - F10 でデバッグウィンドウが開き、直近 50 件の IPC ログが見える（Debug ビルドのみ。F10 は多くのアプリの
    メニューバー起動と衝突するため、製品ビルドでは F10 をアプリへ渡す）
- **参照仕様**: `docs/legacy-parity-spec.md` §8（F10 起動、IPC ログ・状態遷移ログ、セキュリティ配慮）

### M19: マルチディスプレイ / カーソル追従

- **目的**: 候補・予測ウィンドウが現在のキャレット位置のモニタ作業領域内に
  正しく配置される。
- **前提**: M14, M15 完了。
- **変更対象**: `tsf-tip/src/CandidateWindow.cpp`、
  `tsf-tip/src/CaretRectResolver.cpp`。
- **受け入れ条件**:
  - 2 枚モニタ環境で、ウィンドウ移動後の入力でも対象モニタの作業領域内に
    候補が出る
  - Chromium / Electron アプリで `GetGUIThreadInfo` フォールバックが動く
- **参照仕様**: `docs/legacy-parity-spec.md` §9
  - 実装範囲の正典: 仕様書 §9（キャレット矩形取得の 3 段フォールバック、 モニタ判定、Phase 5 範囲の DPI 対応）

## Phase 6: Windows 特化（M20〜M27）

> Phase 5 完了後に着手。3 つのサブフェーズを並列に進められる。推論バックエンド トラック
> （M24/M25/M27）の前提は「Phase 5〜7 の依存関係と実行順」を参照。

| サブフェーズ | 主題 | M |
|---|---|---|
| Phase 6-A | TSF 深耕 | M20〜M23 |
| Phase 6-B | Copilot+ PC / NPU | M24 / M25 / M27 |
| Phase 6-C | ネイティブ UI | M26 |

### M20: ITfReconversion / ITfFnReconversion

- **目的**: 確定済みテキストの再変換に対応（MS-IME 互換）。
- **前提**: Phase 5 完了。
- **変更対象**: `tsf-tip/src/ReconversionFunction.cpp`、
  `tsf-tip/src/TextService.cpp`（`ITfFunctionProvider` 公開）、
  `ipc/src/Payloads.cpp`（`ReverseConvert` 追加）。
- **受け入れ条件**:
  - メモ帳で「明日」を選択し、右クリックの「再変換」または変換キーで「あした」「アシタ」「Ashita」
    等の候補が出る
  - 候補選択で範囲が置換される
- **参照仕様**: `docs/tsf-deep-integration-spec.md` §1

### M21: UI-less Mode / IME On-Off 状態管理

- **目的**: Windows 11 標準 Suggestion UI に乗る + IME On/Off の MS-IME 互換挙動。
- **前提**: Phase 5 完了。
- **変更対象**: `tsf-tip/src/CandidateListUIElement.cpp`、
  `tsf-tip/src/TextService.cpp`（`ActivateEx` でフラグ判定、
  `ITfKeyboardOpenCloseCompartment` 購読）。
- **受け入れ条件**:
  - UI-less Mode（spec §2）:
    - Windows 11 の Office 2021/365（`TF_TMF_UIELEMENTENABLEDONLY`）で TIP の自前ウィンドウが出ず、
      Windows 11 標準の候補 UI に候補が表示される
    - `pbShow == TRUE` を返すアプリ（UI element sink を持たない大多数のレガシー Win32 等）では
      `CandidateWindow` が出る
    - UI-less の環境でも、読み入力中は TIP が自前の候補窓の予測モードで予測を描く。候補の表示中は
      予測を出さない（spec §8）
  - IME On/Off 状態管理（spec §4）:
    - azooKey を選んだ直後、直前の compartment が Off でも IME On で始まる
    - 新しく開いたウィンドウ（新しい入力先）は IME On で始まる
    - 開いたことのある入力先へ戻ったとき、TIP は開閉を書き込まない（IMM32 互換層が入力先ごとの
      状態を戻すアプリでは、Off にした入力先は Off のまま）
    - 半角/全角キーで IME On/Off が切り替わり、Status を反映する。ライブ変換・候補の表示中に Off に
      すると、表示中の文字列を確定してから Off になる
    - フォーカス喪失、TIP の外からの Off、英数モードへの切替では、ライブ変換・候補の表示中なら
      表示中の文字列が確定し、学習観測は送られない（spec §4.3）
    - 確定の edit session が拒否されて再試行を待つ間に打ったキーは、次のキーで確定し直した後に
      打った順で入力される（spec §2.4.1）
    - `VK_IME_ON` で Off から On になり、On のままなら変わらない。英数モード中の `VK_IME_ON` は
      ひらがなに戻る
    - `VK_IME_OFF` で On から Off になり、Off のままなら変わらない。読み入力中・候補表示中は
      表示中の文字列を確定してから Off になる
    - 初回フォーカスから 1 秒以内でも、開閉キーと入力インジケーターのクリックによる Off は On に
      戻らない
    - `convertKeysAction` が `default` のとき変換・無変換は spec §3.2・§3.3 のとおり。`imeOnOff` の
      とき変換で On、無変換で Off になり、再変換と巡回は起きない
    - 入力インジケーターが On・英数モード・Off を「あ」「_A」「A」で表示し、左クリックで On/Off が
      切り替わる（spec §4.5）
    - 入力インジケーターの右クリックのメニューで、ひらがな・半角英数・直接入力を切り替え、
      ライブ変換と予測変換を反転して settings.json に残し、設定アプリを開ける。管理者・低 IL・
      AppContainer のプロセスではライブ変換と予測変換がグレーアウトする（spec §4.5）
    - Win+Space で別言語に切替時、およびアプリ切替時に composition が確定される
- **参照仕様**: `docs/tsf-deep-integration-spec.md` §2, §4, §8
  - 実装範囲の正典: `docs/tsf-deep-integration-spec.md` §2、§4

### M22: 半角全角 / 無変換 / 変換 / Caps

- **目的**: MS-IME 互換のキー挙動。
- **前提**: M21 完了。
- **変更対象**: `tsf-tip/src/TextService.cpp::OnKeyDown` のテーブル拡張、
  `core/src/CharacterFormCycle.cpp`（無変換キーの巡回ロジック）。
- **受け入れ条件**（F6〜F10 の字種指定確定は M64 が持つ）:
  - メモ帳で半角/全角キーを押すと IME のオン/オフがトグルする
  - 「あした」を選択して無変換キーを押すと「アシタ」→「ｱｼﾀ」→「ＡＳＨＩＴＡ」→「ASHITA」→
    「あした」と巡回する
  - 変換キーで composition 中は候補表示、なしなら再変換（「あした」を選択して変換キーで「明日」
    候補が出る）
  - 英数モードと IME Off でカタカナひらがなキー（修飾なし）を押すとひらがな入力になり、キーは
    アプリへ渡らない。Shift 付き・Alt 付きはアプリへ渡る
  - ひらがなモードで読みが無いときの Space は全角空白、Shift+Space は半角空白を入れる
    （`fullWidthSpace = true`。spec §3.7）
  - `dai3kai` → 読み「だい3かい」、`ji:kan` → 読み「じ：かん」、`kakko[` → 読み「かっこ「」になる
    （`bracketPairing = false`。spec §3.5）
- **参照仕様**: `docs/tsf-deep-integration-spec.md` §3

### M23: 複合 DisplayAttribute / ITfMouseSink

- **目的**: 文節ごとに「注目」「変換済み」「未変換」の色分け + マウスクリックで
  注目文節を移動。
- **前提**: M20 完了。
- **変更対象**: `tsf-tip/include/azookey/tsf/DisplayAttribute.h`（3 新規 GUID）、
  `tsf-tip/src/DisplayAttribute.cpp`、`tsf-tip/src/TextService.cpp`
  （文節ごとに `SetValue`、`ITfMouseSink` 接続）。
- **受け入れ条件**:
  - 一括変換（`batchRomajiConversion`）で「nihongo」入力 → Space で候補表示 → カーソル位置の文節が青背景
  - 一括変換の文節表示中に矢印キー（Left/Right）で文節を移動でき、注目文節の色が移る
  - 一括変換の preedit クリックで該当文節が注目に切り替わり、候補ウィンドウが該当文節の候補を
    表示し直す。文節を表示していないときは、クリックを食わずアプリへ渡す
  - 一括変換でない preedit（core 経由）は文節を持たない。入力中は `docs/tsf-deep-integration-spec.md`
    §5.6 の fallback 属性、候補選択中は composition 全体を注目の属性（§5.3）で表示する
- **参照仕様**: `docs/tsf-deep-integration-spec.md` §5, §7
  - 実装範囲の正典: `docs/tsf-deep-integration-spec.md` §5、§7

### M24: DirectML / NPU バックエンド

- **目的**: Copilot+ PC（NPU）/ DirectML / CUDA / CPU の自動選択と切替。
- **前提**: M8 完了（llama.cpp バインディング選定）。
  - **前提（追加）**: R2（Windows ML）の再開は、R1 と同じモデルを ONNX Runtime GenAI 形式へ
    変換できることを条件とする。zenz-v3（GPT-2）は model builder で変換できないため、Llama 構造の
    `kanakanji-edge-33m` を既定モデルに採ること（`docs/zenzai-inference-spec.md` §2.4.3 の判断基準）が
    `WinMlBackend` の前提になる。条件を満たすまでは Copilot+ PC も R1 CPU を既定とする
    （`docs/copilot-pc-backend-spec.md` §4.3）。
- **変更対象**: `inference-host/include/azookey/host/BackendSelector.h` と
  `inference-host/src/BackendSelector.cpp`（`auto` の解決。優先順位の適用は
  `inference-host/src/main.cpp`）、`inference-host/src/InferenceEngine.cpp`（エンジン分岐）、
  `inference-host/src/WinMlBackend.cpp`（新規、ONNX Runtime GenAI + Windows ML。 <!-- lint:allow path -->
  DirectML が sustained engineering 化したため旧 `DirectMlBackend.cpp` /
  `QnnBackend.cpp` の個別 SDK 実装は採らず、EP は Windows ML の自動配信に委ねる）。
- **受け入れ条件**:
  - Snapdragon X / Intel Core Ultra / NVIDIA GPU の各環境で適切な
    BackendKind が選ばれる
  - `--backend cuda` 指定で失敗時 CPU に自動フォールバック
  - R2（Windows ML）を有効にするのは、`docs/copilot-pc-backend-spec.md` §4.3 項 2 の再開条件を
    満たした後に限る
- **参照仕様**: `docs/copilot-pc-backend-spec.md` §1〜§4、§11（X-1-2）、
  `docs/proofread-view-spec.md` §1（X-3-4）
  - 実装範囲の正典: `docs/copilot-pc-backend-spec.md` §1〜§4（決定は §4.3、enum / 境界 ポリシーは §4.4、フォールバック段位は §4.5）
- **補足**:
  - **リスク**: ORT GenAI の Generator は sequence ごとの KV 分岐を持たず、製品の beam / n-best と
    NLL rerank をそのまま再現できない。NPU / GPU EP で組み込み beam search が動くかを R2 spike で
    確かめ、動かなければ ONNX Runtime session で KV を自前管理する（同 §4.4）。
  - **横断**: X-1-2 (TypingTempoTracker)・PredictWithLLM・
    X-3-4 (DetectAnomalies) はこの段階で Heavy レーンに乗せる。

### M25: mmap ロード / 省電力モード

- **目的**: モデルを mmap でロードしてメモリ圧迫を抑制、バッテリ駆動時に挙動を
  抑制。
- **前提**: M24 完了。
- **変更対象**: `inference-host/src/MmapModelLoader.cpp`、
  `inference-host/src/PowerStatusWatcher.cpp`、
  `inference-host/src/main.cpp`（`WM_POWERBROADCAST` ハンドラ）。
- **受け入れ条件**:
  - 7B gguf をロードしても WorkingSet が肥大化しない（CPU backend のロードが対象。重みを
    GPU へ載せる backend は GPU の確保が commit に計上されるので対象外。spec §5.2）
  - バッテリ駆動時に Heavy レーンが Fast にデグレ
- **参照仕様**: `docs/copilot-pc-backend-spec.md` §5, §6
  - 実装範囲の正典: `docs/copilot-pc-backend-spec.md` §5、§6

### M26: PerMonitorV2 DPI / Dark / DirectWrite

- **目的**: 候補・予測ウィンドウの DPI 換算と配色を Windows 11 のテーマに揃える。
- **前提**: M19 完了。
- **変更対象**: `tsf-tip/src/CandidateWindow.cpp`、
  `tsf-tip/include/azookey/tsf/ThemeColors.h` と `tsf-tip/src/ThemeColors.cpp`、
  `tsf-tip/include/azookey/tsf/DpiScaling.h`、`tsf-tip/src/RenderingEngine.cpp`
  （DComp + D2D + DirectWrite ラッパ）。
- **受け入れ条件**:
  - 96/144/192 DPI で正しくスケール
  - Dark/Light テーマとハイコントラストがシステムに追従
  - 背景はテーマ色の不透明な塗りとし、背景効果に未対応の OS でも同じ見た目になる
- **参照仕様**: `docs/copilot-pc-backend-spec.md` §7、`docs/native-ui-spec.md`
  - 実装範囲の正典: `docs/copilot-pc-backend-spec.md` §7、`docs/native-ui-spec.md` §1〜§4
- **補足**:
  - **範囲外**: 候補ウィンドウの描画を `RenderingEngine` へ移すこと、Acrylic 背景、
    デバッグウィンドウ（M18-3）を新しい描画へ載せること。これらは DEV-1526 の範囲で、方式と
    Acrylic を採らない根拠は `docs/native-ui-spec.md` §2.1、§4.1、§4.3 が定める。

### M27: ARM64 ビルド

- **目的**: Snapdragon X Elite / 他 ARM64 Windows をネイティブサポート。
- **前提**: M24 完了。ARM64 Windows 実機の入手（生成した ARM64 バイナリを検証する実機ゲートの前提）。
  この条件を足した経緯は
  [`docs/decisions/2026-09-arm64-hardware-start-condition.md`](../docs/decisions/2026-09-arm64-hardware-start-condition.md)。
- **変更対象**: `.github/workflows/windows.yml`（ARM64 クロスビルドジョブ追加。
  `amd64_arm64` SDK/リンカ環境 + **clang-cl** + Ninja + ARM64 toolchain。§8.1）、
  `cmake/toolchains/win-arm64-clang.cmake`、各 `CMakeLists.txt`（ARM 最適化
  フラグ。クロス時 `GGML_NATIVE=OFF` 強制。§8.2）。
- **受け入れ条件**（実行経路と課金の比較は spec §8.4）:
  - **CI 緑ゲート（必須・自動）**: 既存 x64 ランナー上の ARM64 **クロスビルド**（clang-cl
    必須＝ggml が MSVC ARM を拒否）が成功し、spec §8.1 の成果物検査を通る（ARM64 バイナリ
    生成まで。新インフラ不要）。
  - **ARM64 単体テスト実行**: `windows-11-arm` ランナーで ctest 緑。**public / private
    いずれでも label は有効**（private は従量課金）なので可視性に依らず CI 化できる。
  - **実機検証**: Snapdragon X 実機での動作確認（`gate:human-required`。CI ブロッカーに
    しない。§4.3 の NPU 非必須方針と整合）。
- **参照仕様**: `docs/copilot-pc-backend-spec.md` §8

## Phase 7: 配布・パッケージング（M28〜M34）

> 配布チャネルと署名要否の**正典仕様**は `docs/sideload-packaging-spec.md` §0。MVP の直接配布は
> 未署名 MSI（M11 / M12）、Microsoft Store は MSIX（M28。Microsoft が再署名する）、自前コード署名は
> M29 が扱う。前提は各節が持ち、Phase 6 の完了を前提としない M もある（「Phase 5〜7 の依存関係と
> 実行順」）。配布方針を決めた経緯は
> [`docs/decisions/2026-06-distribution-channels.md`](../docs/decisions/2026-06-distribution-channels.md)。

### M28: MSIX パッケージング（MS Store 向け）

- **目的**: MSIX パッケージを構成し、MS Store 配布の基盤とする。Store は Microsoft が
  再署名するため自前署名不要。MVP の直接配布は未署名 MSI（M11 / M12、spec §4）であり、
  本マイルストーンはその前提ではない（配布方針は spec §0）。
- **前提**: Phase 6 完了。
- **変更対象**: `pkg/msix/AppxManifest.xml`、`pkg/msix/Package.wapproj`、
  `pkg/msix/Assets/*.png`（新規）。
- **受け入れ条件**（Store 提出パッケージは Partner Center 提出後に Microsoft が署名するため、
  ローカル検証は**開発用自己署名テスト証明書**で行う。配布方針は spec §0）:
  - ローカル検証: 自己署名テスト証明書で署名した MSIX を、証明書を信頼させたクリーン VM で
    `Add-AppxPackage`（A は sparse 登録）成功（`compat-test/msix_install_uninstall.ps1`、残骸 0 smoke）。**対象 OS は
    §1.0 で確定する TIP 配布経路に従う**（Option A = external-location は Win10 2004/build 19041+ / Win11、
    Option B/C = `com4` により build 20348+ = Win11 21H2+。Win10 22H2 client(19045) は B/C では対象外。spec §1.1）
  - clean install / uninstall に加え、**新旧バージョン間の update（上書き）と
    失敗時 rollback** シナリオを `compat-test/msix_install_uninstall.ps1` で検証
    （実機実行は `gate:human-required`）
  - 経路ごとの対象 OS は spec §1.5 の表に従う
  - 言語バーから azooKey が選べる
  - アンインストールで `HKLM\Software\Classes\CLSID\...`（A: `regsvr32` 経路、machine-wide）/
    package manifest 由来の OS 内部 CLSID 登録（B/C）が残骸なく消える
  - 同梱辞書アセットの `ThirdPartyNotices.txt` 同梱と帰属表示が
    `docs/auto-word-registration-spec.md` §14.10 に従う。standalone NEologd 単体パックは同梱しない
    （同 §14.9）
  - Store 提出・審査・Store 署名後のインストール確認は DEV-416（Partner Center）で扱う
- **参照仕様**: `docs/msix-packaging-spec.md` §1
- **補足**:
  - **実装範囲**: `docs/msix-packaging-spec.md` §1（ただし §1.6.1 (b) 初回起動時
    DL は共有 `HttpDownloader` に依存するため M32 へ送り、M28 は (c) 手動配置を
    operative default として出荷する。§1.6.1「マイルストーン順序の制約」）。
  - **設計メモ**: 開発用 `regsvr32` スクリプトは MSIX 登録方式と混同されないよう
    `-dev` 接尾辞（`scripts/register-dev.ps1` / `unregister-dev.ps1`）で経路を分離する。
    MSIX 登録経路と開発用 `regsvr32` 経路を取り違えると登録・解除事故につながる
    ため、`compat-test/msix_install_uninstall.ps1`（残骸 0 smoke）で検証する。
    詳細は `docs/msix-packaging-spec.md` §1.1.1。

### M29: EV/OV コード署名 CI（TIP バイナリ署名。スタンドアロン MSIX 署名は延期）

- **目的**: GitHub Actions で TIP バイナリに署名する。スタンドアロン MSIX サイドロード着手時は
  署名済み MSIX も自動生成する。
- **前提**: EV/OV 証明書の手当て（調達経路は spec §2.0）。M28 完了は MSIX 署名部分だけの前提で、
  TIP バイナリ署名は M28 に依存しない。
- **変更対象**: `.github/workflows/release.yml`、GitHub Secrets 設定。
- **受け入れ条件**:
  - タグ push で、Release の MSI に同梱する TIP DLL（`azookey_tsf_tip.dll`）が署名され、
    `signtool verify /pa` が成功する（v1.0 のリリースゲート）
  - スタンドアロン MSIX サイドロードに着手する場合: タグ push で署名済み MSIX が Draft Release に
    添付され、`signtool verify /pa` が成功する
- **参照仕様**: `docs/sideload-packaging-spec.md` §2
- **補足**:
  - **位置づけ**: 自前コード署名が要る文脈は 2 つある（spec §0.1 / §2）。第三者 IME としての
    TIP バイナリ署名は、入力対象のスコープと独立した **v1.0 のリリースゲート**である。
    スタンドアロン MSIX サイドロードの署名は配布方針（spec §0）により延期する。MVP の未署名 MSI
    は評価配布に限り、署名義務の免除を意味しない。MS Store の MSIX は Microsoft が再署名するため、
    Store チャネルに限れば本マイルストーンを要しない。

### M30: WinUI 3 設定アプリ

- **目的**: TIP / Host とは別プロセスの GUI 設定アプリ。
- **前提**: Phase 5 完了（設定キーが確定）。
- **変更対象**: `settings-app/`（M11 の設定アプリを本格化）、
  `ipc/src/Payloads.cpp`（M11 の最小 `UpdateConfig` を拡張）、
  `inference-host/src/SettingsStore.cpp`（M11 の最小実装を拡張）。
  ※ M30 は M11 が導入する最小 IPC / 設定ストア（`UpdateConfig` /
  settings.json 読込・反映）の上に、UI とフル機能（横断項目・バッチ訂正等）を載せる。
- **受け入れ条件**:
  - 設定アプリで値を変更 → Host が即時反映 or 再起動指示
  - Windows 設定からの「詳細設定」起動で開く（`ITfFnConfigure`）
- **参照仕様**: `docs/settings-app-spec.md` §3、`docs/app-profile-spec.md` §6（X-2-6）、
  `docs/learning-data-management-spec.md` §15（X-2-7）、`docs/proofread-view-spec.md` §2（X-3-6）
- **補足**:
  - **UI フレームワーク**: M11「UI フレームワーク決定」に揃える。
  - **横断**: X-3-6（バッチ訂正ビュー）、X-2-6（promptPrefixByApp UI）、
    X-2-7（Persona 表示）を本マイルストーンで設定アプリ内に集約。

### M31: WiX MSI インストーラ拡張（廃止）

- **位置づけ**: 廃止。M 番号は欠番として残す。LTSC / AppX 無効環境を含む配布は
  `docs/sideload-packaging-spec.md` §4 の MSI 経路（M11/M12 で構築・公開）で扱い、
  Inno Setup 版の成果物はリポジトリに持たない（同 §4.3）。
- **参照仕様**: `docs/sideload-packaging-spec.md` §4

### M32: WinGet マニフェスト + 自動更新 + 初回モデル取得（§1.6.1 (b)）

- **目的**: `winget install dolquis.azooKey` で導入できる + アプリ内自動更新 +
  v1.0 既定のモデル初回取得（§1.6.1 (b) 初回起動時オンデマンド DL）。
- **前提**: M12（MVP の未署名 MSI の公開経路）。WinGet で配るのは v1.0 の
  正式リリースだけであり、MVP の未署名 MSI（評価配布）は載せない。したがって WinGet（§5）の
  公開は M29 の TIP バイナリ署名を前提とする（spec §0.1）。自動更新（§6）とモデル DL は署名に
  依存しない。**(b) 初回モデル DL の有効化に限り**、DEV-202（zenz GGUF
  再配布可否。`gate:human-required`）での auto-DL の承認を追加前提とする。配信元は上流 HF とし
  （CC-BY-SA、§1.6.2）、GitHub 再ホストは著者確認を条件とする（§1.6.1 ライセンス
  分岐 / §1.6.2）。WinGet（§5）/ 自動更新（§6）は DEV-202 に依存しない。
- **変更対象**: `manifests/d/dolquis/azooKey/<ver>/*.yaml`（winget-pkgs への
  外部 PR）、`inference-host/src/UpdateChecker.cpp`（新規。更新チェックは DEV-1934）、
  `inference-host/src/UpdateToast.cpp`（新規。更新の通知）、
  `inference-host/src/UpdateFetchService.cpp` と `settings-app/UpdateInstaller.cpp`（新規。MSI の
  ダウンロードと適用）、
  `inference-host/src/HttpDownloader.cpp`（WinHTTP + SHA256 共通ヘルパの
  切り出し。M36-B が再利用）。**共通 WinHTTP 基盤（セッション/プロキシ/TLS/タイムアウト）は
  M16 が先に最小導入し（`docs/ai-backend-spec.md` §6 で契約化）、M32 はその基盤上に
  GET+SHA256 ダウンロード経路を追加する**、初回モデル取得
  ロジック（既定の catalog の entry との照合 →
  `.part`→検証→rename → probe-load → `selectedPath` コミット）、設定アプリ UI。
- **受け入れ条件**:
  - winget-pkgs に PR が merge され `winget install` で導入可能
  - 更新の確認（opt-in。`autoUpdate.enabled` の既定は `false`）: 有効にしたとき、起動時と
    `checkIntervalHours` の周期で新版を検出し、設定アプリの「バージョン」に表示する。`offline` と
    secure では確認しない（spec §6.1 / §6.2）。見つけた版はトーストで 1 回だけ知らせ、押すと
    リリースページを開く（MSI のショートカットに AUMID を登録。spec §6.3「通知」）
  - MSI の適用（別の受入条件）: 見つけた版の MSI をダウンロード・SHA256 検証（Releases API の
    asset の digest）し、ユーザー承認で適用する（`msiexec /i /qn /norestart`、要再起動時は通知。
    spec §6.3）
  - **DEV-202 で auto-DL が承認されているとき**（上流 HF から、または著者確認後の
    GitHub 再ホストから。ピンは既定の catalog として常に Host に埋め込まれる）: 既定
    設定下（§1.6.1 (b) の前提ガード成立 — `autoLoadOnHostStart=true` かつ
    非 `offline`）で初回起動時に ピンと一致する GGUF を DL → SHA256 検証 →
    probe-load 成功 → `selectedPath` コミット。`offline` / `autoLoadOnHostStart=false`
    時は DL せず (c2) 明示選択に委ねる。
  - **auto-DL が承認されていないとき**: (b) DL を
    有効化せず、**(c2) ユーザー明示選択（`model.selectedPath` を `settings.json` /
    設定 UI で設定）で Zenzai がロードできること**を受け入れ条件とする。
    設定アプリの「AI 変換」ペインの取得ボタンは利用者の操作による取得であり、(b) ではない
    （§1.6.1「利用者の操作による取得」）。ファイルを置くだけ（空 `selectedPath`）では
    不合格（§1.6.1 (c2)）。DL 受け入れ項目は auto-DL 承認後に適用。
    いずれの分岐でも DL 失敗 / 不一致時は手動配置へフォールバックし Host は
    落ちない（§1.6.1 / M8 / M47 と整合）
- **参照仕様**: `docs/sideload-packaging-spec.md` §5, §6、`docs/msix-packaging-spec.md` §1.6.1
  - 実装範囲の正典: `docs/sideload-packaging-spec.md` §5、§6、および `docs/msix-packaging-spec.md` §1.6.1 (b) （初回起動時オンデマンド DL。同 §1.6.1 の取得方式・ピン・autoselect 規律に従う）

### M33: ETW / WER

- **目的**: 本番環境の観測性とクラッシュ収集。
- **前提**: Phase 6 完了（観測性はパッケージング非依存。Store MSIX の M28 には依存しない。spec §0）。
- **変更対象**: `core/src/EtwLogger.cpp`、`core/src/CrashReporting.cpp`、
  `core/src/CrashRetention.cpp`、`settings/mvp-settings.schema.json`
  （`privacy.crashReportConsent` subfield を先行導入。§3.6 / `privacy-and-secure-input-spec.md` §7）。
- **受け入れ条件**:
  - `wpr -start` でトレース取得、`wpa` で Event ID が見える
  - ETW トレース（`.etl`）に入力本文（`reading` / `surface` 等）が含まれない
    （build / env / mode によらず。spec §7.2.1）
  - `privacy.crashReportConsent = local` への明示 opt-in 後、Host クラッシュで
    `%LOCALAPPDATA%\azooKey\crashes\*.dmp` が残る
  - ダンプは許可したメタデータだけを含み、本文を含み得るメモリ・スタック・レジスタを
    収集しない（spec §8.1）
  - 既定の `privacy.crashReportConsent = off` で azooKey 管理のダンプ
    （`%LOCALAPPDATA%\azooKey\crashes\`）が書かれない（OS の WER / LocalDumps はマシン
    ポリシーで azooKey 同意スコープ外。azooKey は自身向け LocalDumps 登録をしない。spec §8.3）
  - ダンプ保持上限（既定 最新 5 / 50 MB / 30 日）超過で古いダンプが削除される（spec §8.2）
- **参照仕様**: `docs/sideload-packaging-spec.md` §7, §8 / `docs/privacy-and-secure-input-spec.md` §7（`crashReportConsent` schema）
  - 実装範囲の正典: `docs/sideload-packaging-spec.md` §7、§8

### M34: DPAPI 学習データ暗号化

- **目的**: `learning.tsv` / `user_dict.json` / OpenAI API キーをユーザースコープ
  で暗号化。M35 / M36 で追加される学習データ（`typo_corrections.tsv` /
  `auto_words.tsv`）も同等の機微情報として対象に含める。
- **前提**: Phase 5 完了。
- **変更対象**: `learning/src/DpapiCrypto.cpp`、`learning/src/LearningStore.cpp`
  （Load/Save をラップ）、`settings-app/`（API キー入力時に暗号化）。M35 / M36 のストアがある
  構成では `TypoCorrectionStore` / `AutoWordStore` の Load/Save も同様にラップ。
- **受け入れ条件**:
  - `learning.tsv.enc` が暗号化済みで、他ユーザでは復号失敗
  - 初回起動時に既存平文 TSV から暗号化形式へ移行
- **参照仕様**: `docs/sideload-packaging-spec.md` §9
- **補足**:
  - **リスク**: M16（Magic Conversion）は M34 を前提にしないため、M34 が無い構成では
    OpenAI API キーが平文で保存される（README で注意喚起する）。
    API キーの at-rest 保存は `dpapi:` prefix 規約（`docs/ai-backend-spec.md` §9）で行い、
    prefix の有無で復号/平文を分岐する。M34 の導入は設定値の移行だけで、AiBackend を変えない。

## 追加機能マイルストーン

> Phase 5〜7 の番号体系とは独立に、差別化機能として追加するもの。

### M35: 個人タイプミス学習・自動修正

- **目的**: ユーザー個人が繰り返す打ち間違い（タイプミス）を学習し、同じ
  タイプミスをしたときに正しい入力へ補正・提示する。汎用 LM 補正
  （`DebugTypoCorrection`）とは独立した、個人の打鍵の癖を学習する機能。
- **前提**: M6（Commit / Observation）完了。M7（学習）と独立に着手可能。
  Zenzai・TSF 深耕・パッケージングのいずれにも依存しない。
- **変更対象**: `learning/src/TypoCorrectionStore.cpp`、`ipc/src/Payloads.cpp`
  ・`ipc/src/Messages.cpp`（`ObserveTypo` 追加）、`inference-host/src/InferenceEngine.cpp`
  ・`Dispatcher.cpp`・`main.cpp`、`tsf-tip/src/TextService.cpp`、
  `settings/mvp-settings.schema.json`。
- **受け入れ条件**:
  - 同一タイプミスを `typo_min_count`（既定 3）回観測すると、以降の変換で
    `suggest` は `typo-correction` マーク付き候補を注入、`auto_replace` は
    補正後読みで変換する
  - しきい値未満では蓄積のみで適用されない
  - `off` で学習・適用が一切行われない
  - `typo_corrections.tsv` の Save→Load で学習内容が保持される
- **参照仕様**: `docs/typo-correction-learning-spec.md`
  - 実装範囲の正典: `docs/typo-correction-learning-spec.md` §1〜§8
- **補足**:
  - **設定**: 設定アプリの「辞書」ペインで編集する（`docs/settings-app-spec.md` §3.2）。

### M36: 新語自動取得

> M36-A（ユーザー入力マイニング）→ M36-B（リモートトレンド語）の 2 段階。
> 正典仕様は `docs/auto-word-registration-spec.md`。

#### M36-A: 新語自動取得（ユーザー入力マイニング）

- **目的**: ユーザー自身の確定履歴から辞書に無い未知語（OOV）を検出し、新語専用
  ストアに蓄積。承認済み（confirmed）の語を変換候補へ注入する。手動登録の
  `UserDictionary` とは独立した自動取得機能。
- **前提**: M6（Commit / Observation）完了のみ。M7・M32 と独立に着手可能。
  HTTP に依存しない（オフライン完結）。既定の `confirm` モードの承認 UI は M30（WinUI 3
  設定アプリ）に依存する。M30 が無い構成では `auto` モードと承認用 `newwords` CLI に限られる。
- **変更対象**: `learning/src/AutoWordStore.cpp`、`ipc/src/Messages.cpp`
  ・`ipc/src/Payloads.cpp`（`ListNewWordCandidates` / `ResolveNewWord` 追加）、
  `inference-host/src/InferenceEngine.cpp`・`Dispatcher.cpp`・`main.cpp`・
  `ZenzaiModelConverter.cpp`・`HostArgs.cpp`・`NewWordsCli.cpp`（承認用
  `newwords` CLI、spec §7-3）、`settings/mvp-settings.schema.json`。
- **受け入れ条件**:
  - `auto` モード: 辞書に無い surface を `miningMinCount`（既定 3）回確定すると
    confirmed に自動昇格し、以降の変換で `auto-word` マーク付き候補が注入される
  - `confirm` モード（既定）: 検出語は count を加算しつつ pending のまま保持され、
    `ResolveNewWord` での承認後にはじめて `auto-word` 候補として注入される。
    承認前（pending）は変換に使われない
  - 記号のみ・英数のみ・1 文字は新語として記録されない
  - reject した語は再観測しても再提示されない
  - `auto_words.tsv` の Save→Load で内容が保持される
- **参照仕様**: `docs/auto-word-registration-spec.md`
  - 実装範囲の正典: `docs/auto-word-registration-spec.md` §3〜§4・§6〜§9

#### M36-B: 新語自動取得（リモートトレンド語）

- **目的**: プロジェクトがホストする整形済みトレンド語リスト（静的アセット）を
  定期ダウンロード・検証し、新語ストアにマージする。
- **前提**: M36-A 完了 + M32 の WinHTTP 基盤（共通ヘルパ `HttpDownloader` の
  切り出し）。
- **変更対象**: `inference-host/src/TrendingWordFetcher.cpp`・
  `inference-host/src/HttpDownloader.cpp`（M32 で新規作成・共有する WinHTTP +
  SHA256 ヘルパを再利用）、`inference-host/src/main.cpp`、
  `inference-host/CMakeLists.txt`（`winhttp.lib` リンク）。
- **受け入れ条件**:
  - 起動時 + 周期で正規アセットを取得し、SHA256 検証通過時のみ取り込む
  - ハッシュ不一致のアセットは破棄しストアを変更しない
  - `trendingEnabled=false` で一切ネットワークアクセスしない
- **参照仕様**: `docs/auto-word-registration-spec.md`
  - 実装範囲の正典: `docs/auto-word-registration-spec.md` §5

### M48: アプリ別入力プロファイル

- **目的**: 前面アプリに応じて予測・学習・文体・AI backend・候補タグ重みを
  切り替える。既存 `promptPrefixByApp`（`settings/mvp-settings.schema.json`）の
  発展統合として位置づける。
- **前提**: M46 完了（セーフ入力モード）。`ForegroundAppDetector` を M46 と
  共用する。
- **変更対象**: `settings/mvp-settings.schema.json`（`profilesByApp` ブロック
  追加、`promptPrefixByApp` を後方互換で読み続ける）、
  `core/src/AppProfileResolver.cpp`、
  `ipc/`（`QueryCandidates` / `QueryPredictions` の `app`、`CandidateField.tag`）、
  `inference-host/src/Dispatcher.cpp`（候補生成・rerank へ前面アプリ識別 `app` を伝播）、
  `inference-host/src/CandidateTags.cpp`（タグ付与と boost）、
  `settings-app/`（アプリ別設定タブ）。
- **受け入れ条件**:
  - VS Code（`code.exe`）で技術語タグの候補順位が上がる
  - Outlook（`outlook.exe`）で polite タグの候補順位が上がる
  - 上の 2 件は、辞書 category から `Technical`、文体判定から `Polite` を付与する
    経路（DEV-1520）が前提
  - secure 指定アプリ（`profile.privacyMode=secure`）で学習・外部 AI が停止する
    （M46 と整合）
  - アプリ切替後 1 秒以内にプロファイルが反映される
  - 既存 `promptPrefixByApp` 値が新 `profilesByApp[].promptPrefix` として読み込まれる
    （後方互換）
- **参照仕様**: `docs/app-profile-spec.md`
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - `ForegroundAppDetector::Get()` による入力先検出とプロセス名キャッシュ
    - 解決順: `profilesByApp[process_name]` →
      `profilesByApp[window_class]` → `profilesByApp[default]` → グローバル
    - 既存 `promptPrefixByApp` 値は `profilesByApp[].promptPrefix` として読む
  - **UI**: アプリ別設定タブは M30（設定アプリ）に載る。

### M58: ローマ字一括変換（Batch Romaji Conversion）

> ローマ字で文章を最後まで打ち切り、最後に一度だけ一括変換する追加入力モード。
> 「変換のたびに思考と視線が中断される」問題の解消を狙う差別化機能。既定 OFF・
> 後方互換で、有効化時のみ動作する。M58-A（コア）→ M58-B（長文・文節再変換）→
> M58-C（AI 整文）の段階構成。正典仕様は `docs/romaji-batch-conversion-spec.md`。

#### M58-A: 一括変換コア

- **目的**: ローマ字蓄積中は推論クエリを発火せず、トリガ（Space）で全文かなを
  Zenzai でかな漢字変換し、全体確定する最小フローを実現する。
- **前提**: M6（Commit / Observation）、M13（InputState 状態機械）、M14（ライブ変換の
  状態基盤）完了。変換品質は M8 / M9（実 Zenzai とユーザー辞書）に依存する。
- **変更対象**: `core/include/azookey/core/InputState.h`（`BatchAccumulating` /
  `BatchConverting` 追加）、
  `tsf-tip/src/TextService.cpp`（`OnKeyDown` の蓄積分岐・Preedit 表示切替）、
  `core/src/RomajiKanaConverter.cpp`（蓄積運用）、`ipc/src/Messages.cpp`・
  `ipc/src/Payloads.cpp`（`QueryBatchConversion` 追加）、
  `inference-host/src/Dispatcher.cpp`・`InferenceEngine.cpp`、
  `settings/mvp-settings.schema.json`。
- **受け入れ条件**:
  - `batchRomajiConversion=true` で、ローマ字全文を蓄積中に候補/予測/ライブ変換の
    IPC が一切送られない（中断ゼロ）
  - Space で全文が一括変換され、Enter で妥当な日本語が確定する
    （例: `kyouhaiitenkidesu` → きょうはいいてんきです → 今日はいい天気です。
    既存 `RomajiKanaConverter` が実際に出力するかなで例を取り、`ii`/`oo` を `ー` に
    正規化しない前提）
  - `batchRomajiPreviewStyle` 切替で Preedit がかな / 生ローマ字に切り替わる
  - `batchRomajiConversion=false` で従来の逐次変換・状態遷移が一切変わらない
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照仕様**: `docs/romaji-batch-conversion-spec.md`
  - 実装範囲の正典: `docs/romaji-batch-conversion-spec.md` §3〜§6・§8
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - `QueryBatchConversion`（`mode="neural"`）IPC の往復、設定キー 3 種

#### M58-B: 長文・文節再変換

- **目的**: 長文の一括変換を成立させ、変換結果を文節単位で再選択できるようにする。
- **前提**: M58-A 完了、M20（再変換）。キャンセルはprimary/control共通の
  `client_id`で分離し、M51のtrace生成から独立させる。応答相関と接続の契約は
  `docs/romaji-batch-conversion-spec.md` §6.3.2を正典とする。
- **変更対象**: `inference-host/src/Dispatcher.cpp`（文境界チャンク分割・結合・協調
  キャンセル）、`ipc/`（segments 構造・`HandshakeResponse.capabilities`・共有
  `CancellationRegistry`）、`tsf-tip/src/TextService.cpp`（文節カーソル移動・候補切替 UI・
  Cancel 専用 control 接続）。
- **受け入れ条件**:
  - フレーム上限内の長文が host 側チャンク分割で変換される
  - 既定経路（単一 `partial:false`／論理バッチ）: 論理バッチの全（サブ）リクエストの
    最終応答が揃うまでは確定不可で、途中の Enter は部分結果を確定しない
  - ストリーミング拡張を採用する場合のみ: `partial:true` の途中で Enter を押しても
    部分結果が確定されず、最終応答まで確定不可
  - フレーム上限（`kMaxFrameSize` = 1 MB）を超える蓄積は TIP 側で複数リクエストへ
    事前分割され、各リクエストが上限未満で送信・変換される（フレーム上限超の単一
    リクエストは IPC 層で拒否されるため送らない）。**分割判定は元バッファ長ではなく
    シリアライズ後のフレーム/エンベロープバイト数で行う**（`reading` +（ai-cleanup の）
    `raw_romaji` + JSON/envelope オーバーヘッド込み）
  - 事前分割した複数サブリクエストは 1 論理バッチとして集約され、全サブリクエストの
    最終応答が揃ってから確定可能になる（最初のチャンクだけで Selecting に入らない）
  - 変換中の Esc / 追加打鍵で **全 in-flight サブリクエスト**がキャンセルされ、
    取り残されたサブリクエストが走り続けない
  - 変換結果の特定文節だけ候補を選び直して確定できる
- **参照仕様**: `docs/romaji-batch-conversion-spec.md`
  - 実装範囲の正典: `docs/romaji-batch-conversion-spec.md` §6.2・§6.3・§6.4（multi-segment commit の `CommitSegmentsObservation`）・§7。設計判断（out-of-band Cancel 方式、ストリーミング拡張の採否）は同 spec が定める

#### M58-C: AI 整文モード

- **目的**: `ai-cleanup` モードで誤字補正・句読点挿入・整文まで AI に委譲する。
- **前提**: M58-A 完了、M16（aiBackend）、M24（local-zenzai）、**M46（セーフ入力モード /
  プライバシー判定）**。`ai-cleanup` は全文を外部 AI（OpenAI 等）に送りうるため、M46 の
  secure ゲートを前提とする（`docs/privacy-and-secure-input-spec.md`）。
- **変更対象**: `inference-host/src/Dispatcher.cpp`・`InferenceEngine.cpp`
  （`mode="ai-cleanup"` 経路）、`settings/mvp-settings.schema.json`
  （`batchAutoPunctuation`）、M46 の プライバシー判定連携。
- **受け入れ条件**:
  - `batchConversionMode=ai-cleanup` で誤字を含むローマ字全文が補正・整文される
    （`raw_romaji` を必須送信し、生ローマ字の誤字パターンを補正に使う）
  - secure 指定アプリ / パスワード欄では `ai-cleanup` が外部 AI に送信せず `neural`
    / かな確定に fallback する（M46 プライバシー判定と整合）
  - `aiBackend=none` のとき `neural` に fallback して動作する
  - `batchAutoPunctuation` ON/OFF で句読点挿入が切り替わる
- **参照仕様**: `docs/romaji-batch-conversion-spec.md`
  - 実装範囲の正典: `docs/romaji-batch-conversion-spec.md` §5・§6.1・§7

### M59: 動的自動句読点（ライブ変換）

> ライブ変換中に、文章の適切な位置へ句読点（読点 `、` / 句点 `。`）を動的に挿入し、
> 文脈の変化に応じて削除・再配置する追加機能。既定 OFF・後方互換で、有効化時のみ
> 動作する。M58-C（一括変換 + AI 整文の句読点）とは別経路で、**通常の逐次ライブ変換中**に
> 動作する。正典仕様は `docs/dynamic-punctuation-spec.md`。

- **目的**: ローマ字でかな漢字変換しながら書くとき、句読点キーを明示的に打鍵しなくても
  IME が節境界・文末へ句読点を補い、入力変化に応じて再配置・削除する。
- **前提**: M13（InputState 状態機械）、**M14（ライブ変換）完了**。決定的ベースライン
  （`PunctuationInserter`）は M14 後に着手可能。ニューラル句読点（zenz 出力）品質レイヤは
  M8（Zenzai）に依存。安定化に X-1-2（`TypingTempoTracker`）を再利用する。
- **変更対象**: `inference-host/`（`PunctuationInserter` 新規、`Dispatcher` /
  `InferenceEngine` の `auto_punctuation` / `punctuation_style` 処理と segments 返却）、
  `ipc/`（`QueryLiveConversion` 拡張・自動句読点マーカ・`CommitSegmentsObservation`。M58-B と共有）、
  `core/`（`InputState` の Backspace 削除単位、`SegmentPos` 新規、`PunctuationRules` 新規）、
  `tsf-tip/src/TextService.cpp`（Preedit 描画・Backspace 単位・確定時の学習分離）、
  `settings/mvp-settings.schema.json`。
- **受け入れ条件**:
  - `liveConversion=true` + `dynamicPunctuation=true` で、文を打つと節境界・文末に
    句読点が現れ、続けて打つと文節構造の変化に応じて句読点が再配置・削除される
  - Enter で句読点を含む妥当な日本語が確定する
  - Backspace がかな 1 単位を削除し、自動句読点を削除単位に数えない
  - 自動句読点を含む確定で学習が汚染されない（直後に同じ読みを打って句読点なしの
    素直な候補が出る）
  - `dynamicPunctuationStyle` 切替で挿入字種が `、。` / `，．` に切り替わる
  - `dynamicPunctuationStability=onPause` でタイピング中は句読点が出ず、入力停止時に挿入される
  - `liveConversion=false` または `dynamicPunctuation=false` で句読点が一切自動挿入されず、
    従来のライブ変換・候補ウィンドウ・状態遷移が一切変わらない
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照仕様**: `docs/dynamic-punctuation-spec.md`
  - 実装範囲の正典: `docs/dynamic-punctuation-spec.md` §3〜§9
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - 品詞フィールド `segments[].pos` / `head_pos` の導出と曖昧性ガードの品詞駆動化（§7.2）
  - **設定**: 設定アプリの「入力」ペインで編集する（`docs/settings-app-spec.md` §3.2）。

### M60: ローマ字入力中インライン英単語候補

> 日本語ローマ字入力中に、英数モードへ切り替えることなく英単語を候補列へ注入し、
> 選択で英単語を確定できる追加機能。azooKey 本家 `englishCandidateInRoman2KanaInput`
> 相当。既定 OFF・後方互換。**スコープは候補注入のみ（1 語単位）**。連続英文タイプは
> 将来課題。正典仕様は `docs/inline-english-candidate-spec.md`。

- **目的**: ローマ字で `apple` と打つと、かな漢字候補に加え英単語候補（`apple` /
  `Apple` …）を注入し、英数モード切替なしで英単語を入力できるようにする。
- **前提**: M5（候補 UI）、M6（Commit / Observation）完了。生ローマ字を reading と別フィールドで
  送る M58 の原則（`docs/romaji-batch-conversion-spec.md` §4.1）を再利用する（バッファは別に持つ）。English タグ
  描画は X-2-3（`CandidateTag`）を再利用。辞書ゲーティング（品質レイヤ）は任意で、
  ベースライン（生ローマ字 + 大文字化）は辞書なしで動作する。
- **変更対象**: `tsf-tip/src/TextService.cpp`（生ローマ字バッファ保持・候補注入経路・
  英単語確定時の Observe）、`ipc/src/Payloads.cpp`（`QueryCandidates` 拡張・候補 `tag`）、
  `inference-host/`（`EnglishCandidateProvider` / `EnglishDictionary` 新規、`Dispatcher` /
  `InferenceEngine` 配線）、`learning/`（English チャネルの区別）、
  `settings/mvp-settings.schema.json`。
- **受け入れ条件**:
  - `inlineEnglishCandidates=true` で、Japanese モードのまま `apple` を打つと候補列に
    `apple` / `Apple` が現れ、選択すると英数モード切替なしで英単語が確定する
  - `inlineEnglishCaseVariants` / `fullWidthEnglishCandidate` の ON/OFF で対応する
    バリアント候補が増減する
  - `inlineEnglishMinLength` 未満の生ローマ字では英単語候補を出さない
  - 弱シグナル（例: `ko`）では英単語候補が第一候補を奪わない／自動選択されない（M63 の設定
    `mixedEnglishAutoConversion` が OFF のとき。ON のときの順位は M63 が定める）
  - 英単語確定で reading=生ローマ字として学習され、再度同じローマ字で英単語候補が
    再提示される（かな漢字学習と混線しない）
  - `inlineEnglishCandidates=false` で英単語候補が一切出ず、従来の候補生成・rerank・確定が
    一切変わらない
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照仕様**: `docs/inline-english-candidate-spec.md`
  - 実装範囲の正典: `docs/inline-english-candidate-spec.md` §3〜§8
- **補足**:
  - **設定**: Zenzai・TSF 深耕・パッケージングに依存しない。設定は設定アプリの「候補」ペインで
    編集する（`docs/settings-app-spec.md` §3.2）。

### M61: 自動カッコペアリング（Bracket Auto-Pairing）

> 開きカッコ（`（` `「` `[` `{` `"` など）を打鍵したとき、iPhone の日本語入力
> キーボードのように対応する閉じカッコを自動補完し、**カーソルをカッコの内側に置く**
> 追加機能。閉じカッコの飛び越え（スキップ）・空ペアの一括削除を含む。既定 OFF・後方
> 互換で、有効化時のみ動作する。**TIP ローカルかつ決定的で、IPC・推論ホストに依存しない**
> （M58/M59/M60 と異なる固有性質）。M61-A（コア）→ M61-B（外部化・アプリ互換・拡張）の
> 段階構成。正典仕様は `docs/bracket-pairing-spec.md`。

#### M61-A: ペアリングコア

- **目的**: 開きカッコ打鍵で対を自動挿入してカーソルを内側へ置き、閉じカッコの飛び越えと
  空ペアの Backspace 一括削除を、英数モードを含めて実現する最小フローを作る。
- **前提**: M13（InputState 状態機械）完了。確定 + カーソル配置は既存 M5/M6 の commit
  経路（`SetText` → `Collapse` → `SetSelection`）を再利用するため追加の前提なし。
- **変更対象**: `core/`（`InputState` へ新 `ClientAction` 3 種と `EditContextHint`、
  `UserActionMap` のブラケット VK 拡張〔新 `UserAction` enum 値は追加しない〕、
  `BracketTable` 新規）、`tsf-tip/src/TextService.cpp`（`OnTestKeyDown` / `OnKeyDown` の
  カッコ・Backspace 分岐、隣接文字の同期読取、カーソル内側配置、TIP ローカル設定読み取り）、
  `settings/mvp-settings.schema.json`（設定キー 5 種）。
- **受け入れ条件**:
  - `bracketPairing=true` で、`「` を打つと `「」` が入りカーソルが内側に来る。続けて
    入力するとカッコ内に入る（immediate、Enter 不要）
  - `「あ」` の `」` 直前で `」` を打つと二重化せずカーソルが `」` の外へ進む（スキップ）
  - 空ペア `「|」` の内側で Backspace を押すと開き・閉じが両方消える
  - `hiragana` と `alnum_half` の双方でペアリングが働く（`bracketPairingInAlnumMode=false`
    で英数モードのみリテラル挿入になる）
  - `bracketPairingTrigger=composition` で `「` 打鍵時に preedit に `「」` が出て、確定操作で
    カーソル内側に確定する。Esc で破棄される
  - 読取 EditSession 拒否・選択取得失敗時にリテラル挿入 / 通常 Backspace へフォールバックし、
    入力を失わない
  - `bracketPairing=false` でカッコ・Backspace・確定・候補・学習の挙動が一切変わらない
  - IPC メッセージを一切追加せず、Host 未接続でも本機能が動作する（TIP が正典
    `config\settings.json` をローカル読みして `bracketPairing` を判定。host 側 SettingsStore 非依存。§6.1）
  - `bracketPairing=true` でも空ペアでない Backspace はアプリへパススルーされ、通常削除・
    read-only 欄・Undo の挙動が変わらない（§5.3）
  - core `HandleEvent` が純粋関数のまま `EditContextHint` 注入で全分岐をテストできる（§3.1.1）
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照仕様**: `docs/bracket-pairing-spec.md`
  - 実装範囲の正典: `docs/bracket-pairing-spec.md` §3〜§6・§8
- **補足**:
  - **設定**: Zenzai・TSF 深耕・パッケージングに依存しない無 IPC 機能。設定は
    `%LOCALAPPDATA%\azooKey\config\settings.json` を TIP がローカル読みし、設定アプリの「候補」ペインで
    編集する（host CLI 経由にしない。§6.1）。

#### M61-B: 外部化・アプリ互換・拡張

- **目的**: カッコ対応表の TSV 外部化（カッコ対専用）、自動ペアするエディタでの二重化回避
  （per-app 制御。アプリリストは `bracketPairingApps` / M48 プロファイル）、対称デリミタ・
  選択囲みなどの拡張挙動を追加する。
- **前提**: M61-A 完了。per-app 制御は M48（アプリ別入力プロファイル）に統合する
  （`docs/app-profile-spec.md`）。M48 未完了時は本機能専用の最小リスト設定で先行可能。
- **変更対象**: `core/src/BracketTable.cpp`（TSV パース / マージ / ホットリロード。M17
  基盤再利用）、`tsf-tip/src/TextService.cpp`（前面アプリ判定・選択囲み・対称デリミタの
  語境界判定）、`docs/app-profile-spec.md` §4.1（M48 プロファイルへ `bracketPairing`
  フィールドを追加）、`settings/mvp-settings.schema.json`（設定キー 5 種）。
- **受け入れ条件**:
  - `bracket-pairs.tsv` でカッコ対の追加・上書き・`off` 無効化ができ、保存で次の入力から
    反映される（ホットリロード）。不正行は warning でスキップ
  - denylist 掲載アプリ（VS Code 等）でペアリングが抑制され二重化しない。allowlist ポリシーで
    掲載アプリのみ有効になる
  - `bracketSymmetricQuotePairing=true` で語境界の `"` がペアになり、語の途中では単一挿入になる
  - `bracketWrapSelection=true` で範囲選択中の開きカッコが選択を囲む
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照仕様**: `docs/bracket-pairing-spec.md`
  - 実装範囲の正典: `docs/bracket-pairing-spec.md` §4.1.1・§4.5・§4.5.0・§4.5.1・§4.9

### M62: 候補リライター層（数字・記号・半角カタカナ・英字・絵文字の異表記候補生成）

> 確定済み候補（または読み）から、数字の各種表記（漢数字・大字・ローマ数字・丸数字・
> 16/8/2 進数）、記号の関連候補、半角/全角カタカナ、英字の大小・全半角、絵文字を
> **自動派生して候補列へ注入する**追加機能。richness（X-1〜X-3。移動先は `docs/rich-features-spec.md` の転送表）
> の範囲外として、数字/記号/絵文字の異表記展開リライターは `docs/candidate-rewriter-spec.md`
> が正典である。参考実装は karukan（`karukan-engine/src/rewriter/`、MIT OR Apache-2.0）。
> **ロジック（アルゴリズム）とデータ（Mozc 由来）を分離**して扱い、karukan のコードは
> 逐語コピーせず設計移植する。M62-A（数字）→ M62-B（半角カタカナ/英字）→ M62-C（記号）→
> M62-D（絵文字）の段階構成。M62-E（日付・時刻・計算の動的候補）は M62-A の上に載る。既定 OFF・後方互換。
>
> ライセンス方針: M62-A/B はアルゴリズムのみで Mozc 由来データに依存しない（最も安全）。
> M62-C/D が Mozc 由来データ（`symbol.tsv` / `emoji_data.tsv`、BSD 3-Clause © Google）+
> Unicode CLDR を使う場合、各データの著作権表記保持とルート `THIRD_PARTY_LICENSES`
> （集約ファイルは既存。運用規約は `docs/licensing-policy.md`）への追記が前提（横断依存）。

#### M62-A: 数字リライター（コア・最小）

- **目的**: 読みが純十進数字のとき、漢数字・大字（壱弐参）・ローマ数字（ⅻ/Ⅻ）・丸数字（⑫）・
  16/8/2 進数（`0x7b` / `0173` / `0b1111011`）の異表記候補を生成し、各候補に和文注釈
  （「漢数字」「大字」「16進数」等）を付けて候補列へ注入する。
- **前提**: M5/M6（候補 UI・確定）と M13（InputState / ClientAction）完了。辞書・推論・IPC に
  依存しない決定的処理で、M61 と同じ **TIP ローカル・無 IPC・Host 非依存**モデルに乗る。
- **変更対象**: `core/`（`NumberRewriter`、および候補注釈 description フィールド）、
  `tsf-tip/src/TextService.cpp`（候補列への注入・dedup・注釈付き候補の view-model）、
  `settings/mvp-settings.schema.json`（`numberRewriter`、既定 OFF）、`core/tests/`。
- **受け入れ条件**:
  - `numberRewriter=true` で `123` の変換候補に `百二十三`/`壱百弐拾参`/`0x7b`/`0b1111011`
    等が注釈付きで出る（丸数字・ローマ数字は範囲内の入力のみ。例: `12`→`⑫`/`ⅻ`）
  - 範囲外（丸数字 51 超等）の表記はスキップし、巨大数で 16 進等を破綻させない
  - `20世紀` のような数字混在は素通し（リライトしない）
  - `numberRewriter=false` で候補・確定・学習の挙動が一切変わらない
  - `core` の純粋関数として全分岐を単体テストできる（TSF/IPC/モデル非起動）
- **参照仕様**: `docs/candidate-rewriter-spec.md` §1〜§5

#### M62-B: 半角カタカナ・英字リライター

- **目的**: 純かな候補から全角/半角カタカナ、ASCII/全角英字から半角小・半角大・全角小・全角大の
  各バリアントを生成する。英字部分は M60（インライン英単語候補）と機能重複するため **M60 設計へ
  統合**し、独立実装にしない。
- **前提**: M62-A 完了。英字部分は M60（`docs/inline-english-candidate-spec.md`）に統合。
  いずれも決定的・Mozc データ非依存で TIP ローカル可。
- **変更対象**: `core/` と `core/tests/`（カタカナリライター。写像は自前定義。リライターの
  抽象化は行わない）。加えて `katakanaRewriter` の設定伝播経路一式を `numberRewriter`
  （M62-A）と同じ範囲で変更する: `settings/`（schema と sample、既定 OFF）、
  `inference-host/`（`SettingsStore` / `Dispatcher`）、`ipc/`（`HandshakeResponse`）、
  `tsf-tip/`、`settings-app/SettingsDocument.cpp`（許可キー）と各層の focused test。
  英字分は `core/` に置かず M60 の候補注入経路へ統合する。
- **受け入れ条件**:
  - 純かな候補に全/半角カタカナ候補が注釈付きで出る。漢字混在（`愛してる`）はリライトしない
  - `katakanaRewriter=true` が settings.json から Host の `RuntimeSettings`、Handshake 応答、
    TIP の保持値まで伝播し、候補注入が実際に有効になる（各層の focused test で確認）
  - `settings/default-settings.sample.json` と settings-app の許可キーが schema と同期する
  - 英字の幅・大小バリアントが M60 の候補注入経路に統合され二重実装しない
  - 既定 OFF で既存挙動不変
- **参照仕様**: `docs/candidate-rewriter-spec.md` §18（カタカナ分。純かな判定の境界、
  半角写像と縮退規則、設定キー、既定 OFF の不変条件）と
  `docs/inline-english-candidate-spec.md` §3 / §4.3（英字分の素材と固定順）
  - 実装範囲の正典: `docs/candidate-rewriter-spec.md` §18、`docs/inline-english-candidate-spec.md` §3・§4.3

#### M62-C: 記号リライター（Mozc 由来データ）

- **目的**: 記号の関連候補チェーン（`「`→`『【〔（`）と、かな読み→記号（`かぎかっこ`→`「」`）を
  生成する。データは Mozc `symbol.tsv` 由来。
- **前提**: M62-A 完了 + ルート `THIRD_PARTY_LICENSES` への追記（Mozc BSD-3 表記保持）。
  データ駆動かつ大きくなりうるため、かな読み引きは **inference-host 側**（別プロセス）で
  `QueryCandidates` 応答に混ぜ、in-proc TIP に大データを抱えない。variant chain（小データ）は
  TIP ローカル可。chain の入口は読みではなく**候補の表層形**とする（M61 により記号キーは
  composition が空のときアプリへ渡り、記号だけからなる読みが発生しないため。
  `docs/candidate-rewriter-spec.md` §19.1）。
- **変更対象**: `core/`（読み引きの索引・順序付けと chain 表）、記号データの再ポート
  （`scripts/symbol_porter.py`）、`inference-host/`（読み引き経路と件数上限）、
  `ipc/`（`CandidateField.description` と `source == "symbol"`。M62-D と共用）、
  `tsf-tip/`（chain 展開・注釈表示・学習観測からの除外）、`THIRD_PARTY_LICENSES`、
  `docs/candidate-rewriter-spec.md`。加えて `symbolRewriter` / `symbolDataPath` の設定
  伝播経路一式を M62-A / M62-B と同じ範囲で変更する（§19.8）。
- **受け入れ条件**:
  - `「`→`『【〔（` の関連候補、`かぎかっこ`→`「」` の読み引きが出る
  - `symbolRewriter=true` が settings.json から Host の `RuntimeSettings`、Handshake 応答、
    TIP の保持値まで伝播し、chain の展開が実際に有効になる（各層の focused test で確認）
  - データ欠損時にフォールバックして既存候補が壊れない。記号 TSV が無くても chain は働く
  - `emojiRewriter` と同時に有効でも変換候補の表示件数が変わらない（§19.5 の適用順）
  - Mozc 由来データの BSD-3 表記が `THIRD_PARTY_LICENSES` とデータヘッダに保持される
- **参照仕様**: `docs/candidate-rewriter-spec.md` §19（責務境界・TSV 列定義と再ポート・
  読み引き・variant chain・件数上限・注釈・学習の扱い・設定キー・M61 との境界・
  フォールバック・ライセンス・テスト観点）

#### M62-D: 絵文字リライター（Mozc + CLDR 由来データ）

- **目的**: かな読み→絵文字（`わらい`→`😄`）と Slack 風 `:trigger` 曖昧検索（`:smile`→`😄`）を
  生成する。データは Mozc `emoji_data.tsv` + Unicode CLDR 由来。
- **前提**: M62-C 完了 + `THIRD_PARTY_LICENSES` に Mozc BSD-3 + CLDR 表記。大規模データ
  （数万行）のため Host 側配信が前提。候補窓 UX（注釈・確定動線）は M5/M14/M15 に合わせ再設計。
- **変更対象**: `core/`（EmojiRewriter ロジック・`:trigger` 曖昧検索スコアリング）、絵文字データ
  再ポート、`inference-host/`、`ipc/`、`tsf-tip/`、`THIRD_PARTY_LICENSES`、
  `docs/candidate-rewriter-spec.md`。
- **受け入れ条件**:
  - かな読み引き（完全一致・末尾注入・上限 4 件）と `:trigger` 曖昧検索
    （Exact / Prefix / Subsequence の 3 クラス）が仕様どおり働き、順序が決定的である
    （`docs/candidate-rewriter-spec.md` §9 の期待値表で検証）
  - `:trigger` モードの状態機械（同 §11）どおりに遷移し、確定文字列に `:` と検索語が残らない
  - 候補窓が注釈を表示し、UI-less / 統合候補リストでは表層形のみへ劣化する（同 §10）
  - 絵文字候補が学習ストアと `CommitObservation.shown` に載らない（同 §12）
  - 既定 OFF で既存挙動不変。データ欠損時にフォールバックして既存候補が壊れない（同 §14）
  - Mozc / CLDR 表記保持と porter の決定性（同 §15）
- **参照仕様**: `docs/candidate-rewriter-spec.md` §6〜§17（範囲・データ形式・Host 配信境界と
  IPC・検索とランキング・候補窓 UX・`:trigger` 状態機械・学習の扱い・設定・フォールバック・
  ライセンス・テスト観点）
  - 実装範囲の正典: `docs/candidate-rewriter-spec.md` §6〜§17（範囲・データ形式・Host 配信境界と IPC・検索とランキング・候補窓 UX・`:trigger` 状態機械・学習の扱い・設定・フォールバック・ ライセンス・テスト観点）

#### M62-E: 日付・時刻・計算の動的候補

- **目的**: 読み `きょう`・`あした`・`ことし`・`いま` などから、その時点の日付・年・時刻の候補（西暦・和暦・曜日を含む）を、
  `1+2=` のように `＝` で終わる式の読みから計算結果と式の候補を生成し、注釈付きで候補列へ差し込む。
- **前提**: M62-A 完了（数字キーの取り込みと TIP ローカルの候補注入の経路）。設定の伝播経路は M62-B と同じ形をとる。
  外部データを使わない決定的処理で、TIP ローカル・無 IPC である。
- **変更対象**: `core/` と `core/tests/`（日付・時刻と計算の純粋関数。時計は引数で受ける）、
  `tsf-tip/src/TextService.cpp`（先頭 1 件の直後への差し込み、時計を読む入口とテスト用の差し替え）。加えて
  `dateTimeRewriter`・`calculatorRewriter` の設定伝播経路一式を M62-B と同じ範囲で変更する: `settings/`（schema と sample、
  既定 OFF）、`inference-host/`（`SettingsStore` / `Dispatcher`）、`ipc/`（`HandshakeResponse`）、`tsf-tip/`、
  `settings-app/SettingsDocument.cpp`（許可キー）と各層の focused test。
- **受け入れ条件**:
  - `dateTimeRewriter=true` で、`きょう`・`ことし`・`いま` の変換候補の先頭 1 件の直後に、spec §20.4 の書式の候補が注釈付きで
    その順に出る。Host の候補の順序と内容は変わらない
  - 和暦が改元日で切り替わり、1 年を `元年` と書く。固定した時刻で、月末・年末・閏年のずれと和暦を core の単体テストで確かめる
  - `calculatorRewriter=true` かつ `numberRewriter=true` で、`1+2=` から `3` と `1+2=3` が出る。`numberRewriter=false` では出ない
  - 読みの `ー`・`・`・`。` の解釈と、小数点以下 10 桁への丸め（整数部と余りに分けて求める）が spec §20.6 のとおりである
  - 0 除算、桁あふれ、読みの長さと括弧の入れ子の上限では計算の候補を出さない
  - Host の候補と同じ表層の動的候補は足さず、Host の候補が残る。照合には補正後の読みを含め、候補列を組み立てる読みを使う
  - 動的候補の確定が学習ストアと `CommitObservation.shown` に載らない。secure の入力中も生成し、何も送らない
  - 一括変換、予測候補、再変換と、ライブ変換の表示に動的候補が出ない。通常の候補が 0 件のときは動的候補を足さない
  - 2 つのキーが settings.json から Host の `RuntimeSettings`、Handshake 応答、TIP の保持値まで伝播する
  - 既定 OFF で候補・確定・学習の挙動が変わらない
- **参照仕様**: `docs/candidate-rewriter-spec.md` §20（範囲・時計の注入・読み・書式・和暦・計算の文法と打ち切り・数字リライター
  との境界・差し込み位置・注釈・設定キー・学習と secure と既定 OFF・テスト観点）

#### M62 横断依存・テスト範囲

- **横断依存**: ルート `THIRD_PARTY_LICENSES`（M62-C/D と M53 辞書強化の共通の追記先。
  attribution 運用規約の正典は `docs/licensing-policy.md`。Mozc 由来データ取り込み時は
  ここへ追記する）。
  `docs/candidate-rewriter-spec.md`（IPC payload・データ形式・ライセンス・TIP/Host 責務境界・
  確定時の学習 reading 扱いの正典）。
- **候補注釈の伝送**: リライタ候補は注釈（description）付きで表示し、確定文字列には
  畳み込まない。TIP ローカルリライタ（M62-A/B）は TIP 内の注釈付き候補型と候補ウィンドウ
  view-model で description を保持する。Host 側データ駆動リライタ（M62-C/D）は
  `ipc::CandidateField` に description 欄を追加して伝送する。正典は
  `docs/candidate-rewriter-spec.md`（欄定義と互換性は §8.2、UI-less での劣化は §10.4）。
- **テスト範囲**: (a) 各リライターの core 純粋関数テスト（karukan のテストは期待値表として
  移植し、逐語コピーしない）。(b) TIP 配線側 — 候補ウィンドウ view-model が注釈を保持・表示し、
  リライタ設定が false のとき候補・確定・学習の挙動が不変であること。
  (c) 記号 / 絵文字（M62-C/D）の再ポート出力に対する round-trip テスト。
- **リスク**: Mozc 由来データ（M62-C/D）の取り込みは BSD-3 / CLDR 表記義務を新規に背負う。
  数字（M62-A）はデータ非依存で最もリスクが低く、ここから着手する。

### M63: 日英混在ローマ字入力の自動変換（Mixed Japanese-English Auto Conversion）

> 日本語入力モードのまま、英単語を含むローマ字の文を打つと、日本語部分はかな漢字に、
> 英単語部分は英字に自動で打ち分けて変換する追加機能。M60（1 語単位の候補注入・明示選択）が
> 非目標とした「自動言語判定」（`docs/inline-english-candidate-spec.md` §1.1）を、文中に英単語が
> 混ざる入力について扱う。空白を含む複数語の英文（同 §9 の「連続英文タイプ」）は対象外。
> 既定 OFF・オプトイン。
> 正典仕様は `docs/mixed-english-auto-conversion-spec.md` とし、本節は定義・依存・受け入れ条件・
> リスクだけを持つ。実現可能性と先行事例の調査記録は `docs/mixed-english-input-feasibility-report.md`
> （特定時点のスナップショット）にある。

- **目的**: `kyouhagithubnipushsita` → 「今日はGitHubにpushした」のように、英数モードへの
  切り替えも候補選択もなしに、日本語と英単語が混ざった文を入力できるようにする。
- **前提**: M60 の実機確認（`gate:human-required`）、M14（ライブ変換）、M8（Zenzai）、
  M52（変換品質ベンチ）。
  - 英語区間は英字のまま Zenzai の入力に入れるため、`core/` の `LiveConversionChunker` の
    Verbatim 分類は M63 では使わない（spec §7）。
  - NllScorer は言語判別に使わず、Track B（`docs/neural-reranker-nll-spec.md` §B1・§B5）の適用範囲は変えない（spec §3）。
- **変更対象**（spec の各章）: `tsf-tip/src/TextService.cpp`（生ローマ字の送信条件、ライブ変換要求、
  区間ごとの確定）、`core/`（日英分割器）、`ipc/include/azookey/ipc/Payloads.h` と
  `ipc/src/Payloads.cpp`（`QueryLiveConversion` / `QueryCandidates` / `LiveSegment` の拡張）、
  `inference-host/`（`EnglishCandidates`、`Dispatcher`、`InferenceEngine`）、
  `settings/mvp-settings.schema.json`、`bench/`。
- **受け入れ条件**:
  - 設定 ON で、Japanese モードのまま `kyouhagithubnipushsita` を打つと、ライブ変換と第 1 候補が
    「今日はGitHubにpushした」相当（英語区間が英字、日本語区間がかな漢字）になる
  - ローマ字かな変換の後に英字が残る英単語（例: `github`、`apple`）は、単独でも文中でもライブ変換と
    第 1 候補で英字になる
  - 1 語の composition で、ローマ字として読める英単語（例: `kite`）は既定で日本語が第 1 候補、
    英字が第 2 候補になり、先頭を Shift で大文字にして打つと英字が第 1 候補になる
  - 文中のローマ字として読める英単語は、日本語のままライブ変換と第 1 候補に出し、候補一覧に
    その区間だけを英字にした候補が並ぶ（spec §8.3）
  - 英単語候補の生成条件を満たさない日本語入力（例: `kyouha`）には英字の候補を足さない
  - 英語区間の確定は English チャネルに、日本語区間の確定はかな漢字学習に記録され、互いに混線しない
  - spec §15.2 の評価セットで、日本語だけの文の変換結果が設定 OFF のときより 1 件も劣化せず、
    自動で英字にした区間の適合率が 95% 以上である
  - ライブ変換の打鍵ごとの応答が `docs/host-availability-spec.md` §8.5.2 のライブ変換の timeout
    （150ms）内に収まる
  - 設定 OFF で、候補生成・ライブ変換・rerank・確定・学習が一切変わらない
  - 実機 Win11 での end-to-end 確認（`gate:human-required`）
- **参照**: `docs/mixed-english-auto-conversion-spec.md`（M63 の正典仕様）、
  `docs/inline-english-candidate-spec.md`（M60）、`docs/romaji-batch-conversion-spec.md`
  §4.1・§7（生ローマ字と chunk）、`docs/zenzai-inference-spec.md` §3・§8、
  `docs/host-availability-spec.md` §8.5.2（ライブ変換の timeout）、
  `docs/neural-reranker-nll-spec.md`（Track B）、`docs/mixed-english-input-feasibility-report.md`
- **補足**:
  - **ユーザー可視挙動の要求**（仕様化の前提として固定する）:
    1. 英語の可能性が高い語は、ライブ変換と第 1 候補で英字になる。日本語の可能性が高い語は
       日本語が第 1 候補になり、英字の候補は第 2 候補に置く。
    2. 1 つの composition の中に、日本語部分と英単語部分が複数混在できる。
    3. ローマ字としても読める英単語（`kite` / 来て、`same` / 鮫、`made` / まで など）は、
       既定で日本語として扱う。先頭を Shift で大文字にして打った語は英語として扱う
       （`Kite` → 英語）。
    4. 対象アプリを限定しない（設定が ON のとき全アプリで動作する）。アプリ別の重み付けは
       M48 の候補タグ重みへ委ね、M63 の必須範囲にしない。
    要求 1 の「英字を第 2 候補に置く」対象は、英単語候補の生成条件（M60 §4.2 のゲーティング。
    spec §8.2）を満たす語に限る。すべての日本語入力に英字の候補を足すと、
    M60 §4.2 が避けている雑音（`ko` で英語を出す等）になるためである。
  - **M60 との関係**: M60 の生ローマ字バッファ、英単語辞書（TSV・`.bin`・overlay）、English
    学習チャネル、`CandidateTag::English`、英語意図シグナル（`docs/inline-english-candidate-spec.md`
    §3〜§5）を再利用する。M60 は第 1 候補を英単語へ置き換えず（`docs/inline-english-candidate-spec.md` §4.3）、ライブ変換へ英単語を
    注入しない（`docs/inline-english-candidate-spec.md` §4.1）。M63 はこの 2 点を、M63 の設定が ON のときに限って変える。
    M60 の spec（§2・§4.1・§4.3）と M60 の受け入れ条件は、M63 の設定が OFF の composition に
    適用する。
    - M63 の設定（`mixedEnglishAutoConversion`）は、M60 の設定（`inlineEnglishCandidates`）が ON の
      ときだけ働く（spec §5・§14）。TIP の生ローマ字の保持条件は変えない。
    - M63 の設定が ON のとき、Shift 先頭大文字と「ローマ字かな変換の後に英字が残り、辞書に一致する」
      ことを高確度の信号として扱う（spec §8.1）。
  - **リスク**:
    - **曖昧語の誤判定**: 英単語の多くはローマ字としても読める。辞書の一致だけでは判別できず、
      M63-0 の測定では NllScorer による文脈判別も成り立たなかった。spec は自動英字化を高確度の語
      （ローマ字として読めない辞書語と Shift 先頭大文字）に絞り、ほかは英字を第 2 候補に置く
      （spec §3・§8.1）。
    - **Zenzai の入力分布外**: zenz の入力はカタカナの読みであり、英字を含む入力や英字の出力が
      学習分布にどれだけ含まれるかは M63-0 で測定する。spec は英語区間を Zenzai の外で確定し、
      英字のまま Zenzai の入力に入れる方式を採る（spec §3・§7）。zenz のモデルを差し替えるときは、
      英字を写す挙動が保たれるかを spec §15.2 の評価セットで確かめる。
    - **レイテンシ**: 分割の候補ごとに推論が増える。ライブ変換は打鍵ごとに走り、client は 150ms で
      打ち切る（`docs/host-availability-spec.md` §8.5.2）。spec §10 は打鍵ごとの推論を 1 回に限り、
      分割器の上限と打ち切りを定める。
    - **打ち間違い補正との重なり**: ローマ字かな変換の後に英字が残ることは、M35 / M55 の打ち間違い
      補正（`docs/typo-correction-learning-spec.md`）の信号でもある。英単語と打ち間違いのどちらとして
      扱うかは、分割を先に行い英語区間を補正の対象から外す（spec §12）。
    - **カスタムローマ字テーブル**: `inputStyle=custom` の表は TIP にだけあるため、Host が生ローマ字から
      かなを再計算できない（`docs/inline-english-candidate-spec.md` §4.1.1 と同じ制約）。`inputStyle` が
      `default` でない composition（カスタム表、AZIK、かな入力）では M63 は働かない（spec §5）。
    - **Backspace と編集**: 生ローマ字とかなの対応は、Backspace・読みの補正・Unicode 入力で崩れる。
      M60 §4.1 と同じく、対応が崩れたときは自動英字化を止めて通常の変換へ戻す。
    - **辞書のライセンス**: 同梱する英単語辞書は再配布可能な出典に限る（`docs/licensing-policy.md`）。
    - **プライバシー**: 生ローマ字はユーザー入力そのものであり、ログとダンプでは既存の redaction
      （`docs/privacy-and-secure-input-spec.md`）に従う。

#### M63-0: 実現性の検証と仕様化

実 pin モデルで、Zenzai が英字を含む入力を英字のまま
出力できるか、NllScorer で日本語表層と英字表層を文脈込みで比べて判別できるかを、
混在文の評価セットで測る。英単語辞書の出典とライセンスは Human Gate で確定し、spec は
辞書の形式（`docs/inline-english-candidate-spec.md` §4.4）にだけ依存する。測定結果を根拠に、
分割の担い手（TIP / Host）、IPC の拡張、ライブ変換経路、順位規則、学習、設定を
spec として確定する。

#### M63-A: 1 語の自動英字化

composition 全体が 1 語のとき、英語の可能性が高ければ
ライブ変換と第 1 候補を英字にし、低ければ英字を第 2 候補に置く。ローマ字かな変換の後に英字が
残る語（M60 §4.2 の `s_nonkana`。例: `github` → `ぎてゅb`）と Shift 先頭大文字は高確度の信号と
して扱う。`l` / `q` / `v` / `x` は内蔵のローマ字表で正規の入力（`ltu` → っ、`vaiorin` →
ゔぁいおりん）なので、文字の種類だけでは英語と判定しない。かなには変換できるが不自然な読みに
なる語（`love` → ぉゔぇ）は、分割器の「不自然なかな」の項で英語区間の側に寄せる（spec §6.3）。
かなに ASCII が残らないので確度は低く、Shift で打たない限り英字は第 2 候補になる（spec §8.1）。

#### M63-B: 文中混在

Host の分割器（spec §6）が、生ローマ字の上の混合ラティスで日本語区間と
英語区間を決める。英語区間は英字のまま Zenzai の入力に入れ、日本語区間だけを 1 回の変換で
かな漢字にする（spec §7）。確定時は区間ごとに学習する
（日本語区間はかな漢字学習、英語区間は English チャネル）。

### M64: 字種指定確定（F6〜F10）

> 読み入力中と候補選択中に F6〜F10 で、読みを字種を変えて 1 打で確定する。legacy（macOS 版）と
> Microsoft IME に共通の操作で、Windows 版には確定後の無変換キーの巡回（M22、
> `docs/tsf-deep-integration-spec.md` §3.2）しか字種を指定する手段が無い。正典仕様は
> `docs/tsf-deep-integration-spec.md` §3.6 と `docs/legacy-parity-spec.md` §1.2・§1.4 とし、本節は定義・依存・
> 受け入れ条件・リスクだけを持つ。

- **目的**: 「アイパッド」「ID」のように字種を指定した語を、候補を探さずに 1 打で確定できるようにする。
- **前提**: M13（`UserActionMap` と `InputState`）、M22（字種の変換 `CharacterFormCycle`）、
  M60（打鍵どおりの生ローマ字）。
- **変更対象**: `core/src/UserActionMap.cpp`、`core/src/InputState.cpp`、`core/src/CharacterFormCycle.cpp`、
  `tsf-tip/src/TextService.cpp`（確定経路、F10 の preserved key とデバッグ窓）、
  `tsf-tip/src/CharacterFormEditSession.cpp`。
- **受け入れ条件**:
  - `kanji` → F6 / F7 / F8 / F9 / F10 で「かんじ」「カンジ」「ｶﾝｼﾞ」「ｋａｎｊｉ」「kanji」が確定する
  - 数字を含む `dai3kai` → F6 / F7 / F8 / F9 / F10 で「だい3かい」「ダイ3カイ」「ﾀﾞｲ3ｶｲ」「ｄａｉ３ｋａｉ」「dai3kai」が
    確定する（記号を含む読みも spec §3.6 の表のとおり）
  - 候補選択中、ライブ変換の表示中、Space の応答待ちでも、表示中の候補ではなく読み全体が対象になる
  - `Kanji` と打った読みの F10 は「Kanji」（打鍵どおりの大小）、カスタムローマ字表の読みと、記号を含む
    `Kakko[` の F10 は、かなから作ったヘボン式の小文字（「kakko[」）になる
  - F7・F8 の確定だけが学習観測を 1 回送り、F6・F9・F10 と secure・学習不可の文脈では送らない
  - 読みが無いときの F6〜F10 はアプリへ渡り、Debug ビルドの Idle の F10 だけがデバッグ窓を開閉する。
    読みがある間は preserved key でもデバッグ窓を開かない
  - 英数モード・IME Off・修飾キー付きの F6〜F10 はアプリへ渡る
  - `keymap_test`・`input_state_test`・`character_form_edit_session_test`・`onkeydown_preedit_test` に上記の検証がある
  - 実機での確認（Notepad・Word・Edge・VS Code、`gate:human-required`）
- **参照**: `docs/tsf-deep-integration-spec.md` §3.2・§3.6、`docs/legacy-parity-spec.md` §1.4・§8.1、
  `docs/inline-english-candidate-spec.md` §4.1（生ローマ字）
- **補足**:
  - **リスク**:
    - **アプリのキーとの衝突**: F7 は Edge・Chrome のキャレットブラウズ、F10 は Win32 のメニューバーに使われる。
      読みがある間だけ食い、読みが無いときは必ずアプリへ渡す。
    - **preserved key**: F10 は Debug ビルドでデバッグ窓の preserved key を登録するため、`OnKeyDown` より先に
      `OnPreservedKey` へ届く。読みがある間は preserved key 側で字種指定確定へ回す。
    - **生ローマ字との対応**: 数字・記号の取り込み、Backspace、読みの補正で生ローマ字とかなの対応が崩れる。
      M60 のバッファと判定（`docs/inline-english-candidate-spec.md` §4.1）は変えず、崩れたときはヘボン式の小文字に
      戻して数字・記号は打鍵した ASCII に戻す。このとき大小と綴りが legacy と変わる（spec §3.6）。

### M66: 文節の伸縮と部分確定

> 通常変換の候補選択中に、Shift+← / Shift+→ で先頭の文節の長さを変え、その文節だけを確定して残りの読みの変換を
> 続ける。legacy（macOS 版）にある操作で（parity 監査 P-09）、Windows 版の通常変換は読み全体しか確定できない。
> 正典仕様は `docs/segment-editing-spec.md` とし、本節は定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: 長い読みの区切りを変換器が誤ったとき、読みを消して打ち直さずに、先頭の文節から順に正しい候補で
  確定できるようにする。
- **前提**: M13（`UserActionMap` と `InputState`）、M23（文節ごとの表示属性）、M64（字種指定確定の経路）。
  モデルを通らない経路で先頭文節の候補に残りの読みを使う部分だけが M65（ラティス変換）にも依存する。語の境目の制約と
  先頭の区間の候補の取り出し（`docs/lattice-conversion-spec.md` §7.3）は本 M で足す。
- **変更対象**: `core/include/azookey/core/UserAction.h`、`core/src/UserActionMap.cpp`、
  `core/include/azookey/core/InputState.h`・`core/src/InputState.cpp`、`core/include/azookey/core/ClientAction.h`、
  `tsf-tip/src/TextService.cpp`（先頭文節の要求と応答待ちの保留、部分確定と F6〜F10 の部分確定の edit session、
  表示属性、観測）、`tsf-tip/src/DisplayAttribute.cpp`、
  `ipc/include/azookey/ipc/Payloads.h`・`ipc/src/Payloads.cpp`（残りの読み）、
  `inference-host/src/Dispatcher.cpp`（先頭文節の要求の補正の停止と、残りの読みの受け渡し）、
  `inference-host/src/InferenceEngine.cpp`（ラティスへの残りの読みの受け渡し）、core のラティスの部品
  （`docs/lattice-conversion-spec.md` §7.3 の語の境目の制約と先頭の区間の候補の取り出し）。
- **受け入れ条件**:
  - 一括変換 OFF の候補選択中に、Shift+← / Shift+→ が先頭文節の長さを spec §4 のとおりに変え、短くなるたびに
    先頭文節の読みで候補窓用の要求が出て、窓が先頭文節の候補に替わる。読み全体に戻ると、Space で出した候補に戻る
  - 先頭文節の要求は spec §5.1 のフィールドを送らず、残りの読みを添える。待つ前の長さの応答は使われない
  - 先頭文節の候補を待つ間のキーが保留され、候補が替わった後に打った順に再生される。伸縮中の ← / → もアプリへ渡らず、
    待つ間の候補窓のクリックは受けない。待つ間に読み全体へ戻ったとき、Esc、IME を Off にするキー、英数モードへの切替、
    フォーカスの喪失で、出している要求が取り消される。Off・英数モードへの切替・フォーカスの喪失は先頭文節を読みのまま
    確定し、観測しない。待つ間の文字入力は保留され、候補が替わった後に表示中の文字列を確定する
  - 候補窓用の 750 ms の期限と Host の喪失では、先頭文節の読みのローカル候補で窓が開く。`corrected_reading` を持つ
    応答と、読みが要求と違う候補は使われず、ローカル候補に落ちる
  - 先頭文節が読みの一部だけを覆うとき、Enter・→・Ctrl+F・数字・候補窓のクリック・F6〜F10 で先頭文節だけが確定し、
    残りの読みの候補窓が開く。確定した文字列に表示属性が残らない。`ShiftStart` が失敗したときも、composition を
    始め直して残りの読みが残る。確定の edit session が拒否されたときは、確定し直すまで残りの読みの要求を出さない
  - 伸縮中の ← / Ctrl+B は消費され、Backspace は読み全体へ戻って末尾を消す。文字入力・句読点の確定・Ctrl+Shift+U は
    表示中の文字列を確定し、Esc は入力を取り消す
  - 先頭文節が読み全体を覆うときの各キーの挙動は、`docs/legacy-parity-spec.md` §1.2・§1.4 のとおりで、本 M の規則を当てない
  - 読み入力中とライブ変換の表示中の Shift+← / Shift+→、Ctrl+I / Ctrl+O はアプリへ渡る。Space の応答を待つ間の
    Shift+← / Shift+→ は、窓が開いた後に伸縮として再生される。一括変換と TIP の前処理の候補窓の Shift+← / Shift+→ は、
    Shift の無い ← / → と同じに扱われる
  - 部分確定のたびに、先頭文節の読みと確定した表層の対だけが観測され（観測の有無は spec §8）、残りの読みの要求の
    左文脈に確定した表層が入る
  - 伸縮中は先頭文節が Focused、残りの読みが Converted で描かれる
  - 先頭文節の要求では、Host が読みを補正せず `corrected_reading` を返さない。モデルを読まない構成で、残りの読みを
    添えた要求の候補が、語の境目の制約を掛けたラティスの先頭文節の表層になる。先頭文節の要求でない要求には、spec §5.3 の
    規則を当てない
  - 語の境目を 1 つ持つ制約で取り出した先頭の区間の候補が、全列挙の結果と一致し、後ろの区間の経路が多くても N 件そろう
    （`docs/lattice-conversion-spec.md` §11）
  - `input_state_test`・`keymap_test`・`onkeydown_preedit_test`・`display_attribute_test`・`payloads_test`・
    `dispatcher_test`・`engine_lattice_test` とラティスの部品の試験に、上記の検証がある
  - 実機での確認（Notepad・Word・Edge・VS Code と UI-less の構成、モデルあり・なし、`gate:human-required`）
- **参照**: `docs/segment-editing-spec.md`、`docs/legacy-parity-spec.md` §1.1・§1.2・§1.4、
  `docs/tsf-deep-integration-spec.md` §3.6・§5.3〜§5.5、`docs/lattice-conversion-spec.md` §7.3・§11
- **補足**:
  - **範囲**: 変換した文を複数の文節に分けて並べ、注目する文節を移す編集と、確定した文節へ戻る編集は含めない
    （「スコープ外」）。Space の候補列の先頭に先頭文節の候補を並べる legacy の挙動も含めない。M64 の受け入れ条件の
    「読み全体が対象」は、先頭文節が読み全体を覆うときの挙動で、伸縮中の F6〜F10 は先頭文節を対象にする。
  - **リスク**:
    - **部分確定のアプリ差**: `ITfComposition::ShiftStart` で composition の先頭をずらしたとき、確定した文字列の扱いと
      元に戻す単位がアプリによって違う。失敗したときは composition を始め直す（spec §6.2）。実機で確かめる。
    - **遅延**: 伸縮のたびに先頭文節の候補を取り直す。Zenzai の予算 600 ms と候補窓の期限 750 ms の内に収まらない
      ときは、TIP のローカル候補で窓を開く（spec §5.2）。
    - **右の文脈**: Zenzai は先頭文節の読みだけを変換するので、縮めた先頭文節では後ろの語で決まる同音異義語を
      誤りやすい（spec §5.3）。

### M67: 入力欄の種類（InputScope）による入力挙動の切替

> アプリが TSF の `GUID_PROP_INPUTSCOPE` で伝える入力欄の種類に応じて、URL・メール・数値・電話・半角英数の欄では英数モードで
> 入力を始め、カッコ補完と自動句読点を止める。検索欄ではひらがなのまま、自動句読点だけを止める。正典仕様は
> `docs/app-profile-spec.md` §13 とし、本節は定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: 入力欄ごとに英数モードへ手で切り替える手間を省く。アプリ単位の切替（M48）を、入力欄単位へ細かくする。
- **前提**: M46（入力 scope の読み取りと secure 判定。本 M はその判定を変えない）、M48（共通 resolver とプロファイルの継承）、
  M21・M22（英数モードと入力インジケーター）、M59（自動句読点。抑制は要求の `auto_punctuation` と TIP の待ちで行う）、
  M61（カッコ補完）。
- **変更対象**: `tsf-tip/src/AiInputGuard.cpp`（同じ読み取りから欄の種類を得る）、`tsf-tip/src/TextService.cpp`（入口のモードと
  戻し、カッコ補完と `auto_punctuation` の抑制、ログ）、`core/src/AppProfileResolver.cpp`（プロファイルの `inputScopeSwitching`）、
  TIP の設定スナップショット、`settings/`（schema と sample。`inputScopeSwitching` は既定 ON）、`settings-app/`（全体の項目と
  アプリ別の編集ダイアログ）と各層の focused test。
- **受け入れ条件**:
  - URL・メール・数値・電話・`IS_ALPHANUMERIC_HALFWIDTH` の欄に入ると英数モードになり、離れると入る前のモードに戻る。
    新しい document の初回フォーカスで TIP が IME を On にした後（1 秒以内の戻しを含む）も英数モードで始まる。その欄で利用者が
    切り替えたモードは、その欄にいる間保たれる
  - その欄では入力モードによらずカッコ補完が働かず、プロファイルの `bracketPairing: "on"` でも働かない。その欄と検索欄では
    自動句読点の要求の `auto_punctuation` が `false` になる。検索欄の入口のモードは変わらない
  - composition があるとき、持ち越した入力があるとき、IME が Off のときは切り替えず、その欄では後から切り替えない。
    フォーカス時に scope を読めなければ、最初のキーの前に 1 回だけ読み直す
  - IME を有効にした時点でフォーカスのある欄も判定する（有効化から戻った後に判定し、読めなければ最初のキーの前に読む）
  - 利用者の開閉キーと入力インジケーターでの On ではひらがなになり、その欄では英数モードを適用し直さない。離れるときは、
    入る前のモードへ戻る（IME が Off で入り、利用者の操作によらない On で英数モードになった欄ではひらがな、英数モードで
    入った欄では英数モード）
  - secure の欄では切り替えず、secure・学習・AI 送信の判定が本 M の導入前と同じである（M46 の試験が通る）。`IS_URL` と
    `IS_PRIVATE` の組では英数モードになり、学習と AI 送信の停止が保たれる
  - InputScope を返さないアプリと、spec §13.2 の表に無い値の欄では、挙動が変わらない
  - グローバルとプロファイルの `inputScopeSwitching: false` で、切替と抑制をすべて行わない
  - 実機での確認（Edge・Chrome・Firefox の各種の欄とアドレス欄、InPrivate、Windows の検索欄、メモ帳、Excel の最初の打鍵、
    Microsoft IME との比較。`gate:human-required`）
- **参照**: `docs/app-profile-spec.md` §13、`docs/privacy-and-secure-input-spec.md` §4.3、
  `docs/tsf-deep-integration-spec.md` §4.2・§4.3・§4.5
- **補足**:
  - **既定**: `inputScopeSwitching` は既定 ON とする（根拠は spec §13.1・§13.6）。M59・M61・M62 の追加機能は既定 OFF だが、
    本 M は既定 ON である。
  - **リスク**:
    - **アプリの誤報告**: 本文を打つ欄に URL などの scope を付けるアプリでは、日本語入力が英数モードから始まる。アプリ別の
      `inputScopeSwitching: false` で外せる。主要なアプリを実機で確かめる。
    - **Microsoft IME との差**: 値ごとの入口のモードが Microsoft IME と違うと、利用者が戸惑う。Human Gate で比べ、差があれば
      spec を改める。

### M68: 候補窓のページ送り

> 候補選択中の候補を 9 件ずつのページに分け、PageUp / PageDown でページを送り、数字でいまのページの候補を選ぶ。
> Windows 版の候補窓は全件に通し番号を振り、数字で選べるのは 1〜9 件目だけで、候補選択中の PageUp / PageDown は
> アプリへ渡る（parity 監査 P-11）。正典仕様は `docs/legacy-parity-spec.md` §1.2・§1.4「候補のページ」、
> `docs/native-ui-spec.md` §4.1・§5.2、`docs/tsf-deep-integration-spec.md` §2.3 とし、本節は定義・依存・受け入れ条件・
> リスクだけを持つ。

- **目的**: 10 件目以降の候補も数字で選べるようにし、候補選択中の PageUp / PageDown でアプリの画面が動かないようにする。
- **前提**: M13（`UserActionMap` と `InputState`）、M19・M26（候補窓の配置と描画）、M21（`CandidateListUIElement`）。
- **変更対象**: `core/include/azookey/core/UserAction.h`（`UserActionEvent` のページ単位の印）、`core/src/UserActionMap.cpp`、
  `core/src/InputState.cpp`、`tsf-tip/src/CandidateWindow.cpp`、`tsf-tip/src/CandidateUiCoordinator.cpp`、
  `tsf-tip/src/CandidateListUIElement.cpp`、`tsf-tip/src/TextService.cpp`（数字の解決と TIP の前処理の候補窓）。
- **受け入れ条件**:
  - 10 件以上の候補で、窓がいまのページ（9 件まで）だけを描き、行頭の番号がページ内の `1.`〜`9.` になる。位置の行が
    全件での番号と件数を出す
  - 数字（テンキーを含む）がいまのページの n 件目を確定し、n 件目が無いページでは消費して何もしない。一括変換の
    複数文節では選択だけが移る
  - 候補選択中の PageDown / PageUp が、次 / 前のページのページ内の同じ位置（無ければ末尾）へ選択を移し、端のページでは
    巡回する。ページが 1 つだけのときは消費して何もしない。どちらもアプリへ渡らない
  - Space・↓ と Shift+Space・↑ が 1 件ずつ動き、ページの端でいまのページが替わる。ページ送りで選択が変わったときも、
    選択中の候補が表示用の preedit に反映される
  - Space の応答待ちと先頭文節の候補待ちの PageUp / PageDown が保留され、窓が開いた後に再生される。Selecting と
    絵文字検索の一覧のほかでは、PageUp / PageDown はアプリへ渡る
  - ページを替えても窓の位置と大きさが変わらず、最後のページの空いた行はクリック領域にならない。1 ページの行が
    作業領域に収まらないときは、ページの中で描く範囲が選択に追従する
  - 通常変換、先頭文節、一括変換の文節、TIP の前処理の候補窓、再変換の一覧に同じ規則が掛かり、予測モードには
    掛からない。絵文字検索の一覧にはページの表示と PageUp / PageDown だけが掛かり、数字は検索語を伸ばす
  - UI-less で、`GetPageIndex` が 9 件ずつのページの先頭を、`GetCurrentPage` が選択を含むページを返し、ページが
    替わると `TF_CLUIE_CURRENTPAGE` が、区切りが件数で変わると `TF_CLUIE_PAGEINDEX` が立つ。`SetPageIndex` が正しい配列を
    受けて、アプリが描く間はその区切りで数字と PageUp / PageDown を解き、一覧が替わる（`TF_CLUIE_STRING`）とその区切りを
    捨てる。不正な配列には `E_INVALIDARG` を返す
  - `keymap_test`・`input_state_test`・`candidate_window_dpi_test`・`candidate_ui_coordinator_test`・
    `onkeydown_preedit_test` に、上記の検証がある
  - 実機での確認（Notepad・Word・Edge・VS Code と UI-less の構成で、ページの表示、数字、PageUp / PageDown が
    アプリへ渡らないこと、`SetPageIndex` を呼ぶアプリの有無。`gate:human-required`）
- **参照**: `docs/legacy-parity-spec.md` §1.2・§1.4・§1.6.2・§9.2、`docs/native-ui-spec.md` §4.1・§5.2・§7、
  `docs/tsf-deep-integration-spec.md` §2.3・§2.8、`docs/segment-editing-spec.md` §4
- **補足**:
  - **外部挙動の変更**: 10 件を超える候補では「10.」以降の通し番号が無くなり、窓は 9 行までになる。候補選択中の
    PageUp / PageDown はアプリへ渡らない。
  - **リスク**:
    - **アプリが描くページとの食い違い**: `SetPageIndex` を呼ぶアプリでは、アプリの区切りで数字を解く。9 件を超える
      ページの 10 件目以降は数字で選べない。どのアプリが呼ぶかは実機で確かめる。
    - **窓の高さ**: 窓を 1 ページの高さに固めるので、最後のページの候補が少なくても窓は縮まない。

### M69: 確定の取り消し

> 確定の直後に Ctrl+Backspace を押すと、直前の確定を確定する前の読みの composition へ戻す。Windows 版には
> 確定を取り消す操作が無く、誤って確定すると文字を消して打ち直すしかない。正典仕様は `docs/commit-undo-spec.md` とし、
> 本節は定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: 確定した直後に誤りに気づいたとき、読みを打ち直さずに変換し直せるようにし、選び直しを訂正の信号として
  学習に入れる。
- **前提**: M13（`UserActionMap` と `InputState`）、M22（無変換の巡回が直近の確定を記録する仕組み）、M54
  （`CommitCorrection`）、M66（部分確定）。
- **変更対象**: `core/include/azookey/core/UserAction.h`（`UndoCommit`）、`core/src/UserActionMap.cpp`、
  `core/src/InputState.cpp`、`tsf-tip/src/TextService.cpp`（取り消しの対象の記録と破棄、キーの判定、学習）、
  取り消しの edit session（`tsf-tip/src/TextService.cpp`。`tsf-tip/src/CharacterFormEditSession.cpp` の直近の確定と同じ手順で確かめる）。
- **受け入れ条件**:
  - spec §4.1 の各確定の直後の Ctrl+Backspace で、確定した表層が確定する前の読みの composition に置き換わり、
    `Composing`（ライブ変換 ON は `Previewing`）になる。Space で候補窓が開き、Esc で文字列が消える
  - 戻す読みが spec §5 のとおりになる（typo 補正・英単語・日英混在の候補でも composition の読み、生ローマ字、
    句読点の確定は句読点を足す、F6〜F10 は字種を変える前の読み）。自動句読点は戻らない
  - spec §4.1 の対象にしない確定の後、および spec §4.2 の条件が欠けるとき（別のキーの後、キャレットの移動、別の
    context、IME Off、英数モード、composition がある間）は、Ctrl+Backspace がアプリへ渡る。修飾キーだけの押下では
    取り消しの対象を捨てない。取り消しに使った Ctrl+Backspace のキーリピートは消費され、戻した入力を消さない
  - 確かめ直しの失敗、同期の edit session の拒否、composition を始められないときは、文書が変わらず Ctrl+Backspace が
    アプリへ渡る。composition を始めた後に読みへ置き換えられないときは、確定した表層のまま composition を終えて
    キーを消費する
  - Ctrl+Shift+Backspace は忘却のまま変わらない。取り消しで、忘却の対象、即 Backspace の `undo` の窓、無変換の巡回の
    直近の確定が捨てられ、typo の確定直後の打ち直しの窓が閉じる
  - 戻した入力の最初の確定（部分確定でない）が、取り消した確定の観測と同じ読みで違う表層の観測を送ったときだけ、
    取り消した観測の組の `CommitCorrection{kind:"undo"}` が 1 回送られる。同じ表層の選び直し、読みの変更、部分確定、
    Esc、secure・学習不可の文脈、M63 の区間ごとの観測を送った確定の取り消しでは送られない。自動句読点の組は比べる組に
    数えない。取り消した時点では学習のメッセージが送られない
  - 部分確定の後は、残りの読みを確定して Idle に戻った後の確定だけが戻り、先に確定した先頭文節へは遡らない
  - secure の文脈でも取り消しが働き、学習のメッセージが Host へ送られず、読みと表層がログに出ない
  - `keymap_test`・`input_state_test`・`onkeydown_preedit_test` に上記の検証がある
  - 実機での確認（Notepad・Word・Edge・Chrome・VS Code・Excel のセル編集・スタート検索、Microsoft IME との比較。
    `gate:human-required`）
- **参照**: `docs/commit-undo-spec.md`、`docs/legacy-parity-spec.md` §1.1・§1.2・§1.4・§7、
  `docs/user-learning-enhancement-spec.md` §4.1、`docs/segment-editing-spec.md` §6.1、`docs/tsf-deep-integration-spec.md` §1.1・§3.2
- **補足**:
  - **外部挙動の変更**: 確定の直後の Ctrl+Backspace は、アプリの単語削除にならない。設定キーは置かず、既定で働く。
  - **範囲**: 2 回以上前の確定への遡り、取り消しのやり直し、一括変換の確定の取り消しは含めない。取り消した確定の
    学習観測は Host から取り除かない（spec §7）。
  - **リスク**:
    - **アプリ差**: 確定した文字列の範囲で composition を始めたときの扱いと、アプリの元に戻すの単位が、アプリに
      よって違う。条件を確かめ直してから書き換え、書き換えられなければキーをアプリへ渡す（spec §6）。実機で確かめる。
    - **単語削除との衝突**: 確定の直後に単語削除のつもりで Ctrl+Backspace を押すと、読みが戻る。戻した読みは Esc で
      消せる。

### M70: 入力方式の追加（AZIK・かな入力）

> 設定 `inputStyle` に AZIK とかな入力（JIS 配列）を足す。legacy（macOS 版）は、ローマ字表とカスタム表のほかに
> AZIK とかな入力を選べる（parity 監査 P-18）。正典仕様は `docs/input-style-spec.md` とし、本節は定義・依存・
> 受け入れ条件・リスクだけを持つ。

- **目的**: AZIK とかな入力の利用者が、打ち方を変えずにこの IME を使えるようにする。あわせて、カスタムローマ字表で
  英字の大文字と小文字を区別し、Shift 付きの英字に別の規則を書けるようにする。
- **前提**: M13（キーの写像の 2 層と `InputState`）、M17（カスタムローマ字表の表駆動の変換）、M22（開閉キーと英数モード）、
  M30（設定アプリの入力ペイン）。
- **変更対象**: `core/src/RomajiKanaConverter.cpp`（表駆動の変換での大文字と小文字）、
  `core/src/CustomRomajiLoader.cpp`（大小を区別する読み込みで、規則を小文字に正規化しない）、
  `core/include/azookey/core/AzikTable.h`・`core/src/AzikTable.cpp`（AZIK の内蔵表。新規）、
  `core/include/azookey/core/KanaInput.h`・`core/src/KanaInput.cpp`（かなの表と濁点・半濁点の合成を持つ純関数。新規）、
  `tsf-tip/src/TipLocalSettings.cpp`（`inputStyle` の読み込み）、
  `tsf-tip/src/TextService.cpp`（かな入力のキーの経路、各機能の除外）、`inference-host/src/SettingsStore.cpp`、
  `settings/mvp-settings.schema.json`・`settings/default-settings.sample.json`、`settings-app/SettingsFields.cpp`・
  `settings-app/SettingsDocument.cpp`・`settings-app/Strings/ja-JP/Resources.resw`、`docs/settings-app-spec.md`（設定キーの表）、
  `THIRD_PARTY_LICENSES`（上流の MIT の表記と AZIK の考案者）。
- **受け入れ条件**:
  - TIP・Host・設定アプリが `inputStyle` の `azik` と `kanaJis` を読み、列挙外の値を `default` として扱う。既定値は
    `default` のままで、既定の入力の結果が変わらない
  - AZIK の表が spec §3.1 の版から写され、全角のキーが ASCII に戻り、`-` と `ji` の規則がある。`kk` → きん、`nt` → にち の
    ように、内蔵ローマ字表の特例を通らない。`;` が っ、`:` が ー、`-` が ー になる（composition が空で、絵文字検索が
    有効なときの `:` を除く）。確定時に残る `n` は英字のまま
  - かな入力で、spec §4.2 の全キーが Shift の有無ごとに表どおりのかなを生む。ろキーと ¥ キーが分かれ、スキャンコードの
    無いキーは VK から写される。拡張キーとテンキーは表を引かない
  - かな入力のキーは、キーの写像より前にスキャンコードで判定され、VK によらず文字の入力になる。絵文字検索の入口・
    カッコ補完・記号の全角化より先に表で引かれ、カッコ補完は表が生む 「 」 にだけ働き、表の 、。 は明示句読点として働く
  - ゛ ゜ が直前の 1 文字と合成され、合成できないときは単独で入る。Backspace が合成した文字を 1 回で消す
  - かな入力の Idle で数字の段のキーが composition を始め、候補窓の表示中の Shift なしの `1`〜`9` は候補番号になる。
    英数モードと IME Off では、キーがアプリへ渡る
  - AZIK とかな入力で `raw_keys` と `alt_readings` を送らず、F9・F10 がヘボン式になる。かな入力で生ローマ字を送らず、
    一括変換と絵文字検索の `:` の入口が働かない（spec §5・§6）
  - カスタム表の大文字の規則が Shift 付きの打鍵だけに当たり、大文字の規則が無いときは小文字の規則に落ちる
    （`docs/legacy-parity-spec.md` §5.1）
  - 設定アプリの入力ペインの「ローマ字・かな入力」で 4 つの方式を選べ、`customRomajiTablePath` は `custom` のときだけ有効になる
  - `THIRD_PARTY_LICENSES` に、AZIK の表の出典（上流の MIT の表記）と考案者が記される
  - core・TIP・settings の試験に、spec §8 の検証がある
  - 実機での確認（JIS 配列の機械でのかな入力の全キー、JIS 配列の機械を 101 配列のドライバで使う構成、AZIK の `;` `:` を
    JIS 配列と US 配列で打つこと、MS-IME のかな入力との比較、メモ帳・Word・Edge。`gate:human-required`）
- **参照**: `docs/input-style-spec.md`、`docs/legacy-parity-spec.md` §1.5.3・§5、
  `docs/tsf-deep-integration-spec.md` §3.1・§3.5・§3.6
- **補足**:
  - **範囲**: US 配列のかな入力は M70 には含めない（M75 で扱う）。legacy の表エディタ・プリセット・書き出し、
    Alt+カタカナひらがな でのローマ字入力とかな入力の切替も含めない（spec §1）。
  - **外部挙動の変化**: カスタム表に大文字で書いた規則は、Shift なしの打鍵に当たらなくなる
    （`docs/legacy-parity-spec.md` §5.1）。小文字だけの表と、既定の `default` の結果は変わらない。
  - **リスク**:
    - **AZIK の表の出典**: 上流は表を起こした資料を記さず、原典にも明示の利用条件が無い。写すのは spec §3.1 の版に
      限り、版を上げるときは出典と条件を確かめ直す。
    - **物理位置で引くこと**: スキャンコードを書き換えるリマップツールや、VK だけを注入する入力では、刻印と違うかなに
      なりうる。実機で確かめる。
    - **候補窓の数字キー**: かな入力でも Shift なしの `1`〜`9` は候補番号なので、候補窓の表示中に ぬ・ふ・あ などを
      打つと候補を選ぶ。MS-IME と比べて確かめる。

### M72: 確定した文字列の読みのプロパティ

> 確定した文字列に、TSF のプロパティ `GUID_PROP_READING` で読みを付ける。Windows 版は確定した文字列に読みを付けない
> ので、Excel のふりがなのように入力したときの読みを使うアプリの機能が働かない可能性がある。アプリがこのプロパティを
> 読むかは一次情報で確かめられないので、実機の観測で採否を決めてから実装する。正典仕様は
> `docs/tsf-deep-integration-spec.md` §5.8 とし、本節は定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: 入力したときの読みを、TSF を通してアプリへ渡す。
- **前提**: M23（確定の edit session での property の扱い）、M46（secure の判定）、M64（字種指定確定）、M66（部分確定）、
  M69（確定の取り消し）。
- **変更対象**: `tsf-tip/src/TextService.cpp`（確定と部分確定の edit session）、取り消しの edit session
  （`docs/commit-undo-spec.md` §6。M69 が置く）、`tsf-tip/src/DisplayAttribute.cpp`（property の設定と消去の共通処理）。
- **受け入れ条件**:
  - 実機の Excel（デスクトップ版）で spec §5.8.3 の観測を行い、結果と採否が spec §5.8 に記録されている
    （`gate:human-required`）。採らないときは、以下を実装しない
  - 読み全体の確定、候補の確定（数字キーによる選択を含む）、句読点キーによる確定、予測の受理、F6〜F8 の字種指定確定で、
    確定した表層の範囲に、確定した候補の読みが `VT_BSTR` で付く。一括変換の複数文節の確定では文節ごと、部分確定では先頭文節の範囲に付く
  - secure の文脈、Windows Store アプリの中、spec §5.8.4 の「付けない場合」の確定では付かない
  - 確定の取り消しで戻した読みの composition に、取り消した確定の読みが残らない
  - property の取得や設定に失敗しても確定が止まらず、ログに読みと表層が出ない
  - TIP の打鍵の試験に、上記の検証がある
  - 実機での確認（Excel のセルのふりがな、Word、Notepad、Microsoft IME との比較。`gate:human-required`）
- **参照**: `docs/tsf-deep-integration-spec.md` §5.3・§5.4・§5.6・§5.8、`docs/segment-editing-spec.md` §6.2、
  `docs/commit-undo-spec.md` §6、`docs/privacy-and-secure-input-spec.md` §5
- **補足**:
  - **外部挙動の変更**: 採用すると、設定キーなしで、確定した文字列の読みがアプリへ渡る。アプリはこれを文書に
    保存しうる。
  - **リスク**:
    - **効果が確かめられない**: アプリがこのプロパティを読むかは一次情報に無い。観測で効果が無ければ実装しない。
    - **表記の食い違い**: 値の表記は一次情報に無い。アプリが期待する表記と違うと、ふりがなが付かないか崩れる。
      実機で確かめる。

### M73: 同音異義語の使い分けの注記

> 同音異義語の候補に、使い分けを示す短い注記を出す。候補の `description` 欄と注記付きの候補窓は M62 で用意されて
> いるが、同音異義語の注記のデータが無いので、「制作」と「製作」のような候補を字面だけで選び分ける必要がある。
> 正典仕様は `docs/homophone-notes-spec.md` とし、本節は定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: 同音異義語を候補窓で選ぶとき、使い分けを注記で示す。
- **前提**: M62-D（`CandidateField.description` と注記付きの候補窓）、M68（候補窓の幅を全ページの候補で測る規則）。
- **変更対象**: 注記データの porter スクリプトと、そこから作る TSV、`core/`（注記の突き合わせ）、
  `inference-host/`（データの読み込みと応答への合流）、`settings/mvp-settings.schema.json`（`homophoneNotes`）、
  `THIRD_PARTY_LICENSES`、TSV を配る経路（`inference-host/CMakeLists.txt` の `data` への写し、`pkg/msi/Package.wxs`、
  `scripts/make-vm-verify-package.ps1` とその試験）。
- **受け入れ条件**:
  - `homophoneNotes == false`（既定）のとき、Host が注記データを読まず、候補の `description` が導入前と一致する
  - `homophoneNotes == true` のとき、同じ読みでデータにある表層が候補列に 2 つ以上あると、その候補に注記が付く。
    rewriter が付けた注記は上書きされない
  - 注記は候補モードの候補窓にだけ出て、予測モード、UI-less、`ITfCandidateListUIElement` の文字列、確定文字列、
    学習観測に入らない
  - データの読み込みに失敗しても、注記だけが止まり、候補生成は続く
  - ビルドの出力先の `data`、MSI、VM 検証パッケージに TSV が入る
  - 注記データのヘッダが出典と BSD-2-Clause の表記を継承し、`THIRD_PARTY_LICENSES`（MSI では `THIRD_PARTY_LICENSES.txt`）に
    該当の節がある
  - porter の検証、core の突き合わせ、Host の合流の試験がある
- **参照**: `docs/homophone-notes-spec.md`、`docs/candidate-rewriter-spec.md` §8.2・§10.1・§10.4、
  `docs/native-ui-spec.md` §4.1、`docs/licensing-policy.md`
- **補足**:
  - **外部挙動の変更**: 既定では変わらない。`homophoneNotes` を有効にすると、注記の分だけ候補窓が広がる。
  - **リスク**:
    - **語釈の出典**: 出典のデータは、語釈の元を書いていない。spec §2 のとおり未確認として扱う。
    - **窓の幅**: 注記で窓が広がる。データ側では字数で切り詰めず（spec §3.3）、候補窓が末尾を省略する。

### M75: US 配列のかな入力

> 設定 `inputStyle` に、US 配列のかな入力 `kanaUs` を足す。M70 のかな入力は JIS 配列の表だけを持ち、US 配列の機械では
> ろ と ー を打てない。legacy（macOS 版）は「かな入力（US）」を選べる（parity 監査 P-18）。配置は Windows の
> 英語キーボード（101/102 キー）の配列 DLL のかなに合わせる。正典仕様は `docs/input-style-spec.md` §4.5 とし、本節は
> 定義・依存・受け入れ条件・リスクだけを持つ。

- **目的**: US 配列の機械でかな入力を使う利用者が、Windows のかな配置のまま、この IME で全てのかなを打てるようにする。
- **前提**: M70（かな入力の経路、`inputStyle` の読み込み、設定アプリの選択肢）。
- **変更対象**: `core/include/azookey/core/KanaInput.h`・`core/src/KanaInput.cpp`（US 配列の表）、
  `tsf-tip/include/azookey/tsf/TipLocalSettings.h`・`tsf-tip/src/TipLocalSettings.cpp`（`kanaUs` の読み込み）、
  `tsf-tip/src/TextService.cpp`（かな入力の区分の判定）、`inference-host/src/SettingsStore.cpp`、
  `settings/mvp-settings.schema.json`・`settings/default-settings.sample.json`、`settings-app/SettingsFields.cpp`・
  `settings-app/SettingsDocument.cpp`・`settings-app/Strings/ja-JP/Resources.resw`、`docs/settings-app-spec.md`（設定キーの表）、
  `docs/legacy-parity-spec.md` §1.5.3・§5、`docs/tsf-deep-integration-spec.md` §3.5、`docs/inline-english-candidate-spec.md` §4.1、
  `docs/romaji-batch-conversion-spec.md` §4.1（かな入力を `kanaJis` に限って書く箇所）、
  `docs/test-inventory.md`。
- **受け入れ条件**:
  - TIP・Host・設定アプリが `inputStyle` の `kanaUs` を読み、列挙外の値を `default` として扱う
  - `kanaUs` で、spec §4.5 の全キーが Shift の有無ごとに表どおりのかなを生む。`0x73`・`0x7D` は表を引かない
  - `0x29` は、VK が半角/全角なら表を引かず（Shift 付きを含む）、修飾キーが無ければ開閉キーとして働く。VK が
    `VK_OEM_3` なら ろ を生む
  - spec §4.1・§4.3・§4.4・§6 の規則が `kanaJis` と同じに働き、カッコ補完は表が生む 「 」 にだけ働く
  - 設定アプリの入力ペインで「かな入力（US 配列）」を選べる
  - core・TIP・settings の試験に、spec §8 の検証がある
  - 実機での確認（英語キーボードのドライバでの Microsoft IME のかな入力との照合、日本語キーボードのドライバでの `0x29` の
    開閉、Alt+`` ` `` がかなを生まないことと開閉の有無、ISO 配列の `0x56`、設定アプリの選択肢、メモ帳・Word・Edge。`gate:human-required`）
- **参照**: `docs/input-style-spec.md` §2・§4.5・§7・§8、`docs/macos-input-parity-audit-report.md` P-18
- **補足**:
  - **外部挙動の変化**: legacy の「かな入力（US）」とは 7 キーで生むかなが違う（spec §7）。legacy から移る利用者は、
    そのキーで別のかなを打つことになる。
  - **リスク**:
    - **Microsoft IME との照合**: 表は配列 DLL のかなの列から起こしたもので、Microsoft IME が US 配列のかな入力で実際に
      生むかなとの一致は実機で確かめていない。違えば spec §4.5 を直す。
    - **日本語キーボードのドライバ**: US 配列の機械を日本語キーボード（106/109 キー）のドライバで使うと、`0x29` が
      半角/全角になり ろ を打てない。spec §4.5 は英語キーボードのドライバを使うよう定める。

## 開発基盤・品質強化トラック（M37〜M43 + M44/M47/M50/M51）

> Phase 5〜7 の番号体系とは独立した、開発基盤・品質の負債解消トラック。
> **正典仕様**は、各節の移動先（`docs/build-ci-spec.md`、`docs/vm-verification-package-spec.md`、`docs/ipc-persistence-hardening-spec.md`、`docs/observability-spec.md`、`docs/host-availability-spec.md`、`docs/diagnostics-compat-spec.md`）が持つ。入口は `docs/dev-infrastructure-spec.md`。
> spec から参照されるため M 番号・Phase グルーピングは変更しない。
>
> M44（診断ウィザード）・M47（復旧 UX）・M50（互換性テスト）・M51（trace
> 内訳）は本トラックの延長であり、M41（構造化ログ）・M42（Host 再接続）
> ・M38（CI）を前提とする（各節の「前提」）。

### M37: ビルド再現性

- **目的**: 手元・CI・AI エージェントでビルド入口を統一し、コンパイル
  オプションを一元管理する。
- **前提**: なし（独立トラック）。
- **変更対象**: `CMakePresets.json`、ルート `CMakeLists.txt`、
  各 `*/CMakeLists.txt`、`.clang-format`、`.gitignore`。
- **受け入れ条件**:
  - `cmake --preset windows-debug` / `windows-release` の
    configure→build→test が成功する
  - 既存全 target が `azookey_project_options` / `azookey_project_warnings` をリンクした
    状態でビルドできる
  - `.clang-format` がルートに存在し、`clang-format --dry-run` が新規追加コードに対して
    差分ゼロ
  - `.gitignore` に Windows/CMake エントリが追加され、ビルド生成物が `git status` に現れない
  - 依存更新手順が `docs/build-ci-spec.md` に記載され、次回の依存
    更新 PR がそれに従える
- **参照仕様**: `docs/build-ci-spec.md` §2, §3、`docs/vm-verification-package-spec.md` §1（旧 §2.6）
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - 依存更新手順の文書化: pin 済み依存（llama.cpp のフル SHA / GoogleTest の
      タグ等）の更新 cadence（四半期）、比較項目（モデルロード / 代表プロンプト /
      レイテンシ / メモリ / ライセンス）、更新を独立 PR にする規約、pin SHA /
      上流日付 / モデル互換性の記録先を `docs/build-ci-spec.md` に定義
      （pin ポリシーと定期更新手順は同 spec §3.4 が正典。pin＝放置と区別する）

### M38: CI 品質ゲート拡張

- **目的**: Debug/Release 両構成・preset 利用・移植性チェックを CI に加え、
  品質ゲートを強化する。
- **前提**: M37 完了（preset / clang-format）。
- **変更対象**: `.github/workflows/windows.yml`、Linux 補助ワークフロー。
- **受け入れ条件**:
  - Debug / Release 両構成が CI で緑
  - CI が preset 経由で configure / build / test を実行する
  - Linux 補助ジョブが非 Windows 部分のテストを実行する
  - bench smoke が CTest 経由で exit=0
  - PR コメントが config ごとの結果に対応する
  - CI で使用する各 Action が完全コミット SHA で固定される
  - Release 成果物に SBOM と provenance が付与される
- **参照仕様**: `docs/build-ci-spec.md` §4
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - Debug/Release マトリクス、runner を `windows-2022` に明示
    - 供給網固定（リリースゲート。機能開発より優先しない）: CI で使用する
      GitHub Actions を完全コミット SHA へ固定 + Dependabot による SHA 更新 PR
      （`.github/dependabot.yml`）、dependency review の PR 追加
      （`windows.yml` の `dependency-review` job）、Release 成果物への SBOM +
      provenance 生成（`release.yml` の `actions/attest`）

### M39: ユーザーデータ永続化の堅牢化

- **目的**: 学習・辞書ファイルの保存先を実行ディレクトリ依存から脱却させ、
  原子的書き込みで破損を防ぐ。
- **前提**: なし（独立トラック）。
- **変更対象**: `inference-host/src/main.cpp`、
  `inference-host/src/`（パス解決ロジック新規）、
  `learning/src/LearningStore.cpp`・`UserDictionary.cpp`（原子的書き込み）。
- **受け入れ条件**:
  - 明示指定なしで `%LOCALAPPDATA%\azooKey\data\learning.tsv` / `user_dict.json` が使われる
  - `--learning` / `--user-dict` 指定時は指定パスが優先される
  - 必要なディレクトリが自動作成される
  - 保存が原子的で、書き込み中クラッシュで既存ファイルが壊れない
  - 保存先決定ロジックの unit test が緑、既存テストが回帰しない
- **参照仕様**: `docs/ipc-persistence-hardening-spec.md` §5
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - 既定保存先を `%LOCALAPPDATA%\azooKey\{config,data,logs,models}\` に

### M40: IPC/JSON 堅牢化

- **目的**: 自前 JSON パーサと Named Pipe 入力の境界堅牢性を上げ、IPC
  境界での事故を減らす。
- **前提**: なし（独立トラック。Phase 3/4 と並行可能）。
- **変更対象**: `ipc/src/Json.cpp`、`ipc/src/Payloads.cpp`、
  `ipc/src/NamedPipeTransport.cpp`、`ipc/tests/`。
- **受け入れ条件**:
  - 既存 `ipc_payloads_tests` / `ipc_named_pipe_transport_tests` が緑
  - malformed JSON・ランダムバイト列でクラッシュしない
  - ネスト深度・最大長超過を拒否する
  - サロゲートペアを正しく結合し、単独サロゲートを拒否する
  - Release ビルドで SID 取得失敗時に Host 起動が失敗する
  - 複数接続・切断テストが追加され緑
  - pending accept 中の `Stop()` が無期限に待たない
  - 切断済み client が解放される
  - 64KiB を超える length-prefix フレームが往復できる
  - 未配線 MessageType に明示エラー応答が返り blocking client がハングしない。MessageType 列挙と
    `Payloads` codec の網羅整合が検査される
  - 数値の parse / stringify が locale 非依存（C ロケール固定）で round-trip する
  - uint64 フィールド（`request_id` / `Ping` / `Cancel.target_request_id` /
    `CommitObservation.timestamp_ms`）が 2^53 超でも丸めず全域 round-trip する
  - 非 plain 数値形の桁あふれ（例 `18446744073709551616.0`）を `nullopt` で拒否する
  - Handshake トークンが per-user ファイルチャネルで配布され、取得・発行に失敗した場合は
    接続または Host 起動を拒否する（spec §6.4.4）
  - ヘッダ受信後に本文を送らない peer に対し、`ReceiveWithTimeout(N)` が概ね N ms で
    `nullopt` を返して当該接続のみ切断し、他クライアントの処理へ影響しない。request deadline を
    渡す呼び出しでは、受信が `min(request の残デッドライン, read ハード)` を超えて戻らない
    （spec §6.4.8。相 A のタイムアウトでは接続を維持し、応答を消費しない）
  - per-client 未完了要求が上限を超えて無制限に積み上がらない
  - `ipc/testdata/` fixture が TIP / Host 双方のテストから参照され、
    transport 層の truncated / 0-byte frame ケースが緑
- **参照仕様**: `docs/ipc-persistence-hardening-spec.md` §6
  - 実装範囲の正典: `docs/ipc-persistence-hardening-spec.md` §6。上限値・タイムアウト値は同節が正典
- **補足**:
  - プロトコル fixture: 固定 JSON / バイナリ fixture を `ipc/testdata/` に置き、TIP 側と Host 側のデコードを同一データで検査する。transport 層の 0-byte / truncated frame ケースを追加する（spec §6.3 は `ipc/testdata/` を fuzz の seed corpus としてだけ記述する）。

### M41: 構造化ログと可観測性

- **目的**: 遅延要因の切り分けとエラー分類を可能にする構造化ログ基盤を
  整える。
- **前提**: M39 完了（ログ出力先 `%LOCALAPPDATA%\azooKey\logs\`）。
- **変更対象**: JSON Lines ロガー `core/src/RuntimeLogger.cpp`、
  `tsf-tip/src/TextService.cpp`、`inference-host/src/`、`ipc/src/`。
- **受け入れ条件**:
  - `AZOOKEY_LOG=1` のとき TIP / Host が JSON Lines ログを `%LOCALAPPDATA%\azooKey\logs\` に出力する
  - 各行に `ts` / `component` / `level` / `event` が含まれ、IPC 要求に関する行は `request_id` を持つ
  - エラーを記録する行の `error_code` が spec §7.4 の 3 カテゴリのいずれかになる
  - タイムアウト規約（spec §7.5）の deadline 超過がログに記録される
  - Release ビルドで入力本文・候補語がログに出力されない
- **参照仕様**: `docs/observability-spec.md` §7
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - 相関 ID（`request_id` は TIP 採番。`QueryCandidates`/staleness は `ipc_pending_id_`、
      送信キュー〔`CommitObservation`〔応答あり〕/ `Cancel`〔応答なし〕〕は接続ローカル連番。
      `trace_id` と組で相関。詳細は `docs/observability-spec.md` §7.3）
    - 入力本文・候補語のログ redaction は §7.6 の優先順位に従う。本文出力は
      `Debug ∧ AZOOKEY_LOG_BODY=1 ∧ ¬secure ∧ policy.detailed_logging_allowed` のときのみ
      （`privacy.redactLogs` 既定 `true`。単に Debug というだけでは出さない）

### M42: Host 可用性・再接続

- **目的**: Host 停止・無応答時も入力が止まらないよう、TIP 側の再接続と
  劣化モードを実装する。
- **前提**: M41 完了（状態遷移ログ）。
- **変更対象**: `tsf-tip/src/TextService.cpp`（`IpcWorkerThread`）、
  `ipc/`（`Health` 利用）。
- **受け入れ条件**:
  - TIP 側 IPC ワーカーが接続状態機械に基づいて動作する
  - Host 停止 → 再起動で TIP が exponential backoff + jitter により自動再接続する
  - Host 無応答時に TIP が劣化モードへ移行し入力が止まらない
  - 状態遷移がログに記録され、Host 復帰後に `Ready` へ復帰する
  - Host 再起動をまたぐ再接続で `host_generation_id` の変化を検知・記録し、旧世代宛の
    遅延応答を破棄し、pending 要求を新しい request ID で再送する
- **参照仕様**: `docs/host-availability-spec.md` §8
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - Host 世代 ID: Host 起動ごとにランダムな世代 ID（インスタンス UUID）を
      発行し `HandshakeResponse` に載せる。TIP は世代変化を検知したら
      pending / in-flight を破棄する。`TextService::ObserveHostGeneration` による検知と破棄は
      Handshaking→Ready 遷移に組み込む

### M43: WIL 段階導入

- **目的**: HANDLE / COM / レジストリ / `HRESULT` の管理を WIL の RAII で
  安全化する。
- **前提**: M37 完了（依存導入手段）。
- **変更対象**: 依存取り込み（submodule または `FetchContent`）、
  `tsf-tip/src/`、`ipc/src/NamedPipeTransport.cpp`。
- **受け入れ条件**:
  - WIL が header-only 依存として取り込まれ、オフラインビルドを壊さない
  - 新規コードが WIL の RAII 型を使用する
  - 既存テストが回帰しない
- **参照仕様**: `docs/build-ci-spec.md` §9

### M44: IME 診断・修復ウィザード

- **目的**: TIP / Host / IPC / モデル / 学習 / 設定の状態をユーザー自身が
  切り分けられるようにし、配布前のサポートコストを下げる。GitHub Issue /
  Discord 報告用の診断 ZIP 生成も含む。
- **前提**: M40（IPC/JSON 堅牢化）完了、M41（構造化ログ）完了。
- **変更対象**: `diagnostics/`（`azookey_diag.cpp` CLI）、
  `ipc/src/Payloads.cpp`（`QueryDiagnostics` 追加）、
  `inference-host/src/Dispatcher.cpp` と `inference-host/src/HealthStateMachine.cpp`
  （状態詳細化）。M44 は
  CLI + 診断 ZIP までを範囲とし、`settings-app/` 診断タブは M30 に載る別作業として
  切り出す（M30 を M44 の前提にはしない）。
- **受け入れ条件**:
  - クリーン環境で全項目チェックが実行できる
  - Host 未起動でも診断アプリがクラッシュしない
  - Zenzai 有効でモデル未選択（`model.selectedPath` 空）時に `warning`、設定済みパスが
    不在の場合は `error` として fallback 状態を表示する（spec §12.2.1 D-007 / D-008）
  - 各診断項目が判定基準（spec §12.2.1）どおりに ok / warning / error を返す
    （空ストア・未設定 optional 機密は誤検知させない）
  - 診断 ZIP から秘密情報が除去され、各メンバが redaction ルール
    （spec §12.5）どおり処理される
  - `--json` 出力が stable schema としてテストされる
  - `--repair` で D-001 / D-002 / D-003 / D-013 の自動修復が動く（spec §12.2.1）
- **参照仕様**: `docs/diagnostics-compat-spec.md` §12
  - 実装範囲の正典: `docs/diagnostics-compat-spec.md` §12（本マイルストーンで追加）

### M47: Host / Zenzai 障害時の自動復旧 UX

- **目的**: Host 停止・IPC 切断・Zenzai ロード失敗が発生しても
  最低限の入力を継続できるよう、ユーザー可視な状態機械と UI 通知を
  実装する。推論 timeout は要求単位の fallback で入力を継続する。**M42（transport 層の再接続）の上に乗るユーザー
  体験レイヤ**として位置づける。
- **前提**: **M42 完了**（再接続・劣化モードの基盤）。M41 の構造化ログを
  状態遷移のトレースに使う。
- **変更対象**: `inference-host/src/HealthStateMachine.cpp`、
  `tsf-tip/src/TextService.cpp`（候補ウィンドウ下部の控えめ UI 通知、
  および SafeMode 入り時の TIP 内通知バナー）。`settings-app/` への
  SafeMode 通知タイル統合は M30 完了後の follow-up とし、M47 v1 は
  TIP 単体で完結させる（M30 を M47 の前提にはしない）。
- **受け入れ条件**:
  - Host を手動 kill しても入力中のアプリが固まらない
  - Host が接続済みのまま `QueryCandidates` に応答しない場合でも、
    `QueryCandidates fast` timeout 後に簡易変換へ劣化し、次の入力を処理できる
  - Host 再起動後に自動復帰する
  - Zenzai モデルロード失敗時に `DegradedModel` 状態が UI に明示される
  - 連続クラッシュ時は SafeMode に入り、次回起動時に通知する
  - 各処理の timeout が spec §8.5.2 の表どおりに動作する（request deadline の行が対象。
    「設計値」の行は含まない）
- **参照仕様**: `docs/host-availability-spec.md` §8
  - 実装範囲の正典: `docs/host-availability-spec.md` §8 拡張。状態機械 5 種・各処理の timeout 値・UI 文言は同節が正典

### M50: アプリ互換性テストハーネス

- **目的**: 主要アプリで TSF composition / 候補ウィンドウ位置 / 確定 /
  キャンセル / Unicode / 絵文字 / Undo / Redo が壊れないことを半自動で
  検証する。
- **前提**: M38（CI 品質ゲート拡張）完了。
- **変更対象**: `compat-test/`、`.github/workflows/`
  （compat ジョブ追加、optional）。
- **受け入れ条件**:
  - Notepad / VS Code / Edge で C-001〜C-012 の自動テストが通る
  - Office（Word / Excel / Outlook）が手動チェックリスト（spec §13.3.1）で
    検証され、結果が Human Gate の課題（DEV-2606）のコメントに記録される
  - 失敗時にスクリーンショットとログが `failures/` に保存される
  - `report.json` が CI artifact としてアップロードできる
  - `report.md` が PR コメント用に整形されている
- **参照仕様**: `docs/diagnostics-compat-spec.md` §13
  - 実装範囲の正典: `docs/diagnostics-compat-spec.md` §13（本マイルストーンで 追加）
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - テストケース C-001〜C-012（`nihongo` Space-Enter / Backspace / ESC /
      候補位置 / マルチディスプレイ端 / DPI 150% / 絵文字 / Undo Redo /
      フォーカス移動 / Host kill 中 / ショートカット・修飾キー透過 /
      ローマ字 ja-ju-jo 系）。追加ケースは `compat-test/cases/` に C 番号で続く
    - 出力: `compat-report-YYYYMMDD/{report.md, report.json, screenshots/,
      logs/, failures/}`

### M51: レイテンシ内訳トレーサ

- **目的**: キー押下から候補表示までのどこに遅延があるかを 1 リクエスト
  単位で可視化し、Zenzai 最適化 / 回帰検出の基盤にする。
- **前提**: M41（構造化ログ）完了。
- **変更対象**: `ipc/src/Messages.cpp`（envelope の既存 `trace_id` フィールドへ
  UUIDv7 を生成・伝播。wire format 変更ではない）、
  `tsf-tip/src/TextService.cpp` / `inference-host/src/Dispatcher.cpp` /
  `inference-host/src/InferenceEngine.cpp`（各フェーズで `latency_ms` 記録、
  絶対オフセットが要る場合のみ任意 `t_ms`）、
  `bench/live_bench.cpp`（既存 `azookey_bench` ターゲットに `--trace`
  フラグ追加）、`bench/azookey_trace_viewer.cpp`（CLI）。
- **受け入れ条件**:
  - 既存の全 IPC envelope の `trace_id` フィールドに UUIDv7 を入れ、JSON parse 後も伝播する
  - 1 リクエスト単位で TIP / IPC / Host / UI の各 phase 時間を JSONL に出力できる
  - `azookey_trace_viewer --summary` で p50 / p95 / p99 を出力できる
  - Zenzai backend 比較（R1: cpu / cuda / vulkan、R2: winml〔EP 自動選択〕）に使える
  - 通常利用時（trace 無効）の追加 overhead が p95 で +1ms 未満
- **参照仕様**: `docs/observability-spec.md` §7
  - 実装範囲の正典: `docs/observability-spec.md` §7 拡張
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - `azookey_trace_viewer trace.jsonl --summary` で p50/p95/p99 を出力

## プライバシー / モデル管理 / 学習データ UI トラック（M45/M46/M49）

> Phase 5/6/7 の既存 M に依存する付加機能トラック。Phase 連番に対し
> M45/M46/M49 は依存先の都合で番号が前後する（M46 は M7、M45 は
> M8 / M30、M49 は M30 / M34 を前提とする）。**正典仕様**は本トラック専用の
> `docs/model-management-spec.md` / `docs/privacy-and-secure-input-spec.md` /
> `docs/learning-data-management-spec.md` に分割する。
>
> M48（アプリ別入力プロファイル）は本トラックと密接だが、依存上は M46
> 完了後の追加機能トラック扱いとし、上記「追加機能マイルストーン」章に
> 配置する。

### M45: Zenzai モデル管理 UI

- **目的**: Zenzai モデル（R1=GGUF / R2=ONNX Runtime GenAI 変換モデル）の
  配置・検証・ロード・backend 選択・fallback 状態確認を GUI で行えるように
  する。M8（モデルロード境界）と M30（WinUI 3 設定アプリ）の上に乗る
  Phase 6-C 拡張。
- **前提**: M8 完了（`LoadModel` 境界）、M30 完了（設定アプリ）。
- **変更対象**: `settings-app/`（Model タブ追加）、`ipc/src/Payloads.cpp`
  （`ListModels` / `BenchmarkModel` 追加）、
  `inference-host/src/ModelCatalog.cpp`（宣言的カタログ）、
  `inference-host/src/ModelScanner.cpp` / `ModelBenchmark.cpp` / `ModelsCli.cpp`
  （走査・形式別検証・ベンチ・`models` CLI）、
  `settings/mvp-settings.schema.json`（`model.*` ブロック追加）。
- **受け入れ条件**:
  - `%LOCALAPPDATA%\azooKey\models\` を discovery した結果としてモデル一覧が GUI に
    表示され、同ディレクトリ内の GGUF が列挙される
  - invalid GGUF は「ロード不可」として明示される
  - ロード失敗時も Host が落ちず `SimpleConverter` fallback へ移行する
  - ベンチマーク結果（p50 / p95 / load_ms / rss_mb / vram_mb）が表示される
  - 選択モデルが Host 再起動後も background preload され、ロード中・失敗時も
    `SimpleConverter` fallback で入力を継続できる
  - `model.backendPreference` が root `backendPreference` より優先される
  - `ListModels` / `BenchmarkModel` の `--json` 出力が stable schema として CI で
    テストされる
- **参照仕様**: `docs/model-management-spec.md`
  - 実装範囲の正典: `docs/model-management-spec.md` §3〜§7
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - backend 自動選択は M24 の決定（`docs/copilot-pc-backend-spec.md` §4.3・§4.5・§4.6）に
      委譲する。旧 `NPU > DirectML > CUDA > CPU` 順は使わない。ベンチ履歴は同順位内の
      タイブレーカーとしてのみ用いる（§5.1）
    - 設定アプリ Model タブの操作・状態表示（§6）と `model.*` 設定スキーマ（§7）

### M46: プライバシー / セーフ入力モード

- **目的**: 学習・予測・外部 AI・ログをユーザーが制御し、パスワード欄や
  機密入力時に自動で安全側に倒す。M16（Magic Conversion / OpenAI API）と
  M34（DPAPI）の前提として「ユーザーが AI/学習を停止できる」契約を確立する。
- **前提**: M7（学習）完了。M34 とは独立。M46 は M48 の前提でもある。M16 との順序の
  リスクは M16 節。
- **変更対象**: `settings/mvp-settings.schema.json`（`privacy.*` ブロック
  追加）、`tsf-tip/src/TextService.cpp`（secure 判定と送信抑止）、
  `inference-host/src/Dispatcher.cpp`（CommitObservation /
  CommitSegmentsObservation / ObserveTypo の学習抑止）、
  `ipc/src/Payloads.cpp`（イベント単位の privacy フラグ）、
  `core/include/azookey/core/PrivacyPolicy.h`（設定解決）、
  `core/src/RuntimeLogger.cpp`（本文ログ許可と redaction）、
  `inference-host/src/SettingsStore.cpp`（Host の privacy 設定）、
  `tsf-tip/src/ForegroundAppDetector.cpp`（M48 と共用）、
  `tsf-tip/src/TipLocalSettings.cpp`・`tsf-tip/src/CandidateUiCoordinator.cpp`・
  `tsf-tip/src/CandidateWindow.cpp`（secure インジケータ）。
- **受け入れ条件**:
  - `secureApps` 指定アプリで `LearningStore::Observe` が呼ばれない
  - secure 中は OpenAI API 呼び出しが発生しない
  - 構造化ログに入力本文が残らない（Release / Debug 双方。Debug ビルドでも
    デフォルト無効）
  - secure アプリから通常アプリへ復帰すると元のモードに戻る
  - `showSecureIndicator=true` のとき候補ウィンドウに secure インジケータが表示される
  - M48 完了後の follow-up: `profile.privacyMode=secure` のプロファイル検出で当該アプリが
    自動 secure 扱いになる（M48 未完了時は M46 単独の `secureApps` リストで判定し、
    本条件は M48 統合時に検証する）
- **参照仕様**: `docs/privacy-and-secure-input-spec.md`

### M49: 学習データ可視化・バックアップ

- **目的**: ユーザーが学習内容を確認・削除・バックアップ・復元できるように
  し、透明性を担保する。M34（DPAPI）と M30（設定アプリ）の自然な拡張。
- **前提**: M30 完了（設定アプリ）、M34 完了（DPAPI 暗号化）。
- **変更対象**: `settings-app/`（学習データタブ）、`ipc/src/Payloads.cpp`
  （`ListLearningEntries` / `ForgetLearningEntry` / `ExportLearningData` /
  `ImportLearningData` 追加）、`learning/src/LearningStore.cpp`（列挙 API 追加）、
  `inference-host/src/BackupArchive.cpp`。
- **受け入れ条件**:
  - 学習データを UI から検索できる
  - 個別忘却が次回候補順位に反映される
  - 同一 Windows ユーザー / 同一マシン上で export → import の round-trip
    が件数一致で復元できる（DPAPI ユーザースコープのため他マシン / 他
    ユーザーへの移行は本受け入れ範囲外。クロス環境復元は §5.2 の
    明示的平文エクスポートを使う）
  - 暗号化済みデータは他ユーザーで復号できない
  - M55 typo / M36-A auto_words の学習データも対象に含む（各 M 完了後）
  - M46 secure 中は export / import が blocking される
- **参照仕様**: `docs/learning-data-management-spec.md`
- **補足**:
  - **実装範囲（spec に同じ記述を確認できなかった分）**:
    - DPAPI 暗号化済み ZIP バックアップ（`manifest.json` + 各 `*.tsv.enc` /
      `*.json.enc`）

## 変換品質トラック（M52〜M57）

> Phase 5〜7 と独立した新トラック。改善提案
> `azookey_windows_ime_improvement_spec.md`（本リポジトリ外の企画文書、§5〜§10）を取り込み、変換品質
> （top-k 精度 / 同音異義語選択 / 固有名詞 recall / 打ち間違え補正 /
> latency）を数値で計測しながら段階改善する。
>
> **正典仕様**は本トラック専用の以下:
> - `docs/conversion-quality-benchmark-spec.md`（M52）
> - `docs/auto-word-registration-spec.md`（M36-A/B 改訂 + M53 追補）
> - `docs/user-learning-enhancement-spec.md`（M54）
> - `docs/typo-correction-learning-spec.md`（M35 改訂 + M55 追補）
> - `docs/neural-reranker-spec.md`（M56 = Track A）
> - `docs/neural-reranker-nll-spec.md`（Track B。M 番号を持たない NllScorer トラック）
> - `docs/modernbert-ja-scoring-spec.md`（M57）
> - `docs/lattice-conversion-spec.md`（M65）
> - `docs/user-dictionary-pos-spec.md`（M71）
> - `docs/conversion-quality-benchmark-spec.md` §15（M74）
>
> リランカーは 2 トラックに分かれる。Track A（`docs/neural-reranker-spec.md` §1〜§14）が
> 本トラックの M56、Track B（`docs/neural-reranker-nll-spec.md` §B1〜§B12）が **NllScorer 型ニューラルリランク**
> （ロード済み Zenzai で辞書由来候補を NLL リランク。karukan 設計参照）である。
> Track B は M8 のみを前提とし M52〜M55 に依存しないため、本トラックの M 番号を
> 与えず独立したトラックとして扱う。既定 OFF で挙動不変（Track B §B9）。

### M52: 変換品質評価ベンチ

- **目的**: 変換精度・同音異義語選択・固有名詞 recall・打ち間違え補正・
  latency・メモリを数値で比較できるベンチを整備し、以降の M53〜M57 の
  効果を baseline 比で測定可能にする。
- **前提**: M7（学習）完了、M9（ユーザー辞書）完了、既存 `bench/`。
- **変更対象**: 既存 `bench/live_bench.cpp`（`azookey_bench` ターゲットの
  ソース。spec §3 の方針に従い拡張する。新規 `azookey_bench.cpp` は
  作らない）、`bench/data/*.jsonl`（評価データ）、
  `bench/CMakeLists.txt`、`.github/workflows/`（評価ジョブ追加、optional）。
- **受け入れ条件**:
  - `azookey_bench --eval bench/data/kana_kanji_eval.jsonl --output
    result.json` で全指標を計算できる
  - 出力 JSON の `summary` が Exact Match / CER（Wagner-Fischer）/ NFKC 二重評価
    （`exact_match_rate` / `nfkc_exact_match_rate` / `cer` / `nfkc_cer`）を含み、
    `--per-case` で per-case 内訳 JSONL が出力される（`summary.cer` は per-case の
    micro 平均に一致）。CER 単体・Exact/NFKC 境界（全半角差）テストが CTest で通る
    （spec §6.1.1 / §6.1.2 / §8.1）
  - `azookey_bench --eval bench/data/typo_eval.jsonl --output
    typo_result.json` で typo 指標が算出・schema 出力される（typo 補正は M55 が
    実装するため既定は `off` とし、補正有効モード `rank`/`aggressive` での実測値検証は
    M55 の受け入れ条件で行う。spec §7 参照）
  - baseline 比較レポート（`diff_vs_baseline`）が生成され、CI artifact 化される
  - `--trace` 指定時は phase JSONL を生成し、`azookey_trace_viewer --json` の schema と phase 別
    p50 / p95 / p99 を検証できる（M51、`docs/observability-spec.md` §7.7.3）
  - 初期評価データが spec §11.2「M52 初期」を満たす（general / homophone /
    typo / typo_clean 各 100・計 ≥400。typo_clean は false-positive /
    overcorrection の分母のため必須）
  - 全評価ケースが `provenance` を持ち spec §13.1 のライセンス方針に適合する
    （データへ複製・派生する出典は CC0 / PD / authored のみ。notice 付き許諾物
    MIT/Apache/BSD は参照のみで複製不可、コピーレフト・来歴不透明は使用不可）
  - `bench/data/DATA-LICENSE.md`（spec §13.4 の CC0 専用宣言。`bench/data/` を
    CC0 として再配布する根拠）が存在する。`authored` 以外の `provenance` を含む
    場合は `bench/data/PROVENANCE.json`（spec §13.3）も存在し各出典に対応する <!-- lint:allow path -->
  - baseline が spec §14 の安定性基準（決定的採取・精度系の再実行差 ≤ 0.2pp）
    を満たす
- **参照仕様**: `docs/conversion-quality-benchmark-spec.md`
- **補足**:
  - **合格基準 v1**（M53〜M57 完了時点で達成）:
    - top1_accuracy: baseline 比 +3% 以上
    - top5_accuracy: 95% 以上
    - homophone top1: baseline 比 +5% 以上
    - named_entity top5: 90% 以上
    - typo_correction_top5_accuracy: 85% 以上
    - typo_false_positive_rate: 1% 未満
    - typo_overcorrection_rate: 0.5% 未満
    - p95 latency: 50ms 以下
    - p99 latency: 100ms 以下
    - timeout_rate: 0.1% 未満
    - inference-host crash: 0 件

### M53: 辞書・固有名詞・新語強化

- **目的**: Zenzai が苦手な固有名詞・新語・技術語・地名・人名・製品名を
  辞書層で補強する。M36-A（AutoWordStore）の上に DictionaryStore 階層を
  載せて全体を再設計する（`neologd_lexicon` optional pack の取り込みは別
  follow-up）。
- **前提**: M9（ユーザー辞書）、**M36-A**（AutoWordStore の移行元として
  必須）、M52（ベンチ）。`neologd_lexicon` optional pack は M53 v1 必須では
  なく別 follow-up 扱い（M36-B / M32 の `HttpDownloader` + SHA256 基盤を
  再利用するが、専用 pack 形式 + DictionaryStore ローダを要する別作業。
  M36-B の trending→AutoWordStore とは別経路。`docs/auto-word-registration-spec.md`
  §14.10）。未完了時は当該 layer を無効化して受け入れる。
- **変更対象**: `learning/src/DictionaryStore.cpp`、
  `learning/src/DictionaryImporter.cpp`（新規）、 <!-- lint:allow path -->
  `inference-host/src/DictionaryCandidateProvider.cpp`、
  `learning/src/AutoWordStore.cpp`（M36-A から移行）、
  `core/src/DoubleArrayTrie.cpp`（物理層 trie と `.azdic` リーダ。spec §15.2/§15.4）、
  `dictbuild/`（オフライン辞書ビルダ。配布物には非同梱。spec §15.6）、
  `docs/auto-word-registration-spec.md`（改訂）。
- **受け入れ条件**:
  - M52 ベンチで named_entity_recall_at_5 が 90% 以上
  - M52 ベンチで neologism カテゴリの top5 が baseline 比で改善する
    （M53 v1 では**同梱の `sudachi_lexicon`(core, NEologd 由来データを
    Apache-2.0 で内包) + `base_lexicon`** の範囲で評価。NEologd 本体は
    同梱しない（`docs/auto-word-registration-spec.md` §14.9）。optional
    `neologd_lexicon` pack（別 DL）有効時の追加改善は neologd pack
    follow-up（spec §14.10。M36-B とは別作業）で当該 pack 有効構成にて確認）
  - 同梱辞書のライセンス遵守（`docs/auto-word-registration-spec.md` §14.9
    の配布判定に従う。同梱は Apache-2.0 / BSD-3-Clause（SudachiDict 内包
    UniDic）/ CC0 / CC-BY-4.0 / 権利主張なし（日本郵便 郵便番号データ等の
    パブリックドメイン相当）のみ、NEologd は同梱せず別 pack DL）。
    **standalone NEologd 単体パック**の混入なしを
    MSIX 構築の配布ガードで CI チェック（SudachiDict 内包の NEologd 由来
    データは対象外。§14.10）
  - 既存 M36-A `auto_words.tsv` が `auto_words` layer として、既存 M9
    `user_dict.json` が `user_dictionary` layer として読み込まれる（後方互換）
  - 任意の layer を ON / OFF できる
  - `app_specific_dictionary` layer のデータ構造と読み込み経路が確立される
    （boost 適用の確認は M48 完了後の follow-up。M48 未完了時は layer を空として扱う）
  - GeoNames 由来データを同梱する場合、設定アプリのライセンス画面に CC-BY-4.0 の
    帰属が表示される
  - `dictionary_score` の確定係数（spec §14.11）が実装の既定値と一致し、worked example
    が単体テストで再現される（M48 タグ boost は `final_score` へ 1 回だけ適用し、
    `dictionary_score` へ二重適用しない）
  - 物理層（`.azdic`）:
    - `.azdic` v1 のリーダとビルダが往復し、同一入力から 2 回ビルドしたアーティファクトが
      バイト単位で一致する
    - `CommonPrefixSearch` / `PredictiveSearch` が spec §15.4 の契約（探索の向き・順序・
      UTF-8 境界・計算量・非例外）を満たし、参照実装との一致テストが緑である。静的層と
      mutable 層が同じ `LookupMode` に対して同じ結果集合を返す
    - 破損した `.azdic` を与えたとき、当該層だけが無効化され、他層の候補生成が継続する
    - `user_dictionary` / `auto_words` / `app_specific_dictionary` が既存の永続化形式の
      まま層として読み込まれ、前方一致を返す（spec §15.7）
    - 同梱アーティファクトの `META` が寄与した上流のライセンスと帰属を保持し、
      `ThirdPartyNotices.txt` に反映される（spec §14.10、`docs/licensing-policy.md`）
    - 同梱 `.azdic` の合計サイズと各検索の p95 が spec §15.9 の予算に収まる。超過する
      場合は同 §15.9 の判断（絞り込みか実装差し替えか）を記録したうえで予算を改訂する
- **参照仕様**: `docs/auto-word-registration-spec.md` M53 追補（§14 論理層。
  ライセンス & 配布判定 §14.9 / パッケージング §14.10 / スコア係数 §14.11 /
  source tagging §14.12 / 受け入れ条件 §14.13。§15 物理層: trie 選定 §15.2 /
  正規化の適用点 §15.3 / 検索 API 契約 §15.4 / `.azdic` 形式 §15.5 /
  ビルドパイプライン §15.6 / mutable 層併存 §15.7 / 予算 §15.9 /
  受け入れ条件 §15.11）
  - 実装範囲の正典: `docs/auto-word-registration-spec.md` の M53 追補章

### M54: ユーザー学習強化

- **目的**: 確定履歴・訂正履歴・アプリ別傾向・打ち間違え採否を細粒度に
  学習し、個人適応を強化する。M7（既存 LearningStore）の発展。
- **前提**: M7、M34（DPAPI）、M52（ベンチ）。
- **変更対象**: `learning/src/LearningStore.cpp`（既存 TSV を後方互換で
  拡張。SQLite 化は別 M に分離する。`docs/user-learning-enhancement-spec.md` §3.3）、
  `inference-host/src/UserLearningScorer.cpp`、
  `docs/user-learning-enhancement-spec.md`。
- **受け入れ条件**:
  - 同じ入力を複数回確定すると、次回以降候補順位が上がる
  - M52 ベンチで `user_adapt` カテゴリの `top1_accuracy` が学習前比 +3% 以上改善する
    （`docs/conversion-quality-benchmark-spec.md` §9）
  - 既存 `learning.tsv`（M7 形式）から自動マイグレートできる
  - secure 中に `Observe` が呼ばれない。TIP と Host の判定責務は
    `docs/privacy-and-secure-input-spec.md` §5.1.1 に従う
  - `app_name` 列がイベントに記録され、`app_profile_weight` の計算経路がある。M48 のプロファイルが
    無い構成では `app_profile_weight = 1.0`（中立）を返す。実 boost は M48 との統合で確認する
  - 即 Backspace と再変換が `CommitCorrection`（spec §4.1）で Host に届き、`correction_reject` /
    `correction_accept` が app 行と `context_hash` 付きで記録される。privacy で拒否された訂正と
    再送は記録しない
  - `event_type` 列が拡張可能な enum で、`commit` / `correction_accept` / `correction_reject` を
    記録できる。`typo_accept` / `typo_reject` は同じ列の enum 値として予約する。M55 が記録するのは
    `typo_accept` だけである（spec §4）
  - 索引構造（spec §14。M15 と共有）:
    - 読みの前方一致で学習履歴を引け、結果が spec §14.5 の順序で返る
    - 前方一致の走査が `lower_bound` の範囲に限られる（`visited_readings ≤ P + 1` で確認）
    - 二層化だけを理由に永続化形式が変わらない（形式の版は spec §3 が決める）
    - 予測候補ウィンドウへ学習由来の候補が spec §14.6 の区分連結で供給され、受理が §14.6.1 の
      追記動作で成立する
    - 減衰後スコアが `exp(-0.15 * days)` のまま維持される
- **参照仕様**: `docs/user-learning-enhancement-spec.md`
  - 実装範囲の正典: `docs/user-learning-enhancement-spec.md` §3〜§9・§14。TSV スキーマ・ half_life 値・`user_score` の式は同 spec が正典。M54 v1 は TSV 拡張で完結させ、 SQLite 分割テーブルは同 §3.3 に将来案として残すのみ

### M55: 打ち間違え学習統合（M35 発展）

- **目的**: M35（個人タイプミス学習）を発展させ、ReadingHypothesis 経由で
  CandidateGenerator 前段に補正を組み込む統合エンジンに昇格する。
- **前提**: **M35 を改訂統合**、M46（secure mode で補正・学習無効化）、
  M52（ベンチ）、M53（辞書）。
- **変更対象**: `correction/`（新規ディレクトリ）、
  `correction/src/TypoCorrectionEngine.cpp`、
  `correction/src/KeyboardAdjacencyModel.cpp`、
  `correction/src/RomajiVariantNormalizer.cpp`、
  `correction/include/azookey/correction/ReadingHypothesis.h`、
  `correction/include/azookey/correction/TypoCorrectionEngine.h`、
  `correction/include/azookey/correction/KeyboardAdjacencyModel.h`、
  `correction/include/azookey/correction/RomajiVariantNormalizer.h`、
  `core/src/QwertyAdjacency.cpp`（§12.4.6 の隣接表。`RomajiKanaConverter::FuzzyMatch` が使う）、
  `learning/src/TypoLearningStore.cpp`（M35 の TypoCorrectionStore の v2。
  v1 のクラスは移行と「v1 のまま読む」のために残す）、`ipc/src/Payloads.cpp`（`QueryCandidates` に `raw_keys` /
  `typo_correction_mode` optional フィールド追加）、`docs/typo-correction-learning-spec.md`
  （改訂）。
- **受け入れ条件**（typo 補正指標は補正有効モードで採取する。
  `conversion-quality-benchmark-spec.md` §7・§14。`--typo-mode off` での値は
  受け入れに用いない）:
  - M52 ベンチ（`--typo-mode rank`）で typo_correction_top5_accuracy が 40% 以上。M55 は合格基準 v1
    （`conversion-quality-benchmark-spec.md` §9）の 85% の例外とし、85% は M53〜M57 完了時点の目標として残す。
    学習済みストアでの評価（DEV-2233、`docs/typo-correction-learning-spec.md` §12.16）では学習による伸びが
    最大 2 ポイント（採用だけのストア。拒否が勝つストアでは下がる）だったので、残りは Zenzai の NLL による読みの仮説の順位付け（DEV-2308）で扱う。`--typo-mode aggressive`
    の先頭化による clean の第一候補の押し出しは、本条件の指標が数えないため本条件には含めず、
    `docs/typo-correction-learning-spec.md` §12.16 の DEV-2406 の測定で扱う
  - M52 ベンチ（`--typo-mode rank`）で typo_false_positive_rate が 1% 未満
  - M52 ベンチ（`--typo-mode aggressive`）で typo_overcorrection_rate が
    0.5% 未満
  - M35 の既存 `typo_corrections.tsv` から自動マイグレートできる
  - M46 secure 中は補正・学習が一切発生しない
  - v1 互換: `mode = off` / `suggest` の挙動が v1 と等価で、v1 の `auto_replace` が
    v2 の `aggressive` として読み替えられる
- **参照仕様**: `docs/typo-correction-learning-spec.md` M55 追補
  - 実装範囲の正典: `docs/typo-correction-learning-spec.md` の M55 追補章
- **補足**:
  - **版**: M35 を v1（基本タイプミス学習）、M55 を v2（統合補正エンジン）とし、
    spec 内に段差をつける。

### M56: Tiny Neural Reranker

- **目的**: Zenzai / 辞書 / ユーザー辞書 / 補正候補を、文脈・特徴量で軽量に
  並べ替える。生成は行わず、候補選択に専念する。
- **前提**: M52（ベンチ）、M53（辞書）、M54（学習強化）、M55（打ち間違え統合）
  の **全 4 つが完了**。reranker の入力特徴量は `dictionary_score`（M53）/
  `user_frequency`（M54）/ `typo_confidence`（M55）を含むため、いずれかが
  欠けると acceptance を満たせない。
  学習データ収集（§6）は M54 / M55 の出力を使い、効果は M52 ベンチで固定した baseline と比べる。
- **変更対象**: `reranker/`（新規ディレクトリ）、
  `reranker/include/azookey/reranker/TinyReranker.h`、`reranker/src/TinyRerankerOnnx.cpp`、 <!-- lint:allow path -->
  `models/tiny_reranker.onnx`（新規アセット）、
  ONNX Runtime の取り込み（`CMakeLists.txt` の取得と pin、MSI への `onnxruntime.dll` の同梱、
  `THIRD_PARTY_LICENSES`。方式は `docs/neural-reranker-spec.md` §7.3）、
  `inference-host/src/Dispatcher.cpp`（rerank フェーズに統合）、
  `docs/neural-reranker-spec.md`。
- **受け入れ条件**:
  - M52 ベンチで top1 が baseline 比 +3% 以上
  - M52 ベンチで p95 latency 悪化が +10ms 以内
  - timeout / load 失敗時に reranker なしで候補が返る（IME が止まらない）
  - 連続失敗（既定 3 回）で circuit breaker が開き fallback する（spec §7.2）
  - v0（LightGBM baseline）と v1（MLP）の比較レポート（feature importance / ablation を含む、
    spec §5.4）が残る
  - 学習データが spec §6.2 のラベリングプロトコルに従って生成されている
- **参照仕様**: `docs/neural-reranker-spec.md`
  - 実装範囲の正典: `docs/neural-reranker-spec.md` §3〜§9（Track A）。特徴量の次元・ モデル構造・timeout 値は同 spec が正典

### M57: ModernBERT-Ja 候補スコアリング

- **目的**: 同音異義語など難しい候補のみ ModernBERT-Ja で文脈自然度を
  評価し、品質を底上げする。**生成には使わない**。
- **前提**: M56（Tiny Reranker と ONNX Runtime の取り込み。`docs/neural-reranker-spec.md` §7.3）、
  M24（R2 の GPU / NPU の EP）。CPU EP が `docs/modernbert-ja-scoring-spec.md` §6.3 の計測ゲートに
  合格した場合は、M24 を待たずに CPU EP で成り立つ。根拠は
  [`docs/decisions/2026-11-20-onnx-runtime-for-reranker.md`](../docs/decisions/2026-11-20-onnx-runtime-for-reranker.md)。
- **変更対象**: `reranker/include/azookey/reranker/ModernBertScorer.h`、 <!-- lint:allow path -->
  `reranker/src/ModernBertScorerOnnx.cpp`、 <!-- lint:allow path -->
  `models/modernbert-ja-70m/`（新規アセット。repo と MSI には置かず、利用者が手元で変換して配置する。spec §6）、
  `inference-host/src/Dispatcher.cpp`（ambiguity 判定で起動制御）、
  `docs/modernbert-ja-scoring-spec.md`。
- **受け入れ条件**:
  - M52 ベンチで homophone top1 が baseline 比 +5% 以上
  - 通常入力の p95 latency 悪化が +20ms 以内
  - ModernBERT がロードできない環境（spec §6.3 の許可した実行 EP が無い / モデル未配置）でも fallback で動作する
    （IME が止まらない）
  - M46 secure 中は完全 OFF（cache 読み書きも行わない）
  - `ambiguity_score < threshold` のリクエストでは ModernBERT が呼ばれない
    （`reason=low_ambiguity` がログに残る）
  - RSS 増分が spec §6.1 の許容上限内（200 MB 以下）。上限超過環境では `reason=rss_cap` で
    ロードせず fallback し、IME が継続動作する
  - `modernbertEnabled=always` でも RSS / 実行 EP / secure の安全ゲートを逸脱しない
    （上限超過時はロードしない）
  - timeout 予算切れ時は評価済み候補のみ適用し、未評価候補は ModernBERT 抜きの順位で確定する
    （spec §5.4）
  - 同一確定文脈の再変換で cache がヒットする（spec §5.2.1）
- **参照仕様**: `docs/modernbert-ja-scoring-spec.md`

### M65: モデル非経由のラティス変換

- **目的**: Zenzai を通らない経路でも、読みを語に分割して変換する。辞書層の語と連接コストからラティスを作り、
  コストの小さい順に N 件の候補と文節の区切りを出す。区切りを指定した再変換と、ユーザー辞書の活用対応の土台にする。
- **前提**: M52（ベンチ）、M53（`.azdic` 物理層と `DictionaryStore`）。
- **変更対象**: `dictbuild/`（連接情報の取り込み、`CONN` と lattice_core の生成、`matrix.def.zip` の固定）、
  `core/`（ラティスの構築と N-best の探索、`CONN`・`CMAT` の読み出し）、`learning/src/DictionaryStore.cpp`、
  `inference-host/src/InferenceEngine.cpp`、`bench/live_bench.cpp`（`--dict-dir`・`--lattice`）、
  `bench/ConversionQuality.cpp` と `scripts/run-quality-bench.py`（互換キー `dictionary_bundle_sha256`・`lattice`）、
  `pkg/msi/`（lattice_core の同梱）、`THIRD_PARTY_LICENSES`。
- **受け入れ条件**:
  - M52 ベンチをモデル無効構成（spec §10.1）で回したとき、ラティス有り（B）の `top1_accuracy` が
    ラティス無し（A）より 10pp 以上高く、`cer` が 0.25 以上低い。補正項の校正は spec §10.3 の半分で行い、
    判定は全件で行う
  - 同じ構成で、`expected` がカタカナを含むケースだけの `top1_accuracy` が、B で A より下がらない。外来語を含む
    文のケースを、A の baseline を採る前に評価データへ足しておく（spec §10.2）
  - B の p95 / p99 latency が M52 の合格基準 v1（50 ms / 100 ms）以下で、ラティスの構築と探索の p95 と
    常駐 RSS の増分が spec §9 の予算に収まる
  - モデルを指定し `--dict-dir` を付けた構成で、`--lattice on` の `top1_accuracy` が `--lattice off` より
    0.5pp を超えて下がらない（M52 の回帰ゲートと同じ閾値。spec §10.1）
  - lattice_core が無いか壊れているとき、ラティスだけが無効になり、それ以外の候補はラティスが無い構成と同じになる。
    ある層の `connection_space` が lattice_core と違うか、`CONN` の ID を連接行列で引けないとき、その層の語は既定の
    ID でラティスに入り、層の完全一致・前方一致・予測は変わらない（spec §3.6）
  - `CONN` を持つ `.azdic` を、`CONN` を知らない reader が読め、完全一致・前方一致・予測の結果が変わらない。
    `CONN` を持たない層（配布済みの `neologd_lexicon` pack を含む）の語が、既定の ID でラティスに入る
  - 同梱 `.azdic` の合計が `docs/azdic-physical-layer-spec.md` §15.9 の 120 MB 以下に収まる
  - `build_bundled.py` が `matrix.def.zip` の SHA256 を固定し、`THIRD_PARTY_LICENSES` と生成した
    `ThirdPartyNotices.txt` に連接行列の由来が載る
  - モデルを読まない実機で、助詞を含む文が変換される（Human Gate）
- **参照仕様**: `docs/lattice-conversion-spec.md`、`docs/azdic-physical-layer-spec.md` §15.5・§15.12、
  `docs/conversion-quality-benchmark-spec.md` §7・§10・§14.1、`docs/zenzai-inference-spec.md` §7.4
- **補足**:
  - SudachiDict の語コストと連接コストは形態素解析のために学習された値で、かな漢字変換では同じ読みの
    カタカナ表記と漢字表記が競合する。補正項（spec §5.2）を M52 で校正しても受け入れ条件に届かないときは、
    spec §8.5 の代案を検討する
  - Zenzai が動いているときにラティスの候補を NLL 再ランクへ渡す段階 2（spec §3.3）は既定で無効とし、
    本 M の受け入れ条件に含めない
  - モデル無効構成の定期採取は、品質 workflow に同梱辞書の生成を足す変更を伴う
    （`docs/conversion-quality-benchmark-spec.md` §10）

### M71: ユーザー辞書の品詞・活用と他 IME の辞書の取り込み

- **目的**: ユーザー辞書の語に品詞を持たせ、動詞と形容詞の活用形を変換の候補に出す（M71-B）。Microsoft IME と
  Google 日本語入力のテキスト形式の辞書を取り込めるようにする（M71-A）。
- **前提**: M71-A は M9（ユーザー辞書）、M30（設定アプリ）、M49（学習データ管理）。M71-B は M65（ラティス変換）と M71-A。
- **変更対象**: `learning/`（`UserDictionary` の version 2、展開形の索引）、`ipc/`（`AddUserWord` の `pos`、
  `ImportUserDictionaryText`）、`inference-host/`（テキスト辞書の解析と取り込み、`userdict` と `lookup` の CLI、
  `InferenceEngine` の活用語の経路）、`core/`（ラティスの語彙へのユーザー辞書の展開形）、`settings-app/`（品詞の欄と
  取り込みの導線）、`dictbuild/tests/`（語尾表の照合）。
- **受け入れ条件**:
  - M71-A:
    - 品詞を持つ語の無い `user_dict.json` は、読み書きしても version 1 のまま変わらない。品詞を持つ語を足すと
      version 2 で書き、読み戻せる。未知のメンバーは往復で残る。version 3 以上の辞書は読めるが、それを書き換える操作と
      書き出す操作はすべて失敗し、ファイルを変えない（spec §3.2）
    - 自作の fixture（Microsoft IME 形式の UTF-16LE と CP932、Google 日本語入力形式の UTF-8、azooKey TSV）を取り込むと、
      spec §6.5 の対応表どおりの品詞で入る。未対応の品詞と不正な行は、理由ごとの件数で除かれる
    - 文字コードの判定失敗、上限超過、ロックの時間切れ、保存の失敗のどれでも、ディスクの辞書と Host が公開中の辞書が
      変わらない。`dry_run` は何も変えない（spec §6.8）
    - `merge` で既存の語が残り、`overwrite` で置き換わる。`userdict import` の既定で、5 列以下の行の扱いは品詞に対応する前と
      同じである（spec §7.5）
    - Host の privacy の方針が secure か学習を許さないとき、または SafeMode のとき、取り込みは `blocked` で失敗する（spec §6.8）
    - 設定アプリは、capability `user_dict_pos`・`user_dict_text_import` を告知した Host にだけ、品詞の欄と取り込みの
      導線を出す（spec §7.4・§8）
    - Microsoft IME と Google 日本語入力の実際の書き出しファイルを取り込める（Human Gate）
  - M71-B:
    - 五段・一段・サ変・形容詞の各型の語の展開形が、spec §4.2 の語尾表どおりにラティスのノードになる。展開形は
      完全一致・前方一致・予測・新語判定・一覧に出ない（spec §4.6）
    - モデル無効構成で、「ググる」（ラ行五段）を登録すると、「ぐぐった」の候補に「ググった」が出る
    - Zenzai が正常に返した要求で、読みが展開形の索引に当たるとき、ユーザー辞書の展開形を含む経路の候補が、
      モデルの 1 位の直下の score で 1 件足される。当たらない要求、`live` の要求（ライブ変換と再変換）、lattice_core が
      無いとき、cancel と deadline では足されない（spec §5）
    - 無関係な入力（ユーザー辞書の語を含む最良の経路のコストが、制約なしの最良の経路から T を超えて大きい）では足されない。
      T はエンジンの定数で初期値 10000 とし、実機確認で見直す（spec §5.2）
    - M52 のベンチ（ユーザー辞書を読まない）の結果が変わらない
    - dictbuild の試験で、代表の語の SudachiDict の活用形を SudachiDict の形式で書いた fixture を lattice_core まで通し、
      語尾表の各形が fixture の活用形と一致し、fixture から作った `META.lattice` の品詞の表にその組がある（spec §9）。
      実データの品詞の表に無い組の展開形は作らない（spec §4.5）
    - 実機で、活用した登録語が候補に出る（Human Gate）
- **参照仕様**: `docs/user-dictionary-pos-spec.md`、`docs/lattice-conversion-spec.md` §3・§8.3、
  `docs/learning-data-management-spec.md` §4.5・§6・§13・§14
- **補足**:
  - 品詞に対応する前の版の Host と `userdict` CLI が辞書を保存すると、品詞が消える（語は残る）。防げないので
    既知の制約とする（spec §3.5）
  - ATOK・ことえり・Gboard・macOS のユーザ辞書の形式は扱わない（spec §1）

### M74: 個人回帰ベンチ

- **目的**: 利用者の端末の中だけで、利用者自身の確定履歴（かなの学習ストア）を評価ケースにして、モデル・辞書・
  ビルドを差し替えた前後の変換の当たり方を比べる。M52 の合成データでは測れない、利用者ごとの語彙への当たり方を測る。
  結果はどこへも送らない。
- **前提**: M46（privacy の設定の解決と実効の `secureApps`）、M48（アプリ別プロファイルの解決）、M52（指標・出力形式・
  互換キー）、M54（学習ストアの v2 形式と `app_name` 列）。
- **変更対象**: `bench/live_bench.cpp`（`--personal-eval` ほかのオプション）、
  `bench/PersonalEval.cpp`・`bench/PersonalEval.h`（学習ストアの読み取りとケースの作り方）、
  `bench/ConversionQuality.cpp`（指標、互換キー `eval_source`・`profile_sha256`）、
  `bench/CMakeLists.txt`・`bench/personal_eval_test.cpp`・`bench/AssertPersonalEvalOutput.cmake`（テスト）、`inference-host/src/InferenceEngine.cpp`（bench から `instruction_profile` を渡す入口。
  Host の要求処理からは使わない）、
  `scripts/run-quality-bench.py`（`eval_source` を持たない結果を `bundled`、`profile_sha256` を持たない結果を `none` として
  比べる）、
  `docs/learning-data-management-spec.md` §14（学習ストアの読み手の追記）。
- **受け入れ条件**:
  - `azookey_bench --personal-eval --output result.json` が spec §15.6 の指標を出し、学習ストアのファイルのバイト列と
    更新時刻が実行の前後で変わらない
  - `--output` と stderr に読み・表層が出ない。`--per-case` は `--include-personal-text` が無ければ入力エラーになり、
    有れば spec §15.7 の警告を出して書く。実行のたびに、結果ファイルを共有しない旨を stderr に出す
  - 学習許可が偽になる設定（`secure`、`private`、`custom.learning = false`、設定の読取失敗・JSON 不正、`--settings` で
    明示したファイルが無いとき）では評価せず、JSON 不正の設定ファイルを移さない
  - 実効の `secureApps` とアプリ別プロファイルの `privacyMode` / `learningEnabled` に当たる行が、理由ごとの件数とともに
    除かれ、`app_name` が空の行は含まれる（spec §15.4）
  - 同じ学習ストアと構成で 2 回実行すると `eval_dataset_sha256` と精度系の指標が一致し、`--baseline` は互換キーが
    一致するときだけ `diff_vs_baseline` を出す
  - spec §15.5 で受け付けないオプションが入力エラーになる
  - bench 専用の `--profile`（`--profile-file`）がモデル変換と NLL 再ランクの prompt の `[PROF]` に文字列を置き、`config.profile_sha256` を記録する。文字列は出力に
    出ず、製品の設定と Host の挙動は変わらない
  - 実機の DPAPI で暗号化された学習ストアで実行でき、出力に本文が無いことと、1 万行の学習ストアでの所要時間を
    記録する。実モデルで `--profile` の有無と中立の文言の結果も記録する（Human Gate）
- **参照仕様**: `docs/conversion-quality-benchmark-spec.md` §15・§14.1、`docs/zenzai-inference-spec.md` §9.4.3
- **補足**:
  - 左文脈による同音異義語の選び分けと、学習係数（`docs/user-learning-enhancement-spec.md` §13）の校正は測らない。
    理由は spec §15.1 が持つ
  - `--dict-dir`・`--lattice` と互換キー `dictionary_bundle_sha256`・`lattice` は M65 が bench に足す。M65 を持たない
    ビルドの個人回帰ベンチでは受け付けない（spec §15.5）。M65 は M74 の前提ではない
  - Zenzai の個人化は v1 では採らない（`docs/zenzai-inference-spec.md` §9.4.2）。`--profile` は、利用者のデータで
    プロファイルの効果を確かめる手段であり、効果が出たときに `model.profile` を製品の設定にする M を立てる条件は
    同 §9.4.3 が持つ

## 横断テーマと Phase の対応

各リッチ化テーマ（移動先は `docs/rich-features-spec.md` の転送表）の実装タイミングは
以下のマイルストーンに紐付ける（本表は `docs/rich-features-spec.md` から参照される）：

| テーマ | 短期（Phase 5 末） | 中期（Phase 6 統合） | 長期（Phase 7 後） |
|---|---|---|---|
| X-1 ライブ変換 | M14 末（信頼度 4 段階） | M24（重い推論） | — |
| X-2 AI 予測 | M15 末（段落文脈） | M24（PredictWithLLM） | M30（promptPrefix UI） |
| X-3 誤変換訂正 | M16 末（Post-Commit Lint）/ M17 末（FuzzyMatch） | M24 後（DetectAnomalies） | M30（バッチ訂正ビュー） |
| X-4 基盤 | M13〜M19 で個別 | M24 後にスケジューラ統合 | — |

個人タイプミス学習（M35）は X-3「誤変換訂正」と関連するが、**かな読みレベルの
打鍵ミス**を対象とする独立機能であり、`docs/typo-correction-learning-spec.md` を
正典とする。M55 は M35 を発展させた統合補正エンジンであり、同じ正典 spec
（M55 追補章）で扱う。

新語自動取得（M36-A / M36-B）は手動登録の `UserDictionary` とは独立した辞書自動
拡充機能であり、`docs/auto-word-registration-spec.md` を正典とする。M53 は
M36-A/B を内包する辞書層全体の再設計であり、同じ正典 spec（M53 追補章）で扱う。

動的自動句読点（M59）は X-1「ライブ変換」経路の上に載る enhancement であり、
`docs/dynamic-punctuation-spec.md` を正典とする。M58-C の `batchAutoPunctuation`
（一括変換 + ai-cleanup 限定の句読点挿入）とは別経路で、逐次ライブ変換中に動作する。
X-1-2（`TypingTempoTracker`）を挿入安定化に再利用する。

インライン英単語候補（M60）は X-2-3（`CandidateTag::English`）と、生ローマ字を reading と
分ける原則（M58 §4.1）を再利用する候補注入機能であり、`docs/inline-english-candidate-spec.md` を
正典とする。スコープは 1 語単位の候補注入のみで、連続英文タイプは将来課題。
日英混在ローマ字入力の自動変換（M63）は、M60 の素材（生ローマ字、英単語辞書、English 学習
チャネル）を再利用し、文中の英単語をライブ変換と第 1 候補で英字にする。M60 との関係は上記 M63 節を
正典とする。

変換品質トラック（M52〜M57）の各 spec は本ロードマップで定めた M 番号と
1:1 対応する。M52 ベンチで baseline を固定し、M53〜M55 並行 → M56 → M57 の
順で効果を測定しながら進める。例外は `docs/neural-reranker-nll-spec.md`（Track B）
（NllScorer）で、M 番号を持たず本トラックの依存順にも乗らない独立トラックである
（前提は M8 のみ。上記「変換品質トラック（M52〜M57）」冒頭を参照）。
M74 は M52 と同じ `docs/conversion-quality-benchmark-spec.md` の §15 を正典とする。
