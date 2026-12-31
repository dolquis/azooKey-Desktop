---
kind: spec
milestones: [M13, M14, M15, M16, M17, M18, M19, M64, M66, M68, M69, M70]
canonical_for: ["Phase 5（M13〜M19）のレガシー parity", "字種指定確定（F6〜F10）"]
---

# Legacy Parity 仕様（Phase 5）

本書は macOS 版 (`legacy/azooKeyMac/`) が持つ機能を Windows 版へ
復元する際の **正典仕様** である。`plans/windows-port-roadmap.md` の Phase 5
（M13〜M19）が本書を参照する。

Windows 版としての仕様判断は本書が正典であり、`legacy/` は参照資産である
（`AGENTS.md`「対象と正典」）。legacy との差異が生じた場合は、legacy に合わせるのでは
なく本書へ Windows 版の結論を書いて確定する。実装で挙動が変わる場合も本書を先に更新する。

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1 | M13。§1.2・§1.4 の字種指定確定（F6〜F10）は M64、§1.2・§1.4 の文節の伸縮（Shift+← / Shift+→）は M66、§1.2・§1.4 の候補のページ（PageUp / PageDown とページ内の数字）は M68、§1.1・§1.2・§1.4 の確定の取り消し（Ctrl+Backspace）は M69 |
| §2 | M14 |
| §3 | M15 |
| §4 | M16 |
| §5 | M17。§5.1・§5.4 の英字の大文字と小文字の区別は M70 |
| §6 | M18-1 |
| §7 | M18-2 |
| §8 | M18-3 |
| §9 | M19 |
| §10〜§11 | M13〜M19 共通 |
| §12 | M5 |

## 1. 入力パイプライン (M13)

### 1.1 UserAction

レガシー `legacy/Core/Sources/Core/InputUtils/Actions/UserAction.swift` の
列挙を C++ `enum class` で再現する。

新規ヘッダ: `core/include/azookey/core/UserAction.h`

```cpp
enum class UserAction : uint16_t {
    // 文字入力
    Input,              // 通常の文字入力（VK_A 等）
    InputAlnum,         // 英数モード時の文字入力

    // 編集操作
    Backspace,
    Delete,
    Forward,            // Ctrl+F / Right
    Backward,           // Ctrl+B / Left
    Up,                 // Ctrl+P / Up
    Down,               // Ctrl+N / Down
    LineHead,           // Ctrl+A / Home
    LineEnd,            // Ctrl+E / End

    // 変換制御
    StartConversion,    // Space
    NextCandidate,      // Space (2回目以降)
    PrevCandidate,      // Shift+Space
    SelectByDigit,      // 1〜9
    Commit,             // Enter
    Cancel,             // Esc

    // モード切替
    ToggleHankaku,      // 半角/全角キー
    ToggleHiraKata,     // 無変換 (Hira ⇄ Kata)
    StartUnicodeInput,  // Ctrl+Shift+U
    StartAlnumDouble,   // 英数キーダブルタップ → 選択テキストの英訳（§4.1）
    StartKanaDouble,    // かなキーダブルタップ → 選択テキストの和訳（§4.1）

    // 学習
    Forget,             // Ctrl+Shift+Backspace で直近確定を忘却

    // デバッグ
    ToggleDebugWindow,  // F10（読みが無いとき）
    ToggleAlnum,        // 英数キー

    // 字種指定確定（docs/tsf-deep-integration-spec.md §3.6、DEV-1812）
    CommitHiragana,           // F6
    CommitKatakana,           // F7
    CommitHalfwidthKatakana,  // F8
    CommitFullwidthRoman,     // F9
    CommitHalfwidthRoman,     // F10（読みがあるとき）

    // 確定の取り消し（docs/commit-undo-spec.md、DEV-2032）
    UndoCommit,               // Ctrl+Backspace（Idle、確定の直後）

    // 文節の伸縮（docs/segment-editing-spec.md §4、DEV-2036）
    ShrinkSegment,            // Shift+←（Selecting）
    ExtendSegment,            // Shift+→（Selecting）
};

struct UserActionEvent {
    UserAction action;
    char32_t   codepoint = 0;     // Input/InputAlnum 時のみ
    uint32_t   modifiers = 0;     // bit0=Shift bit1=Ctrl bit2=Alt bit3=Win
    int        digit     = 0;     // SelectByDigit 時の 1〜9（いまのページの n 件目。§1.4）
    bool       by_page   = false; // PageUp / PageDown の Up / Down（ページ単位。§1.4）
    std::vector<uint32_t> page_starts;  // アプリの区切り（数字と PageUp / PageDown に TIP が添える。空なら 9 件ずつ）
    std::string reading;      // UndoCommit が戻す読み（かな。TIP が edit session の後に添える。`docs/commit-undo-spec.md` §5）
};
```

VK → UserAction マッピングは `core/src/UserActionMap.cpp` のテーブル（`MapUserAction`）で
実装し、TIP（`tsf-tip/src/TextService.cpp` の `OnTestKeyDown` / `OnKeyDown`）と将来の
Linux ポート両方で再利用できる形にする。層の分界は §1.5.3 に従う。

> **参考（fkunn1326/azooKey-Windows, MIT）**: 先行 Windows 実装も独立に
> **UserAction（物理キー→意味）→ process_key（状態機械で ClientAction 列を生成）→
> handle_action（副作用実行）** の三段分離を採っており、本節の UserAction →（§1.2 InputState
> 状態機械）→ ClientAction 設計の妥当性を裏付ける。状態遷移を宣言的な表へ集約する思想は
> 参照価値が高い（ただし参考実装は `Selecting` 状態が未配線等の未完成があり、鵜呑みにしない）。

### 1.2 InputState

レガシー `legacy/Core/Sources/Core/InputUtils/InputState.swift` の状態機械を
C++ で再現する。

新規ヘッダ: `core/include/azookey/core/InputState.h`

```cpp
enum class InputStateKind {
    Idle,                // 入力中でない（composition 無し）
    Composing,           // ローマ字入力中 (preedit のみ)
    Previewing,          // ライブ変換中（preedit に最良候補が表示中）
    Selecting,           // 候補ウィンドウ表示中
    ReplaceSuggestion,   // legacy の Ctrl+S（AI の提案）用の予約。遷移で入らない
    UnicodeInput,        // U+XXXX 入力モード
};
```

遷移表（主要遷移のみ）：

<!-- lint:allow status -->
| 現状 | 入力 | 次状態 | 副作用 |
|---|---|---|---|
| Idle | Input | Composing（liveConv ON なら Previewing） | StartComposition、liveConv ON では QueryLiveConversion |
| Idle | Space / Shift+Space（ひらがなモード） | Idle | `fullWidthSpace = true` なら Space、false なら Shift+Space で全角空白を composition を作らずに挿入する。もう一方は半角空白としてアプリへ渡す（core を通さず TIP が判定する。`docs/tsf-deep-integration-spec.md` §3.7） |
| Composing (liveConv OFF) | Input（文字・数字・記号。§1.5.3） | Composing | 読みに足して Preedit 更新、打鍵ごとの `QueryCandidates` |
| Composing | StartConversion | Composing | 候補窓用の `QueryCandidates`（`live = false`）送信のみ。打鍵中の候補キャッシュは使わない。**`Selecting` へ遷移せず**応答到着で `Selecting`（§1.5.4。応答を待つ間のキーは TIP が保留し、窓が開いた後に再生する） |
| Composing / Previewing / Selecting | 字種指定確定（F6〜F10） | Idle | 読み全体を指定の字種に変えて確定する（`docs/tsf-deep-integration-spec.md` §3.6。文節の伸縮中は下の文節の伸縮の行）。F7・F8 だけ ObserveCommit を送る。確定は TIP が行い、`InputState` は Idle に戻される |
| Composing (liveConv ON) | Input | Previewing | QueryLiveConversion + Preedit 更新（`punctuationConversion = commit` の `、` `。` `？` `！` は下の句読点の行が優先） |
| Previewing | Input | Previewing | QueryLiveConversion + Preedit 更新（`punctuationConversion = commit` の `、` `。` `？` `！` は下の句読点の行が優先） |
| Previewing | StartConversion | Previewing | Composing と同じく候補窓用の `QueryCandidates` を送り、応答到着で `Selecting`（最良候補にハイライト） |
| Selecting | NextCandidate | Selecting | 選択 index +1 |
| Selecting | Up / Down（ページ単位。PageUp / PageDown） | Selecting | 選択を前 / 次のページの同じ位置へ移す（§1.4「候補のページ」） |
| Selecting | SelectByDigit | Idle（n 件目が無ければ Selecting のまま） | いまのページの n 件目を Commit と同じく確定する（§1.4「候補のページ」。一括変換の複数文節では選択だけを移し、文節の伸縮中は下の文節の伸縮の行） |
| Selecting | Commit | Idle | EndComposition + CommitObservation（文節の伸縮中は下の文節の伸縮の行） |
| Selecting | Input（英字・記号・長音 `-`・句読点） | Composing（liveConv ON なら Previewing） | 選択中の候補を Commit と同じく確定して CommitObservation を送り、そのキーを Idle からの入力として新しい composition を始める。一括変換の複数文節は表示中の全文節を確定する。文節の伸縮中は表示中の文字列を確定する（`docs/segment-editing-spec.md` §4）。例外は `punctuationConversion = commit` の `、` `。` `？` `！`（下の句読点の行） |
| Selecting | Backspace | Composing（liveConv ON なら Previewing） | 候補窓を閉じ、reading の末尾 1 単位を消して再問い合わせ（選択中の候補は確定しない） |
| Selecting | 文節の伸縮（`ShrinkSegment` / `ExtendSegment`） | Selecting | 先頭文節の長さを変え、先頭文節の読みで候補窓用の `QueryCandidates` を送る。伸縮中の Enter・→・Ctrl+F・数字・F6〜F10 は先頭文節だけを確定して残りの読みを続け、文字入力などは表示中の文字列を確定する（`docs/segment-editing-spec.md` §4・§6） |
| Composing / Previewing / Selecting | Input（`、` `。` `？` `！`、`punctuationConversion = commit`） | Idle | 第 1 候補（Selecting は選択中の候補）に句読点を続けて確定し、句読点を除いた読みと候補を観測する。条件と待ち方は `docs/tsf-deep-integration-spec.md` §3.5.1 |
| Composing / Previewing / Selecting / UnicodeInput | Cancel | Idle | 候補窓を閉じ（Selecting のとき）、CancelComposition。候補キャッシュは破棄し、保留中と送信済みの候補・予測の要求も取り消し、学習観測は送らない。確定済みテキストには触れない |
| Idle | StartAlnumDouble / StartKanaDouble | Idle | `ShowReplaceSuggestionPrompt`（英数は初期プロンプト英訳、かなは和訳。§4.1）。プロンプト窓は自分の欄とキーを持つ別の窓なので、この文書の状態は Idle のまま変えない |
| Idle | StartUnicodeInput | UnicodeInput | StartComposition + hex buffer |
| Idle | UndoCommit（確定の直後の Ctrl+Backspace） | Composing（liveConv ON なら Previewing） | 直前の確定を、確定する前の読みの composition へ戻す。戻す読みは `UserActionEvent.reading` で受け、読みが空なら何もしない。composition の文字列は TIP が書くので `ReplaceMarkedText` は出さず、`QueryCandidates` だけを出す。取り消せる確定、条件、edit session は `docs/commit-undo-spec.md` |
| UnicodeInput | Commit | Idle | hex → UTF-32 → UTF-16 surrogate, EndComposition |

> **候補窓の取得**: `StartConversion` は打鍵中の候補キャッシュの有無によらず、候補窓用の
> `QueryCandidates`（`live = false`）を送って **`Composing` / `Previewing` を維持**し、応答到着時に
> `Selecting` へ遷移する。打鍵ごとの `live = true` の応答はモデル候補 1 件で、typo 補正の提案
> （M35 suggest）、英単語候補（M60）、記号・絵文字の rewriter を含まないため、候補窓には使わない。
> 応答が届く前に届いた別の候補通知（予測、ライブ変換、Host 状態の更新など）は待ちを終わらせない。
> Space の処理中に届いた打鍵中の応答でも窓を開かない（下の deadline 切れの並びには使う）。
> これは TIP の前処理を通る Space の経路（英単語候補、記号・絵文字の rewriter）でも同じである。
> 例外は、前処理を通る理由が数字リライターだけのときである。TIP が Space の処理の中で候補列を見る時点までに
> 打鍵中の応答の候補列が届いていれば、それで窓を開く（`docs/candidate-rewriter-spec.md` §20.2）。
> ただし、候補列が無いとき、Space が残りのローマ字をかなにしたとき（表示中の読みが変わらない場合を含む）、
> 読みに曖昧な位置があるとき（§5.4）は、この例外に当たらず、候補窓用の要求を送って待つ。
> 応答が TIP の deadline（`host-availability-spec.md` §8.5.2 の候補窓用 750ms）に間に合わなかったときは、
> 打鍵中の応答を先頭に、TIP ローカル候補をその後ろに並べて窓を開く。打鍵中の応答は、ライブ変換 OFF
> なら `live = true` の `QueryCandidates` の候補、ON なら `QueryLiveConversion` の表層（句読点を
> 挿入していないもの）である。読み・左文脈・学習許可が Space の要求と一致し、secure でない context の、
> staleness 判定を通った応答だけを使う。auto_replace で読みを補正した応答は使わず、Host との接続を
> やり直すと捨てる。
> 候補スナップショット未確定のまま Enter / 数字 / 矢印が Selecting 挙動になる回帰を防ぐためで、
> 詳細は §1.5.4。

> **応答を待つ間のキーは保留して再生する（DEV-1813）**: `StartConversion` の応答を待つ間に来たキーのうち、
> `MapUserAction(VK, modifiers, Selecting)`（§1.5.3）が `nullopt` でないキー（Enter、Space、Shift+Space、↑↓、
> PageUp / PageDown、変換、数字、Backspace、Ctrl+P/N/H、Ctrl+Shift+U など）、F6〜F10、`docs/tsf-deep-integration-spec.md` §3.5 で
> 取り込む文字・記号・数字は、TIP が消費して保留し、窓が開いた時点（応答の到着、上記の 750ms の deadline、
> Host 不通のローカル候補）で打った順に `Selecting` へ再生する。それ以外のキー（`Selecting` で割り当ての
> 無い ←→、Home など）は保留せず、その場でアプリへ渡す（保留中のキーはそのまま残す）。
> Tab・Shift+Tab は保留せず、消費して何もしない（§3.4）。
> 記号キーと Shift 付きの数字キーは `Selecting` でも `Input` だが、生んだ文字が
> `docs/tsf-deep-integration-spec.md` §3.5 の全角化の表に無いキーは
> 保留せずアプリへ渡す（DEV-1811）。`0` とテンキーの数字は保留し、`0` は再生した時点で選択中の候補を確定して
> 次の読みを始め、テンキーの `1`〜`9` は候補番号になる（§1.4）。
> Esc と、IME を Off にするキー（`VK_IME_OFF`、半角/全角、`imeOnOff` の無変換）と英数モードへの切替（英数キー、
> 入力インジケーター）は保留せず、その場で処理して保留中のキーを捨てる。IME を On にするキー（`VK_IME_ON`、
> `imeOnOff` の変換）は保留せず、保留中のキーも捨てない（←→ などと同じくその場で処理する）。応答を待つ間に
> Host を失ったときは、Esc とオフのキーと Tab・Shift+Tab 以外の次のキーが来た時点でローカル候補の窓を開き、保留中のキーを
> 再生してからそのキーを処理する。結果は legacy の同期処理と同じになる。Space→Enter は第 1 候補、
> Space→Space→Enter は第 2 候補を確定し、Space→`2` は 2 番目の候補を確定し、Space→文字は選択中の
> 候補を確定して次の入力を始める。待つ間の 2 回目以降の Space で候補窓用の要求を出し直さない（候補が 0 件で
> 窓が開かずに待ちが終わった後に再生した Space は、`Composing` の Space として要求を出し直す）。
> 保留は `docs/tsf-deep-integration-spec.md` §2.4.1 の確定の再試行を待つキーと同じキューを共有し、
> 打鍵時の Shift 状態を保って、両方の待ちを合わせて最大 16 個とする（17 個目以降は捨てる）。保留の上限は
> 750ms の deadline で、新しいタイマーは作らない。候補が 0 件で窓が開かずに待ちが終わったときは、
> `Composing`（`Previewing`）のまま再生する（Enter は読みの確定になる）。Esc はその場で入力を取り消し、
> IME を Off にするキーと英数モードへの切替はその場で表示中の文字列を確定する（`docs/tsf-deep-integration-spec.md`
> §4.2・§4.3）。フォーカス喪失、composition の終了、Deactivate も保留中のキーを捨てる。ただし、表示前の入力を次の
> document へ持ち越す切替では、保留中のキーも移して再生する（同 §4.3）。TIP の前処理を通る Space の経路
> （英単語候補、記号・絵文字の rewriter）も同じ規則に従う。一括変換の応答待ちは
> `docs/romaji-batch-conversion-spec.md` §3 に従い、この保留を当てる場合は同 spec に書く。
> `docs/dynamic-punctuation-spec.md` §7.3 の Enter の保留中に来た文字キーも同じ保留に積み、確定の後に
> 再生する（DEV-1794）。

> **ライブ変換の既定は OFF（意図した legacy との差）**: legacy の `LiveConversion` は既定 true だが、
> Windows 版の `liveConversion` は既定 false とする。Windows 版の利用者の多くはライブ変換の無い
> Microsoft IME から移ってくることと、打鍵ごとの推論が CPU だけの機械に負荷をかけることによる。
> ライブ変換 OFF の Space の段数も legacy と違う。legacy は 1 回目の Space で窓を出さずに先頭候補を
> 表示し、2 回目で窓を開く。Windows 版は 1 回目で窓を開くので、次候補へ進むのが 1 打早い。

