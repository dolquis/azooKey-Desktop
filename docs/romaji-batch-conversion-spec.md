---
kind: spec
milestones: [M58, M58-A, M58-B, M58-C]
canonical_for: ["ローマ字一括変換"]
---

# ローマ字一括変換 仕様（追加機能 / M58）

本書は azooKey-Desktop Windows 版の「ローマ字一括変換（Batch Romaji
Conversion）」機能を定める。`plans/windows-port-roadmap.md` の M58（M58-A /
M58-B / M58-C）が本書を参照する。本書は機能仕様（InputState・IPC payload・
設定項目・ユーザー可視挙動）の正典であり、進捗・状態は持たない（状態の正典は
Linear。運用規約は `docs/linear-conventions.md` を参照）。

関連 spec:

- `docs/legacy-parity-spec.md` … InputState 状態機械（§1.2）、キーバインド（§1.4）、
  ライブ変換（§2）。本機能はこれらを土台にする。
- `docs/ai-backend-spec.md` と `docs/legacy-parity-spec.md` §3.8 … AI 変換・文単位予測。M58-C の AI 整文と接続。
- `docs/tsf-deep-integration-spec.md` … 再変換・multi-segment。M58-B の文節再変換と接続。

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§2 | M58 共通 |
| §3〜§4 | M58-A |
| §5 | M58-A（`neural`）・M58-C（`ai-cleanup`） |
| §6.1 | M58-A・M58-C |
| §6.2〜§6.3 | M58-A・M58-B（文節・長文・キャンセル） |
| §6.4 | M58-B（M59・M60 と共有） |
| §7 | M58-B（長文）・M58-C（AI 整文の失敗時） |
| §8 | M58-A |
| §9〜§10 | M58 共通 |

## 1. 目的（と背景）

「かな漢字変換のたびに思考と視線が中断される」問題を解消する。ユーザーは
ローマ字で文章を最後まで打ち切り、**最後に一度だけ一括変換**する。変換待ち・
候補選択・誤変換修正が入力の流れに割り込まないため、画面を注視せず（相手の目を
見たまま）連続入力できる。

参考: note 記事「ローマ字のまま入力して最後に AI 変換」
（https://note.com/fta7/n/nb8ccb733c425）、議論まとめ
（https://togetter.com/li/2702866）。これらが提起する入力スタイルを、決定的な
ニューラルかな漢字変換（既定）と、AI による誤字補正・整文（オプション）の
2 系統として IME 機能化する。

### 1.1 非目標

- 既定の逐次変換（liveConversion / 予測）の置き換えではない。`batchRomajiConversion`
  を有効化したときのみ動作する追加モードである（既定 OFF）。
- 上流のデータ生成・LLM ホスティングは範囲外。AI 整文は既存 `aiBackend`
  （local-zenzai / openai）に委譲する。
- セキュリティ非目標: `ai-cleanup`（M58-C）は secure 入力のセーフモード契約
  （M46 / `docs/privacy-and-secure-input-spec.md`）に従い、secure 指定時は外部 AI へ
  送らない。secure ゲートを迂回する独自の送信経路は設けない。

## 2. 設計原則

- **蓄積中は IPC を発火しない。** ローマ字→かな変換はローカル（`RomajiKanaConverter`、
  `core/src/RomajiKanaConverter.cpp`）で逐次行い、推論（候補・予測・ライブ変換）の
  クエリは一括変換トリガまで一切送らない。これが「中断ゼロ」の中核。
- **既定 OFF・後方互換。** OFF のときは従来の逐次変換・状態遷移を一切変えない。
- **段階導入。** M58-A（コア）→ M58-B（長文・文節再変換）→ M58-C（AI 整文）。

## 3. InputState への統合

`core/include/azookey/core/InputState.h`（`docs/legacy-parity-spec.md` §1.2 で
定義）の `InputStateKind` に状態を 1 つ追加する。

```cpp
enum class InputStateKind {
    Idle,
    Composing,
    Previewing,
    BatchAccumulating,   // 追加: ローマ字蓄積中（推論クエリを発火しない）
    BatchConverting,     // 追加: 一括変換リクエスト送信済み・応答待ち（候補未確定）
    Selecting,
    ReplaceSuggestion,
    UnicodeInput,
};
```

遷移表（`batchRomajiConversion == true` のとき。主要遷移のみ）:

<!-- lint:allow status -->
| 現状 | 入力 | 次状態 | 副作用 |
|---|---|---|---|
| Idle | Input | BatchAccumulating | StartComposition / ローカルでかなバッファ更新 / Preedit 更新 |
| BatchAccumulating | Input | BatchAccumulating | かなバッファ更新 / Preedit 更新（**IPC 無し**） |
| BatchAccumulating | Backspace | BatchAccumulating / Idle | バッファ 1 単位削除（空になれば Idle） |
| BatchAccumulating | StartConversion (Space) | BatchConverting | `QueryBatchConversion` 送信（応答待ち。Preedit は蓄積内容のまま） |
| BatchConverting | 中間応答 (`partial:true`) | BatchConverting | `full_surface` を Preedit に漸進更新（**確定不可**。`segments` を蓄積） |
| BatchConverting | 最終応答 (`partial:false`) | Selecting | 完全な `full_surface` / `segments` を確定可能候補として表示 |
| BatchConverting | Commit (Enter) | BatchConverting | 無視（最終応答前は確定しない。部分結果を commit させない） |
| BatchConverting | Input | BatchAccumulating | in-flight を `Cancel` → 打鍵をバッファに追加 |
| BatchConverting | Cancel (Esc) | BatchAccumulating | in-flight を `Cancel` → 蓄積状態へ戻す |
| Selecting | NextCandidate / SelectByDigit | Selecting | 候補選択（M58-B では文節単位） |
| Selecting | Forward/Backward | Selecting | 文節カーソル移動（M58-B） |
| Selecting | Commit (Enter) | Idle | EndComposition + 全文確定（multi-segment は `CommitSegmentsObservation` §6.4、単一は `CommitObservation`） |
| Selecting | Cancel (Esc) | BatchAccumulating | 変換結果を破棄し蓄積状態へ戻す |
| BatchAccumulating | Cancel (Esc) | Idle | CancelComposition |

