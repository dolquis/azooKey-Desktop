---
kind: reference
---

<!-- lint:allow-file status -->
<!-- 本ファイルは作成日時点の調査スナップショットであり、更新しない前提の記録である。 -->

# azooKey-Desktop / karukan 比較調査レポート

> **種別**: 調査記録（特定時点のスナップショット）
> **作成日**: 2026-06-30
> **対象**: 自リポジトリ `azooKey-Desktop`（Windows TSF / C++）と参考実装 `togatoga/karukan`（Rust / Linux + macOS）
> **位置づけ**: 本ファイルは時点依存の**調査レポート**であり、状態の正典ではない。
> - マイルストーン定義・受け入れ条件の正典 → `plans/windows-port-roadmap.md`（候補リライターは **M62**）。roadmap の M と karukan の対応は本書「付録 3」
> - 進捗・状態・優先度の正典 → Linear（team `Dev`）
> - 機能仕様の正典 → `docs/*-spec.md`
> - karukan は**読み取り専用の参考実装**。コードは逐語移植せず設計思想のみ参照する。
> - 取り込みの追跡（Linear, team Dev）→ DEV-397（Tracking）/ 子課題 DEV-398〜413（M62 リライター・モデル管理・設定・CLI 等）
> - 製品どうしの比較と取り込み候補の順位付けに当たる節（§1〜§8、付録 A〜E、結論）は、`docs/linear-conventions.md` §13 に従い DEV-2414 で Linear Documents へ移した（[karukan 比較調査レポート：機能比較と取り込み候補の順位付け（2026-06-30 時点）](https://linear.app/dolquis/document/karukan-比較調査レポート機能比較と取り込み候補の順位付け2026-06-30-時点-c567ff7909df)）。本書に残すのは §9 参照ファイル一覧、付録 2、付録 3 で、節番号は移設前のまま。
>
> 調査方法: 両リポジトリを読み取り専用で 10 観点に分割し、各観点エージェントが実ファイルを
> 読んで file:line 付き所見を作成。高インパクト主張 6 件を別エージェントが再検証（confirmed/corrected）。
> `legacy/` は参照専用として除外。本調査ではコードを変更していない。

---

## 9. 参照ファイル一覧

### azooKey-Desktop 側
- `README.md`, `AGENTS.md`, `CMakeLists.txt`, `plans/windows-port-roadmap.md`（M0-M62）, `settings/mvp-settings.schema.json`
- `core/include/azookey/core/`（`IConverter.h`, `Candidate.h`, `RomajiKanaConverter.h`, `SimpleConverter.h`）, `core/data/mock-dictionary.tsv`
- `tsf-tip/`（`TextService.h/.cpp`, `CandidateSelection.h`, `CandidateUiCoordinator.cpp`）
- `inference-host/`（`InferenceEngine.h/.cpp`, `ZenzaiModelConverter.cpp`, `Dispatcher.cpp`, `RequestScheduler.cpp`, `SettingsStore.*`, `UserDataPaths.cpp`, `UserDictCli.cpp`）
- `ipc/`（`Messages.h`, `Payloads.h`, `Limits.h`）, `learning/`（`LearningStore.*`, `Reranker.cpp`, `UserDictionary.*`, `AtomicFile.h`）, `bench/live_bench.cpp`
- `docs/`: `legacy-parity-spec.md`(M13), `windows-tsf-host-architecture.md`, `tsf-deep-integration-spec.md`, `zenzai-inference-spec.md`, `ai-backend-spec.md`, `model-management-spec.md`, `copilot-pc-backend-spec.md`, `zenzai-gpu-route.md`, `learning-data-management-spec.md`, `user-learning-enhancement-spec.md`, `neural-reranker-spec.md`, `rich-features-spec.md`, `inline-english-candidate-spec.md`, `dynamic-punctuation-spec.md`, `bracket-pairing-spec.md`, `romaji-batch-conversion-spec.md`, `conversion-quality-benchmark-spec.md`, `dev-infrastructure-spec.md`
- `.github/workflows/windows.yml`, `release.yml`

### karukan 側
- `README.md`, `Cargo.toml`, `THIRD_PARTY_LICENSES`, `LICENSE-MIT`, `karukan-cli/docs/LEGAL`
- `karukan-engine/src/`: `lib.rs`, `dict.rs`, `learning.rs`, `kanji/`（`mod.rs`, `backend.rs`, `llamacpp.rs`, `model_config.rs`, `hf_download.rs`, `error.rs`）, `rewriter/`（`mod.rs`, `number.rs`, `alphabet.rs`, `half_katakana.rs`, `symbol.rs`, `emoji.rs`）, `romaji/`, `models.toml`, `data/symbols.yml` <!-- lint:allow path -->
- `karukan-im/src/`: `lib.rs`, `core/state.rs`, `core/keycode.rs`, `core/engine/`（`mod.rs`, `input.rs`, `input_buffer.rs`, `mode.rs`, `cursor.rs`, `conversion.rs`, `chunk.rs`, `strategy.rs`, `types.rs`, `tests/*`）, `config/settings.rs`, `config/default.toml`, `server/mod.rs`, `server/protocol.rs` <!-- lint:allow path -->
- `karukan-cli/src/bin/`（`dict.rs`, `server.rs`, `sudachi_dict.rs`, `ajimee_bench.rs`）
- `karukan-macos/Sources/KarukanIME/KarukanInputController.swift`, `karukan-fcitx5/src/ffi/`
- `.github/workflows/`（`karukan-engine-ci.yml` 他 5 本）, `scripts/emoji_porter.py`

---

## 付録 2: M13 状態機械と karukan-im の突き合わせ詳細

本付録は `docs/legacy-parity-spec.md` §1.6 から移した突き合わせの記録である。
結論（azooKey が採る設計と取り込まない境界）は同 §1.6 が持ち、本付録は照合の根拠だけを残す。
本付録の「§1.x」は `docs/legacy-parity-spec.md` の節を、「§1.6.x」は本付録の「付録 2.x」を指す。

karukan 側の参照点（本レポート §9。**外部リポジトリの
ため、実際の位置は M13 実装着手時に現物で確認する**）: `karukan-im/src/core/state.rs`
（`InputState`＝状態が値）、`karukan-im/src/core/engine/types.rs`（`EngineAction`
＝6 種の抽象出力アクション）、`karukan-im/src/core/engine/mod.rs`（`Engine` が状態でディスパッチ）、
`karukan-macos/.../KarukanInputController.swift`（薄いフロントエンドの到達点）。

### 付録 2.1 三段分離の対応（karukan の到達点 ↔ azooKey M13 の設計）（旧 §1.6.1）

| 段 | karukan（到達済み・参照） | azooKey M13（本書の設計） |
|---|---|---|
| 物理キー → 意味 | XKB keysym → 内部キー抽象 | §1.5.3 第 1 層 `UserActionMap(VK, modifiers, kind) → optional<UserActionEvent>`（純粋・状態注入） |
| 状態機械（OS 非依存・アクション出力） | `InputState` enum（値）を保持し、`process_key(&mut self, ...)` が `self.state` でディスパッチして `EngineAction` 列を出力（**engine 状態を内包・可変。純粋関数ではない**。`engine/mod.rs`） | §1.5.1 `InputState::HandleEvent(event, hint) → HandleResult{actions, next}`（**純粋・文書非依存＝azooKey 独自の設計選択**） |
| 副作用の抽象出力 | `EngineAction` 6 種（`UpdatePreedit` / `ShowCandidates` / `HideCandidates` / `Commit` / `UpdateAuxText` / `HideAuxText`。`types.rs`） | §1.3 `ClientAction`（variant・append-only。§1.5.2） |
| 薄いフロントエンド | fcitx5 / macOS が抽象アクションを実行するだけ | `TextService.cpp::ApplyClientAction`（§1.3）が TSF 操作へ翻訳 |

karukan が「状態を単一の OS 非依存クレートに内包し、抽象アクションを出力してフロントエンドを
本当に薄く保つ」点が、azooKey の §1.5.3 2 層分界（状態機械を OS 非依存層へ閉じる）が目指す構造の
**動作実例**である。**ただし karukan の `process_key(&mut self, ...)` は `self.state` を可変に持ち
メトリクス更新や状態変更ヘルパを呼ぶステートフルなアクション発行器であり、純粋関数ではない**
（`engine/mod.rs`）。したがって azooKey の §1.5.1 純粋関数境界（値状態＋副作用なしの `HandleEvent`）は
**karukan が実証済みの性質ではなく azooKey 独自の設計選択**である。この純粋境界を karukan の既成
事実と誤認して API・テスト設計の根拠にしないこと（karukan から借りるのは「OS 非依存層に状態と
アクション出力を閉じる構造」であって、関数の純粋性ではない）。azooKey 側の出発点は、`tsf-tip/src/TextService.cpp`
の `OnTestKeyDown` / `OnKeyDown` に VK 別 if/else と暗黙フラグ（`preedit_kana_` /
`candidate_ui_.IsShowing()` / `committing_` の組合せ）で状態が集中している構造であり、
M13 はここから純粋状態機械層を切り出す（§1.5.4）。

### 付録 2.2 `EngineAction` ↔ `ClientAction` 突き合わせ（真の欠け / 設計オプションの区別）（旧 §1.6.2）

karukan の抽象出力（`EngineAction` 6 種: `UpdatePreedit` / `ShowCandidates` / `HideCandidates` /
`Commit` / `UpdateAuxText` / `HideAuxText`。karukan `types.rs` / `conversion.rs`
に照合したもの）と azooKey の §1.3 `ClientAction→TSF` 表を突き合わせた。§1.3 は現状 10 行
（`appendToMarkedText` / `replaceMarkedText` / `commitMarkedText` / `cancelMarkedText` /
`showCandidateWindow` / `hideCandidateWindow` / `showPredictionWindow` / `hidePredictionWindow` /
`replaceSelectedText` / `playBeep`）である。突き合わせの結論を、**(A) karukan にも対応アクションが
在り azooKey に無い「真の欠け」**と、**(B) karukan にも対応アクションが無く azooKey 側で決める
「設計オプション」**に区別して確定する（区別を明示するのは、karukan 由来でない設計判断を
「karukan の欠け」と誤って正典化しないため）。追加はいずれも append-only 方針（§1.5.2）に従い、
最終決定は M13 実装 PR で行う（本節は enum を確定変更しない）。

**(A) 2 つの別チャネルに分離**: karukan は「候補ごとの説明」と「aux / ステータス
テキスト」を**別チャネル**で扱う。azooKey も 2 つに分離して確定する。両者を混同すると、
aux テキスト用 `ClientAction` を 1 つ足しただけで、M62 リライターが実際に必要とする候補説明
データ経路（候補データ構造・ビューモデル）が未拡張のまま残るため、明確に分ける。

- **(A1) 候補注釈（per-candidate description）データ経路**: karukan は
  `karukan-im/src/core/candidate.rs` の `Candidate.description` として**候補ごと**の右側コメントを
  運ぶ。azooKey も `core::Candidate`（`core/include/azookey/core/Candidate.h`）に `description` を
  持ち、候補ウィンドウがこれを描画する。**M62 候補リライター**が載る前提はこの**データ /
  ビューモデル**であって、§1.3 に `ClientAction` を 1 つ足すことでは満たせない。
  伝送経路は M62 のローカル / Host 分割に従い、**IPC 拡張を一律の前提にしない**
  （正典は `docs/candidate-rewriter-spec.md`）。
  - **TIP ローカルリライタ（M62-A 数字 / M62-B 半角カナ・英字。無 IPC・Host 非依存）**: description は
    **`core::Candidate` + 候補ウィンドウ view-model** で保持・表示する。`ipc::CandidateField`
    の変更は**不要**（M62-A を膨らませない）。
  - **Host 側データ駆動リライタ（M62-C 記号 / M62-D 絵文字）**: このときに限り `ipc::CandidateField`
    に `description` フィールドを append-only 追加して伝送する。
- **(A2) aux / ステータステキスト表示アクションの欠落（M62 とは別チャネル）**: karukan の
  `EngineAction::UpdateAuxText` / `HideAuxText`（`engine/types.rs`）は、reading やモード表示など
  **候補に紐づかない補助 / ステータステキスト**のためのチャネルで、(A1) の候補ごとの説明とは別物。
  azooKey の §1.3 には対応する aux テキストアクションが無い。azooKey は reading を preedit、
  モードを別 UI で扱うため、このチャネルを持たないこと自体は設計として成立する。導入する場合は
  §1.3 に `showAuxText(s)` / `hideAuxText` を append-only 追加する。**(A1) とは独立**に扱い、
  aux テキストアクションの追加で (A1) を満たしたと誤認しないこと。

**(B) 設計オプション（karukan 由来の欠けではない）**: 以下は karukan にも専用アクションが無く、
azooKey が自分で決める設計判断である。karukan の欠けとして正典化せず、azooKey 側の選択肢として記す。

- **候補選択（ハイライト）更新の反映方式（azooKey 設計判断）**: §1.2 の遷移表は
  `Selecting | NextCandidate → 選択 index +1` を副作用として要求する。**karukan は候補移動専用の
  アクションを持たず**、`update_conversion_preedit`（`conversion.rs`）から `UpdatePreedit` +
  `ShowCandidates` を再発行して選択状態を更新する（＝再描画で反映）。よって「選択移動アクションの
  欠落」は karukan 由来の欠けではない。azooKey は次のいずれかを M13 で選ぶ: (a) karukan と同様に
  `showCandidateWindow(list, selected_index)` を再発行して反映する、(b) `CandidateWindow` の
  ハイライトのみ更新する `updateCandidateSelection(index)` を**最適化として**追加し窓の作り直しを
  避ける、(c) `HandleResult.next` の選択 index を TIP が読んで反映する契約に一本化する。レガシー
  Swift `ClientAction`（`legacy/.../Actions/ClientAction.swift`）は
  `selectNextCandidate` 系を持つが、これは Swift 実装の選択であって C++ 側の必須要件ではない。
  azooKey は (b) を採る（TSF では窓の再構築コストが実測課題になり得るため）。
  `UpdateCandidateSelection(index)` + `ReplaceMarkedText(surface)` の列で反映する（§1.3）。
- **候補ページング・スクロールの反映方式（azooKey 設計判断）**: 候補数が窓の表示件数を超えるときの
  ページ送りも karukan に専用アクションは無い（同様に `ShowCandidates` 再発行で表現しうる）。
  M13 スコープでは 1〜9 の数字選択と Up/Down 巡回のみを保存（§1.5.4）すれば足りる。候補窓が複数
  ページを持つ設計へ進む場合に限り、`pageCandidates(delta)` 相当を append-only で足すか
  `showCandidateWindow` 再発行で表現するかを選ぶ（`UserAction` は §1.5.2 に従い新規追加せず、
  既存 Up/Down の意味拡張で吸収可）。

- **取りこぼしでないもの（確認済み）**: レガシー Swift の複合アクション
  （`commitMarkedTextAndAppendToMarkedText` 等）は §1.5.2 の「複合アクションを作らない」方針
  どおり細粒度アクションの列 `[commitMarkedText, appendToMarkedText(s)]` で表現するため、
  §1.3 に複合行が無いのは**意図的**であり欠けではない。`consume` / `fallthrough` は
  §1.5.3 の `optional<UserActionEvent>`（`nullopt`＝パススルー）と eaten 判定に吸収され、
  ClientAction 化しないのが正しい。

### 付録 2.3 azooKey 独自に再設計が必要な 3 点（karukan を写経しない境界）（旧 §1.6.3）

karukan は参考になるが、以下 3 点は **karukan に対応概念が無いか、TSF / Windows 固有のため
逐語移植不可**である。M13 は本書 §1 の設計（レガシー Swift + spec）を一次参照とし、karukan は
補助に留める。

1. **VK → UserAction 表（karukan は XKB keysym ベース）**: karukan のキー抽象は XKB keysym で
   あり、Windows の VK コード・修飾・IME モード（`VK_KANJI` / `VK_NONCONVERT` / `VK_DBE_*`、
   MS-IME 互換）とは写像が根本的に異なる。§1.4 の VK 表と §1.5.3 の 2 層分界（core が
   `(VK, modifiers, kind) → UserAction`、TIP が codepoint 解決）が azooKey の正典であり、
   karukan のキー層は**取り込まない**。
2. **IPC 非同期の cache hit / miss 分岐（karukan に対応概念なし）**: karukan は同期変換前提で
   状態表を組むため、「候補問い合わせを送って応答到着まで `Selecting` に遷移しない」という
   §1.5.4 の非同期契約に相当する概念を持たない。azooKey は候補生成が別プロセス
   （`inference-host`）への非同期 IPC で、候補窓用の要求の応答到着イベント
   （`HandleCandidatesArrived(list)`）で `Selecting` へ遷移する（§1.2 の StartConversion 行・
   §1.5.4）。staleness（`ipc_pending_id_` 等）は TIP 側に残し core を純粋に保つ。この非同期
   境界は azooKey 独自設計であり、karukan の同期状態表を**そのまま持ち込まない**。
3. **`ClientAction` → `ITfComposition` / `ITfRange` 翻訳層（karukan は preedit を自前 String 保持）**:
   karukan はフロントエンドが preedit を自前 `String` バッファで持つが、TSF はアプリの実テキストを
   `ITfComposition` / `ITfRange::SetText` 経由で編集する。§1.3 の `ClientAction→TSF` 対応表と
   `ApplyClientAction`（EditSession キューイング）が azooKey の翻訳層であり、毎キーの preedit
   自前保持・高頻度 `UpdatePreedit` は**取り込まない**（再描画・ちらつき要因）。

### 付録 2.4 テスト様式の雛形（karukan tests → `input_state_test.cpp`）（旧 §1.6.4）

karukan の状態機械テスト `karukan-im/src/core/engine/tests/{basic,cursor,mode_toggle}.rs` を、
§10 の `core/tests/input_state_test.cpp`（全状態 × 全 UserAction 網羅）の**様式雛形**として使う
（データの逐語移植ではなく、テスト設計の観点を借りる）。

| karukan テスト観点 | azooKey `input_state_test.cpp` での対応 |
|---|---|
| `basic.rs`: 入力 → composition 生成 → 確定の基本往復 | `Idle→Composing→(Selecting)→Commit→Idle` の基本経路。`HandleEvent` が返す `(actions, next)` を AAA で固定 |
| `cursor.rs`: カーソル移動・削除単位 | `Backward` / `Forward` / `Backspace` の削除単位（§1.5.4「かな/生ローマ字 1 単位・自動句読点は数えない」）を検証 |
| `mode_toggle.rs`: モード切替の状態保存 | `ToggleHiraKata` / `ToggleHankaku` / `VK_KANJI` / `VK_NONCONVERT`（§1.5.4「意図的追加」）の切替で reading バッファが壊れないこと |

雛形化の要点（§1.5.1 純粋性契約を活かす）: (a) `HandleEvent` は純粋関数なので TSF / Zenzai / IPC を
起動せず、`EditContextHint` を注入して文書なしに網羅できる。(b) 各ケースは
`(現在状態, UserActionEvent, hint) → (期待 ClientAction 列, 期待 next)` の表明に落とす。
(c) cache miss 経路は `HandleCandidatesArrived` 相当のフィードバックイベント注入で
`Composing→Selecting` 遷移を検証する。応答未到着中のキーは TIP が保留して core へ渡さない（§1.2・§1.5.4）
ので、core のテストは「待ちの間に `Selecting` 挙動にならないこと」と「候補 0 件で `Composing` のまま
再生されたときの Enter=as-is 確定」を固定し、保留と再生の順序は TIP のテストで固定する。

### 付録 2.5 取り込まない範囲（明示）（旧 §1.6.5）

karukan の設計のうち、M13（状態機械）に関わる範囲で取り込まないものを本節で明示的に除外する。

- **プロセス結合トポロジ**: karukan の macOS 子プロセス spawn / fcitx5 in-proc FFI は取り込まない。
  azooKey は共有 per-user `inference-host` + Named Pipe + クラッシュ隔離が正典
  （`docs/windows-tsf-host-architecture.md`）。
- **preedit 自前 String 保持 + 毎キー UpdatePreedit**（§1.6.3-3 参照）。
- **XKB keysym キー抽象 / 一方向モードトグル**（§1.6.3-1 参照）。VK / MS-IME 互換が正典。
- **同期変換前提の状態表**（§1.6.3-2 参照）。IPC 非同期・staleness 契約が正典。

---

## 付録 3: roadmap のマイルストーンと karukan の対応

本付録は `plans/windows-port-roadmap.md`「横断テーマと Phase の対応」の末尾にあった段落を、
commit `32cf626` 時点の原文のまま移したものである。原文の「上記」は roadmap の M62 節を、
「調査レポート」は本書を指す（原文が挙げる比較・優先度などの節は、冒頭の注記のとおり
Linear Documents へ移した）。M の定義と受け入れ条件の正典は roadmap、
NllScorer 型ニューラルリランクの正典は `docs/neural-reranker-spec.md` Track B である。

karukan（`togatoga/karukan`、MIT OR Apache-2.0、Linux/macOS 向け日本語 IME）は、azooKey が
計画済みのいくつかのマイルストーンに対する**設計参照実装**として扱う。コードは逐語移植せず
設計思想のみ参照する。主な対応: M13（TSF 非依存 IM 状態機械 = `karukan-im` の InputState /
EngineAction / 純粋関数。`docs/legacy-parity-spec.md` §1.1 が既に引用済み）、M14（ライブ変換の
増分再チャンク・非日本語チャンク verbatim 通過）、M32 / M45（モデル DL・宣言的レジストリ・
プリフェッチ・pre-tokenizer 上書き。ブロッカー: zenz GGUF 配布ライセンス DEV-202）、M52（Exact
Match / CER 評価 CLI。評価データは品質ベンチ spec §13 準拠で自前作成）、M15 / M54（学習の
reading-keyed 二層 + 前方一致予測）、M62（候補リライター層、上記）、NllScorer 型ニューラル
リランク（コンテキスト再利用で辞書由来候補を Zenzai の文字あたり NLL でリランク。M 番号を
持たない独立トラックで、正典は `docs/neural-reranker-spec.md` Track B〈§B1〜§B12〉）。詳細な比較・優先度・最小
導入案・テスト方針・ライセンス注記は調査レポート `docs/karukan-comparison-report.md`
（特定時点のスナップショット）を参照する。