> **Esc は 1 回で入力を取り消す（意図した legacy との差）**: legacy（macOS 版）は Selecting の Esc で
> Composing（ライブ変換 OFF では先頭候補プレビューを経由）へ戻り、さらに Esc で停止する 2〜3 段だった。
> Windows 版は 2026-10-17 のユーザー決定により、どの表示状態（候補窓・予測窓・ライブ変換の
> 候補窓）からでも Esc 1 回で入力中の読みを取り消す。読みへ戻る専用キーは設けない。候補窓から
> 読みの編集に戻るキーは Backspace だけである（文字入力は選択中の候補を確定して次の入力を始める）。
> 例外として、数字リライターの候補窓で押した `0`（候補番号ではない数字）は、窓を閉じて読みに足す。
> 例外は次の 2 つで、段階的に効く:
> 一括変換（`docs/romaji-batch-conversion-spec.md` §3）と絵文字検索（`docs/candidate-rewriter-spec.md`
> §11）。Unicode 入力と置換提案プロンプトの Esc は従来から 1 回で閉じる。

> **候補窓での文字入力は確定して続ける（legacy と同じ、DEV-1735）**: legacy の Selecting は `.input` を
> `commitMarkedTextAndAppendPieceToMarkedText` として扱い、表示中のテキストを確定してから入力を
> Composing で続ける（Backspace は `removeLastMarkedText` で読みへ戻る）。Windows 版も同じにする。
> legacy 自身の注記のとおり、これは macOS 標準の IME（Selecting を Composing に戻して入力を続ける）とは
> 異なる。数字は候補番号、Space / ↑↓ / Enter / Esc は上の行のまま変えない。Space 後で候補応答が
> 届く前（§1.5.4、状態は Composing）の入力は、上の保留により窓が開いた後に同じ規則で扱う。
> ライブ変換の Previewing（候補窓なし）の入力は読みに足す。絵文字検索、Unicode 入力、
> 置換提案プロンプトは対象外である。

各遷移を `InputState::HandleEvent(UserActionEvent, const EditContextHint&)` →
`HandleResult`（`ClientAction` 列 + 次状態）を返す純粋関数として実装し、テストで網羅する
（`core/tests/input_state_test.cpp`）。シグネチャ・純粋性契約・条件遷移（レガシーの
`ClientActionCallback`）の扱いは §1.5.1 を正典とする。

### 1.3 ClientAction → TSF 翻訳

レガシーの `ClientAction`（`appendToMarkedText` 等）を Windows TIP の
TSF 操作に対応付ける。

| ClientAction | TSF 操作 |
|---|---|
| `appendToMarkedText(s)` | `ITfRange::SetText(s)` + `kInputAttributeGuid` Property |
| `replaceMarkedText(s)` | composition を `s` にする（前回と異なる末尾だけ `SetText`。`docs/tsf-deep-integration-spec.md` §5.6） |
| `commitMarkedText()` | `ITfComposition::EndComposition` |
| `cancelMarkedText()` | composition range を空文字に SetText → EndComposition |
| `showCandidateWindow(list)` | `CandidateWindow::Show(list, anchor)` |
| `hideCandidateWindow()` | `CandidateWindow::Hide()` |
| `showPredictionWindow(list)` | `CandidateWindow::ShowPredictions(anchor, list)`（候補窓の予測モード） |
| `hidePredictionWindow()` | 予測モードの `CandidateWindow::Hide()` |
| `replaceSelectedText(s)` | selection range に `SetText(s)`、composition 無し（§4.6 の例外を除く） |
| `playBeep()` | `MessageBeep(MB_OK)` |

M3〜M10 の通常入力では、`TextService::ApplyInputStateResult` が `InputState` の返す
`ClientAction` 列を順に処理し、TSF 側の副作用を `TextService::ApplyClientAction` に渡す。
`ClientAction` は variant 型である。EditSession が必要な preedit 更新と確定は
`RequestPreeditUpdate` と `RequestCommitEditSession` を介して適用する。

C++ の `ClientAction` は `core/include/azookey/core/ClientAction.h` の `std::variant` で、
上表の各行に対応する struct（`AppendToMarkedText` / `ReplaceMarkedText` / `CommitMarkedText` /
`CancelMarkedText` / `ShowCandidateWindow` / `HideCandidateWindow` / `ShowPredictionWindow` /
`HidePredictionWindow` / `ReplaceSelectedText` / `PlayBeep`）に、状態機械が必要とする次の副作用を
append-only で加える（§1.5.2）。preedit の更新は romaji のかな化で既存文字が変わるため、
`AppendToMarkedText` ではなく `ReplaceMarkedText`（全体置換）で表す。

| ClientAction | 意味 | TSF / TIP 側の操作 |
|---|---|---|
| `QueryCandidates(reading)` | reading の候補を問い合わせる。先頭文節の要求は残りの読みを添える（`docs/segment-editing-spec.md` §5.1） | `PostQueryCandidates`。request id と staleness は TIP が持つ（§1.5.4） |
| `UpdateCandidateSelection(index)` | 表示中の候補窓のハイライトだけを動かす | `CandidateUiCoordinator::MoveSelection`（§1.6.2 (B)） |
| `ObserveCommit(reading, surface)` | 候補確定を学習へ記録する | `PostCommitObservation` |
| `ToggleInputMode(Hankaku / HiraKata)` | 入力モードを切り替える | 入力モードの compartment 更新 |
| `ShowReplaceSuggestionPrompt(preset)` | 選択テキストを取得してプロンプト窓を出す（§4.2, §4.3）。`preset` は初期プロンプト（`English` / `Japanese`） | Magic Conversion のプロンプト窓 |
| `SubmitReplaceSuggestion` | 予約（legacy の Ctrl+S 用。どの遷移も出さない） | — |
| `HideReplaceSuggestionPrompt` | 予約（同上） | — |
| `ForgetLastCommit` | 直近確定を忘却する（§7） | 忘却 IPC |
| `ToggleDebugWindow` | デバッグ窓を開閉する（§8） | デバッグ窓の表示切替 |
| `CommitFirstSegment(surface, remaining_reading)` | 先頭文節を surface に置き換えて確定し、残りの読みを composition に残す（`docs/segment-editing-spec.md` §6.1） | 部分確定の edit session（同 §6.2） |

候補確定は `[HideCandidateWindow, ReplaceMarkedText(surface), CommitMarkedText,
ObserveCommit(reading, surface)]`、as-is 確定は `[ReplaceMarkedText(reading), CommitMarkedText]` の
列で表す。as-is 確定は読みのままの確定を指し、学習観測を出さない。ライブ変換の応答を表示しているときの Enter も
この列で届くが、TIP が表示中の表層に置き換えて確定し、学習観測は §2.3.1 の規則で TIP が決める。

### 1.4 キーバインドマッピング

`core/src/UserActionMap.cpp` の table で実装し、TIP は `tsf-tip/src/TextService.cpp` の
`OnTestKeyDown` / `OnKeyDown` から引く（§1.5.3）：

| VK | Modifier | UserAction |
|---|---|---|
| VK_A〜VK_Z | (none) | Input |
| VK_BACK | (none) | Backspace |
| VK_DELETE | (none) | Delete |
| VK_LEFT | (none) | Backward |
| VK_RIGHT | (none) | Forward |
| VK_LEFT / VK_RIGHT | Shift（Selecting） | ShrinkSegment（←）/ ExtendSegment（→）。文節の伸縮（`docs/segment-editing-spec.md` §4） |
| VK_UP | (none) | Up |
| VK_DOWN | (none) | Down |
| VK_PRIOR / VK_NEXT | (none, Selecting) | Up / Down（ページ単位。前 / 次のページ。下の「候補のページ」） |
| VK_HOME | (none) | LineHead |
| VK_END | (none) | LineEnd |
| VK_SPACE | (none) | StartConversion / NextCandidate |
| VK_SPACE | Shift | PrevCandidate |
| VK_RETURN | (none) | Commit |
| VK_ESCAPE | (none) | Cancel |
| VK_1〜VK_9、VK_NUMPAD1〜VK_NUMPAD9 | (none, Selecting) | SelectByDigit（いまのページの n 件目。下の「候補のページ」。テンキーも候補番号。legacy はテンキーの数字を文字入力として扱うので、テンキーだけ legacy との差） |
| VK_0、VK_NUMPAD0 | (none, Selecting) | Input（選択中の候補を確定して `0` で次の composition を始める。legacy と同じ。数字リライターの候補窓の例外は §1.2） |
| VK_0〜VK_9、VK_NUMPAD0〜VK_NUMPAD9 | (none, Composing / Previewing) | Input（半角数字を読みに足す。Idle は `numberRewriter` が OFF ならパススルー。§1.5.3） |
| VK_ADD / VK_SUBTRACT / VK_MULTIPLY / VK_DECIMAL / VK_DIVIDE | (none, Composing / Previewing / Selecting) | Input（`＋` `ー` `＊` と半角の `.` `/`。Idle はパススルー。`docs/tsf-deep-integration-spec.md` §3.5） |
| VK_1 | Shift | Input（`！`。Selecting でも候補番号にしない） |
| VK_0〜VK_9 | Shift | Input（生む文字が `docs/tsf-deep-integration-spec.md` §3.5 の表にあれば全角で取り込む。無ければパススルー） |
| VK_H | Ctrl | Backspace |
| VK_P | Ctrl | Up |
| VK_N | Ctrl | Down |
| VK_F | Ctrl | Forward |
| VK_B | Ctrl | Backward |
| VK_A | Ctrl | LineHead |
| VK_E | Ctrl | LineEnd |
| VK_U | Ctrl+Shift | StartUnicodeInput |
| VK_BACK | Ctrl+Shift | Forget |
| VK_BACK | Ctrl（Idle） | UndoCommit（確定の取り消し。`docs/commit-undo-spec.md`） |
| VK_KANJI | (none) | ToggleHankaku（core の写像。TIP は開閉キーとして写像より前に処理する。最終挙動は `docs/tsf-deep-integration-spec.md` §3.1） |
| VK_NONCONVERT | (none) | ToggleHiraKata（core の写像。TIP の最終挙動は `docs/tsf-deep-integration-spec.md` §3.1・§3.1.1・§3.2） |
| VK_F6 | (none) | 字種指定確定（ひらがな）。読みがある状態だけ |
| VK_F7 | (none) | 字種指定確定（全角カタカナ）。読みがある状態だけ |
| VK_F8 | (none) | 字種指定確定（半角カタカナ）。読みがある状態だけ |
| VK_F9 | (none) | 字種指定確定（全角英字）。読みがある状態だけ |
| VK_F10 | (none) | 読みがある状態は字種指定確定（半角英字）、Idle は ToggleDebugWindow |

「英数キー」「かな」のダブルタップは独自検出ロジック → §4.1（トリガ検出）参照。

状態ごとの解決（§1.5.3 第 1 層）は `core/src/UserActionMap.cpp` の
`MapUserAction(VK, modifiers, InputStateKind)` が持ち、表の補足として次を定める。

- composition 内カーソルを持たないため、`VK_DELETE` / `VK_HOME` / `VK_END` / Ctrl+A / Ctrl+E は
  どの状態でも `nullopt`（パススルー）とする。Ctrl+I / O / S は割り当てず `nullopt` とする。
- F6〜F10 は Composing / Previewing / Selecting（Space の応答待ちを含む）で字種指定確定になり、
  Idle では `nullopt` とする（F7 は Edge・Chrome のキャレットブラウズ、F10 は Win32 のメニューバーへ渡る）。
  例外として、Idle の F10 は `ToggleDebugWindow` とし、TIP が食うのはデバッグ窓を持つ Debug ビルドだけ
  である（§8.1）。字種と確定の規則は `docs/tsf-deep-integration-spec.md` §3.6。UnicodeInput でも F6〜F10 を
  字種指定確定の 5 値に写像し、TIP は消費して何もしない（16 進バッファを終えない）。
- `VK_LEFT` / `VK_RIGHT` / Ctrl+B / Ctrl+F は Selecting でだけ `Backward` / `Forward` になる。
  TIP は batch 変換の文節移動と、通常変換の伸縮中（`docs/segment-editing-spec.md` §4）にだけ使い、
  どちらでもないときはパススルーする。
- Shift 付きの `VK_LEFT` / `VK_RIGHT` は、通常変換の Selecting で文節の伸縮になる。batch 変換の文節を表示している
  ときは、Shift の無い ← / → と同じ文節移動とする。この区別は `MapUserAction` の引数 `segment_resize`（既定 false）が
  受け持ち、true の Selecting でだけ `ShrinkSegment` / `ExtendSegment` に写す。TIP は通常変換で true、batch 変換の
  文節を表示しているときは false を渡す。
- Zenzai の非ライブ変換では、読みが全角の `＿` または `＠` を含む場合、モデル生成を行わず読み全体をそのまま候補にする。
- Ctrl+H は reading（または Unicode 16 進バッファ）がある状態で `Backspace`、Ctrl+P / Ctrl+N は
  Selecting で `Up` / `Down` になる。
- PageUp / PageDown（`VK_PRIOR` / `VK_NEXT`。修飾キーなし）は Selecting でだけ `Up` / `Down` になり、ページ単位の移動で
  あることを `UserActionEvent` に載せる（`UserAction` は増やさない。§1.6.2 (B)。フィールドの名前は実装で決める）。
  ほかの状態では `nullopt` とする。
- Ctrl+Backspace（修飾キーは Ctrl だけ）は Idle でだけ `UndoCommit` になり、ほかの状態では `nullopt` とする。
  TIP は `docs/commit-undo-spec.md` §4 の条件が揃うときだけ消費し、揃わなければアプリへ渡す。例外として、取り消しに
  使った Ctrl+Backspace のキーリピートは、戻した入力（Composing）の間も TIP が消費して何もしない（同 §3）。
- Alt または Win を含む組合せは常に `nullopt` とする。
- 開閉キー（半角/全角、`VK_IME_ON` / `VK_IME_OFF`、ひらがなキー `VK_DBE_HIRAGANA`、`convertKeysAction` が
  `imeOnOff` のときの変換・無変換）は、TIP がこの写像より前に処理する（`docs/tsf-deep-integration-spec.md`
  §3.1・§3.1.1）。`VK_IME_ON` / `VK_IME_OFF` / `VK_DBE_HIRAGANA` はこの写像では `nullopt` である。
- TIP は効果を実装している `UserAction`（文字入力、Backspace、変換・候補操作、Commit、Cancel、
  Selecting 中の Forward / Backward、TIP が確定する字種指定確定、モード切替（`ToggleHiraKata` /
  `ToggleAlnum`。`ToggleHankaku` のキーは前項の開閉キーとして写像より前に処理する）、`StartUnicodeInput`（§6）、`Forget`（§7）、`ToggleDebugWindow`（§8）、`UndoCommit`（`docs/commit-undo-spec.md`））を
  消費する。`Forget`、`ToggleDebugWindow`、`UndoCommit` を食う条件はそれぞれの節と spec が定める。
  Magic Conversion のダブルタップ（`StartAlnumDouble` / `StartKanaDouble`）は `UserActionMap` の写像に無く、
  TIP が英数キーとひらがなキーの押下の間隔から検出する（§4.1）。

> **字種指定のキーと legacy との差（DEV-1812）**: F6〜F10 は legacy と Microsoft IME に共通の操作として
> 割り当てる（roadmap M64）。legacy で F6〜F10 と同じ働きをする Ctrl+J / K / ; / L / : と、Microsoft IME の
> Ctrl+U / I / O / P / T は割り当てない（Ctrl+P は Selecting の `Up` に使う）。legacy の Ctrl+I / O（文節の
> 伸縮）は M66 でも割り当てず、伸縮は Shift+← / Shift+→ で行う（`docs/segment-editing-spec.md` §4）。
> Ctrl+S（AI の提案）も割り当てない。Microsoft IME の F6〜F10 は確定せずに字種を巡回し、Enter で
> 確定するが、Windows 版は legacy と同じく 1 打で確定する。

> **候補のページ（M68、DEV-2037）**: 候補選択中の候補は、先頭から 9 件ずつのページに分ける。選択中の候補を含む
> ページをいまのページとし、ページは区切りと選択の index から決める。区切りは既定の 9 件ずつで、core・候補窓・
> UIElement で同じ区切りを使い、ページを別に持たない。例外として、アプリが候補一覧を描く構成（`pbShow == FALSE`）で
> `SetPageIndex` が区切りを渡したときは、TIP がその区切りを持ち、候補一覧が替わるまで数字と PageUp / PageDown を
> その区切りで解く。core へは、数字と PageUp / PageDown を渡すときに区切りを添える（渡し方は実装で決める。
> `docs/tsf-deep-integration-spec.md` §2.3）。
>
> - 数字 `1`〜`9`（テンキーを含む）は、いまのページの n 件目を選んで Commit と同じく確定する。いまのページに
>   n 件目が無ければ消費して何もしない。一括変換の複数文節では確定せずに選択だけを移す。`0` は上の表のとおり。
> - ページ送りで選択が変わったときも、↑↓ と同じく選択中の候補を表示用の preedit に反映する
>   （`docs/tsf-deep-integration-spec.md` §2.4.1）。
> - PageDown は次のページ、PageUp は前のページへ選択を移す。移った先はページ内の同じ位置とし、そのページに
>   同じ位置の候補が無ければ末尾の候補とする。最後のページの PageDown は先頭のページへ、先頭のページの PageUp は
>   最後のページへ巡回する（↑↓ の巡回と同じ）。ページが 1 つだけのときは消費して何もしない。
> - Space・↓・Ctrl+N と Shift+Space・↑・Ctrl+P は 1 件ずつ動き、ページの端を越えるといまのページが替わる。
> - 当てる一覧は、通常変換の候補、先頭文節の候補（`docs/segment-editing-spec.md`。伸縮中の PageUp / PageDown は
>   先頭文節の長さを保つ）、一括変換の文節の候補、TIP の前処理が出す候補窓（数字・英単語・記号・絵文字のリライター）、
>   再変換の候補一覧（`docs/tsf-deep-integration-spec.md` §1）のすべてとする。予測モード（§3）には当てない。
> - 絵文字検索の一覧（`docs/candidate-rewriter-spec.md` §11 の `Listing`）は、窓をページで描き、PageUp / PageDown で
>   ページを送る。数字は同 §11 のとおり検索語を伸ばし、ページ内の番号では選ばない。
> - `maxCandidates` は Host が返す件数の上限であり、ページの区切りに関係しない。TIP が足す候補（リライター、
>   英単語、typo 補正の提案など）で、既定の 9 件でも 1 ページを超えうる。
> - 候補窓の描き方（いまのページだけを描くこと、ページ内の番号、窓の大きさ）は `docs/native-ui-spec.md` §4.1 が定める。
> - Selecting と絵文字検索の一覧のほかでは、PageUp / PageDown をアプリへ渡す。候補選択中と Space の応答待ち
>   （§1.2 の保留）の PageUp / PageDown はアプリへ渡らない。10 件目以降の候補は、全件の通し番号ではなくページ内の番号で選ぶ。