Host が使えない間（接続・Handshake の失敗、切断、`Degraded`。`docs/host-availability-spec.md`
§8.3）は次の例外がある。BatchAccumulating の Space は `QueryBatchConversion` を送らず、読み全体を
1 文節とする TIP 内ローカル候補で Selecting に入る（`Degraded` では最初の Space だけ Host へ送る）。
BatchConverting の Space は in-flight を `Cancel` してローカル候補で Selecting に入り、Enter は
読み（かな）をそのまま確定する。応答が来ない Host を待ち続けて入力が止まることを防ぐためである。
TIP が要求を取り消すために自分で接続を切った直後の再接続の間は、この例外に当たらない（同 §8.3）。

候補の選択中に候補窓だけが閉じた後（`docs/legacy-parity-spec.md` §2.3.1）は、文節ごとの選択を残す。
その間は、上の表と次の点が違う。

- かな・英字・数字・記号・句読点は、バッファに足さず、選択を確定してから次の入力とする。
  BatchConverting の間も同じとする。
- BatchConverting の Esc は、in-flight を `Cancel` して選択を残す。BatchConverting でなければ、Esc は入力を破棄する。
- Host が使えない間の BatchConverting の Enter は、読みではなく選択を確定する。
- 選択を確定したときの学習の可否は、その候補を出した変換のものを使い、次の要求のものを使わない。

`batchRomajiConversion == false` のときは従来どおり Composing / Previewing に
遷移し、本状態は使われない。ライブ変換（M14）・予測（M15）は
BatchAccumulating 中は抑制する。候補 UI をアプリが描く UI-less
（`TF_TMF_UIELEMENTENABLEDONLY`）でも、打鍵ごとに問い合わせないことは変わらない。

`QueryBatchConversion` は非同期のため、Space 直後は `Selecting` ではなく
`BatchConverting`（応答待ち）に入る。応答前の追加打鍵 / Esc / 別の context の push と、フォーカス喪失や英数モードへの
切り替えによる確定をアプリが拒んだときは、in-flight を `Cancel` して `BatchAccumulating` に戻す
（空の候補集合で `Selecting` に入らない）。

ストリーミング拡張（同一 `request_id` への複数応答）は **M58-B 既定では採用しない
（§6.3.5 で決定。将来の任意拡張）**。この拡張を採用した場合に限り `partial:true` の
中間応答が複数届きうる。その場合、中間応答は `BatchConverting` のまま `full_surface`
を Preedit に漸進更新するだけで**確定不可**とし、**最終応答 `partial:false` を受信して
から初めて `Selecting`（確定可能）へ遷移**する。これにより、最初のチャンクだけが確定
して残りの蓄積入力が欠落する事故を防ぐ（`BatchConverting` 中の Enter は無視する）。
M58-B 既定（ストリーミング非採用）では各（サブ）リクエストは `partial:false` の最終
応答を 1 つ返し、TIP は論理バッチ集約（§6.3.3）で全サブリクエスト完了後に `Selecting`
へ遷移する。M58-A は単一リクエスト・単一 `partial:false` 応答で即 `Selecting` へ遷移する。

## 4. 入力中の表示・トリガ・確定

### 4.1 蓄積中の Preedit 表示

設定 `batchRomajiPreviewStyle` で切替える（両対応）。

- `kana`（既定）: `RomajiKanaConverter` の出力（内蔵表ではかな。例: `nihongo` → `にほんご`）を
  アンダーライン付き Preedit に表示。漢字変換はしない。読みやすく既存 IME に近い。
- `romaji`: 入力された生ローマ字（半角英字、例 `nihongo`）をそのまま Preedit に
  表示。画面を見ない運用に最適。

いずれのモードでも内部では変換後の読みバッファを保持し、一括変換時の読みとして使う。
**`TextService` は `batchRomajiPreviewStyle` に関わらず常に生ローマ字バッファも保持
する**（`kana` プレビューでも破棄しない）。`batchConversionMode=ai-cleanup` は
プレビュー表示と独立に `raw_romaji`（生ローマ字）を必須とする（§4.2・§6.1）ため、
`kana` プレビュー時に生ローマ字を捨てると AI 整文リクエストを組み立てられなくなる。
`inputStyle` が `custom` と `azik`（表駆動の入力方式。`docs/input-style-spec.md` §5）では、その表の出力を
表示と変換の読みの両方に使い、蓄積中は入力開始時の表を保持する。かな入力（`kanaJis`・`kanaUs`）では一括変換は働かず、
`batchRomajiConversion` が true でも通常の入力にする（同 §6）。長音は内蔵表の仕様どおり `-`（ハイフン）入力で `ー` になる
（例: `ko-` → `こー`）。`ii` / `oo` 等は `いい` / `おお` になり `ー` には正規化
されないため、本書の例も実際の出力に合わせる（`kana` 読みがそのまま `reading` と
して zenz に渡るため、例と実装の不一致は変換品質を損なう）。

### 4.2 一括変換トリガ

**Space（`StartConversion`）をバッファ全体に適用**する。日本語入力中は空白を
打たないため、`docs/legacy-parity-spec.md` §1.4 の既存キーバインドと衝突しない。
`QueryBatchConversion` を送信する際は、`batchRomajiPreviewStyle` の表示設定や
`batchConversionMode` に関わらず、**常に蓄積した全文かなを `reading` に入れる**。
生ローマ字は `reading` に入れず、`raw_romaji` へ別途格納する。`raw_romaji` は
**`mode=ai-cleanup` では必須**、`mode=neural` では任意である（§5・§6.1）。`reading` に
生ローマ字を入れると `neural` 変換および `ai-cleanup`→`neural` fallback が zenz に
アルファベットを渡してしまい、変換が成立しなくなるため。

### 4.3 確定・キャンセル

- Enter（`Commit`）で全文を確定（`EndComposition` + 確定観測。multi-segment は
  `CommitSegmentsObservation`（§6.4）、単一文節は `CommitObservation`）。
- Esc（`Cancel`）は Selecting / BatchConverting からは蓄積状態へ戻し（後者は in-flight を
  `Cancel`）、BatchAccumulating からは破棄。通常入力の Esc は 1 回で取り消す
  （`docs/legacy-parity-spec.md` §1.2）が、一括変換は文節移動中の誤操作で蓄積した読みを
  失わないよう、この 2 段を例外として保つ。
- M58-B では Selecting 中に ←/→ で文節カーソル移動、Space/数字キーで文節候補切替。
- 通常変換の文節の伸縮と部分確定（`docs/segment-editing-spec.md`）は一括変換に掛けない。一括変換の文節は
  §7 の文境界と長さで切ったまとまりであり、伸縮の対象にしない。Selecting 中の Shift+←/→ は ←/→ と同じ
  文節カーソル移動とする。

## 5. 一括変換モード（2 系統）

設定 `batchConversionMode` で選択する。

- `neural`（既定 / M58-A）: 蓄積かなを Zenzai/zenz でかな漢字変換する。誤字補正・
  句読点の自動挿入はしない素直な変換。
- `ai-cleanup`（M58-C）: `aiBackend`（local-zenzai / openai）に全文を渡し、
  誤字補正・句読点挿入・整文まで委譲する。非決定的でレイテンシが大きい。
  `includeContextInAITransform` の文脈付与方針と整合させる。`aiBackend == none`
  のときは `neural` に fallback する。**このモードでは `raw_romaji`（生ローマ字）が
  必須**（§6.1）。誤字補正は打鍵そのものの誤りパターンを参照するため。
  **secure 入力（M46 のプライバシー判定）では本モードを強制無効化**し、全文を外部 AI へ
  送らない（`neural` / かな確定へ fallback）。`ai-cleanup` は全文を外部 AI
  （OpenAI 等）に渡しうるため、secure-app・パスワード欄の入力が漏れないよう M46 の
  セーフ入力契約（`docs/privacy-and-secure-input-spec.md`）に従う。
  Host も、Host が SafeMode（`docs/host-availability-spec.md` §8.5.3。engine の状態で判定する）、
  要求の `secure` が true、Host の privacy 設定が secure（読めない設定ファイルを含む。
  `docs/privacy-and-secure-input-spec.md` §5.1.1）のどれかなら、AI backend を呼ばずに `neural` へ
  落とす。要求の `ai_backend` はこの停止を解かない。このときの候補は学習に使わない
  （`source = privacy-fallback`）。

## 6. IPC プロトコル

新 `MessageType::QueryBatchConversion` を追加する（`ipc/include/azookey/ipc/Messages.h`
・`ipc/include/azookey/ipc/Payloads.h`）。

### 6.1 Request

```jsonc
{
  "reading": "全文かな",        // 必ず蓄積した全文かな（生ローマ字は入れない）
  "raw_romaji": "nihongo...",   // 生ローマ字。mode=ai-cleanup では必須 / neural では任意
  "mode": "neural",             // "neural" | "ai-cleanup"
  "auto_punctuation": false,     // ai-cleanup 時の句読点自動挿入（batchAutoPunctuation を伝搬）
  "ai_allowed": false,           // TIPの安全入力判定。欠落・型不正はfalse
  "external_ai_allowed": false,  // ai_allowedとの積。hostの設定でも再制限
  "ai_backend": "none",         // アプリ別解決後。欠落時はhostのroot設定を継承
  "max_candidates": 5,           // 文節あたり候補数。1 文節の neural 要求では、この後に
                                 // 英単語候補（tag=4、reading=生ローマ字）が加わりうる
  "english_candidates": true,    // 任意。M60 の英単語候補。false は省略
  "secure": false                // 任意。入力欄が secure か。省略時と bool 以外は true。true は省略
  // `ipc::QueryBatchConversionRequest` は "left_context" を持たない。M58-C（AI 整文）で
  // 直近確定文を渡す必要が生じた場合は、payload revision とともに追加する
}
```

フィールド制約:

- `reading` は常に全文かな（必須）。`mode=neural` はこれを変換入力に使う。
- `raw_romaji` は **`mode=ai-cleanup` では必須**（任意ではない）。AI 整文は
  ユーザーが打った生ローマ字の誤字パターン（アルファベットの打ち間違い）を見て補正
  するため、かなの `reading` だけでは元の誤りを復元できず M58-C の補正挙動を満たせない。
  `mode=neural` では `raw_romaji` は任意。
- `auto_punctuation` は `batchAutoPunctuation` 設定をリクエストに**伝搬**する。句読点
  挿入は host 側で行われるため、設定値をペイロードに載せないと host が ON/OFF を
  判別できず、roadmap M58-C の「ON/OFF で句読点挿入が切り替わる」受け入れ条件を
  満たせない。`mode=neural` では無視される。
- `english_candidates` は M60 の英単語候補を要求する任意フィールドで、欠落と bool 以外の値は
  false とする。Host は、`mode=neural` で読みが 1 文節になるときだけ、その文節の候補に
  `raw_romaji` から作った英単語候補を加える。TIP が true にする条件、Host の処理、制約は
  `docs/inline-english-candidate-spec.md` §4.1.1・§6.7 が持つ。