**キー割当の legacy との差**: 上の表と補足は Windows 版の割当であり、legacy の
`UserAction.getUserAction` と `InputState` の写像そのものではない。legacy と違う割当は次のとおりで、
どれも意図した差である。F6〜F10 と Ctrl+I / O / S は上の引用が決めている。

| キー・場面 | legacy | Windows |
|---|---|---|
| Ctrl+P / Ctrl+N | 読み入力中と候補選択中に ↑ / ↓ にする。読み入力中の Ctrl+N は候補選択を開き、Ctrl+P は何もしない | Selecting でだけ `Up` / `Down`。それ以外はアプリへ渡す |
| Ctrl+F | → にする。読み入力中は何もせず、候補選択中は選択中の候補が覆う部分だけを確定して残りを続ける | Selecting でだけ `Forward`。TIP は一括変換の文節移動と、通常変換の伸縮中の部分確定（`docs/segment-editing-spec.md` §4）に使い、どちらでもないときはアプリへ渡す |
| Ctrl+I / Ctrl+O、Shift+← / Shift+→ | 読み入力中・先頭候補の表示中・候補選択中に文節を伸縮する（Ctrl+I と Shift+← が縮め、Ctrl+O と Shift+→ が伸ばす） | 候補選択中の Shift+← / Shift+→ だけを先頭文節の伸縮に使う（`docs/segment-editing-spec.md` §4・§9）。Ctrl+I / Ctrl+O は割り当てず、アプリへ渡す |
| Ctrl+B / Ctrl+A / Ctrl+E | 割当なし（未定義の Ctrl 組合せ） | Ctrl+B は Ctrl+F と対にして Selecting の `Backward` とする。Ctrl+A / Ctrl+E は割り当てない。表の `LineHead` / `LineEnd` は `UserAction` の名前で、この版は割り当てない |
| Ctrl+M | Enter と同じ | 割り当てない。アプリへ渡す |
| Tab | 読み入力中は予測の受理（予測が無ければ消費）。候補選択中は消費 | 予測窓があるときだけ第 1 候補を受理する（Shift+Tab は第 2 候補。第 2 候補が無ければ素通し）。候補窓の応答を待つ間は消費して何もしない（§3.4）。それ以外はアプリへ渡す |
| ↓ | 読み入力中に候補選択を開く | Space で開く。Selecting 以外の ↓ はアプリへ渡す |
| ← / → / ↑ | 読み入力中は消費する。候補選択中の → は選択中の候補が覆う部分の確定、↑ は前の候補 | Selecting 以外はアプリへ渡す。Selecting の ← / → は Ctrl+B / F と同じ、↑ は前の候補 |
| PageUp / PageDown、候補の番号 | 候補窓に 9 行を表示してスクロールし、数字は表示中の 9 行の中で選ぶ。PageUp / PageDown のページ移動（9 行ずつ。先頭のページの PageUp は補助候補を出す）は upstream の #394 で入ったもので、`legacy/` には無い | 9 件ずつのページで、番号と数字はいまのページの中で決まる（上の「候補のページ」）。先頭のページの PageUp は最後のページへ巡回し、補助候補は出さない |
| 未定義の Ctrl 組合せ | 読み入力中・候補選択中は消費する | アプリへ渡す。ただし Ctrl+Z / Ctrl+Y は読み入力中・候補選択中に消費して何もしない（下の段落） |
| 英数キー | 英語への絶対指定。読み入力中は読みを残したまま英字を足し、候補選択中は確定してから英語に切り替える | `VK_OEM_ATTN` のトグル。読みがあれば確定してから切り替える（`docs/tsf-deep-integration-spec.md` §3.1） |
| 忘却 | Ctrl+Delete（Backspace）。候補選択中に選択中の候補の記憶を消す | Ctrl+Shift+Backspace。入力していないときに直近の確定を消す。読み入力中・候補選択中は消費して何もしない（§7.1） |
| 確定の取り消し | 無い | 確定の直後の Ctrl+Backspace で、直前の確定を確定する前の読みの composition へ戻す（`docs/commit-undo-spec.md`） |
| Unicode 入力中の Space と hex 以外のキー | Space は確定してアプリへは渡さない。hex 以外は消費して入力を続ける | Space は確定した後、`fullWidthSpace` に従う（既定では全角空白を入れ、アプリへは渡さない。`docs/tsf-deep-integration-spec.md` §3.7）。hex 以外は確定して通常入力に移る（§6.1） |

素通しにしたキーについて、TIP は composition を確定も取り消しもしない。キーを受けたアプリが
composition の内側と外側のどちらへ作用させるかはアプリ次第である。legacy は読み入力中にこれらを
消費するので、composition の扱いがアプリに左右されない。

例外として、アプリの元に戻す・やり直し（Ctrl+Z / Ctrl+Y）と忘却キー（Ctrl+Shift+Backspace）は、
読み入力中と候補選択中に TIP が消費して何もしない。読みと候補窓はそのまま残る。再変換の候補一覧の表示中も
候補選択中に含め、一覧と対象の文字列はそのまま残る。選んだ候補の置換が文書の edit session を待つ間も
消費する。置換は利用者が選んだ候補で行われるので、読みの確定を待つ間とは扱いが違う。アプリの元に戻すが
composition を書き換え、TIP の持つ読みと画面が食い違うのを防ぐためである（DEV-1845）。Unicode 入力中（§6）と、
確定を待つ間（`docs/tsf-deep-integration-spec.md` §2.4）、カッコ補完の composition（`docs/bracket-pairing-spec.md`）は、
この例外に含めない。Ctrl+X / Ctrl+V /
Ctrl+Backspace / Delete など、ほかの編集のキーはアプリへ渡す。そのキーでアプリが composition の文字列を
変えたときの扱いは `docs/tsf-deep-integration-spec.md` §2.4 が定める。

### 1.5 C++ 移植境界（純粋性契約・拡張点・VK 表所有権・非回帰戦略）

§1.1〜§1.3 はレガシー（macOS）の UserAction / InputState / ClientAction を定義する。§1.4 は Windows 版の
VK 表であり、レガシーと違う割当は §1.4 の「キー割当の legacy との差」が持つ。
本節は、それを C++ へ移植する際の **境界判断**（責務分界・拡張点・
純粋性契約・非回帰戦略）を定める。M13 の状態機械の上には後続マイルストーン
（M14 / M15 / M16 / M17 / M58-A / M59 / M61-A）がすべて載るため、各自が `InputState` /
`ClientAction` / `UserAction` を場当たり拡張すると enum 破壊・二重実装・回帰を招く。
後続はいずれも本節を正典として拡張すること。

#### 1.5.1 純粋性契約（core は文書を読まない）

`InputState::HandleEvent` は **純粋関数**である。同一の (現在状態, イベント, ヒント) からは
同一の (`ClientAction` 列, 次状態) のみを返し、TSF / エディタバッファ / IPC / ファイル /
グローバル状態に依存しない。

- **シグネチャ**（M13 で確定。M61-A `docs/bracket-pairing-spec.md` §3.1.1 が前提とする
  `EditContextHint` 引数を最初から含め、後続が引数を増やさずに済むようにする）:
  ```cpp
  // core/include/azookey/core/InputState.h（純粋・TSF 非依存）
  struct HandleResult {
      std::vector<ClientAction> actions;  // TIP が順に適用する副作用指示
      InputState                next;     // 適用後の論理状態（値）
  };

  // 文書事実は hint 経由でのみ core へ渡る。既定は空（全 nullopt）。
  HandleResult HandleEvent(const UserActionEvent& event,
                           const EditContextHint& hint = {}) const;
  ```
- **`EditContextHint`**（正典定義。`core/include/azookey/core/EditContextHint.h`。`docs/bracket-pairing-spec.md` §3.1.1 は本定義を参照する）:
  ```cpp
  struct EditContextHint {
      std::optional<char32_t> char_before;  // キャレット直前 1 文字（無ければ nullopt）
      std::optional<char32_t> char_after;   // キャレット直後 1 文字
      std::optional<bool> selection_collapsed;  // true=collapsed / false=範囲選択 / nullopt=不明
  };
  ```
- **責務分界**: core は文書（`ITfContext` / `ITfRange` / 選択範囲 / 周辺文字）を
  **直接読まない**。隣接文字・選択状態が必要な判定（M61-A のスキップ / 空ペア削除など）は、
  TIP が同期読取専用 EditSession（`docs/bracket-pairing-spec.md` §5.3）で `EditContextHint` を
  埋め、その hint を付けて `HandleEvent` を呼ぶ。読取が拒否されたら hint は空
  （全フィールド `nullopt`）で渡し、core は安全側（リテラル挿入 / 通常 Backspace）へ分岐する。
- **選択状態は三値**: `selection_collapsed` は `std::optional<bool>` とし、`true`=collapsed 確定 /
  `false`=範囲選択確定 / `nullopt`=不明（読取失敗）を区別する。**`true` のときだけ collapsed 前提の
  経路**（M61-A の開きカッコ→`insertBracketPair` 等）を採り、`false`・`nullopt` はいずれも安全側
  （M61-A 既定はリテラル挿入。M61-B の `bracketWrapSelection` は `false` 確定時のみ選択を囲む）へ
  倒す。plain `bool`（既定 `true`）にすると空 hint が「collapsed 確定」と区別できず、範囲選択中の
  読取失敗が誤ってペア挿入に倒れるため避ける（`docs/bracket-pairing-spec.md` §3.3）。実装は
  collapsed 判定を必ず `hint.selection_collapsed == true`（または `.value_or(false)`）で書く。
  `std::optional<bool>` は engaged な `false` も真と評価されるため、`if (hint.selection_collapsed)`
  の素の真偽評価は使わない（`docs/bracket-pairing-spec.md` §3.3 / §5.3 の collapsed 条件も同様）。
- **遡及適用**: この純粋性契約は M13 本体にも適用する（M61-A だけでなく、M13 の
  Composing / Selecting / Commit 経路も文書非依存に保つ）。現行 `TextService.cpp` の OnKeyDown は
  EditSession 内で `GetSelection` を呼ぶが、これは **TIP 側のレンダリング / EditSession 都合**で
  あり、状態遷移の判断材料ではない。状態遷移に必要な文書事実は `EditContextHint` のみに限定する。

> **型の整理（レガシーとの差異）**: レガシー Swift は
> `event(...) -> (ClientAction, ClientActionCallback)` で、遷移を `ClientActionCallback`
> （`transition` / `basedOnBackspace` / `basedOnSubmitCandidate` 等の条件分岐）として返す。
> C++ 版は **core が論理 composition バッファ（reading）と候補・選択 index を所有する**ため、
> `basedOnBackspace`（削除後に空か）・`basedOnSubmitCandidate`（確定後に残りがあるか）は
> **core 内部で決定的に解決**できる。したがって `ClientActionCallback` は移植せず、
> `HandleResult.next` に解決済みの次状態を載せる。文書依存の分岐のみ `EditContextHint`
> から解決する。

#### 1.5.2 拡張点ポリシー（どの enum を後続が拡張してよいか）

3 つの enum は安定性のティアが異なる。新機能は以下に従って拡張する。

- **`UserAction`（最安定・原則追加しない）**: 新しい文字・記号は `Input` / `InputAlnum` を
  再利用し、`UserActionEvent.codepoint` に載せる（M61-A のカッコ入力もこの方式で新 enum 値
  なし。`docs/bracket-pairing-spec.md` §3.1）。新 case の追加は「新しい *意味的キー意図*」
  （既存のどの UserAction でも表現できない操作）に限る。追加時は末尾に append し、
  `UserActionMap` と全 consumer を同時更新する。
- **`InputStateKind`（append-only・追加的拡張可）**: 新状態は **末尾に追加**し、既存値の
  並び替え・削除・renumber をしない。実例: M14 の `Previewing`（§1.2 に既出）、M58-A の
  `BatchAccumulating` / `BatchConverting`（`docs/romaji-batch-conversion-spec.md` §3）。
  **既存状態 + `EditContextHint` で表現できる機能は状態を追加しない**（M61-A は状態追加ゼロで
  `Idle` を再利用）。状態追加は「IPC 発火条件・確定可否・preedit の意味が既存と質的に異なる
  ライフサイクル」（batch の無 IPC 蓄積など）に限る。
- **`ClientAction`（拡張の主戦場・append-only variant）**: 新しい副作用は ClientAction を
  末尾追加する。パラメータ付きは payload を持つ（`insertBracketPair(open, close)` 等。
  variant 型）。**複合アクションを作らない**: レガシーの `commitMarkedTextAndAppendToMarkedText`
  相当は `[commitMarkedText, appendToMarkedText(s)]` のように **細粒度アクションの列**で表現する
  （組合せ爆発を防ぐ）。

**状態データ（associated value）の扱い**: C++ `enum class InputStateKind` は値を持てない。
レガシーの `unicodeInput(String)`（16 進バッファ）・`attachDiacritic(String)`（デッドキー）に
相当する状態データは、`InputState` 値オブジェクトのフィールド（`kind` でスイッチして使う）
として保持する。`InputState` が持つもの: `kind`、reading バッファ
（`core::RomajiKanaConverter` + 確定済みかな）、候補スナップショット + 選択 index、
Unicode 16 進バッファ。

- **予約状態**: レガシーの `attachDiacritic` は §1.2 の表に未掲載だが、M16（Magic）/
  M17（カスタムローマ字・デッドキー）で必要になりうる。M13 では実装せず、`InputStateKind` の
  **将来追加候補として予約**する（M17 着手時に末尾追加）。M13 のスコープは §1.2 に列挙した
  6 状態 + M3〜M10 parity に限定する。

#### 1.5.3 VK→UserAction 表の所有権（2 層分界）

VK→UserAction マッピング（§1.4）は 2 層に分け、責務を分界する。

- **第 1 層 — core `UserActionMap`（純粋・モード非依存・状態は明示引数）**: `(VK, modifiers,
  現在の InputStateKind)` → `std::optional<UserActionEvent>` を返す純粋関数（`nullopt` = その状態で
  IME が消費しない＝アプリへパススルー。`OnTestKeyDown` の eaten=FALSE に対応）。戻り値は enum 単体
  ではなく **`UserActionEvent` 全体**で、`action` / `modifiers` / `digit`（`SelectByDigit` の 1〜9 を
  VK から決定）を埋める（`codepoint` は第 2 層で TIP が解決した値を載せる）。これにより数字キーは
  index 付きで一意に識別でき、TIP が VK から digit を再導出する二重マッピングを不要にする。状態依存の解決
  （`Space` は Composing / Previewing で `StartConversion`、Selecting で `NextCandidate`、
  `Shift+Space` で `PrevCandidate` / 数字は Selecting の `1`〜`9` で `SelectByDigit`、Selecting の `0` と
  Composing / Previewing で `Input`、**Idle では `nullopt`＝パススルー**）は、**現在状態を引数として明示的に受け取って**決める。
  ある状態でその IME が扱わないキーは `nullopt` を返す（例: Idle の数字）。**hint 依存の例外**: Idle の Backspace は既定 `nullopt`
  （パススルー）だが、M61-A（`bracketPairing` ON）では TIP が §5.3 の同期読取で空ペアを確認した
  ときだけ Backspace を core の純粋関数 `EvaluateBracketBackspace(…, hint, …)` へ回し、返った
  `deleteBracketPair` を `BracketEditSession::Apply` で適用して eaten=TRUE にする
  （`docs/bracket-pairing-spec.md` §3.3・§5.3）。すなわち **hint に依存する eaten 判定は map
  （VK, mod, kind）ではなく OnKeyDown / OnTestKeyDown 層で hint を用いて上書き**する。文書・TSF・IO に触れないため純粋関数のままで、`kind` を
  注入して `tsf-tip/tests/keymap_test.cpp` で網羅テストできる。キーボードレイアウト・入力モードには依存しない
  （codepoint は解決しない＝第 2 層の責務）。
- **数字キー（DEV-1811）**: 主キーの `0`〜`9` とテンキーの `0`〜`9` は、Composing / Previewing で `Input`
  とし、読みに半角数字として足す。`numberRewriter`（`docs/candidate-rewriter-spec.md` §3）は候補を足すだけで、
  読みがあるときの取り込みの可否を変えない。Selecting では `1`〜`9`（テンキーを含む）が `SelectByDigit`、
  `0`（テンキーを含む）が `Input` である（§1.4）。Idle の数字は `nullopt` とし、`numberRewriter` が OFF のときは
  表計算などへ数字を直接入れる操作を変えない（legacy は Idle の数字でも入力を始めるので、意図した legacy
  との差である）。`numberRewriter` が ON で一括変換ではないときは、従来どおり TIP の前処理が Idle の数字を
  取り込んで composition を始める。Space の応答待ちの数字は §1.2 の保留で窓が開いた後に `SelectByDigit` として効く。
- **記号キー（DEV-1811）**: 記号を生む OEM キー（`VK_OEM_1`〜`VK_OEM_8`、`VK_OEM_102`、`VK_OEM_MINUS`、
  `VK_OEM_PLUS`、`VK_OEM_COMMA`、`VK_OEM_PERIOD`）と Shift 付きの数字キーは、Idle / Composing / Previewing /
  Selecting で `Input` とする。どの文字を生むか、全角化の表に載るかは第 2 層が `ToUnicodeEx` の結果で決め、
  表に無い文字ならキーをアプリへ渡す。表と取り込み方は `docs/tsf-deep-integration-spec.md` §3.5。
  core が `InputState` を所有するため本写像も **core 側**に置き、TIP は `(VK, modifiers, 解決済み codepoint)`
  を core へ渡す。`docs/bracket-pairing-spec.md` §3.1 のカッコ補完は、このキーを TIP が写像より前に処理する。
  テンキーの記号キー（`VK_ADD`、`VK_SUBTRACT`、`VK_MULTIPLY`、`VK_DECIMAL`、`VK_DIVIDE`）は Composing /
  Previewing / Selecting で `Input`、Idle で `nullopt` とする（§1.4）。文字は全角化の表ではなく VK で決める
  （`docs/tsf-deep-integration-spec.md` §3.5）。legacy はテンキーの記号でも Idle から入力を始めるので、Idle の素通しは意図した legacy との差である。