- `secure` は入力欄が secure かを表す任意フィールドで、欠落と bool 以外の値は true（secure）とする。
  TIP は secure でない入力の要求にだけ false を載せる。Host は true の要求に英単語候補を加えず、
  読みを補正せず（`docs/typo-correction-learning-spec.md` §12.12.2）、`mode=ai-cleanup` でも
  AI backend を呼ばない（§5）。
  secure の入力では、TIP は生ローマ字で読みを分割したうえで、送る要求に `raw_romaji` を載せない
  （`mode=ai-cleanup` の必須条件は、secure では AI 整文が無効になるので当たらない。`raw_romaji` の無い
  `ai-cleanup` は Host が backend を `none` にして `neural` へ戻す）。
  経緯と旧 TIP との組み合わせの扱いは `docs/mixed-english-auto-conversion-spec.md` §9.1・§9.4 が持つ。

### 6.2 Response

```jsonc
{
  "segments": [                  // 文節構造（M58-B で複数、M58-A は単一でも可）
    {
      "reading": "にほんご",
      "candidates": [ { "surface": "...", "reading": "...", "score": 0.0 } ]
      // segment 自体の "surface" は持たない。文節の表層形は candidates[0].surface
    }
  ],
  "full_surface": "日本語を入力する", // 全文の最良連結（Preedit 即時表示用）
  "partial": false,              // チャンク逐次変換途中は true
  "canceled": false,              // §6.3.2 の out-of-band Cancel で打ち切られた場合 true
  "error_class": "RateLimit"      // 任意。ai-cleanup 失敗時の分類名
}
```

`error_class` は `ai-cleanup` の失敗を neural fallback 後にも伝える加算的フィールドである。
成功時と `neural` 要求では省略する。§5 の secure・SafeMode で AI 整文を止めた `ai-cleanup` は
`BlockedBySecure` を返し、SafeMode を secure と分ける値は持たない。旧 Host の応答で欠落した場合、TIP は従来の
fallback を維持し、分類別案内は出さない。未知の分類名も同様に扱う。`canceled=true`
では案内を出さない。TIP が表示する文言は分類名から選んだ固定文言だけとし、
プロバイダ応答本文、入力、鍵を含めない。候補の表層形と確定結果は案内の有無で変えない。

既存 `QueryCandidates`（単一読み・単一候補列）と分離する理由: 一括変換は
**複数文節（segments）構造**を返す必要があり、既存 `Candidate`
（`core/include/azookey/core/Candidate.h`、segments フィールド無し）では表現
できない。multi-segment は `docs/tsf-deep-integration-spec.md` で将来課題と
されていた領域であり、本機能で初めて必須化する。

### 6.3 キャンセル・長文・トランスポート契約

本節は M58-B のトランスポート設計を**確定**する。out-of-band Cancel 経路（§6.3.2）と
ストリーミング拡張の採否（§6.3.5）は本書で決定済みであり、実装はこの決定に従う。

#### 6.3.1 in-flight Cancel と状態

進行中の一括変換は既存 `CancelPayload`（`target_request_id`）でキャンセルする。
`BatchConverting`（応答待ち）中に追加打鍵 / Esc があれば in-flight リクエストを
`Cancel` して結果を破棄し、`BatchAccumulating` へ戻す（§3）。

#### 6.3.2 out-of-band Cancel 経路

Cancel専用の制御接続、host共有`RequestScheduler`、チャンク境界での協調キャンセルを組み合わせる。
`NamedPipeServer`は接続ごとに同期ハンドラを実行するため、primary接続が変換中でも
control接続からCancelを処理できる。1リクエスト1応答を維持し、非同期pushは要求しない。

- キャンセルのキーは既存の`(client_id, request_id)`とする。primaryとcontrolは同じ
  TIPインスタンスのUUIDをHandshakeの`client_id`へ設定する。クライアント間のID衝突を
  分離し、追跡用`trace_id`の生成規則をキャンセルの正しさの前提にしない。
- control接続もprimaryと同じtokenでHandshakeを完了してからCancelを送る。
  接続ごとの認証ゲートを迂回しない。
- hostは`TrackCancellation`で登録したtokenを各チャンクの前後で検査する。
  取消時は部分結果を破棄して`canceled:true`の最終応答を1つ返す。
  `RequestCompletionGuard`で成功・取消・例外の終端時に登録を解放する。
- TIPはサブリクエストを逐次送信し、in-flightは最大1件とする。未送信分は取消時に破棄する。
  これにより、長い変換の背後に未読サブリクエストを蓄積させない。Cancelがqueryに先行した
  場合のマーカ保持と上限は`RequestScheduler`の既存契約に従う。
- 1論理バッチのサブリクエストは同一のUUID `trace_id`を共有し、各応答を
  `(trace_id, request_id, type)`で照合する。取消・タイムアウトではprimary接続を閉じ、
  次のHandshakeまでに遅延応答を排除する。
- hostは`HandshakeResponse.capabilities`に`oob_cancel`を広告する。
  これを持たないhostには単一リクエストへ縮退する。フレーム上限を超える場合は
  全文かなへフォールバックし、互換経路への縮退を診断ログに記録する。

#### 6.3.3 論理バッチ集約・タイムアウト・確定可否

- **論理バッチ（複数サブリクエストの集約）**: TIP がフレーム上限超の蓄積を複数の
  `QueryBatchConversion` へ事前分割した場合、それらを **1 つの論理バッチ**として扱う。
  TIP は全サブリクエストの `request_id` 集合と、各サブリクエストの最終応答
  （`partial:false`）受信状況を管理し、**全サブリクエストが最終応答を返してから初めて**
  `BatchConverting` → `Selecting` へ遷移する（最初のチャンクの最終応答で `Selecting`
  に入らない）。`full_surface` / `segments` は送信順どおりに連結する。`CancelPayload`
  は単数（`target_request_id`）のため、キャンセル時は **in-flight な各サブリクエスト
  ID に対して control 接続から `Cancel` を 1 件ずつ送る**（§6.3.2。取りこぼした
  サブリクエストを走らせ続けない）。M58-A（単一リクエスト）は論理バッチがサブ
  リクエスト 1 件の特殊ケース。
- **確定可否**: 論理バッチは全サブリクエストが `partial:false` を返すまで**確定不可**。
  途中の Enter は無視する（部分結果を commit させない。§3）。
- **タイムアウト戦略**: TIP は各 in-flight サブリクエストに受信タイムアウト `T_sub` を
  設ける（`NamedPipeClient::ReceiveWithTimeout` を利用）。`T_sub` 超過は当該サブ
  リクエストの**失敗**とみなす。論理バッチ全体にも上限予算を設けてよい（具体値は
  実装で規定。spec は戦略のみ固定）。
  neuralの`T_sub`は30秒とする。1要求内のモデルチャンクを逐次処理するため、単一の短文
  QueryCandidatesのdeadlineとは分離する。外部AIは`ai-backend-spec.md` §7.1に従う。
- **失敗時方針（部分確定しない）**: いずれかのサブリクエストがタイムアウト / エラーに
  なった論理バッチは**部分確定しない**。TIP は残る in-flight 全サブリクエスト ID へ
  control 接続から `Cancel` を送り、§7 の fallback 連鎖（`ai-cleanup` → `neural` →
  かな確定）で入力を失わずに確定可能にする。
- **stale 応答の drain（必須）**: `ReceiveWithTimeout` はフレーム到着待ちの
  タイムアウト時に応答を消費せず `nullopt` を返す（`ipc/src/NamedPipeTransport.cpp`。
  相の定義は `docs/ipc-persistence-hardening-spec.md` §6.4.8。`T_sub` は同項の
  request deadline として渡し、フレーム転送中に `T_sub` を超えた場合のみ接続を
  切断するため、以下の drain は接続が維持されている場合の規約である）。host 側
  `ClientLoop` はハンドラ完了後に最終 / canceled 応答を **primary 接続に必ず書き込む**ため、タイム
  アウト / キャンセルした各サブリクエストの応答は遅れて primary パイプに到着する。
  したがって TIP は、**fallback / 新しいバッチを同じ primary 接続へ送る前に**、次の
  いずれかで stale 応答を排除しなければならない:
  - **(推奨) `(trace_id, request_id)` 相関**: TIP は全応答を envelope の
    `(trace_id, request_id)`（`ipc/include/azookey/ipc/Messages.h`・
    `docs/observability-spec.md` の横断追跡キー）で照合し、**現在 await 中の
    in-flight サブリクエスト集合に属さない応答は drain して破棄**する（タイムアウト /
    キャンセル済みの遅延応答を含む）。`request_id` 単独はインスタンスごと採番で
    衝突しうるため、グローバル一意な `trace_id` を組で使う（§6.3.2）。これにより
    古い `segments` が新しい入力に誤って結合される事故を防ぐ。
  - **(代替) primary 接続の再接続**: タイムアウト / キャンセル後に primary
    `NamedPipeClient` を `Disconnect` → 再 `Connect`（+ 再 Handshake）して未読の stale
    応答を捨てる。
  どちらの場合も、`(trace_id, request_id)` での応答相関は論理バッチの正しさの前提と
  する（送信順だけに依存して応答を結合しない）。

#### 6.3.4 フレーム上限と分割（シリアライズ後バイト基準）

- 1 リクエストは `ipc/include/azookey/ipc/Limits.h` の `kMaxJsonInputBytes` /
  `kMaxFrameSize`（ともに 1 MB）以内に収める必要がある。IPC フレーミング/パーサが
  この上限を超えるフレームを `inference-host` 到達前に拒否するため、フレーム上限を
  超えうる蓄積バッファは **TIP 側で文境界により複数リクエストへ事前分割**してから
  送る（M58-B）。host 側分割は到達済みリクエストにしか効かず、フレーム上限超は救済
  できない。
- **分割判定はシリアライズ後のフレームバイト数で行う**: IPC 上限は**エンコード後の
  フレーム**に適用される。`QueryBatchConversion` は `reading` に加え（`ai-cleanup` では）
  `raw_romaji` を必須で重複保持し、JSON/エンベロープのオーバーヘッドも乗るため、
  元のかなバッファ長が 1 MB 未満でもシリアライズ後に上限超となりうる。TIP は
  **エンコード後のリクエスト/エンベロープサイズ（重複フィールド込み）**を測って分割
  境界を決める（元バッファの文字数ではなく）。特に `ai-cleanup` は `reading` +
  `raw_romaji` で実効ペイロードがほぼ倍になる点に注意する。
- これとは別に、フレーム上限内のリクエストでも zenz のコンテキスト長に収めるため、
  `inference-host` 側でさらに文境界でチャンク分割して逐次変換する（§7）。

#### 6.3.5 トランスポート契約とストリーミング拡張の採否（決定）

- **トランスポート契約と `partial` の扱い**: 現行の Named Pipe は **1 リクエストにつき
  1 Envelope 応答**の request/response 契約である（`ipc/include/azookey/ipc/NamedPipeTransport.h`
  のハンドラ戻り値・`ipc/src/NamedPipeTransport.cpp` の `ClientLoop` は単一応答のみ書き出す）。
  したがって**正しさの担保には streaming を前提にしない**: 各 `QueryBatchConversion`
  （およびサブリクエスト）は host 側で内部チャンク分割・変換・連結を済ませ、
  **`partial:false` の最終応答を 1 つだけ返す**。長文の進捗フィードバックは、TIP 側
  論理バッチで**サブリクエストが 1 つ完了するたびに Preedit を更新**することで得る
  （サブリクエストはフレーム上限超のときのみ複数になる）。