- **第 2 層 — TIP `TextService.cpp::OnKeyDown`（プラットフォーム・モード依存）**:
  `Input` / `InputAlnum` の **codepoint** を、`ToUnicodeEx` + 現在の入力モード
  （ひらがな / カタカナ / 英数）と記号写像（`hiragana` で `[`→`「` 等）から解決し、
  `UserActionEvent.codepoint` に載せる。キーボードレイアウト・IME モードの関心を所有する。
  `inputStyle` が `kanaJis` または `kanaUs` のとき、TIP はこの写像より前にスキャンコードで表のキーを判定する。
  表のキーは文字の入力として扱い、第 1 層と同じにするのは状態ごとの扱いだけである（`docs/input-style-spec.md` §4.1・§4.5）。
  AZIK（`azik`）の文字は、カスタム表と同じ表駆動の経路で解決する（同 §3.3・§5）。
- **状態を翻訳境界に含める根拠（無状態 map にしない）**: `Space` は Selecting で次候補・他で変換
  開始、数字は Selecting の `1`〜`9` で候補選択・Selecting の `0` と読み入力中で文字入力・Idle でパススルーと、**同一キーの意味が現在状態に依存する**。
  無状態 `(VK, modifiers)` 写像ではこれを表現できず、§1.1 に raw `Space` / `Digit` 変種を増やすと
  状態解決を状態機械の外へ二重化してしまう。そこで **`InputStateKind` を写像の引数に含める**
  （round-2 レビュー提示の選択肢「状態を翻訳境界に含める」）。これは状態の二重保持ではない:
  写像は「キー＋状態 → どの `UserAction` か」の宣言的解決だけを担い、**遷移と副作用は引き続き
  状態機械（`HandleEvent`）が単独で所有**する。`UserActionMap` は状態を保持せず引数として受ける
  純粋関数なので、テスト容易性と Linux 再利用性は保たれる。§1.1 の `StartConversion` /
  `NextCandidate` / `PrevCandidate` / `SelectByDigit` は本写像が返す値であり、別途の raw 変種を
  §1.1 へ追加しない（append-only 方針を維持）。
- **分界規則**: **core は「キー（＋現在状態）がどの `UserAction`（種別・`digit` 等。消費しないなら `nullopt`）か」を決め、TIP は「どの文字を
  生むか（codepoint）」を決める**。これにより OEM キーの取り込みは「core 表への `Input` 追加」＋
  「TIP の codepoint 解決追加」で済み、`UserAction` enum を不変に保てる。
- **テスト分界**: roadmap M13 受け入れの `tsf-tip/tests/keymap_test.cpp` は
  `UserActionMap(VK, modifiers, kind)` → `std::optional<UserActionEvent>` の全エントリ（状態依存解決・`digit` ペイロード・`nullopt` パススルーを含む）を各 `kind`
  注入で検証する。状態遷移・副作用は `core/tests/input_state_test.cpp`、codepoint 解決（モード依存）は
  TIP レベルのテストで検証する。

#### 1.5.4 非回帰移行戦略（M3〜M10 の挙動保存）

M13 の載せ替え対象は、M3〜M10 の通常入力における reading と候補選択の論理状態である。
`OnKeyDown` は入力を `InputState::HandleEvent` に渡し、非同期候補の鮮度を TIP 側で確認してから
`InputState::HandleCandidatesArrived` に渡す。本節は、載せ替えの後も守る状態の分界と非同期の契約を定める。
移行の段取り（特性化テストを先に置く strangler 移行）は roadmap M13 と Linear が持ち、
挙動を回帰させないことの条件は roadmap M13 の受け入れ条件が持つ。

- **状態所有の分割**: 暗黙状態を以下に振り分ける。
  - **core `InputState`（論理状態）**: `kind`、reading（確定かなと pending romaji）、
    候補スナップショットと選択 index、Unicode 16 進バッファ。
  - **TIP 専有（プランビング・`TextService` に残す）**: `ITfComposition* composition_`、
    `ITfContext*`（active / commit context）、IPC の id 群（`ipc_pending_id_` /
    `ipc_inflight_id_` / `ipc_has_request_` — **staleness は TIP 側に残す**）、
    `CandidateUiCoordinator`（ウィンドウ）、`caret_pt_`、`committing_`（EditSession 再入ガード）、
    `ui_less_mode_`。
  - **分界の根拠**: IPC staleness と TSF オブジェクトは本質的に非同期・プラットフォーム依存。
    core は同期・純粋に保つ。候補の **データ + 選択 index** は core へ、候補 **ウィンドウ** は
    TIP に残す。
  - **TIP の mirror と例外経路**: `preedit_kana_` / `romaji_` は EditSession と例外経路の表示用、
    `shown_candidates_` / `selected_candidate_idx_` は候補 UI と IPC 学習 metadata 用の mirror とする。
    通常入力の正典は `input_state_` とし、batch、emoji、number rewriter、rewriter 有効時の
    Space は TIP の前処理を維持する。例外経路から通常入力へ戻す際は composition を core に
    取り込むか、reading が空なら core を初期化する。
- **非同期候補と staleness の保存**: 候補問い合わせは非同期のため、純粋 core は待てない。
  `HandleEvent(StartConversion)` を `Composing` で受けたら `[queryCandidates(reading)]` を出すが、
  **候補が未到着のうちは `Selecting` へ遷移しない**（候補スナップショット・窓が無い状態で Enter /
  数字 / 矢印が Selecting 挙動になると、M10 の pending-candidate 経路を回帰させる）。core は `Composing`
  （または下記の pending 状態）に留まる。待つ間のキーは TIP が保留して core へ渡さず、`Selecting` へ
  遷移した後に打った順に渡す（§1.2「応答を待つ間のキーは保留して再生する」）。core の `Composing` が
  Enter を `CommitPreeditAsIs` として扱うのは、候補が 0 件で窓が開かなかった後の再生と、保留を通らない
  経路に限られる。`Selecting` への遷移は **候補が適用された時点**で起きる: 候補窓用の要求
  （`queryCandidates` の `for_window`）の応答到着を TIP が core へ供給するフィードバックイベント
  （`HandleCandidatesArrived(list)`）で。応答到着時の窓表示は TIP 側の機構
  （`candidate_window_show_pending_` + request_id staleness）が処理し、staleness を core へ
  移さないことで M10 を保存する。
  - **代替**: 「クエリ送信済み・応答待ち」を明示する pending 状態（M58-A の `BatchConverting`
    `docs/romaji-batch-conversion-spec.md` §3 と同型）を `InputStateKind` へ append しても良い。
    その場合も、待つ間のキーは TIP の保留を通し、pending 状態でキーを解釈しない。
- **削除単位の契約（M59 連携）**: Backspace は **かな / 生ローマ字バッファの 1 単位**を削除し、
  自動句読点（M59）は削除単位に数えない（`docs/dynamic-punctuation-spec.md` §5.2）。reading
  バッファを core が所有することで、この「削除単位」を core 内部で定義でき、M59 は状態追加なしで
  載る。
- **テストの分担**: 状態遷移は `core/tests/input_state_test.cpp`（`EditContextHint` を注入して文書なしに
  網羅する）、VK 表は `tsf-tip/tests/keymap_test.cpp`（§1.5.3）、M3〜M10 の通常入力は
  `tsf-tip/tests/onkeydown_preedit_test.cpp` が固定する。

### 1.6 karukan-im 設計参照（M13）

本節は、参考実装 `togatoga/karukan`（Rust / Linux + macOS）の状態機械層 `karukan-im` と
§1.1〜§1.5 を突き合わせた結論だけを置く。karukan は読み取り専用の参考実装で、
コードは逐語移植せず設計思想のみ参照する。karukan 側の参照点、対応表、照合の詳細は
`docs/karukan-comparison-report.md` の「付録 2」にある。

#### 1.6.1 三段分離の対応（karukan の到達点 ↔ azooKey M13 の設計）

azooKey は karukan と同じく、物理キー → 意味（§1.5.3 第 1 層）、OS 非依存の状態機械（§1.5.1）、
副作用の抽象出力（§1.3 `ClientAction`）、薄いフロントエンド（`TextService.cpp::ApplyClientAction`）の
段に分ける。karukan から借りるのは「OS 非依存層に状態とアクション出力を閉じる構造」である。
§1.5.1 の純粋関数境界（値状態＋副作用なしの `HandleEvent`）は karukan が実証した性質ではなく
azooKey の設計選択であり（karukan の `process_key` は engine の状態を内包して可変に持つ）、
karukan を根拠に API やテストの設計を決めない。

#### 1.6.2 `EngineAction` ↔ `ClientAction` 突き合わせ（真の欠け / 設計オプションの区別）

**(A) 別チャネルとして分けるもの**:

- **(A1) 候補ごとの説明（description）**: `core::Candidate`（`core/include/azookey/core/Candidate.h`）の
  `description` と候補窓の view-model が運ぶ。§1.3 に `ClientAction` を足すことでは満たさない。
  Host との伝送の要否は M62 のローカル / Host 分割に従い、正典は `docs/candidate-rewriter-spec.md`。
- **(A2) aux / ステータステキスト**: azooKey は reading を preedit、モードを別 UI で扱うため、この
  チャネルを持たない。導入するときは §1.3 に `showAuxText(s)` / `hideAuxText` を append-only で足し、
  (A1) とは独立に扱う。

**(B) azooKey 側の設計判断**:

- **候補のハイライト移動**: 窓を作り直さず、`UpdateCandidateSelection(index)` +
  `ReplaceMarkedText(surface)` の列で反映する（§1.3）。
- **候補のページ送り・スクロール**: M13 の範囲は 1〜9 の数字選択と Up/Down の巡回である。
  ページを持つ窓（M68、§1.4「候補のページ」）は `UserAction` を増やさず（§1.5.2）、PageUp / PageDown を
  ページ単位の Up/Down として既存の意味を広げる。ページは区切りと選択の index から決まるので、`ClientAction` は足さず、
  `ShowCandidateWindow` も出し直さずに `UpdateCandidateSelection(index)` で表す。
- **複合アクションと consume / fallthrough**: レガシー Swift の複合アクションは細粒度アクションの列で
  表す（§1.5.2）。`consume` / `fallthrough` は §1.5.3 の `nullopt` と eaten 判定に吸収し、
  `ClientAction` にしない。

#### 1.6.3 azooKey 独自に再設計が必要な 3 点（karukan を写経しない境界）

M13 は本書 §1 の設計（レガシー Swift + spec）を一次参照とし、karukan は補助に留める。
次の 3 点は karukan に対応概念が無いか TSF / Windows 固有であり、取り込まない。

1. **VK → UserAction 表**: karukan は XKB keysym ベースである。正典は §1.4 の VK 表と §1.5.3 の 2 層分界。
2. **IPC 非同期の候補到着**: karukan は同期変換前提である。正典は §1.5.4 の非同期契約
   （`HandleCandidatesArrived` で `Selecting` へ遷移し、staleness は TIP に残す）。
3. **`ClientAction` → `ITfComposition` / `ITfRange` 翻訳層**: karukan はフロントエンドが preedit を
   自前の文字列で持つ。正典は §1.3 の対応表と `ApplyClientAction`（EditSession キューイング）であり、
   毎キーの preedit 自前保持は取り込まない。

#### 1.6.4 テスト様式の雛形（karukan tests → `input_state_test.cpp`）

karukan の状態機械テストとの観点の対応は `docs/karukan-comparison-report.md` の「付録 2」にある。
`core/tests/input_state_test.cpp` の様式は、`(現在状態, UserActionEvent, hint) → (期待 ClientAction 列,
期待 next)` の表明とし、応答到着は `HandleCandidatesArrived` の注入で検証する。保留と再生の順序は
TIP のテストが固定する（§1.2・§1.5.4）。

#### 1.6.5 取り込まない範囲（明示）

karukan のプロセス結合トポロジ（macOS の子プロセス spawn、fcitx5 の in-proc FFI）は取り込まない。
azooKey は共有 per-user `inference-host` + Named Pipe + クラッシュ隔離が正典
（`docs/windows-tsf-host-architecture.md`）。キー抽象、同期状態表、preedit の自前保持は §1.6.3 のとおり。

## 2. ライブ変換 (M14)

### 2.1 動作概要

`settings.liveConversion == true` のとき、Composing 状態では
**候補ウィンドウを表示せず、Preedit にライブ最良候補を表示** する。
数値・括弧など従来のリライター経路は候補一覧を保持するため、
`QueryCandidates` の先頭候補をライブ表示に使い、Space で候補一覧を開く。

### 2.2 IPC

ライブ変換は `QueryLiveConversion` を使う。payload の正典は `ipc/include/azookey/ipc/Payloads.h` の
`QueryLiveConversionRequest` / `QueryLiveConversionResponse`（wire key は `ipc/src/Payloads.cpp`）である。
本節は `docs/windows-tsf-host-architecture.md`「IPC メッセージ」の索引から参照され、フィールドの意味を定める。
要求 ID は Envelope の `request_id` に置き、payload には持たない。

| フィールド | 意味 | 欠落時 |
|---|---|---|
| 要求 `kana` | preedit のかな読み | 必須 |
| 要求 `context` | 左文脈 | 必須 |
| 要求 `auto_punctuation` / `punctuation_style` | M59 の動的句読点（`docs/dynamic-punctuation-spec.md` §7.1） | `false` / `"ja"` |
| 要求 `raw_romaji` / `mixed_english` | M63 の生ローマ字と設定（`docs/mixed-english-auto-conversion-spec.md` §9.1） | 空 / `false`。値があるときだけ wire に載せる |
| 要求 `secure` | 入力欄が secure か（同 §9.4） | secure とみなす。wire には `false` だけを載せる |
| 応答 `surface` | 最良 1 件の表層 | 必須 |
| 応答 `confidence` | 最良候補の信頼度。有限の 0.0..1.0 で、範囲外の応答は不正とする | 必須 |
| 応答 `segments[]` | 句読点を挿入した要求での `surface` の分節（`docs/dynamic-punctuation-spec.md` §7.2）、M63 の区間（`docs/mixed-english-auto-conversion-spec.md` §9.2）、要求と違う読みから変換した応答の 1 文節（下記） | 空 |

M14 の軽量経路では候補の順位スコアをゼロ基準の sigmoid で単調に写像する。
X-1 の多 pass 推論では上位 2 候補の差を使って信頼度を較正する。
Host は Handshake 応答で `query_live_conversion` capability を広告する。

応答の表層を変換した読みが要求の `kana` と違うときは、句読点と M63 の `segments` が無くても、表層全体を
その読みの 1 文節として `segments[]` に載せる（offset は UTF-16 単位で表層全体、`score` は 1.0）。打ち間違いの
補正で読みを置き換えたとき（`docs/typo-correction-learning-spec.md` §5）と、モデルを使わない変換器が要求の読みで
始まる長い語を返したときに起きる。TIP はこの読みで学習を観測し、打った読みと表層の組を観測しない（§2.3.1）。
読みが同じ応答、表層が空の応答、`secure` の要求への応答には載せない。
旧 Host が広告しない場合、TIP は `QueryCandidates` の先頭候補を preedit に使う。

既存 `QueryCandidates` と分けるのは：
- 返却するのは「最良 1 件」だけで軽量
- バッチ周期が異なる（タイピング中は短く）
- Phase 5 末尾でリッチ化（信頼度返却）が入る

### 2.3 シーケンス

```
[ローマ字入力]
   ↓
RomajiKanaConverter::Feed (preedit kana 更新)
   ↓
PostQueryLiveConversion(req_id=N, kana, context)
   ↓
InferenceEngine: 軽量推論 (モデルがあれば live = true の Zenzai 1-pass、無ければ SimpleConverter)
   ↓
QueryLiveConversionResponse(req_id=N, surface, confidence)
   ↓
[TIP] req_id staleness check
   ↓
EditSession: Preedit を surface にする（前回の表示と異なる末尾だけ書き換える。
             docs/tsf-deep-integration-spec.md §5.6）
   ↓
DisplayAttribute: kInputAttributeGuid (Phase 5 は単一属性)
                  → Phase 5 末尾で 4 段階に拡張 (§2.6)
```

#### 2.3.1 応答待ちの表示

打鍵で読みが変わってから、その読みへの応答が届くまでの preedit は、読みをそのまま見せずに
同じ入力の間に表示した応答を引き継いで表示する。応答は別プロセスへの非同期 IPC で返るため、読み全体を見せると
打鍵ごとに「変換済みの表記 → ひらがな → 新しい表記」と表示が往復する。

- 引き継ぐのは、同じ入力の間に表示した応答のうち、未確定ローマ字を含まない読みへのものである。
  読みごとに最新の 1 件を、新しいものから 8 件まで持つ。`かk` への応答は `かき` の先頭にならないので
  引き継がない。
- 各応答は区切り（piece）に分けておく。`segments[]` の各文節（持たないときは表層全体を 1 文節とする）を、
  読みと共通するかな（ひらがな、ひらがなとして比べるカタカナ、長音符）とその間の他の文字の並びに分け、
  他の文字の並びにはそれぞれ 1 文字以上の読みを当てる。この当て方が 1 通りに決まるときだけ分け、
  決まらない文節や 64 文字を超える文節は分けない。`ヵ` と `ヶ` は読みが一つに決まらないので、かなとして
  扱わない。
- 表示は、引き継いだ応答のうち、現在の読みの先頭と一致する区切りを最も長く残せるもの（同じ長さなら
  新しいもの）を使う。残すのは、かなで終わる区切りか文節の末尾までとし、残りの読みはかなのまま続ける。
  漢字の並びの直後で切ると、送り仮名を落とした語（`書く` から `書`）になるので切らない。
  - 例: `か` → `蚊` の後に `き` を打つと、`かき` への応答が届くまで `蚊き` と表示する。
  - 例: `はなをみる` → `花を見る` から Backspace で `る` を消すと、応答が届くまで `花をみ` と表示する。
  - 例: `か` → `蚊`、`かき` → `柿` の後に Backspace で `き` を消すと、`蚊` と表示する。
- 残せる区切りがなければ読みをそのまま表示する。
- 残した部分の末尾に来る自動句読点（`docs/dynamic-punctuation-spec.md` §5.1）は外し、間にあるものは残す。
  末尾の句読点は次の応答が決め直す。句読点の挿入を求めた要求への応答で、読みと表層に一致する
  `segments[]` を持たないものは、末尾が自動句読点か区別できないので引き継がない。