- **ストリーミング拡張の採否（決定）**: M58-B の既定（正しさ）経路では request 内の
  `partial:true` ストリーミング（同一 `request_id` への複数応答）を**採用しない**。
  採用には案 (b) と同じ multi-response トランスポート改造（`NamedPipeTransport` の
  多重応答対応）が必要であり、§6.3.2 で温存した 1 リクエスト 1 応答契約を崩すため、
  **M58-B 必須スコープから除外**し、将来マイルストーンの任意拡張に回す。これにより
  M58-B が必須とするトランスポート変更は「control 接続 + 共有キャンセルレジストリ +
  協調キャンセル」（§6.3.2）に限定され、multi-response 改造を要しない。`partial:true`
  中間応答は送られず、`Response.partial` フィールド自体は将来拡張のために予約する
  （既定では常に `false`）。`partial:true` を扱う §3 遷移表の行は、この任意拡張を
  採用したときにのみ有効になる。

### 6.4 multi-segment commit observation（M58-B / M59 / M60 共有）

文節列を **1 メッセージで原子的に確定・学習**するため、新
`MessageType::CommitSegmentsObservation` を追加する（`ipc/include/azookey/ipc/Messages.h`・
`Payloads.h`）。M58-B（一括変換の文節列確定）・M59（句読点込み文の確定、自動句読点除外。
`docs/dynamic-punctuation-spec.md` §5.3）・M60（英単語確定 `reading=生ローマ字`。
`docs/inline-english-candidate-spec.md` §6.4）が共有する正典 payload。

#### 6.4.1 Payload

型の正典は `ipc/include/azookey/ipc/Payloads.h` の `ObservedSegment` と
`CommitSegmentsObservationRequest`。応答は単発確定と同じ `CommitObservationResponse`（`ok`）を使う。
本 spec が定めるフィールドの意味は次のとおり。

- `ObservedSegment.reading`: 文節読み。`is_auto_punctuation=true` の文節は空。
- `ObservedSegment.chosen`: 確定候補（`surface` はテキストに含む。`tag` / `source` 付き）。
- `ObservedSegment.shown`: その文節で提示した候補（任意・学習文脈）。
- `ObservedSegment.is_auto_punctuation`: true の文節はテキストには含むが Observe しない（M59）。
- `segments`: 送信順 = テキスト連結順。
- `left_context`: 文全体の直前確定文脈（文頭のみ）。
- `observation_id`: 再送時も同じ ID。空は旧版互換。
- `secure` / `learning_allowed` / `app`: 単発 `CommitObservation` と同じプライバシー判定と
  アプリ別記録に使う。`secure` / `learning_allowed` が欠落した payload は学習を拒否する側に倒す。

```jsonc
{
  "segments": [
    { "reading": "きょうは",       "chosen": { "surface": "今日は",   "reading": "きょうは",       "score": 0.95, "source": "model", "tag": 0 }, "shown": [], "is_auto_punctuation": false },
    { "reading": "いいてんきです", "chosen": { "surface": "いい天気です","reading": "いいてんきです","score": 0.90, "source": "model", "tag": 0 }, "shown": [], "is_auto_punctuation": false },
    { "reading": "",               "chosen": { "surface": "。",        "reading": "",               "score": 0.0,  "source": "punct", "tag": 0 }, "shown": [], "is_auto_punctuation": true }
  ],
  "left_context": "",
  "timestamp_ms": 0,
  "observation_id": "",
  "secure": false,
  "learning_allowed": true
}
```

#### 6.4.2 host セマンティクス

既存 `InferenceEngine::CommitObservation`（`store_->Observe` +
`active_converter_->Commit`）を文節列へ一般化する:

```text
ctx = request.left_context
for seg in request.segments:                       # 送信順
    if !seg.is_auto_punctuation:
        store_->Observe(seg.reading, seg.chosen.surface, alpha, ts)
        active_converter_->Commit(Candidate{seg.chosen.surface, seg.reading, ...}, ctx)
    ctx += seg.chosen.surface                       # 句読点含め文脈を伸ばす
return { ok: true }
```

- `is_auto_punctuation` セグメントは Observe / Commit しないが、`ctx` には連結する
  （後続文節の文脈に句読点を反映）。
- **原子性**: 1 メッセージで全文節を確定し、N 回の単発 `CommitObservation` 往復を置換。
- hostはpayload全体を検証後、`observation_id`単位で重複を抑止する。
  後続文節へ渡す文脈は末尾128文字を保持する。送信payloadがフレーム上限に
  収まらない場合は学習通知を省略し、確定テキストを優先する。
- `left_context` は文頭の 1 つだけ送り、host が文節ごとに伸ばす（TIP は文節別 context を
  組まなくてよい）。

#### 6.4.3 後方互換・capability ネゴシエーション

- 単一文節確定（通常確定 / M58-A 単一）は既存 `CommitObservation`（単発）を継続使用。
  本 payload は廃止・置換しない。
- 旧 host は新 `MessageType` を解せない。**TIP は host が `CommitSegmentsObservation` を
  解せると確認できたときだけ送る**。確認は Handshake で行う。`HandshakeRequest.capabilities`
  は TIP→host の広告であり、host→TIP の広告は **`HandshakeResponse.capabilities`** が担う
  （型の正典は `ipc/include/azookey/ipc/Payloads.h` の `HandshakeResponse`）。

  このフィールドは複数の host 拡張機能を広告する共通枠であり、M58-B では少なくとも
  **`"commit_segments"`**（本節）と **`"oob_cancel"`**（§6.3.2 の out-of-band Cancel
  対応）を載せうる。TIP は各 capability 文字列の有無で当該拡張への依存可否を個別に
  判定する。

  - host は対応時に `capabilities` へ **`"commit_segments"`** を載せて応答する。
  - TIP は `HandshakeResponse.capabilities` に `"commit_segments"` が**含まれるときだけ**
    `CommitSegmentsObservation` を送る。
  - Build/Parse は既存流儀（`BuildHandshakeResponse` で `o.emplace("capabilities", array)`、
    `ParseHandshakeResponse` で配列が無ければ**空**）。**後方互換**: 旧 host は本フィールドを
    返さない → TIP からは空 capabilities = 未対応とみなす。