- 現在の読みそのものへの応答（Backspace で読みが戻った場合を含む）は、ほかの応答より優先してその表層を
  表示する（引き継いだ応答では末尾の自動句読点を外す）。
- 未確定ローマ字は、表示ではそのままの文字で、Enter とカッコ補完のキーの確定では確定時の変換（`CommitAsIs` の flush）で
  並べる。表示で入力どおりに見せていた末尾だけを置き換え、変換済みとして見せていた部分は変えない。
  応答が未確定ローマ字ごと変換していて、置き換える末尾が表示に無いときは、読みを確定する。応答の末尾の文節で、
  その末尾の直前が英字のとき（「ほn」への「hon」）も、変換済みの語の一部とみなして同じにする。
- この表示中の Enter（`CommitAsIs`）、カッコ補完のキー、フォーカス喪失時の確定（`docs/tsf-deep-integration-spec.md`
  §4.3）は、表示している文字列を確定する。学習観測を送るのは、確定した文字列が現在の読みへの応答の
  表層であるときだけとする。引き継いだ応答から組み立てた表示は Host が返した変換ではないので、
  Backspace で読みが引き継いだ応答の読みに戻った場合も観測しない。表示中にライブ変換を OFF にしても、
  preedit を描き直すまでは表示している文字列を確定する。
- Enter、カッコ補完のキー、オフのキー、Unicode 入力の開始、フォーカス喪失などキーによらない確定（アプリが先に
  composition を終了した場合を含み、候補の選択中を除く。`docs/tsf-deep-integration-spec.md` §4.3）が確定する文字列は、
  次の順で最初に当てはまるものとする。
  アプリが preedit の書き込みを後回しにすると、画面が最新の読みや応答に追いつかないことがあるためである。
  1. ライブ変換が ON で、現在の読みへの応答を受けて、その描画を待っている間は、その応答の表層。
  2. 現在の読みを描いた文字列が画面にあれば、その文字列。ライブ変換の ON / OFF と、その後の切り替えにはよらない。
     読みを打ち直して描いた後は、同じ読みへの以前の応答があっても、描いた読みを確定する。
  3. 打ったキーがまだ描かれていなければ、次に描く文字列。打った文字を落とさないためである。Esc か Backspace で
     終えた入力の文字列が画面に残っていても、次の入力の確定には使わない。ただし、内蔵のローマ字テーブルで
     `numberRewriter` が ON のときは、Backspace で読みを空にして同じ読みを打つと以前の応答を再び表示するので、
     次に描く文字列はその応答の表層になる。
  - 1 の例外として、描画を待つ間にライブ変換を OFF にすると、画面にその応答と同じ表層が無い限り、カッコ補完の
    キーは読みを確定する。Enter とオフのキーは、`numberRewriter` が ON なら読みを、OFF なら届いた応答の表層を
    確定する。Unicode 入力の開始は、届いた応答の表層を確定する。キーによらない確定は、`numberRewriter` が ON で、
    内蔵のローマ字テーブルを使うか、カスタムローマ字テーブル（§5）に無いキー（Backspace など）を打った後なら
    読みを、ほかは届いた応答の表層を確定する。
- 候補の選択中に候補窓だけが閉じた後（別の context が重なった、フォーカス喪失の書き込みを拒まれた）は、Enter、
  オフのキー、カッコ補完のキー、キーによらない確定のどれでも、選択中の候補を確定する。アプリがその選択をまだ
  描いていないときと、ライブ変換を OFF にした後も同じとする。学習観測は候補窓の表示中と同じで、キーによる
  確定は送り、キーによらない確定は送らない。拒まれたフォーカス喪失の確定が確定待ちで残り、次のキーがそれを
  終えたときは、キーによらない確定として送らない。
  かな・英字・数字・記号・句読点を打つと、選択中の候補を確定してから、打った文字を次の入力として扱う（句読点の
  扱いは `docs/tsf-deep-integration-spec.md` §3.5.1）。core を通らない経路では、入力方式の設定を変えた後に打った文字も、
  候補窓の表示中と同じ規則（`docs/input-style-spec.md` §2）で読む。候補窓の表示中だけの例外（§1.2 の `0` と、一括変換で読みに
  足すカッコ）は当てはめない。
  この選択は、読みを変えるか、取り消すか、確定するか、新しい候補窓を開くと手放す。文節の伸縮中に、設定の切り替えで
  次のキーが core を離れたときも手放す。Space で次の候補窓を待つ間は選択を残し、その窓を開けないか、アプリが描画を
  拒んだときは、開く前の一覧と選択に戻す。
  一括変換でも同じとし、文節ごとに選んだ候補を確定する。応答待ちの間の Enter と Esc は
  `docs/romaji-batch-conversion-spec.md` §3 に従う。
- 現在の読みへの応答の表層を Enter か句読点キー（`docs/tsf-deep-integration-spec.md` §3.5.1）で確定したら、
  動的句読点と `numberRewriter` の設定によらず学習観測を 1 回送る。Enter と同じく確定するオフのキー
  （`docs/tsf-deep-integration-spec.md` §4.2）と Unicode 入力の開始（§6）でも送る。カッコ補完のキーによる
  確定では送らない。候補窓を開かずに確定した誤変換も学習の対象になる。
  応答に `segments[]` があれば文節ごとに観測し（`docs/dynamic-punctuation-spec.md` §7.4）、なければ読み全体と
  表層の 1 組を観測する。secure・private・学習不可の文脈での抑止は `docs/privacy-and-secure-input-spec.md` §5 に
  従う。`segments[]` を持たない応答のうち、次のものは観測しない。
  - 表層が読みと同じ応答。Host が変換できずに読みを返した場合を含み、読みのままの確定として扱う。
  - 句読点の挿入を求めた要求への応答。末尾が自動句読点か区別できない。
  - 英字を含む読みへの応答。未確定ローマ字や英単語の綴りをかなの学習に混ぜない。
  - `QueryCandidates` の先頭候補を表示した応答のうち、候補が、句読点キーで確定しても観測しないもの（TIP が
    作った候補、記号、絵文字、LLM、Host の代替候補、前方一致や補正による別の読みの候補）と、English タグか
    `segments` を持つもの。先頭候補を表示するのは、Host が `QueryLiveConversion` に対応しないときと、
    `numberRewriter` が ON のときである。
  - 表示した後に別の文字列を描いた応答。`numberRewriter` が ON のときに Backspace で読みが戻って同じ表層を
    表示しても、その読みへの新しい応答が届くまでは観測しない。
  - 表示した後に読みだけが補正されたもの（`docs/typo-correction-learning-spec.md` §5）。表層は補正前の読みの変換である。
- 句読点キーで第 1 候補と句読点を確定する経路（`docs/tsf-deep-integration-spec.md` §3.5.1）は、
  候補の表記を確定し、この表示を使わない。
- 引き継ぎは確定・Esc・secure 入力・フォーカスの移動で破棄し、次の入力へ持ち越さない。
  候補窓から Backspace で読みに戻ったときは同じ入力が続くので残す。ライブ変換 OFF では使わない。
- **legacy との差**: legacy は、Backspace の後のライブ変換の表示を必ず読み（ひらがな）に戻す
  （`SegmentsManager` のライブ変換の表示は、削除の後は常にひらがなを示す。次の挿入までの間、
  `lastOperation` が削除である間続く）。Windows 版は、上の規則で
  引き継いだ応答のうち現在の読みの先頭と一致する区切りを残し、現在の読みへの応答が届いたら差し替える。
  削除のたびに「変換済みの表記 → ひらがな → 新しい表記」と往復させないための差である。

### 2.4 キャンセル経路

- Esc: `ITfComposition::EndComposition` で composition 消去 + InputState=Idle
- Backspace: kana を 1 文字戻し、再度 `PostQueryLiveConversion`。応答までの表示は §2.3.1
- Secure 入力: M14 の Payload には secure フラグがないため、TIP は Host へ
  `QueryLiveConversion` を送らず、ローカルの kana を Preedit に保つ。
- 別のアプリへフォーカス移動: `OnEndEdit` で commit する

### 2.5 staleness check との併用

既存 M10 の `ipc_pending_id_` staleness check をそのまま利用。
QueryLiveConversion も同じ ID 空間。古い response は破棄。

確定（Enter）時は in-flight の QueryLiveConversion に `Cancel` を送ってから
`EndComposition`。

### 2.6 信頼度 4 段階の DisplayAttribute（M14 の横断項目）

Phase 5 は単一属性 `kInputAttributeGuid` で、`confidence` に応じた 4 段階の属性への拡張は M14 の横断項目である
（roadmap M14）。

#### 2.6.1 GUID 設計

`tsf-tip/src/DllMain.cpp` に 4 新規 GUID を追加する。

```cpp
// {AAB0...}: 高信頼ライブ変換結果 (score >= 0.9) — 黒・実線下線
constexpr GUID kLiveAttrConfidentGuid       = { 0xAAB0..., ... };
// {AAB1...}: 中信頼 (0.7..0.9) — 濃グレー・実線下線
constexpr GUID kLiveAttrLikelyGuid          = { 0xAAB1..., ... };
// {AAB2...}: 低信頼 (0.5..0.7) — 薄グレー・実線下線
constexpr GUID kLiveAttrUncertainGuid       = { 0xAAB2..., ... };
// {AAB3...}: 仮確定なし (< 0.5) — 既定下線（kInputAttributeGuid と同等）
constexpr GUID kLiveAttrTentativeGuid       = { 0xAAB3..., ... };
```

GUID 実値は着手時に `uuidgen` で確定し、本節に追記する。

#### 2.6.2 EnumDisplayAttributeInfo 拡張

`tsf-tip/src/DisplayAttribute.cpp`（M3 が実装する enumerator）に 4 新規エントリを追加する。
`ITfDisplayAttributeInfo::GetAttributeInfo` の返却内容は次のとおり。

| GUID | TF_DA_COLOR_TYPE | rgb | TF_DA_LINESTYLE | bAttr |
|---|---|---|---|---|
| Confident | RGB | 0x000000 | TF_LS_SOLID | TF_ATTR_INPUT |
| Likely | RGB | 0x404040 | TF_LS_SOLID | TF_ATTR_INPUT |
| Uncertain | RGB | 0x808080 | TF_LS_SOLID | TF_ATTR_INPUT |
| Tentative | RGB | 0xA0A0A0 | TF_LS_DOT | TF_ATTR_INPUT |

#### 2.6.3 段階分け閾値

| score | 段階 |
|---|---|
| ≥ 0.9 | Confident |
| 0.7 ≤ s < 0.9 | Likely |
| 0.5 ≤ s < 0.7 | Uncertain |
| < 0.5 | Tentative |

スコアは `QueryLiveConversionResponse.confidence`（0.0..1.0。§2.2）で受け取る。
Zenzai 多 pass 推論時は最良候補の対数尤度を 0..1 に正規化（softmax 温度 1.0、
top-2 候補との差を基準）する。

#### 2.6.4 文節単位の混在

文節（segment）ごとに異なる属性を割り当てる。`ITfRange` を文節境界で分割し、
`ITfProperty::SetValue` を文節ごとに呼ぶ。文節境界は `QueryLiveConversionResponse.segments[]` の
`start_char` / `end_char` / `score`（§2.2。`LiveSegment`）で受け取る。通常の要求の応答は、要求と違う読みから変換したとき（§2.2）を除いて `segments[]` を持たないので、持たない応答は表層全体を 1 文節として属性を決める。
通常の要求の `segments[]` に信頼度の `score` を載せる拡張は、この横断項目で行う。要求 ID は Envelope の `request_id` に置く。

## 3. 予測候補ウィンドウ (M15)

### 3.1 候補窓との関係

予測は、変換候補と同じ 1 枚の窓（`tsf-tip/src/CandidateWindow.cpp`）の **予測モード** で出す。
窓は一度に予測モードか候補モードのどちらか一方だけを出し、予測と変換候補は同時に出さない。
描き方と予測モードの行の構成は `docs/native-ui-spec.md` §4.1・§4.2 が定める。

2 つのモードは、表示の時機、寿命、操作が異なる。

- 時機: 予測モードは読み入力中（`Composing`）とライブ変換のプレビュー中（`Previewing`）、
  候補モードは Space などの後の `Selecting` に出す
- 寿命: 変換候補の表示中は予測を出さず、届いた予測の結果も捨てる（ライブ変換のプレビュー中は
  変換候補を出さないので、予測を出す）。Space などで候補窓を求めた時点で予測を消し、応答を待つ間は
  窓を出さない。応答を待つ間に届いた予測も出さない（DEV-1938）。Backspace などで候補選択から
  読み入力へ戻るときは、いったん窓を隠し、§3.3 の規則で予測を選び直す。予測を出せる時点で、
  窓は非表示から予測モードで現れる（フェードは `docs/native-ui-spec.md` §6.1 の規則どおり掛かる）
- 操作: 予測はキーで選択を動かさず、Tab・Shift+Tab とクリックで受理する（§3.4）。キーの判定に使う
  「予測を出している」は、予測モードの行を実際に表示していることを指す。予測モードの描画に失敗して
  窓を出せない間は、予測を持たないものとして扱い、Tab・Esc は予測窓が無いときと同じに処理する。
  候補は §1.2・§1.4 の選択と確定に従う

legacy（macOS）は予測と変換候補を別々の窓に描く。ライブ変換が OFF の打鍵中は、変換候補の窓に
先頭候補 1 件を番号なしで出す 1 行のプレビュー窓を開き、予測の窓をその右に並べる
（`azooKeyMacInputController.refreshPredictionWindow` の `positionPredictionWindowRightOfCandidateWindow`、
`SegmentsManager.getCurrentCandidateWindow` の `.composing`）。Windows 版はこのプレビュー窓を持たず
（`docs/macos-input-parity-audit-report.md` の P-14）、予測と変換候補を 1 枚の窓に統合して 2 つを並べない。
これらが legacy との差である。

### 3.2 配置アルゴリズム

予測モードの窓は次のように置く。窓は候補モードと共有するが、置き方は予測モードの規則に従う。

1. anchor = composition 全体の text extent（`ITfContextView::GetTextExt`）。アプリが返さない
   ときはキャレット矩形で代える
2. 窓の大きさを計算する（最大 5 件。行の寸法は候補モードと同じ。`docs/native-ui-spec.md` §4.2）
3. 配置候補:
   - composition 開始位置の下に配置: `x = anchor.left`, `y = anchor.bottom`
   - 下が画面外なら上に: `y = anchor.top - height`
   - 作業領域の外に出る分は内側へ寄せる
4. 候補モードと同じ anchor 点（anchor の左下）で対象モニタを判定し（§9.2）、矩形外チェック

打鍵で動く anchor の辺は、1 行に収まる composition では右辺だけである。左辺と上下辺から位置を
決めるので、composition の間、窓は打鍵ごとに動かない。候補モードも同じ anchor の矩形を受け、
同じ点（composition 開始位置の左下）を基準にする（§9.2）。Space の後に候補モードで出し直しても、基準は変わらない。
上へ置くときは両モードとも窓の下端を anchor の上辺にそろえる（窓の大きさが変わるので、上端の位置は変わりうる）。

次の場合、窓は打鍵に合わせて動く。

- アプリが text extent を返さず、キャレット矩形で代えるとき（キャレットに追従する）
- composition が折り返して複数行になったとき（左辺と下辺が変わった打鍵で 1 回動く）

作業領域が狭く、composition の下にも上にも収まらないときは、作業領域の内側へ寄せる。この
場合、窓は composition に重なる。縦書きの配置は扱わない。

### 3.3 キャッシュ

`InferenceEngine::QueryPredictions` の応答を TIP 側で 1 秒キャッシュ
（既存レガシーの挙動）。同じ context で連続呼び出しを抑制。

キャッシュキー: `(kana, leftSideContext_hash)`。Phase 5 では単純な hash map。

キャッシュに無い読みでも、直前に問い合わせた読みと同じで 1 秒以内なら問い合わせ直さない。
この抑止は、その問い合わせの応答か、応答を落としたときの再試行が残っていることを前提とする。
Esc などで予測を消すと、問い合わせも再試行も捨てるので、抑止も解く。直後に同じ読みを打てば
問い合わせ直す。

1 秒の期限は、同じ読みの連続呼び出しの抑制と、別の読みから戻ったときや候補窓を閉じた後の
表示し直しに使う。いま窓に出ている読みの結果は、元のキャッシュ項目が期限を過ぎた後に
入力の更新や candidates-ready の通知で評価し直しても、同じ読みと context のあいだは窓に残し、問い合わせ直さない。設定の変更と、応答を落としたときの
再試行は、表示中の窓に頼らず、上のキャッシュと問い合わせの規則で選び直す。

### 3.4 操作

本節と §1.4 のキー対応表、§3.6 の「予測窓」は、候補窓を予測モードで表示している状態を指す
（§3.1。描画に失敗して表示できていない間は含めない）。候補モードで表示している窓は含めない。

- Tab: 第一候補を受理（preedit に追記）
- Shift+Tab: 第二候補
- 候補窓の応答を待つ間（§1.2）の Tab・Shift+Tab は、TIP が消費して何もしない（予測を受理せず、アプリへも渡さず、窓が開いた後に再生もしない。DEV-1938）
- Esc: 入力中（preedit か romaji 保留がある）は予測窓を閉じて入力を取り消す（§1.2 の Cancel と同じ。
  1 回で終わる）。入力中でなく窓だけが残っている場合は窓を閉じるだけ（入力先のアプリで予測変換が
  有効（§3.6）なら次の入力更新で再表示）
- マウス左クリック: 該当候補を受理。5 件のどれでも受理できる

予測モードの 1 件目の行には Tab、2 件目の行には Shift+Tab の手掛かりを出す。3〜5 件目には
手掛かりを出さず、クリックだけで受理する。予測の行には番号も選択の強調も付けない。
読み入力中の数字キーは読みに入り、矢印キーはアプリへ渡るので（§1.4）、行の見た目がこれらの
キーで選べるように見えてはならない。手掛かりは表示だけであり、キーの意味は上の一覧から変えない。

### 3.5 IPC