- **未対応 host では TIP がフォールバック**して、`!is_auto_punctuation` の各文節を既存
  `CommitObservation` で順次送る（自動句読点は学習に送らない、という不変条件は同じ）。

#### 6.4.4 M58-B 統合点

- M58-B の Selecting 確定（Enter）で、各 segment の**選択候補**を `ObservedSegment.chosen`
  に、残りを `shown` に詰めて送る（§6.2 の `segments[].candidates` から選ぶ）。
- §6.2 応答の `full_surface` は `ObservedSegment.chosen.surface` の連結と一致する
  （不一致はバグ）。これにより §3 遷移表「Selecting →（Enter）→ Idle: EndComposition +
  CommitObservation（全文確定）」は本 payload を使う（下記注記）。

#### 6.4.5 M59 / M60 統合点

- **M59**: 句読点込み文の確定で、`!auto_punctuation` 文節を `chosen` に、自動句読点を
  `is_auto_punctuation=true`（`reading=""`、`chosen.surface="、"`/`"。"`）として送る。
  host は前者のみ学習、後者は `ctx` 連結のみ。`docs/dynamic-punctuation-spec.md` §5.3 /
  §7.4 の「文節ごと複数回 CommitObservation」を本 payload に統合する。
- **M60**: 英単語確定が文の一部（multi-segment）の場合、その `ObservedSegment.reading=
  生ローマ字`、`chosen.tag=English`。単発確定なら既存 `CommitObservation`
  （`reading=生ローマ字`）を使う。

#### 6.4.6 テスト（`ipc/tests/payloads_test.cpp`）

- `CommitSegmentsObservationRequest` の round-trip（`segments[]` の `reading` /
  `chosen`(tag 含む) / `shown[]` / `is_auto_punctuation` / `left_context` / `timestamp_ms`）。
- `is_auto_punctuation=true` 要素が学習対象外であることを host テスト（`inference-host/tests`）で
  検証（Observe 呼び出し回数 = `!is_auto_punctuation` 文節数）。
- `HandshakeResponse.capabilities` の round-trip（`"commit_segments"` を含む応答・欠落応答の
  build/parse）。欠落時に空 capabilities へパースされ、TIP が単発 `CommitObservation`
  フォールバックを選ぶこと（§6.4.3）。

## 7. 長文・性能・失敗時（主に M58-B）

AI整文は生ローマ字と読みを共有バックエンドへ送り、成功時だけ`source=llm`の
結果を採用する。未設定、HTTP失敗、不正応答は通常変換へ戻す。安全入力の判定が
不明または禁止ならAI処理を行わず、通常のかな漢字変換へ戻す。句読点OFFでは入力にない
句読点の追加を結果側でも抑える。生成文と読みの細かな対応を持たないため、
AI整文結果の学習通知は省略する。private/secureのAI経路でも学習通知を省略する。
TIPはAI期限に5秒の余裕を足して待機する。ローカル一括整文の期限は外部API設定と
独立した30秒とする。実モデルで1変換のハード予算の上限（800 ms、`host-availability-spec.md` §8.5.2）を超えるため、M47の短いローカル処理とは区別する。
AI通信失敗時は同じ論理バッチをneuralで再試行し、neuralも失敗した場合だけ全文かなへ戻す。
追加入力・Escではキャンセルする。

M58-Bの実装では、TIPは生ローマ字を512バイト程度（未確定子音は最大4バイトの
余裕を持たせる）で分割し、一つのローマ字変換器を通して読みの欠落を防ぐ。
UTF-8の文字境界を保ち、送信直前にもシリアライズ後サイズを確認する。
hostの再選択単位は句点・改行を優先し、最大96バイト程度で区切る。
形態素解析に基づく文節境界の推定はこの実装には含まれない。

- **TIP 側事前分割（フレーム上限対策）**: シリアライズ後のフレームサイズが IPC フレーム
  上限（`kMaxFrameSize` = 1 MB）を超えうる場合、TIP は送信前に文境界で複数の
  `QueryBatchConversion` リクエスト（各々上限未満）へ分割して送る。**分割判定は
  エンコード後のフレーム/エンベロープバイト数**（`reading` +（ai-cleanup の）`raw_romaji`
  + オーバーヘッド込み）で行い、元バッファ長では判定しない（§6.3）。フレーム上限を
  超える単一リクエストは IPC 層で拒否されるため、host 側分割では救済できない。
  **文境界が無い場合のフォールバック分割**: 文境界（句点・改行・推定文節境界）で
  各サブリクエストを `kMaxFrameSize` 未満に収められない場合（例: 長い無区切りの
  ローマ字 / ASCII 連続列）、TIP は**バイト安全なハード分割**（UTF-8 境界を壊さない
  位置で、シリアライズ後サイズが上限の安全マージン以内になるオフセットで強制分割）に
  切り替える。これにより、上限超フレームの送信や変換不能を回避する。蓄積バッファ
  自体にも早期ハードキャップ（後述「蓄積長上限」）を設ける。
  分割した複数リクエストは 1 つの論理バッチとして集約し、全サブリクエストの最終応答
  受信で `Selecting` へ、Esc / 追加打鍵では全 in-flight サブリクエストへ `Cancel` を
  送る（§6.3）。
- **host 側チャンク分割（モデルコンテキスト対策）**: フレーム上限内の 1 リクエストでも、
  `inference-host` 側で文境界（句点・改行・推定文節境界）により分割し、zenz の
  コンテキスト長制限内で逐次変換 → 結合する。**分割・連結は host 内部で完結し、
  当該リクエストには `partial:false` の最終応答を 1 つだけ返す**（現行トランスポートの
  1 リクエスト 1 応答契約に従う。§6.3）。request 内の `partial:true` 逐次表示は
  multi-response トランスポート拡張を要するため **M58-B では非採用**（§6.3.5。将来の
  任意拡張）。
- **host 側のコンテキスト超フォールバック分割**: TIP のフレーム上限分割とは別問題として、
  フレーム上限内（< 1 MB）でも zenz のコンテキスト長を超え、かつ文境界（句点・改行・
  推定文節境界）が無いリクエスト（長い無区切り入力）があり得る。この場合 host チャンカは
  文境界が無くても**バイト/トークン安全なハード分割**（UTF-8 / トークン境界を壊さず、
  各チャンクが zenz コンテキスト長内に収まる位置で強制分割）に切り替える。これにより
  モデルコンテキスト溢れや変換不能を回避する。
- **蓄積長上限**: バッファ長の上限と超過時の挙動を実装で規定する。文境界が無い
  無区切り入力でも各サブリクエストが `kMaxFrameSize` 未満になるよう、バイト安全な
  ハード分割（上記）または早期ハードキャップ（警告ビープ + 以降の打鍵抑制 / 強制
  変換）で必ず救済し、上限超フレームを送らないことを保証する。
- **非同期・キャンセル可能**: 一括変換は UI スレッドをブロックしない。
- **fallback 連鎖**: `ai-cleanup` 失敗時は `neural` へ、`neural` 失敗時はかなのまま
  確定可能にする（入力を失わない）。

## 8. 設定スキーマ

`settings/mvp-settings.schema.json` に以下を追加する（`additionalProperties:false`
を維持。`description` に対応 M を記載する既存流儀に合わせる）。

| キー | 型 | 既定 | 説明 |
|---|---|---|---|
| `batchRomajiConversion` | boolean | `false` | M58-A: ローマ字を蓄積し最後に一括変換するモードを有効化 |
| `batchRomajiPreviewStyle` | enum `kana`/`romaji` | `kana` | M58-A: 蓄積中 Preedit の表示（かなプレビュー / 生ローマ字） |
| `batchConversionMode` | enum `neural`/`ai-cleanup` | `neural` | M58-A/M58-C: 一括変換の処理系（zenz かな漢字変換 / AI 整文） |
| `batchAutoPunctuation` | boolean | `false` | M58-C: `ai-cleanup` 時に句読点を自動挿入 |

## 9. テスト計画

- **状態機械** (`core/tests/input_state_test.cpp`): `batchRomajiConversion` ON で
  Idle→BatchAccumulating→（Space）→BatchConverting→（`partial:false`）→Selecting→
  （Enter）→Idle、`partial:true` 中間応答では BatchConverting に留まり Enter が
  確定しないこと、BatchConverting 中の追加打鍵 / Esc で in-flight Cancel →
  BatchAccumulating 復帰、Esc の戻り、OFF で従来遷移が不変であることを網羅。
- **IPC** (`ipc/tests/payloads_test.cpp`): `QueryBatchConversion` の build/parse、
  segments 構造の往復、`partial` フラグ、Cancel の ID 整合。`HandshakeResponse.
  capabilities` の round-trip（`"oob_cancel"` を含む応答 / 欠落応答）と、欠落時に TIP が
  out-of-band Cancel に依存せず best-effort fallback を選ぶこと（§6.3.2）。
  `english_candidates` の往復と、Host・TIP の英単語候補のテストは
  `docs/inline-english-candidate-spec.md` §8 が持つ。
- **out-of-band Cancel** (`inference-host/tests` + `ipc/tests`): 共有
  `CancellationRegistry` 経由で、別接続（control 接続相当）からの `Cancel` が in-flight な
  長い `QueryBatchConversion` をチャンク境界で中止させ、canceled 応答（部分結果なし・
  確定不可）を 1 つ返すこと。パイプにバッファされ未読のサブリクエストが冒頭の
  `IsCanceled` チェックで変換せず短絡すること（§6.3.2）。token 保護構成
  （`handshake_token` 設定）では、Handshake 前の control 接続からの `Cancel` が
  `HandleUnauthenticated` で捨てられ in-flight を止めないこと、Handshake 済み control
  接続からの `Cancel` が共有 registry/scheduler 経由で停止させることの双方を検証（§6.3.2）。
  **クロスクライアント分離**: 異なる`client_id`のクライアントが同じ`request_id`を持っても、
  一方へのCancelが他方のバッチを止めないことを検証する。`trace_id`が同じ場合にも
  この分離を保つ。終端時の`CompleteRequest(client_id, request_id)`による登録解放と、
  queryが来ないCancelマーカの上限制御も検証する。
- **論理バッチ集約・タイムアウト** (`core/tests` + `inference-host/tests`): 複数サブ
  リクエストの全 `partial:false` 受信まで `Selecting` へ遷移しないこと、いずれかの
  サブリクエストが `T_sub` タイムアウト / エラーのとき部分確定せず全 in-flight を
  Cancel して fallback 連鎖（`ai-cleanup`→`neural`→かな確定）へ進むこと（§6.3.3）。
  タイムアウト後に遅れて届く stale 応答が `(trace_id, request_id)` 相関で drain・破棄され、
  fallback / 新バッチの応答に古い `segments` が結合されないこと（§6.3.3 stale 応答の drain）。
- **変換** (`inference-host/tests`): 固定かな全文 → 妥当な segments / full_surface。
  チャンク分割（句点を含む長文）・キャンセルの動作。
- **手動 / 実機（Win11、`gate:human-required`）**: `kyouhaiitenkidesu`（→ きょうは
  いいてんきです → 今日はいい天気です）等を蓄積 → Space で一括変換 → Enter 確定で
  妥当な日本語が入る。設定 OFF で従来逐次動作が不変。`batchRomajiPreviewStyle`
  切替が反映される。

## 10. 受け入れ条件（M58 全体）

M58-A / M58-B / M58-C ごとの受け入れ条件は `plans/windows-port-roadmap.md` の
各マイルストーンに定義する（本書は仕様、roadmap は受け入れ条件の「定義」、
達成状態は Linear）。