予測は `QueryPredictions` を使う。payload の正典は `ipc/include/azookey/ipc/Payloads.h` の
`QueryPredictionsRequest` / `QueryPredictionsResponse`（wire key は `ipc/src/Payloads.cpp`）である。
本節は `docs/windows-tsf-host-architecture.md`「IPC メッセージ」の索引から参照され、フィールドの意味を定める。
要求 ID は Envelope の `request_id` に置く。wire key と C++ のメンバ名は、左文脈だけが異なる
（wire `leftSideContext`、C++ `left_side_context`）。

| フィールド | 意味 | 欠落時 |
|---|---|---|
| 要求 `kana` | 予測の起点にする読み | 必須 |
| 要求 `leftSideContext` | 左文脈（下記） | 必須 |
| 要求 `mode` | 予測の単位。§3.8 で `word \| phrase \| sentence` へ拡張する。Phase 5 では `word` のみ | 必須 |
| 要求 `app` | `docs/app-profile-spec.md` §3.1 の前面アプリ識別。予測には boost を掛けない（同 §7） | 識別なし |
| 要求 `secure` | 入力欄が secure か。Host は secure の要求に予測 0 件の成功応答を返す（`docs/privacy-and-secure-input-spec.md` §5.1.1） | secure とみなす。wire には `false` だけを載せる |
| 応答 `predictions[]` | 予測候補。各要素は既存の `CandidateField`（`tag` を含む） | 必須 |
| 応答 `ok` / `error` | `ok=false` のとき `error` に失敗理由を載せる | `ok=true` |

`leftSideContext` には、読みが変わったときの候補照会（Space の候補窓用の照会を含む）
またはライブ変換の照会が取得した左文脈
（`docs/privacy-and-secure-input-spec.md` §5.3 の行境界・上限・空文字列の規則）をそのまま使い、
予測のために文書を読み直さない。動的句読点の idle や確定前の照会し直しでは置き換えない。
確定・取消・フォーカス喪失で空に戻す。
§3.3 のキャッシュキーと、応答を表示する前の左文脈の照合（変わっていれば捨てる）も同じ値を使う。
private の入力でも左文脈を送る（予測は維持する。同 §3）。secure の入力では予測の照会そのものを出さない。

### 3.6 設定

`settings.predictionEnabled`（bool、default=true）。
OFF のときは候補窓の予測モードを出さない。候補窓は変換に使うので残す。

既定 ON は意図した legacy との差である。legacy の予測（`DebugPredictiveTyping`）は開発中の機能として既定
OFF で、Tab は予測を受理しない。Windows 版は既定 ON で、予測窓があるときの Tab で第 1 候補を受理する
（§3.4）。Microsoft IME も予測入力が既定 ON で、Tab で予測を選ぶ操作が近い。

アプリ別の `profilesByApp.<アプリ>.predictionEnabled`（`docs/app-profile-spec.md` §4.1）は、全体の値より優先する。
TIP は予測を照会する前と、届いた予測を表示する前に、入力先のアプリ（同 §3）について
同 §5 の解決順で値を決める。そのアプリに当たる層のどれもこのフィールドを持たなければ、全体の値に従う。
アプリ別の値は予測を出すかだけを決め、プライバシー判定が予測を禁じているときに許すことはない。

### 3.7 診断ログ

予測が窓に届くまでの経過は `AZOOKEY_LOG` の info ログ `prediction_state` で追える。
`reason` は止まった箇所または結果を表し、照会しない理由（`disabled` / `app_profile_disabled` / `not_allowed` /
`no_context` / `keyboard_closed` / `alphanumeric_mode` / `candidate_window` / `not_composing` /
`secure_input` / `thread_focus_lost`）、照会の経過（`queued` / `host_unsupported` / `response_dropped`）、
応答の破棄（`stale_reading` / `stale_context` / `stale_generation`）、
表示の結果（`no_acceptable_prediction` / `window_create_failed` / `window_show_failed` / `shown`。
1 秒キャッシュからの表示を含む）のいずれかをとる。
`disabled` は全体の `predictionEnabled` が、`app_profile_disabled` は入力先のアプリのプロファイル（§3.6）が予測を止めたことを表す。
`thread_focus_lost` は TIP のスレッドが UI のフォーカスを失っている間に照会しなかったことを表す（`docs/tsf-deep-integration-spec.md` §4.5）。
`window_create_failed` と `window_show_failed` は失敗した初期化・描画の段階 `stage` と `hresult` を持つ。
各 `reason` は composition ごとに 1 回だけ出し、打鍵ごとには出さない。
composition の開始と TIP の deactivate で記録済みの `reason` を戻すので、次の入力でも同じ `reason` を出す。
どの行も入力本文、予測候補、打鍵の回数を持たない。

### 3.8 予測モードの拡張と段落文脈（M15 の横断項目）

#### 3.8.1 `mode` の拡張

`QueryPredictionsRequest.mode`（§3.5）を次の 3 値に拡張する。wire の `mode` は文字列（`word` / `phrase` / `sentence`）で、次の enum は Host 内部の表現である。Phase 5 の Host が受けるのは `word` だけである。

```cpp
enum class PredictionMode : uint8_t {
    Word     = 0,   // 単語予測（既定）
    Phrase   = 1,   // フレーズ予測（〜10 文字）
    Sentence = 2,   // 文単位予測（〜50 文字、LLM 必須）
};
```

| mode | 候補長 | バックエンド | 想定用途 |
|---|---|---|---|
| Word | 1〜6 文字 | SimpleConverter 辞書 | 速いタイピング補助 |
| Phrase | 〜10 文字 | Zenzai 軽量 (1-pass) | 慣用句・連語 |
| Sentence | 〜50 文字 | Zenzai 多 pass / LLM | メール定型・コード |

トリガ:

- Word: 全 composition 中（常時）
- Phrase: composition の末尾が「。」「、」「\n」直後 or 段落頭
- Sentence: 確定直後 + `settings.sentenceCompletion == true`

#### 3.8.2 段落文脈

現在の `leftSideContext` は、`docs/privacy-and-secure-input-spec.md` §5.3 の規則（同じ行、最大 30 コードポイント）で
取得する。`Phrase` と `Sentence` を出すために直近 N=512 字の段落文脈へ拡張するときは、取得の上限を定める
同節と同時に改める。拡張後の取得は次の手順で行う。

1. `ITfContext::GetEnd` でカーソル位置を取得
2. `ITfRange::ShiftStart(read_cookie, -512, &shifted, nullptr)` で 512 字遡る
3. 段落境界（`\n` `。`）に当たったらそこで打ち切り
4. `GetText` で UTF-16 を取得し、UTF-8 に変換して Payload に含める

要求のフィールドは `kana` / `leftSideContext` / `mode` / `app` / `secure`（§3.5）のままで、段落文脈は
`leftSideContext` に載せる。`secure` の欠落は secure とみなす（`docs/privacy-and-secure-input-spec.md` §5.1.1）。
`app` の形は `docs/app-profile-spec.md` §3.1 に従う。同節のとおり、TIP は `QueryPredictions` には `app` を入れない。

### 3.9 ラベル付き候補（M15 の横断項目）

`Candidate` 構造体（`core/include/azookey/core/Candidate.h`。次は `tag` に関わるフィールドの抜粋）に `tag` を持つ。

```cpp
enum class CandidateTag : uint8_t {
    None        = 0,
    Polite      = 1,   // 敬語
    Casual      = 2,   // 砕け
    Technical   = 3,   // 専門用語/識別子
    English     = 4,
    Kaomoji     = 5,   // 顔文字
    Idiom       = 6,   // 慣用句
};

struct Candidate {
    std::string surface;
    std::string reading;
    double      score;
    CandidateTag tag;
};
```

候補 UI のアノテーション列に `[敬]` `[砕]` `[技]` 等の 2 文字バッジを表示する
（`CandidateWindow.cpp` の候補・予測の両モード共通）。

IPC: `CandidateField`（候補・予測の両 payload が使う）に `tag: uint8` フィールドを持つ（0 = None は省略）。

## 4. Magic Conversion / Replace Suggestion (M16)

> AI 変換バックエンド（`AiBackend` / OpenAI 互換 API 呼び出し）の契約は
> **`docs/ai-backend-spec.md` が正典**である。本節は TIP 側の挙動（トリガ、選択テキストの取得、
> プロンプト UI、結果の反映）を定め、IPC payload・`mode`→system-prompt マッピング・
> HTTP 経路・エラー/リトライ/タイムアウト・secure ゲート（M46）・API キー保存（M34）・
> ストリーミング境界・M58-C / X-3-3 との共有契約は同書に置く（§4.4・§4.5 はそのリンク）。

### 4.1 トリガ検出（ダブルタップ）

英数キーまたはかなキーを **0.5 秒（500ms）以内に 2 回押下** で起動する。間隔は legacy の
`doubleTapInterval`（0.5 秒）に合わせる。

- 英数キー: `VK_OEM_ATTN`（`VK_DBE_ALPHANUMERIC` と同じ 0xF0。`docs/tsf-deep-integration-spec.md` §3.1）。
  `VK_OEM_AUTO`（0xF3）は半角/全角キーの別名であり、英数キーではない。
- かなキー: ひらがなキー `VK_DBE_HIRAGANA`（0xF2）。

TIP は `TextService::OnKeyDown` で押下を判定する。同じキーを修飾キーなしで 500ms 以内に 2 回押したときだけを
ダブルタップとする。押しっぱなしのキーリピートは数えない。2 回の間に別のキーを押したら
数え直す。この別のキーは、`OnTestKeyDown` だけに届いてアプリへ渡したキーも含む。

キーリピートは lParam の bit 30（直前も押下）が立って届く。ただし日本語 106 キーボードのドライバは、英数キーと
かなキーのもう一方を押すまで key-up を送らないので、押し直しにも bit 30 が立つ。そこで bit 30 が立った押下は、
OS の「表示までの待ち時間」（`SPI_GETKEYBOARDDELAY`。約 250ms〜約 1 秒）と比べて次のように見分ける。
bit 30 が立たない押下の判定は、この設定によらない。

- **2 回目の押下**: 1 回目からの間隔が待ち時間より短ければ、ダブルタップの 2 回目とみなす。押しっぱなしの
  リピートは、待ち時間より前には始まらないためである。上の 500ms の上限も掛かる。

この見分けには、次の規則を加える。

- **間隔の余裕**: 2 回目とみなすのは、間隔が待ち時間の 8 割より短いときに限る（待ち時間の設定が短い順に
  200ms、400ms、500ms、500ms 未満）。実際の待ち時間はハードウェアで変わり、時刻の分解能も 10〜16ms あるので、
  待ち時間ちょうどで切ると最初のリピートを 2 回目と誤ることがある。
- **1 回目の押下**: 同じキーの直前の押下と、入力先がフォーカスを得た時刻のどちらからも、待ち時間に 250ms を
  足した時間が過ぎていれば、新しい 1 回目とみなす。押しっぱなしなら、その間にリピートが届いている。それより早い
  押下は、2 回目とみなせない限りリピートとして扱い、数えない。このため、このドライバではキーを普通に 1 回
  押した直後も、待ち時間に 250ms を足した時間が過ぎるまで、次のダブルタップが成立しないことがある。
- **リピートかもしれない 1 回目**: 次のどれかに当たる 1 回目は、押しっぱなしのリピートかもしれない。その後の
  bit 30 が立った 2 回目は、間隔がリピートの間隔（`SPI_GETKEYBOARDSPEED`）の 1.25 倍に 16ms を足した時間以上の
  ときに限る（最速の設定で 57ms）。リピートが遅い設定では、この下限が上限を超え、ダブルタップは成立しない。
  - bit 30 が立っている。メニューを開いている間のように、アプリがフォーカスを変えずにリピートを TIP へ
    渡さないと、その後のリピートが新しい 1 回目に見える。
  - bit 30 が立っていないが、直前の押下が同じ物理キー（lParam のスキャンコード）の別の仮想キーで、そこから
    待ち時間に 250ms を足した時間が過ぎていない。Shift とかなキーを押したまま Shift だけを離すと、仮想キーが
    `VK_DBE_KATAKANA` から `VK_DBE_HIRAGANA` に変わる。スキャンコードが 0 のキーは、同じ物理キーとみなさない。
  - bit 30 が立っていないが、入力先がフォーカスを得てから、待ち時間に 250ms を足した時間が過ぎていない。
    入力方式の有効化も、フォーカスを得たことに含む。
- **フィルターキー機能**: オンの間は、リピートの始まりを別の設定が決めるので、bit 30 が立った押下を数えない。

待ち時間、リピートの速さ、フィルターキー機能の状態のどれかを読めないとき、1 つのメッセージにまとめられたリピート
（lParam の繰り返し回数が 2 以上）、確定の再試行を待つ間に預かって後から処理する押下も、同じく bit 30 が立った
押下のダブルタップに数えない。
上限と比べる間隔は、1 回目のメッセージが積まれた時刻（`GetMessageTime`）から 2 回目を処理する時刻までで測る。
下限と比べる間隔は、1 回目を処理した時刻から 2 回目のメッセージが積まれた時刻までで測る。アプリの処理が遅れても、
押しっぱなしの間隔を上限より短く、または下限より長く見誤らないためである。

2 回目の押下も、そのキーの通常の効果は保つ。英数キーは 2 回のトグルで押す前のモードに戻る。ひらがなキーの
1 回目は `VK_IME_ON` と同じ効果（Off なら On、英数モードならひらがなへ。`docs/tsf-deep-integration-spec.md` §3.1）を
持ち、2 回目は変化を起こさない。そのうえで、次の条件をすべて満たすときに窓を開く。

- 読みの入力中でない（composition、読み、未確定のローマ字、確定の再試行がない）
- 設定 `llmMagicConversion` が true（既定 false。`settings/mvp-settings.schema.json`）
- Host が Handshake で capability `transform_selected_text` を告知している（`docs/ai-backend-spec.md` §4.1）
- 入力先が secure でなく、AI 候補生成と外部 AI が許可され、実効 backend が `openai`
  （`docs/privacy-and-secure-input-spec.md` §5）
- 選択テキストがある（§4.2）

条件を満たさなければ、キーの通常の効果だけが起きる（legacy の AI backend が off のときと同じ）。例外として、
案内だけの窓（§4.3）を出す場合が 3 つある。secure の入力先では、`llmMagicConversion` が true で Host が対応して
いれば出す。外部 AI への明示同意 `privacy.externalAiConsent`（`docs/ai-backend-spec.md` §14.2）だけが欠けている
ときは、同意があれば外部 AI が許可される状態（`normal`、または `custom` で AI 候補生成と外部 AI が有効）で、入力先が
secure でなく、アプリのプロファイルが外部 AI を止めておらず、プロファイルの `auto` を展開した backend（同意があれば実効
backend になる値。`docs/app-profile-spec.md` §4.2 の step 1）が `openai` で、`llmMagicConversion` が true で Host が
対応していれば出す。選択は読まないので、選択が無くても出す。`private` / `offline`、`custom` の外部 AI 無効、
プロファイルの `privacyMode = private`、展開した backend が `openai` でないこと、AI 候補生成の不許可（`custom` の
AI 候補生成無効、真偽値でない同意、欄の種類（`IS_PRIVATE` など）、アプリを解決できないことを含む）による不許可では
出さない（利用者が選んだ制限、または入力先の制限であり、同意を足しても送れないため）。長すぎる選択では、選択の長さのほかの条件をすべて満たすときに出す。ただし、TIP にキーが届かない入力先
（キーボードが無効の context。`docs/privacy-and-secure-input-spec.md` §4.3）ではダブルタップを数えないので、案内も出さない。
窓が開いている間のダブルタップは、もう一つの窓を開かない。

どちらのダブルタップも同じプロンプト窓（§4.3）を開き、初期プロンプトだけが違う（英数は「英語に翻訳」、
かなは「日本語に翻訳」。core の `PromptPreset`）。かなダブルタップを「言い換え」の別機能（Replace Suggestion）にはしない。
Replace Suggestion は、legacy では Ctrl+S（AI の提案）から入る状態であり、このダブルタップとは別である。Windows 版は
Ctrl+S を割り当てない（§1.4）。

> **英数ダブルタップで読みを半角英字で確定する枝は持たない（意図した legacy との差）**: legacy は選択が無く読みが
> あるとき、英数ダブルタップで読みを半角英字で確定する。Windows 版の英数キーはトグルであり、1 回目の押下で読みを
> 確定して英数モードになるので、2 回目の押下はこの枝に届かない。読みの半角英字の確定は F10 で行う
> （`docs/tsf-deep-integration-spec.md` §3.6）。

### 4.2 選択テキスト取得

TIP は窓を開くキーの処理の中で、同期の読み取り専用 EditSession で既定の選択を読む
（`tsf-tip/src/SelectedTextEditSession.cpp`）。再変換と違い、日本語を含まない選択も受け付け、空の選択を段落へ
広げない。選択が空なら窓を開かない。読むのは UTF-16 で 4096 単位までで、それを超える選択は切り詰めずに断り、
案内だけの窓を出す。secure の入力先と、外部 AI への明示同意だけが欠けているとき（§4.1）は選択を読まない。読んだ選択の範囲（`ITfRange`）と原文は、窓が閉じるまで
入力状態の外に保持する（窓へフォーカスが移ると入力状態は消えるため）。

### 4.3 プロンプト UI

Win32 のモードレスの窓で出す（`tsf-tip/src/PromptDialog.cpp`。`docs/native-ui-spec.md` §4.4）。窓は自分の
メッセージループを持たず、アプリのループで動く。キーの処理の中では開かず、候補窓へ送ったメッセージで、
キーの処理が返った後に開く（送れなければ開かない）。WinUI 3 への移行は Phase 7-M30。

窓は legacy と同じく 2 段である。利用者は指示を送って結果を確かめ、[適用] で選択に反映する。

```
+--------------------------------------------------+
| 指示                                             |
| [日本語に翻訳___________________________________] |
| 選択テキスト                                      |
| [Good morning.                                 ] |
| 結果                                             |
| [おはようございます。                            ] |
| （状態行: 変換中… / 失敗の案内）                   |
|                     [キャンセル] [ 変換 ] [ 適用 ] |
+--------------------------------------------------+
```

- 開いただけでは何も送らない（legacy は初期プロンプトがあると開いた直後に送る。外部への送信には明示同意が要る。`docs/ai-backend-spec.md` §14.2）。
  指示欄で Enter を押すか [変換] を押したときに送る。指示が空なら送らない。
- 入力先のアプリの `promptPrefix`（`docs/app-profile-spec.md` §4.1）は、窓を開くときに入力先のアプリで解決する。
  前置きは、指示と同じく両端の空白・タブ・改行（CR・LF）・全角空白を除いてから使う。除いた後が空でなければ、送る指示の
  先頭に付けて改行で区切り、空なら付けない。窓の指示欄には出さない。除いた後の前置き・改行・指示を合わせて 4096 バイトを
  超えるときは送らず、前置きと合わせると長すぎるという案内を出す。前置きだけで指示の入る余地が無いときは、設定の
  前置きが長すぎるという案内を出す（窓の中では直せないため）。前置きは、secure・同意・外部 AI 許可の判定（§4.1）の
  後に解決する。案内だけの窓と開かない場合には、前置きの長さによる案内を出さない。
- 送った後は指示欄を読み取り専用にし、[変換] と [適用] を押せなくする。待つ間も Esc と [キャンセル] は効く。
- 結果が届いたら結果欄に出す。この状態の Enter は [適用] になり、指示を直して [変換] で送り直せる。
- 失敗したときは選択を変えず、状態行に分類ごとの固定の案内を出す（`docs/ai-backend-spec.md` §7.5）。
  Host が安全モード（SafeMode）で断った場合は、secure とは別の案内を出す。
  TIP が応答を待つのは、Enter か [変換] を押した時点から `openAiTimeoutMs` に 5 秒を足した時間までとする。
  Host との再接続を待って要求をまだ Host へ書けていない間もこの期限で数え、過ぎたら要求を取り消して timeout の
  案内を出す。Host へ書けないまま期限を過ぎた要求は、窓が期限の 1 秒後に自分で取り消す。再接続した先の Host が
  capability `transform_selected_text` を告知していなければ送らず、応答なしの案内を出す。
  Host が使えない間（`docs/host-availability-spec.md` §8.3）は送らずに応答なしの案内を出すが、窓の要求の timeout や
  取り消しのために TIP が自分で接続を切った後の再接続の間は、再接続を待って送る。その再接続に失敗したときは、
  Host へ書けていない要求を期限を待たずに取り消し、応答なしの案内を出す。自分で切った後でない接続の失敗では、
  Host へ書けていない要求を取り消さず、上の期限まで待つ（その間に Host が戻れば送る）。
- Esc、[キャンセル]、閉じるボタン、窓が非アクティブになったとき、アプリの窓とともに破棄されたときは、送った要求を
  取り消して窓を閉じる。
  取り消した要求の応答と、待っていない `request_id` の応答は捨てる。
- 入力方式の切替（`Deactivate`）でも要求を取り消して窓を閉じる。指示欄に残る入力（読み、変換中の候補、未確定の
  ローマ字）は、アプリへも指示欄へも確定せず、学習にも使わない。Enter の確定を指示欄が拒み、確定待ちになっていた
  文字も、その確定の観測ごと捨てる。TIP は窓を壊す前に、文字を消して composition を
  終える。窓を壊した後の指示欄の context への書き込みは、フォーカスの戻ったアプリの欄へ届くためである。指示欄が
  編集を許さないときは composition を手放し、窓とともに終わるのに任せる。アプリの欄の入力と、アプリの欄から
  持ち越して指示欄にまだ出ていない入力は、`docs/tsf-deep-integration-spec.md` §4.3 のとおりに扱う。入力先の窓を
  TSF から取れず、どちらの欄の入力か判定できないときは、アプリの欄の入力として同節のとおりに確定する。
- secure の入力先、外部 AI への明示同意だけが欠けているとき（§4.1）、4096 単位を超える選択では、指示欄と選択欄を
  出さず、案内と [閉じる] だけの窓を出す。同意の案内は、設定アプリの「AI サービス」で OpenAI への送信をオンにすると
  使えることを伝える固定の文言にする（`docs/ai-backend-spec.md` §7.5）。
- 待つ間、Host への同じ接続の後続の要求は、Host の応答まで待たされる（`docs/ai-backend-spec.md` §4.1 の制約）。
  窓の中で読みを打ったときの候補の要求もこれに含まれる。

TIP のログは段階名と HRESULT だけを持ち、選択テキスト・指示・結果を出さない。

### 4.4 IPC

`TransformSelectedText` の Request / Response の payload は `docs/ai-backend-spec.md` §4.1 が正典である。
TIP は `ShowReplaceSuggestionPrompt`（§1.3）でプロンプト窓を開き、窓で送るときに選択テキスト（§4.2）と
プロンプト（§4.3）を Host へ送り、応答を §4.6 で反映する。

### 4.5 OpenAI API 呼び出し

Host の `AiBackend`（`inference-host/src/AiBackend.cpp`）が担う。エンドポイント、認証、モデル、
ストリーミングの境界、Windows 版で実装しない backend は `docs/ai-backend-spec.md` §1.2・§5・§10 が正典である。

### 4.6 結果反映

[適用] で窓を先に閉じ、アプリへフォーカスが戻ってから、保持した選択の範囲に結果を書く。書き込みは
アプリが今か後で許す読み書きの EditSession で行い（`TF_ES_ASYNCDONTCARE`）、composition を作らない。例外として、
校正ビューから TIP が選択した範囲と同じときだけ、`docs/proofread-view-spec.md` §2.6 の手順で書く。書く前に、
範囲の文字列が窓を開いたときの原文と同じかを照合し、違えば書かずに警告音を鳴らす。EditSession が許されない
ときも原文のままにする。置換は確定ではないので、学習の観測（`ObserveCommit`・`CommitCorrection`）を送らない。
core の `ReplaceSelectedText` はこの経路では使わない。

## 5. カスタムローマ字テーブル (M17)

### 5.1 TSV フォーマット

```
# 行頭 # はコメント
# 空行は無視
# 各行は <input>\t<output>\t<consume> （consume は省略可で default=全消費）
xa	ぁ
xi	ぃ
sha	しゃ
@@	@
```

仕様詳細：
- 文字コード: UTF-8（BOM 許容）
- セパレータ: タブ文字 `\t`
- `<input>`: ASCII 1〜8 文字
- `<input>` の ASCII 英字は大文字と小文字を区別する（M70）。打鍵の英字の大小は Shift の有無で決め、CapsLock の
  状態は見ない。
  - 打鍵の並びと大小まで一致する規則があれば、その規則に当たる。大文字を含む規則は、Shift 付きで打った英字にだけ当たる。
  - 大小まで一致する規則が無いときは、並びの英字をすべて小文字にした規則を引く。Shift 付きの英字は、大文字の規則が
    無ければ小文字の規則でかなになる。
  - 表が続けられるか（前方一致）の判定も、この順で行う。大小まで一致する前方一致があれば、小文字にした完全一致より
    先に、次の打鍵を待つ。例えば表に `KA` と `k` があり、未確定が Shift 付きの `K` なら、次の打鍵を待つ。続く打鍵が
    Shift 付きの `A` なら `KA` に当たり、それ以外なら `K` を `k` の規則で変換してから、続く打鍵を引き直す。
  - 小文字の前方一致が、大文字の 1 文字の規則より先に待たれる。表に `K` → ケー と `ka` → か があるとき、
    Shift 付きの `K` の次に `a` を打つと、最長一致で `ka` に当たり か になる（`K` の規則で ケー に変換して
    から `a` を引き直さない）。
  - 規則に当たらない英字は、小文字にして読みに残す。
  - 一括変換の蓄積中は raw 入力を小文字で持つ（`docs/inline-english-candidate-spec.md` §4.1 の `batch_raw_romaji`）ので、
    小文字の規則だけを引く。
  - 大文字の規則を持たない表の結果は、英字を小文字に正規化して引く場合と変わらない。
  - 外部挙動の変化（区別する読み込みのとき）: 大文字で書いた規則（`KA	か`）は、Shift なしの `ka` には当たらない。
    英字を小文字に正規化して表を引いていた版では、Shift の有無によらず当たっていた。
  - core の `CustomRomajiLoader::Parse` は、区別するかを引数 `case_sensitive_rules` で受ける。false（既定）は
    規則の英字を小文字に正規化し、Shift の有無によらず引く。TIP が Shift から大小を決めて `Feed` へ渡す経路は、
    true で読む。
- 記号・数字を含む規則は、通常入力と batch 入力の双方でキーの ASCII 文字を照合する。
  一致しない記号は従来の句読点・記号表示に従う。
- `<output>`: 任意 Unicode（UTF-16 で 8 code unit まで）
- `<consume>`: 整数 1〜len(input)。`<input>` の何文字を消費するか。
  省略時は `len(input)`。例: `nn\tん\t2`、`n\tん\t1`（n 単独入力時）
- 重複定義はファイル末尾の定義が勝つ
- パース失敗行は warning ログを残してスキップ

### 5.2 配置と検出

- 既定パス: `%LOCALAPPDATA%\azooKey\custom-romaji.tsv`
- 設定 `customRomajiTablePath` で上書き可
- 設定 `inputStyle == "custom"` のときのみロード

### 5.3 ホットリロード

`ReadDirectoryChangesW` で TSV のディレクトリを監視。
ファイル変更検出時は表を再読込し、新規入力からテーブルを差し替える。
各入力セッションは開始時の表を保持し、進行中の preedit は触らない。

### 5.4 内蔵テーブルとの関係

`inputStyle == "default"`：内蔵テーブルのみ
`inputStyle == "custom"`：**内蔵テーブルを差し替え**（マージしない）
`inputStyle == "azik"`：カスタム表と同じ表駆動の経路で変換し、本節のカスタム表の規則（`Feed` の特例を通らない、
`alt_readings` を送らない）を同じく当てる（`docs/input-style-spec.md` §5）。
`inputStyle` が `kanaJis` または `kanaUs` のときは、かな入力の表を使う（同 §4）。

内蔵テーブルは、レガシーが依存する AzooKeyKanaKanjiConverter の `defaultRomanToKanaMap`
（`legacy/Core/Package.swift` で固定した revision）と同じ表規則を持つ。小書き（`xtu`、`la` など）、
`wi`、`ve` などの拡張綴りもこれに含まれる。子音の重ね打ち（`kk` → `っk`）、`nn`、`n` の後に
子音が続く場合の「ん」は、表ではなく `RomajiKanaConverter::Feed` で処理し、レガシーと同一の
挙動は求めない。例えば `nn` の後に母音か `y` が続くと、`n` を次の音節へ持ち越す（`konnichiha` →
「こんにちは」）。レガシーの表は `nn` → 「ん」で 2 文字とも消費するので、`genninn` はレガシーでは
「げんいん」、Windows 版では「げんにん」になる。

未確定ローマ字が `n` か `nn` のときのアポストロフィ（`n'`、`nn'`）は、Mozc の慣習に合わせて「ん」で
区切り、アポストロフィを消費する（`gen'inn` → 「げんいん」、`kann'a` → 「かんあ」）。レガシーの表に
この規則は無い。前に `n` が無いアポストロフィは従来どおり文字として残る。カスタム表はこの処理を
通らない。キーの割り当ては `docs/tsf-deep-integration-spec.md` §3.5 が持つ。

この `nn` + 母音の曖昧さは、ローマ字の規則を変えずに変換の段階で解決する方針とする。その素材として、
`RomajiKanaConverter::AmbiguousReadings` は生ローマ字を受け取り、各 `nn` + 母音・`y` を
「ん」+ な行（既定）と「ん」+ あ行・や行の両方で読んだ読みの一覧を返す。

- 先頭は既定の読みである。
- 変える位置は先頭から 3 か所までとし、それより後ろは既定の読みに固定する。
- `nnn` + 母音（「ん」+ な行を明示した綴り）、`n'` / `nn'`（「ん」で区切ることを明示した綴り）と
  末尾の `nn` は、曖昧な位置に数えない。
- その位置だけを「ん」+ あ行・や行で読むと、未変換の英字の数が既定の読みと変わる位置（末尾の
  `nny`、`nnyi` など）は変えない。
- カスタム表は `Feed` の `nn` 処理を通らないので、読みは 1 つだけになる。

曖昧な位置は reading（かな）からは復元できないため、この関数は生ローマ字を入力に取る。

この一覧は、次の経路で変換窓の読みを選ぶのに使う。

- TIP は、打鍵した生ローマ字が今の読みを綴っている間だけ、先頭の曖昧な位置を変えた読みを 1 つ
  `alt_readings` として送る。生ローマ字そのものは送らない。カスタム表では送らない。
  - 送るのは変換窓の要求（Space）だけで、打鍵ごとの候補要求とライブ変換の要求には付けない。
    secure の要求にも付けない（secure では TIP が `corrected_reading` を捨てるため）。Host も
    secure の要求では比べない。
    曖昧な位置があるときの Space は、打鍵ごとの候補キャッシュではなく変換窓の要求で候補を得る。
- Host（`InferenceEngine::QueryAmbiguousCandidatesEx`）は、既定の読みと `alt_readings` の
  先頭の読みをそれぞれ変換する。M35 が既定の読みを補正したとき、既定の読みの変換が期限で
  打ち切られたとき、M63 の分割で変換する要求、先頭文節の要求（`docs/segment-editing-spec.md` §5.3）では
  比べない（2 回目の変換をしない）。
  - もう一方の読みは同じ打鍵の別の解釈なので、その照会では打ち間違い補正を掛けない。
  - 先に学習ストアの確定で決める。読みごとに、その読みの候補の表示文字列について
    `LearningStore::Score`（app ごとの行の減衰つき重みの合計）を引き、その最大値を比べる。
    どちらかの読みに確定があれば、もう一方の読みの最大値が既定の読みのものを上回るときだけ
    もう一方の読みを選び、同点は既定の読みにする。どちらにも確定が無いときだけ、次のモデルスコアで比べる。
    - もう一方の読みを選んだとき、両方の読みのモデルの候補があり、どちらの変換も期限で打ち切られて
      いなければ、モデルスコアで切り替えたときと同じ形で返す。それ以外は既定の読みの候補を
      すべて残し、もう一方の読みで確定のある候補をその読みのまま先頭へ移す。同じ表示文字列の
      候補は、もう一方の読みの 1 件にまとめる。`corrected_reading` は設定しない。
    - 先頭へ移した分だけ候補は増える。記号・絵文字の rewriter が有効なときは、rewriter の候補を
      足すときの上限で既定の読みの末尾の候補が落ちることがある。上限は広げない。
    - 確定は候補の読みで記録されるので、`san'in` と打って確定した「山陰」も さんいん の確定に
      数える。さんにん の確定が無いと、次の `sannin` では「山陰」が先頭になる。そこで「三人」を
      1 回確定すれば、新しいほうの確定が勝つか同点になり、既定の読みに戻る。
    - 学習ストアは、既存の reranker と同じく読み取るだけで、要求の `learning_allowed` を見ない。
      `learning_allowed` が止めるのは学習の書き込みである（`docs/privacy-and-secure-input-spec.md`
      §5.1.1）。secure の要求は比べないので、学習も引かない。この比較は読みも語もログに出さない。
  - モデルの候補が両方にあるとき、もう一方の読みの最良のモデルスコア（正規化 logprob）が
    既定の読みのものを一定の差（`kAmbiguousReadingModelMargin`）を超えて上回れば、もう一方の
    読みの候補を返し、`corrected_reading` でその読みを示す。差が小さいとき、どちらかの変換が
    期限で打ち切られたときは、既定の読みの候補を返す。
  - もう一方の読みに切り替えたときも、既定の読みの上位の候補（`kAmbiguousReadingTypedKept` 件）の
    うち表示文字列が重ならないものを、その読みのまま候補の後ろに足す。モデルのスコアは、意図と違う読みを選ぶことがある
    （`sennenn` の先頭が「千年」ではなく「遷延」、`tennin` の先頭が「転任」ではなく「転院」に
    なる）。そのときも、既定の読みの語は変換窓から選べる。
  - モデルが無いとき（fallback converter だけのとき）は、学習ストアの確定が無ければ選ばない。既定の読みの候補の後ろに、
    もう一方の読みの辞書候補のうち表示文字列が重ならないものを、その読みのまま足す。どちらの読みも、読み全体が語
    （辞書層、ユーザー辞書、確定した自動語の完全一致）でないときは、もう一方の読みのラティスの経路の上位
    `kAmbiguousReadingLatticePaths` 件（`docs/lattice-conversion-spec.md` §3.2 の段階 1）も辞書候補として足す
    （`naibugenninn` の「内部原因」）。どちらかの読みが語のときは経路を足さない。既定の読みが語なら（`konnichiha` の
    「今日は」）、もう一方の読みの経路は区切りの推測（こんいちは の「紺一は」）に留まり、もう一方の読みが語なら
    （`genninn` の「原因」）、その語が経路の代わりになる。モデルがあっても、もう一方の読みの変換がモデルから落ちた
    とき（劣化、期限、例外）は、段階 1 の規則でその読みに経路が付き、モデルのスコアが無いので同じように足す。
- TIP は、送った `alt_readings` に含まれる `corrected_reading` を M35 の補正とは区別する。
  候補の読みには使うが、preedit のかなと入力状態は書き換えない。この差し替えは打ち間違い学習の
  観測にならない。もう一方の読みの候補を確定したときの学習の観測と undo の組は、その候補の読み
  （`genninn` で「原因」なら げんいん → 原因）で記録する。M35 の補正読みで確定したときに、補正読みで
  記録するのと同じ扱いである。
- ライブ変換では比べない。ライブ変換の表示は既定の読みの変換になり、Space の変換窓で直る。
- 打鍵中のかな preedit は既定の読みのままである。`genninn` の preedit は「げんにん」と表示され、
  ひらがなのまま確定すると「げんにん」になる。「げんいん」側が効くのは変換窓の候補とその確定である。

カスタム TSV が存在しない、読み込めない、または有効な規則が 0 件のときは
内蔵テーブルを使う。

カスタム表（`inputStyle == "custom"`）は、`RomajiKanaConverter::Feed` が内蔵表に対して行う処理を
通らない（`Feed` は `custom_table_` があると `ConvertCustomPending` だけで返す）。

- 打鍵した英字は、§5.1 の大文字と小文字の規則で表を引く。上流（AzooKeyKanaKanjiConverter）の表は大文字と
  小文字を別の規則として書く（かな入力の表は `q` と `Q` を両方持つ）。Windows 版のカスタム表も、Shift 付きの
  英字に別の規則を書ける。
- 子音の重ね打ちによる促音、`nn` と `n` の処理、`-` の長音符への変換、`n'` の処理は適用しない。
  これらが要るときは、規則を表に書く。

レガシー macOS 版が「差し替え」方式なのでそれを踏襲。マージ方式は混乱しやすい。
ユーザーが既定 + α を望む場合は内蔵テーブルを書き出して編集するスクリプトを
別途用意する（Phase 7 設定アプリで実装）。

## 6. Unicode 入力モード (M18-1)

### 6.1 起動と終了

- 起動: Ctrl+Shift+U （Composing でなくても可）
- 入力受理: `[0-9a-fA-F]` を最大 8 桁
- 終了:
  - Enter: hex → コードポイント → UTF-16 サロゲートペアで commit
  - Esc: キャンセル
  - 非 hex キー: 直前の hex を確定して通常入力へ移行

legacy との差: legacy は Space を確定として扱いアプリへ渡さず、hex 以外のキーは消費して Unicode 入力を
続ける。範囲外のコードポイントは何も入力せずに閉じる（beep しない）。Windows 版は Space も非 hex キーの
一つとして確定し、その後は Idle の Space と同じく `fullWidthSpace` に従う（既定では全角空白を入れ、アプリへは
渡さない。`docs/tsf-deep-integration-spec.md` §3.7）。範囲外は beep して取り消す（§6.3）。

### 6.2 表示

Preedit に `U+XXXX` 形式で表示（例: 入力中 `30A1` なら `U+30A1`）。
DisplayAttribute は通常の入力下線。

### 6.3 範囲チェック

- `0x0` ～ `0x10FFFF`
- サロゲート領域 `0xD800`〜`0xDFFF` は拒否（beep）
- それ以外は `wchar_t[2]` でサロゲートペアを生成

### 6.4 実装の配置

hex バッファと範囲チェックは `core::InputState` の Unicode 入力状態（`HandleUnicodeInput`）が持ち、
確定は UTF-8 の `ReplaceMarkedText` と `CommitMarkedText` で出す。サロゲートペアは TIP が
UTF-8 を UTF-16 へ変換するときに生じる。範囲外の beep は `PlayBeep` の `ClientAction` であり、
TIP は `MessageBeep(MB_OK)` で鳴らす。

TIP は Unicode 入力状態の間、キーを状態 `UnicodeInput` として第 1 層へ渡し、hex 数字（Shift なしの主キーと
テンキー、A〜F）をキーボード配列によらずコードポイントにして core へ渡す。Shift+数字は hex 数字ではなく、
入力された記号として §6.1 の非 hex キーに当たる。Unicode 入力のキーは数値リライターや一括変換が
有効でも TIP 側の前処理を通さない。Ctrl+Shift+U で入れるのは、読みが無いときと、core が持つ読みや
候補ウィンドウがあるときである。絵文字検索・カッコペア・一括変換の蓄積など TIP が持つ composition の
途中では入らず、キーはアプリへ渡す。

hex 数字・Backspace・Enter・Esc 以外のキー（core が割り当てない Space や矢印も含む）は、TIP がキーを
分類する前に Unicode 入力を終える。値がスカラー値なら確定し、空なら取り消し、範囲外なら beep して取り消す。
その後のキーは Idle から押したときと同じに扱う。Idle で素通しするキーはアプリへ渡し、一括変換や数値
リライターが有効なら、その前処理を通る。TSF は `OnTestKeyDown` が食わないキーを `OnKeyDown` へ渡さないため、
この終了は `OnTestKeyDown` で行う。

core の 1 回の結果が確定（`CommitMarkedText` と続く `ObserveCommit`）の後に新しい marked text を出すことがある
（読みや候補ウィンドウからの Ctrl+Shift+U）。TIP は確定する文字列と学習観測を確定の時点で固定し、
後続の操作は確定の後の preedit として適用する。

## 7. 学習忘却 (M18-2)

### 7.1 トリガ

- Ctrl+Shift+Backspace: 直前の commit を忘却
- 設定アプリ（Phase 7）から指定エントリを削除

legacy との差: legacy の忘却は Ctrl+Delete（Backspace）で、候補選択中に選択中の候補の記憶を消す
（`SegmentsManager.forgetMemory`）。読み入力中の忘却は何もしない。Windows 版は、キーを
Ctrl+Shift+Backspace とし、入力していないときだけ働いて直近に確定した組を消す（§7.2）。
読み入力中と候補選択中は、TIP がこのキーを消費して何もしない（アプリの単語削除へ渡さない。§1.4）。
確定前の候補を忘れさせるキーは無い。
Shift の無い Ctrl+Backspace は忘却ではなく、確定の直後の確定の取り消しである（`docs/commit-undo-spec.md`）。

### 7.2 API

`learning/include/azookey/learning/LearningStore.h`:

```cpp
class LearningStore {
public:
    // 組の全 app 行の weight と回数を 0 にする。行が無ければ false
    bool Forget(const std::string& reading, const std::string& surface);
    size_t size() const;
};
```

- `Forget(reading, surface)`: 組の weight と回数（`user-learning-enhancement-spec.md` §3.2）を
  0 にする。同じ組を再 commit すると初回として扱う。`Score()` は 0 を返し、前方一致にも出ない。
- **直近 commit の忘却**: Ctrl+Shift+Backspace は直近 commit の組の weight を 0 にする。
  `Observe` の逆操作（weight から 1 回分を引くこと）ではない。
  Host は複数の TIP から確定を受けるため、「直近」は TIP ごとに決まる。
  そこで TIP は、直近の確定が学習観測を送った確定であるときだけ、その `(reading, surface)` の組を保持する。
  Ctrl+Shift+Backspace では、その組を `ForgetLearningEntry`（`learning-data-management-spec.md` §4.2）で
  Host へ送り、組を捨てる。補正の語の確定の組は、Host が露出トレースを除いて補正後の読みの組に読み替えて忘れる
  （`docs/typo-correction-learning-spec.md` §12.9.1）。
  確定（候補・読み・Unicode 入力・カッコ挿入・再変換）のたびに保持した組を捨て、学習観測を送ったときだけ
  保持し直す。確定の取り消し（`docs/commit-undo-spec.md` §7）でも、保持した組を捨てる。したがって学習観測を送らなかった確定（`learning_allowed` が false の確定を含む）の後は
  忘却の対象が無く、それより前の組へは遡らない。対象が無いとき Ctrl+Shift+Backspace はアプリへ渡す。
  保持した組はフォーカスを跨がない。フォーカスの移動、context の push / pop、Deactivate で捨てる。
  secure の文脈では `ForgetLearningEntry` を送らず、組だけを捨てる（M46 の学習系メッセージと同じ扱い）。
  このとき忘却の対象は無いので、Ctrl+Shift+Backspace はアプリへ渡す。
  English タグの組は保持しない。組の形式で指定できるのはかなチャネルだけだからである。
  `LearningStore` は直近の commit を持たず、`ForgetMostRecent` は置かない。
- 変換器の学習バケットと自動単語登録（M36-A）への観測は取り消さない。

### 7.3 永続化

`Forget` した組は次の保存で学習ファイルから除く
（`learning-data-management-spec.md` §4.2）。ファイルロックは既存の `Save()` フローに従う。

## 8. デバッグウィンドウ (M18-3)

### 8.1 起動と表示

- 起動: F10（トグル）。**Debug ビルド（`_DEBUG`）だけ**で有効にする。F10 は多くのアプリでメニューバーを
  開くキーであり、製品ビルドが取るとアプリの F10 が使えなくなるためである。製品ビルドでは preserved key を
  登録せず、読みが無いときは `OnKeyDown` でも F10 を食わずにアプリへ渡す。
  F10 は `WM_SYSKEYDOWN` として届き、キーイベントシンクに来ないホストがあるため、
  TIP は F10 を TSF の preserved key としても登録する。登録できたときは preserved key の通知だけで切り替え、
  `OnKeyDown` は F10 を食うだけにして 1 回の押下で 2 回切り替えない。読みがある間の F10 は、どちらのビルドでも
  デバッグ窓に使わず字種指定確定にする（preserved key の通知は食わずにキーイベントシンクへ渡す。
  `docs/tsf-deep-integration-spec.md` §3.6）。IME が閉じているとき、英数モード、
  アプリがキーボード入力を無効にした文脈では、どちらの経路でも F10 をアプリへ渡す
- ウィンドウ: `WS_POPUP`（枠は描画で付ける）、半透明、サイズ 600×400。初回の表示で UI スレッドに作る
- 内容:
  - 直近 50 件の IPC ログ（QueryCandidates / QueryLiveConversion /
    QueryPredictions の req_id, kana, 応答候補上位 3 件, latency_ms）
  - InputState の遷移ログ
  - staleness で破棄された応答の表示

### 8.2 実装

- TIP プロセス内で circular buffer に保持（`tsf-tip/src/DebugLogBuffer.cpp`。
  IPC ログと状態遷移ログをそれぞれ直近 50 件。Windows API に依存しない）
- `WM_PAINT` で `RenderingEngine` により描画（`tsf-tip/src/DebugWindow.cpp`。`native-ui-spec.md` §4.3）
- ログ取得は `OutputDebugString` と二重出力（既存の DebugView 経路も維持）。
  二重出力するのは §8.3 のゲートを通した後の行だけである

### 8.3 セキュリティ

- 入力中のキー押下や preedit 文字は表示しない（デバッグ窓に出さない）
- 表示してよい本文は Reading と候補テキストだけ。Magic Conversion のプロンプトは表示しない
- Reading と候補テキストも、M41 の本文ログゲート（`core::BodyLoggingAllowed`。
  `observability-spec.md` の本文ログ規則）が開いているときだけ表示する。
  ゲートは Debug ビルド、`AZOOKEY_LOG_BODY=1`、非 secure、詳細ログ許可のすべてを要する。
- ゲートが閉じているときは本文を `<redacted len=N>`（N はコードポイント数）に置き換える。
  ゲートの判定はログを記録する時点で行い、閉じていれば本文を保持しない。
  後でゲートが開いても、secure 中の本文は表示されない。
  記録時の判定には、そのリクエストを出したときのプライバシー判定（secure と詳細ログ許可）を使う。
  描画時の判定には、直近のプライバシー判定を使う。
- 本節はデバッグ窓の表示だけを定める。ログの `tip_state` が preedit を書く条件は `observability-spec.md` §7.2 と §7.6 に従う。

## 9. マルチディスプレイ / カーソル追従 (M19)

### 9.1 キャレット矩形取得

優先順:

1. `ITfContextView::GetTextExt(range, &rect, &clipped)` を使う
2. `S_OK` でも `rect` が空の場合、`GetGUIThreadInfo` で `gti.rcCaret` を取得
3. それも失敗（rcCaret が 0,0,0,0）の場合、`GetPhysicalCursorPos` を `pt` として 1×16 論理 px の矩形を仮定

(2) は Chromium / Electron アプリで必要。(3) は最終フォールバック。

### 9.2 モニタ判定

キャレットの解決（§9.1、§9.3）とモニタ作業領域の解決は `tsf-tip/src/CaretRectResolver.cpp` が持つ。
Win32 API は関数ポインタの組（`CaretWin32Api`、`MonitorWin32Api`）で受け取り、テストでは偽物に差し替える。

```cpp
MonitorWorkArea m = ResolveMonitorWorkArea(DefaultMonitorWin32Api(), point);
// MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST) のモニタの rcWork（タスクバー除外）。
// GetMonitorInfo が失敗したときは仮想スクリーン全体を使う。
```

候補ウィンドウ（予測モードと候補モードの 1 枚の窓。§3.1）と、その詳細ポップアップはこの解決を通す。

モニタを選ぶ点は次のとおりである。

- 候補ウィンドウ: anchor 点。両モードで同じ点を使う。anchor 点は composition 全体の text extent
  （`ITfContextView::GetTextExt`）の左下で、アプリが返さないときはキャレット矩形の左下で代える。
  再変換の候補一覧では、再変換の範囲の text extent の左下を anchor 点とする。範囲は候補一覧を作る読み取り session の中で測る。
  アプリが返さないとき（失敗、空の矩形、`TS_E_NOLAYOUT`）は §9.1 の (2)、(3) で代える。
  前の composition で測った点は、別の位置を指すので使わない。
- 詳細ポップアップ: 候補ウィンドウの矩形の中心。

候補ウィンドウは作業領域内に収まるよう配置する。
配置の計算は Win32 を呼ばない純粋関数（`CandidateWindow::ComputePlacement`、`CandidateWindow::ComputeDetailsPlacement`）とする。予測モードも `CandidateWindow::ComputePlacement` を使う。

- 候補ウィンドウは両モードとも anchor の矩形（composition 全体の text extent。返さないときは anchor 点から上へ
  16 論理 px のキャレット矩形。再変換の候補一覧では範囲の text extent）を基準に、その左下の下に開く。下端からはみ出すときは
  窓の下端を矩形の上辺にそろえて上へ反転し、右端からはみ出す分は内側へ寄せる。幅は作業領域の幅を上限とする（§3.2）。
- 候補モードの描く行数は、1 ページ（§1.4「候補のページ」）の行を上限に、矩形の下辺から下の空きと、上辺から上の空きの広い方に収め、
  反転した窓を作業領域の上端へ寄せない。1 行まで減らしても収まらないときに重なることは `docs/native-ui-spec.md` §4.1 が定める。

### 9.3 DPI 対応（Phase 6-B M26 と分担）

候補ウィンドウは、`WS_POPUP` の生成時と表示位置の計測、配置時に、スレッドの DPI awareness
context を `DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2` に切り替える。
各処理の完了後は、元の context へ戻す。

`ITfContextView::GetTextExt` から得た screen 座標は、`ITfContextView::GetWnd` の文書 HWND を
`LogicalToPhysicalPointForPerMonitorDPI` に渡して物理 screen 座標へ正規化してからキャッシュする。
これにより、DPI 非対応または system-DPI-aware のホストと PMv2 の候補ウィンドウで
キャレット座標の取得から `SetWindowPos` まで物理 screen 座標系を一致させる。
文書 HWND がない windowless context、または変換 API が失敗した場合は、
利用可能な `GetTextExt` 座標を保持する。

`GetGUIThreadInfo` の `rcCaret` は `hwndCaret` 基準の論理 client 座標として扱う。
`ClientToScreen` で screen 座標へ変換した後、同じ `hwndCaret` を
`LogicalToPhysicalPointForPerMonitorDPI` に渡して物理座標へ正規化する。
変換 API が失敗した場合は、`ClientToScreen` で得た座標を保持する。
最終フォールバックでは、参照 HWND を推測せず `GetPhysicalCursorPos` から物理 screen 座標を直接取得する。
キャレット高の 16 論理 px は、カーソル位置のモニター拡大率を使って物理 px へ換算する。
拡大率を取得できない場合は、16 物理 px を使う。
候補ウィンドウ（両モード）が `GetTextExt` の矩形を得られずに anchor 点から矩形を作るときも、同じ換算でキャレット高を決める。

候補ウィンドウは `WM_DPICHANGED` と表示先モニタの DPI に応じて、
配置範囲、行高、余白、フォントを更新する。

## 10. テスト戦略

| テスト | 場所 | 内容 |
|---|---|---|
| UserAction VK マッピング | `tsf-tip/tests/keymap_test.cpp` | Windows 限定。テーブル全エントリ |
| InputState 遷移 | `core/tests/input_state_test.cpp` | 全状態 × 全 UserAction の遷移網羅 |
| ライブ変換 IPC | `ipc/tests/payloads_test.cpp` | `QueryLiveConversion` の build/parse |
| カスタムローマ字 TSV | `core/tests/custom_romaji_test.cpp` | パース、重複、コメント、不正行 |
| LearningStore::Forget | `learning/tests/learning_store_v2_test.cpp` | Forget 後の Score=0、保存で行が除かれること、再観測が初回扱いになること |
| Unicode 入力 | `core/tests/input_state_test.cpp` | 範囲チェック、桁数上限、`30A1` の確定 |
| 候補ウィンドウのレイアウト、DPI 換算、配置 | `tsf-tip/tests/candidate_window_dpi_test.cpp` | Windows 限定。行高・余白・最大幅の DPI 換算、作業領域内への配置と上への反転、上下の空きの広い方に収める行数で composition に重ならないこと、負座標のモニタ（§9.2） |
| キャレット座標の取得と正規化 | `tsf-tip/tests/caret_position_test.cpp` | Windows 限定。物理 screen 座標への正規化とフォールバック段位（§9.3）、モニタ作業領域の解決と仮想スクリーンへの fallback（§9.2） |
| 予測候補ウィンドウ配置（§3.2） | `tsf-tip/tests/candidate_window_dpi_test.cpp`（`CandidateWindowPredictionTest`） | Windows 限定。予測モードで anchor の左下の下への配置と、下が溢れるときの上への反転、両モードが同じ anchor 点でモニタを選ぶこと、`WM_DPICHANGED` での測り直し |

## 11. 参照

- 旧 macOS 実装：`legacy/azooKeyMac/InputController/azooKeyMacInputController.swift`
- 入力状態機械：`legacy/Core/Sources/Core/InputUtils/InputState.swift`
- UserAction：`legacy/Core/Sources/Core/InputUtils/Actions/UserAction.swift`
- カスタムテーブル：`legacy/Core/Sources/Core/Configs/CustomInputTableStore.swift`
- AI バックエンド：`legacy/Core/Sources/Core/MagicConversion/AIBackend.swift`
- ウィンドウ配置：`legacy/Core/Sources/Core/Windows/WindowPositioning.swift`
- 横断リッチ化：§2.6・§3.8・§3.9、`docs/copilot-pc-backend-spec.md` §11（各項の対応は `docs/rich-features-spec.md` の転送表）
- macOS 版との入力体験の差の監査記録：`docs/macos-input-parity-audit-report.md`（本書の節を
  指摘ごとに参照する。指摘への結論は本書へ書く）
- karukan-im との突き合わせの詳細：`docs/karukan-comparison-report.md` 付録 2（§1.6 の根拠）

## 12. UI-less / `pbShow` アプリ互換チェック（M5・実機 Win11）

計測手順・対象アプリ・合格条件は `compat-test/m5_uiless_pbshow_checklist.md` が定める。
アプリ互換チェックリストは `docs/diagnostics-compat-spec.md` §13 と `compat-test/` に置く。
