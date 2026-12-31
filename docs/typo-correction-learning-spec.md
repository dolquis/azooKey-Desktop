---
kind: spec
milestones: [M35, M55]
canonical_for: ["v1 基本タイプミス学習", "v2 統合補正エンジン"]
---

# 個人タイプミス学習・自動修正 仕様（Typo Correction Learning）

本書は「ユーザー自身がよくする打ち間違い（タイプミス）を学習し、同じタイプミスを
したときに正しい入力へ変換・提示する」機能の仕様を定める。対象は **Windows 版
（C++ 移植: `core/` `learning/` `ipc/` `inference-host/` `tsf-tip/`）** のみ。
macOS 版 `legacy/` は対象外。

関連: `docs/ai-backend-spec.md` §4.3（Post-Commit Lint）、
      `docs/user-learning-enhancement-spec.md` §4.2（訂正の学習）、
      `docs/conversion-quality-benchmark-spec.md`（M52）、
      `docs/user-learning-enhancement-spec.md`（M54）、
      `docs/privacy-and-secure-input-spec.md`（M46）。

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§11 | M35（v1: 基本タイプミス学習） |
| §12 | M55（v2: 統合補正エンジン） |
| §12.4.6 | M17（`FuzzyMatch`。M17 の横断項目） |

§12 は M55 の追補章で、v1 の機能を発展させ、ReadingHypothesis 経由で CandidateGenerator 前段に
補正を組み込む統合エンジンに昇格する。v1 の `wrong_reading → correct_reading`
ペア学習は v2 でも下位互換として維持する。

## 1. 背景と目的

- 既存の `DebugTypoCorrection`（macOS 版）は HuggingFace 配布の汎用 n-gram 言語
  モデル（`input_n5_lm_v1`）による確率的なタイプミス補正であり、**ユーザー個人の
  打鍵の癖は学習しない**。
- 本機能は、ユーザー個人が繰り返す特定のタイプミス（例: 「こんにちは」を
  「こんちには」と打つ転置ミス）を観測・蓄積し、しきい値を超えた頻出パターンを
  変換時に補正する。
- 汎用 LM 補正と独立した機能であり、併用可能。

## 2. 用語と学習単位

- **学習単位はかな読み（reading）**。ローマ字入力のミスは結果的に誤ったかな読みに
  なるため、`wrong_reading(かな) → correct_reading(かな)` のペアで学習する。
  変換器（SimpleConverter / Zenzai）に非依存で、IPC が既に `reading` を扱うため
  実装が素直。
- **頻度カウント方式**。`LearningStore` の時間減衰つき重みとは別の永続化を持つ。

## 3. 動作モード

設定 `typoCorrectionMode`（3 値）で切り替える。M55 の `typoCorrection.mode`（§12.14）があればそちらを使い、
v2 の 4 モードと本表の 3 値の対応は §12.14 の「engine への反映」が定める。

| 値 | 学習 | 適用 |
|---|---|---|
| `off` | しない | しない |
| `suggest`（既定） | する | 補正後読みの変換結果を `typo-correction` マーク付きで候補リスト先頭付近に注入。元の読みの候補も残す。 |
| `auto_replace` | する | 補正後読みのみで変換し、preedit のかなも補正後へ置換。 |

- 実効値の経路は `settings.json` の `typoCorrection.mode` と `typoCorrectionMode` とする（§8・§12.14）。host の
  `SettingsStore` が読み、`ApplyRuntimeSettingsToEngineConfig` が
  `EngineConfig::typo_correction_mode` へ反映する。TIP は設定を参照しない。
- `off` の最終ゲートは host 側。TIP は検出した観測を緩く送り、蓄積・適用の
  可否は host が判定する（TIP に設定プラミングを持ち込まない）。

## 4. 検出（TIP: `tsf-tip/`）

タイプミスの「検出」は TIP 側で行い、観測を `ObserveTypo`（fire-and-forget）で
host に送る。検出トリガは 2 種。

### 4-1. 未確定中の backspace 訂正

確定前に backspace でかな読みを消して打ち直したケース。

- `TextService` がかなを削除するキー処理に成功したとき、削除前の全かな読みを
  `TypoCorrectionTracker::BeforeBackspace` へ渡す。保留ローマ字だけを削除した場合は
  このトリガを発火させない。訂正中でなければ削除前の読みをスナップショットする。
- 連続 backspace ではスナップショットを更新しない（burst の最初の状態を保持）。
- core の確定アクション、`CommitSelected`、`CommitPreeditAsIs` は最終かな読みと
  tracker を保留する。`EditSession::DoEditSession` で本文の確定に成功した後、
  `TypoCorrectionTracker::Commit` が §6 のフィルタを満たすペアを返せば
  `ObserveTypo` を送る。要求の受理だけ、書込み失敗、アプリによる本文の置換では送らない。
  確定 callback は既存の edit cookie で入力先の privacy を再評価し、再試行や
  遅延実行の間に学習不可へ変わった観測を失効させる。
- 部分確定（M66、`docs/segment-editing-spec.md` §8）では tracker と保留中の確定を捨て、`ObserveTypo` を送らない。その後に残りの読みを確定したときも、部分確定の前の訂正の組は送らない。

### 4-2. 確定直後の打ち直し

確定したテキストを直後に backspace で消し、別入力をやり直したケース。

- 確定成功時に tracker が最終かな読みを保存し、最初の 1 キーの判定窓を開く。
- `TypoCorrectionTracker::BeginKey` は確定直後の **最初のキーが Ctrl / Alt / Win を伴わない VK_BACK** かつ
  preedit が空（= 確定済みテキストを消す方向）のとき、保存した読みを訂正前の読みとする。
  以降の打ち直し→確定で §4-1 と同じ比較ロジックが発火する。
- アプリへ渡すキーは `OnKeyDown` に届かないため、`OnTestKeyDown` でも判定する。
  同じキーの `OnKeyDown` で二重に数えず、確定の再試行に使われたキーは窓を消費しない。
- 訂正前の読みが未保存で判定窓が開いている、空 preedit の Backspace に限り
  privacy を評価する。判定窓の外でアプリへ渡す Backspace では scope probe を行わない。
- 通常入力が続いた場合は短いウィンドウ（最初の 1 キーのみ）でリセット。

### 4-3. 状態リセット

`Deactivate` / 外部からの `OnCompositionTerminated` / `OnSetFocus(FALSE)` と
入力先の変更で tracker、保留した確定観測、送信待ちの `ObserveTypo` をリセットする。
TIP 自身の確定に伴う composition 終了は、成功後の観測を消さない。
学習不可への遷移でも同じリセットを行い、IPC worker が取り出した観測は世代の照合で捨てる。
フォーカス移動・言語切替・学習不可の区間を跨いだ誤学習を防ぐ。

## 5. 蓄積と適用（host: `learning/` + `inference-host/`）

### 5-1. `TypoCorrectionStore`（`learning/`）

- 永続化: TSV `wrong_reading\tcorrect_reading\tcount last_updated_epoch`
  （`LearningStore` の `weight epoch` 区切り規約に合わせる）。
- 既定の保存先: `%LOCALAPPDATA%\azooKey\data\typo_corrections.tsv.enc`
  （`learning.tsv.enc` / `user_dict.json.enc` と同じ `data\` 配下。
  旧平文 `typo_corrections.tsv` は移行元。host CLI `--typo-store` で論理パスを上書き可）。
- API:
  - `bool Observe(wrong, correct, now_epoch_sec)`
    — §6 のフィルタを満たすペアのみ count++。範囲外は記録せず false。
  - `std::optional<std::string> Lookup(wrong, uint32_t min_count = 3)`
    — count 最大かつ `min_count` 以上の correct を返す。`last_updated` が
    極端に古い（例: 180 日超）レコードは無視。
  - `bool Load(); bool Save() const; void Reset();`
  - `static size_t Utf8EditDistance(a, b); static size_t Utf8CharLength(s);`
    — かな 1 文字 = 3 バイトのため、編集距離はバイト単位ではなく
    **UTF-8 コードポイント単位**で計算する。

### 5-2. `InferenceEngine`（`inference-host/`）

- `EngineConfig` に `typo_correction_mode`、`typo_min_count`（既定 3）、
  編集距離しきい値を追加。
- typo のストアを非所有で保持（`SetTypoStore`）。M55 からは v2 の `TypoLearningStore`（§12.8）を持つ。
- `ObserveTypo(wrong, correct, now)`: 読みの組を観測し、件数と時間でまとめて保存する（§12.8）。
- 候補取得は新オーバーロード `QueryCandidatesEx` で補正後読みも返す:
  - `struct CandidatesResult { std::vector<core::Candidate> candidates;
    std::string corrected_reading; }`
  - 変換前に `typo_store_->Lookup(kana, typo_min_count)`:
    - **suggest**: 補正読みでも `converter_->Convert` し、候補を
      `debug_info="typo-correction"` でマークして先頭付近へ注入。
      `corrected_reading` は空。
    - **auto_replace**: 補正読みのみで変換し、reranker も補正読みで適用、
      `corrected_reading = 補正読み` を返す。`QueryLiveConversion` の応答では、補正読みを
      `segments[]` の 1 文節で示す（`docs/legacy-parity-spec.md` §2.2）。
    - **off / 非ヒット**: 従来動作。
  - 既存 `QueryCandidates` は `QueryCandidatesEx(...).candidates` のラッパに。

### 5-3. preedit への反映（auto_replace）

`auto_replace` で `QueryCandidatesResponse.corrected_reading` が非空のとき、TIP は
`preedit_kana_` を補正後読みへ置換する。応答は候補と同じ freshness 判定を通して
元読みと request ID を保留し、反映時にも入力先、元読み、request ID、secure を照合する。
TSF のスレッド制約のため非同期 preedit
更新は行わず、**次のキー入力時 / VK_SPACE 候補表示時に反映** する
（候補ウィンドウには既に補正後候補が出ているため体験上の影響は小さい）。
要求で送った `alt_readings` に含まれる `corrected_reading` は、`nn` + 母音の読みの選択であり、
補正ではない（`docs/legacy-parity-spec.md` §5.4）。TIP はこれで preedit を置換しない。

通常入力は `InputState::WithCorrectedReading` で読みを置換して保留ローマ字を消す。
Composing / Previewing / Selecting の状態、候補のスナップショット、選択位置、
候補待ち、live conversion 設定、カスタムローマ字表を保持する。
ライブ変換の表層を表示中は表層を保持し、対応する読みだけ補正する。
Enter では補正後のかな読みではなく、表示していたライブ変換の表層を確定する。
空読みとそれ以外の状態では置換しない。`suggest` / `off` の応答は補正読みが空なので、
TIP の読みを変更しない。モードの判定は §3 のとおり Host が担う。

## 6. 検出ロジックのエッジケース方針

- **編集距離しきい値**: 長い側の読みのコードポイント数を `len` とし、
  `min(3, max(1, ceil(len*0.34)))` を上限にする。TIP と Host は同じ条件を使い、
  どちらかの読みが 64 コードポイントを超えるペアを除外する。
- **最小長**: 2 文字以上のペアのみ学習対象。1 文字読み（「い」→「え」等）は
  単なる候補選択ミスと区別不能。
- **完全一致除外**: `wrong == correct` は学習しない（同じものを打ち直しただけ）。
- **空読み除外**: 確定読みが空なら学習しない（入力放棄の可能性）。
- **頻度しきい値**: `typo_min_count`（既定 3）未満は蓄積のみで適用しない。
  誤学習が混入しても適用されない安全マージン。
- **確定直後打ち直しの誤検出回避**: 「確定直後の最初のキーが VK_BACK」に厳格
  限定し、判定ウィンドウを最初の 1 キーのみに絞る。
- **古いレコード**: `Lookup` 時に `last_updated` が極端に古いレコードは無視。

## 7. IPC プロトコル変更（`ipc/`）

payload の正典は `ipc/include/azookey/ipc/Payloads.h` の `ObserveTypoRequest` /
`ObserveTypoResponse` と `QueryCandidatesResponse` である（wire key は C++ のメンバ名と同じ）。
本節は `docs/windows-tsf-host-architecture.md`「IPC メッセージ」の索引から参照され、
M35 が使うフィールドの意味を定める。

- `ObserveTypo` は fire-and-forget であり、Host は応答を返さない。`ObserveTypoResponse` は
  対称性のためだけに定義する。
- TIP は Handshake の `capabilities` に `observe_typo` を載せる。

| payload | フィールド | 意味 | 欠落時 |
|---|---|---|---|
| `ObserveTypoRequest` | `wrong_reading` | 打ち間違えた読み | — |
| 同上 | `correct_reading` | 打ち直した正しい読み | — |
| 同上 | `timestamp_ms` | 観測時刻（epoch ミリ秒） | — |
| 同上 | `secure` / `learning_allowed` | そのイベントの privacy（§12.13） | `true` / `false`（fail-closed） |
| `QueryCandidatesResponse` | `corrected_reading` | Host が要求の読みの代わりに使った補正後の読み（§5-3）。空は補正なし | 空（補正なし。古い Host との後方互換） |

## 8. 設定（`settings/`）

型・既定値・範囲の正典は `settings/mvp-settings.schema.json` の root キー `typoCorrectionMode` /
`typoMinCount` である（`typoCorrectionMode` の schema の `description` が本節を指す）。
`SettingsStore` が読み、本節は各キーの意味と反映先を定める。M55 の `typoCorrection.*` は §12.14 が定め、
`typoCorrection.mode` があれば `typoCorrectionMode` より優先する。

| キー | 意味 | `EngineConfig` の反映先 |
|---|---|---|
| `typoCorrectionMode` | 動作モード（`off` / `suggest` / `auto_replace`。値の意味は §3。§12.14 の migration で v2 の mode として読む） | `typo_correction_mode` |
| `typoMinCount` | 同じ打ち間違えペアをこの回数観測してから補正候補に使う | `typo_min_count` |

`settings.json` に無いキーは schema の既定を使う。`typoMinCount` の範囲外の値は既定へ戻す。

## 9. テスト計画

- `tsf-tip/tests/typo_correction_tracker_test.cpp`: 2 トリガ、連続 backspace、
  最初の 1 キー以外での誤検出防止、リセット、UTF-8 長と編集距離のフィルタ。
- `tsf-tip/tests/onkeydown_preedit_test.cpp`: 成功後の観測、確定失敗と再試行、
  lifecycle と privacy のリセット、handshake、補正読みの保留・次キー反映・stale 拒否。
- `core/tests/input_state_test.cpp`: 補正読みの置換で状態、固定候補、選択位置、
  候補待ち、カスタムローマ字表を保持し、空読みと非入力状態では変更しない。

- `learning/tests/typo_correction_store_test.cpp`:
  Observe/Lookup、しきい値未満で `nullopt`、編集距離超過ペアの拒否、
  UTF-8 編集距離（かな）、Save→Load ラウンドトリップ、Reset。
  `learning/tests/CMakeLists.txt` に登録。
- `ipc/tests/payloads_test.cpp`: `ObserveTypoRequest` Build→Parse 往復、
  `QueryCandidatesResponse.corrected_reading` 往復、欠如時の後方互換。
- `ipc/tests/messages_test.cpp`: `ObserveTypo` の `TypeToString`/`TypeFromString`。
- `inference-host/tests/engine_test.cpp`: ObserveTypo 後の suggest 注入 /
  auto_replace の `corrected_reading` / off 無変化 / しきい値未満で非適用。
- `inference-host/tests/dispatcher_test.cpp`: `ObserveTypo` で応答なし
  （`std::nullopt`）かつストア更新、`QueryCandidates` 応答に `corrected_reading`。

## 10. 変更対象ファイル一覧

本節は削除した（変更対象は roadmap の M 節、テストは `docs/test-inventory.md` が持つ）。

## 11. 検証手順（実装後）

本節は削除した（ビルドとテストの手順は `README.md`、テスト一覧は `docs/test-inventory.md` が持つ）。

---

## 12. M55 追補: 統合補正エンジン（v2）

本章は M55 で導入する v2 仕様。M35（v1）が `wrong_reading →
correct_reading` の頻度ペア学習だったのに対し、v2 は以下を統合する:

- 入力 hypothesis 生成（Weighted Edit Graph + Keyboard Adjacency +
  Romaji Variant + Dictionary/Context Constraint）
- 4 モード（off / suggest / rank / aggressive）
- TypoLearningStore による pattern 学習（accept_weight=0.25 /
  reject_weight=0.45）
- 11 種の `typo_type` 対応
- raw_keys を IPC で受領（プライバシー処理）

v1 の `wrong_reading → correct_reading` ペア学習は v2 でも下位互換
として残す。マイグレート時は v1 の組を §12.8 の `typo_reading_pairs` へ移し、
`typo_patterns` と `typo_events` には入れない（手順は §12.8「v1 からの移行」）。
v1 の組に由来する候補を示す `pattern_id` の文字列値（例: `"v1_legacy"`）は
JSON 候補メタデータ（§12.2 の `pattern_id` フィールド、TEXT）でのみ使い、
SQL の INTEGER 列（`typo_events.pattern_id`）とは混在させない。

### 12.1 アーキテクチャ

```
raw_keys / observed_reading
  ↓
InputNormalizer
  ↓
TypoCorrectionEngine        ← M55 で新設
  ↓
ReadingHypotheses
  ├─ original_reading
  ├─ corrected_reading_1
  ├─ corrected_reading_2
  └─ corrected_reading_3
  ↓
CandidateGenerator
  ├─ Zenzai
  ├─ Dictionary
  └─ UserDictionary
  ↓
CandidateMerger
  ↓
ScoringPipeline
```

`TypoCorrectionEngine` は CandidateGenerator の **前段** に置く。
複数の reading hypothesis を生成し、それぞれに対して候補を求めて
merge する。

### 12.2 ReadingHypothesis

```json
{
  "reading": "こうしょう",
  "source": "typo_correction",
  "confidence": 0.86,
  "typo_type": "adjacent_key",
  "pattern_id": "j_insert_after_u",
  "edit_distance": 1,
  "personalized": true
}
```

| フィールド | 内容 |
|---|---|
| `reading` | 補正後の読み |
| `source` | `original` / `typo_correction` |
| `confidence` | 0.0〜1.0 |
| `typo_type` | §12.3 の 11 種 |
| `pattern_id` | TypoLearningStore の pattern_id |
| `edit_distance` | observed との編集距離 |
| `personalized` | 個人パターンか汎用ルールか |

C++ の型は `correction/include/azookey/correction/ReadingHypothesis.h` の `ReadingHypothesis` で、上の表に加えて次を持つ。

| フィールド | 内容 |
|---|---|
| `cost` | §12.4.1 の重み付き編集コスト（個人化の減額の後）。元の読みは 0 |
| `edits` | observed の向きの編集の列（§12.12.1 の align の操作）。元の読みは空 |
| `edit_space` | 編集を取った列。打鍵（`raw_keys`）か読み |

- `confidence` は、個人パターンが当たった仮説ではそのパターンの §12.9 の値、当たらない仮説では 0.5
  （§12.9 の `base`。実績の無いパターンと同じ）とする。0.5 は `minConfidenceForRanking` より低いので、
  汎用の規則だけの仮説は §12.11 により「もしかして」枠に留まる。元の読みは 1.0。
- `edit_distance` は、observed の読みと補正後の読みのコードポイント単位の編集距離（重みなし。§6 と同じ単位）。
- `pattern_id` は、個人パターンが当たった仮説だけが持つ。

### 12.3 対象 typo_type（11 種）

| `typo_type` | 内容 | 例 |
|---|---|---|
| `adjacent_key` | 隣のキーを押した | `koujsyou` → `kousyou` |
| `missing_char` | 文字抜け | `hasuru` → `haisuru` |
| `extra_char` | 余分な文字 | `kouhsyou` → `kousyou` |
| `transposition` | 文字順入れ替わり | `ahsita` → `ashita` |
| `double_key` | 同じキーを重複 | `koussyo` → `kousyo` |
| `romaji_variant` | ローマ字表記揺れ | `syou` / `shou` / `syo` |
| `n_handling` | んの入力ミス | `kani` / `kanni` / `kan'i` |
| `small_tsu` | 促音の入力ミス | `kita` / `kitta` |
| `long_vowel` | 長音・母音揺れ | `ou` / `oo` / `o` |
| `dakuten_confusion` | 濁点・半濁点のミス | `かいしや` / `がいしゃ` |
| `kana_shape_confusion` | かな形状・入力癖 | `しや` → `しゃ` |

補正エンジン（`correction/src/TypoCorrectionEngine.cpp`）は、仮説ごとに 1 つの型を次の規則で決める。

1. 補正後の読みが observed の読みと同じ長さで、違う文字がすべて下の表の組の置き換えなら、
   `dakuten_confusion`（清音・濁音・半濁音の組）か `kana_shape_confusion`（大小・形の組）とする。
   両方を含むときは `dakuten_confusion` とする。
2. そうでなければ、打鍵の編集ごとに、次の順で最初に当たる型を取る。
   - `n_handling`: `n` か `'` の余分・抜け
   - `small_tsu`: 直前の打鍵と同じ子音（`n` と母音を除く）の抜け
   - `double_key`: 直前の打鍵と同じキーの余分
   - `romaji_variant`: 編集の前後で §12.4.3 の正規化が同じになるもの（`shyou` と `shou` など）と、
     正規化すると `sho`・`shu`・`cho`・`chu`・`jo`・`ju` で終わる打鍵の後の `u` の余分・抜け（`syo` と `syou`）
   - `long_vowel`: `o` か `u` の後の `o`・`u` の余分・抜けと、`o` の後の `o` と `u` の置き換え
   - `transposition`: 隣り合う 2 キーの入れ替え
   - `adjacent_key`: 隣接か同一指（§12.4.6）のキーの置き換えと、直前の打鍵に隣接するキーの余分
   - `extra_char`: そのほかの余分
   - `missing_char`: そのほかの抜け

   どれにも当たらない置き換え（隣接でも同一指でもない）を含む仮説は作らない。編集が 2 つの仮説は、
   この節の冒頭の `typo_type` の表の順で先に来る型を取る（上の判定の順ではない）。

| 組の種類 | 組 |
|---|---|
| 清音・濁音・半濁音 | か行・さ行・た行の清音と濁音、は行の清音・濁音・半濁音、う と ゔ |
| 大小・形 | あ・い・う・え・お・つ・や・ゆ・よ・わ・か・け とその小書き、ぬ と め、わ と ね と れ、る と ろ、は と ほ、さ と ち |

`nn` + 母音を「ん」+ あ行・や行で読む読み（`RomajiKanaConverter::AmbiguousReadings`）は読みの選択であり
（`docs/legacy-parity-spec.md` §5.4）、補正の仮説にしない。

### 12.4 補正候補生成アルゴリズム

#### 12.4.1 Weighted Edit Graph

ローマ字列または読み列に対して重み付き編集距離を使う:

```
cost =
  insertion_cost
+ deletion_cost
+ substitution_cost
+ transposition_cost
+ personalized_pattern_cost
```

個人がよく行う誤りは `personalized_pattern_cost` を下げる。

本節と §12.4.2 は重み付き編集距離のコストモデルの正典であり、§12.4.6 のコスト表を初期値とする。

例:

```
ユーザーがよく j を余分に打つ
  koujsyou → kousyou
  personalized_pattern_cost: low
```

補正エンジンは、observed の読みと `raw_keys`（§12.13）から次の 2 つの経路で仮説を作り、同じ読みは
最も安いものを 1 つ残す。

- 打鍵: `raw_keys` が英字の打鍵で、組み込みのローマ字表で observed の読みに変換されるときだけ、
  §12.4.6 の `FuzzyMatch` が 2 編集までの読みを挙げる。置き換えは隣接か同一指のキーに限る。それ以外の
  置き換えは §12.3 のどの型にも当たらず、清濁・大小の差になるものは読みの経路が同じコストで出すためである。
- 読み: observed の読みがひらがなと長音符だけのとき、その 1 文字または 2 文字を、§12.3 の表の組で
  置き換える。置き換え 1 つのコストは substitution と同じ 1.0 とする。

`personalized_pattern_cost` は、学習ストアのパターンを引く注入点が、仮説の型と編集の列に対して返す
減額とする。減額の後のコストは 0 を下回らない。減額は `FuzzyMatch` が読みごとに 1 つ選んだ打鍵の編集の列と、
その 256 件に残った読みにだけ当たる。同じ読みに届く別の打鍵の編集の列や、256 件の外に落ちた読みには当たらない。
仮説は安い順（同じコストは読みの順）に最大 256 件を返す。
`typoCorrection.maxReadingHypotheses`（§12.14）で切るのは、§12.4.4 の辞書の制約の後である。辞書を使わずに
コストだけで並べると、辞書に無い読みが意図した読みより上に多く並ぶためである。入力が長いと 1 編集の読みだけで
256 件を超え、同じコストの読みはかなの順で切られる。さらに長い入力（64 キー近く）では、`FuzzyMatch` の探索が
256 件より先に上限（§12.4.6 の 20,000 状態）に達し、そこまでに見つかった読みだけを返す。このときは同じコストの
読みが揃わず、かなの順で切ったものにならない。

Host の注入点は、§12.8 の `typo_patterns` を `typo_type` と 2 つのパターン（§12.12.1）で引く。`keyboard_layout` だけが
違う行は、件数を足し合わせて 1 つとして数える。warm-up（§12.11）を満たし confidence が `minConfidenceForRanking` 以上の
パターンは、`personal_cost_reduction`（§12.16）× confidence を減額として返す。ほかの当たったパターンは減額 0 で返し、
その confidence と件数は §12.10・§12.11 に渡る。引く表はストアの内容に合わせて保つ（更新の方法は §12.8）。

observed の読みが `LEN_MIN`（§12.16）以下のとき、読みか `raw_keys` が 64 コードポイントを超えるとき（§6）、
どちらかが §12.12.1 の文字集合の外の文字を含むときは、仮説を作らない。
仮説は要求の読み全体（`QueryBatchConversion` では chunk の読み全体。§12.7）に対して作る。長い入力の扱いと見直す条件は §12.16 の
`HYP_MAX_READING` / `HYP_MAX_KEYS` の注記にある。

#### 12.4.2 Keyboard Adjacency Model

JIS / US 配列を考慮して隣接キー誤打鍵を低コストにする:

```
u の隣に i / y / j がある
s の隣に a / d / w / x がある
```

`settings.typoCorrection.keyboardLayout`（§12.14）で切替える。schema が受ける値は `auto`（OS の配列に
従う）だけとし、配列を固定する `jis` / `us` は配列ごとの隣接表と同時に足す。

隣接は、同じ行の左右のキーと、タッチタイピングの同じ列（q-a-z、w-s-x、e-d-c、r-f-v、t-g-b、y-h-n、
u-j-m、i-k、o-l、p）の上下のキーとする。英字の並びは JIS と US で同じなので、`auto` はこの 1 枚の表を使う。
`-` と `'` は配列によって位置が違うので、隣接を持たない。表は `core/src/QwertyAdjacency.cpp` に置き
（§12.4.6 の `FuzzyMatch` が core から使う）、`correction/` の `KeyboardAdjacencyModel` は、配列の選択と、
分類・コストの問い合わせをこの表に委ねる。

#### 12.4.3 Romaji Variant Normalizer

| variant | canonical |
|---|---|
| `si` | `shi` |
| `ti` | `chi` |
| `tu` | `tsu` |
| `syo` | `sho` |
| `syou` | `shou` |
| `zya` | `ja` |
| `jya` | `ja` |
| `nn` | `n` |

ただし全部を一律補正すると誤爆が増えるため、個人設定・辞書ヒット・
文脈スコアと組み合わせて判定する。

`correction/` の `RomajiVariantNormalizer` は、表の行を同じ行の a・u・e・o に広げ（`sya` → `sha`、
`zyu` → `ju` など）、表に無い書き換え（`ty` + a・u・e・o → `ch`、混在形の `shy` → `sh` と `chy` → `ch`）も行う。組み込みのローマ字表は、
`nn` と混在形を除き、表の左右を同じかなに変換する。そのため正規化は綴りを比べるためのもので、変換には
使わない。§12.3 の `romaji_variant` の判定に使う。

#### 12.4.4 Dictionary-Constrained Correction

補正後の読みが辞書・Zenzai・ユーザー辞書いずれにも候補を持たない場合
は **棄却** する:

```
observed_reading
  ↓ typo correction
corrected_reading
  ↓ dictionary lookup（M53）
候補あり → 採用候補
候補なし → 棄却
```

#### 12.4.5 Context-Constrained Correction

補正候補の surface が文脈に合わない場合は減点する:

```
left_context: 明日の会議では価格について
observed: こうじゃう
corrected: こうしょう
candidate: 交渉
```

文脈上「交渉」が高スコアなら補正候補を上げる。M57 ModernBERT が有効
なら文脈自然度スコアを利用する。

#### 12.4.6 `RomajiKanaConverter::FuzzyMatch`（M17 の横断項目）

入力ローマ字 `input` に対して、上位 `k` 通りのかな解釈を返す API。

```cpp
struct FuzzyKanaCandidate {
    std::string kana;
    double      cost;    // 編集距離 + ペナルティ
    std::string romaji;  // kana に変換される編集後のローマ字
};

enum class FuzzySubstitutions {
    All,           // すべての英字の置き換え
    NearKeysOnly,  // 隣接か同一指のキーの置き換えだけ
};

std::vector<FuzzyKanaCandidate>
RomajiKanaConverter::FuzzyMatch(std::string_view input, size_t k,
                                FuzzySubstitutions substitutions = FuzzySubstitutions::All) const;
```

コストは Damerau-Levenshtein を拡張した次の初期値で与える。個人化の項（§12.4.1）と
JIS / US 配列の隣接（§12.4.2）は、この初期値の上に載る。

| 操作 | コスト |
|---|---|
| substitution | 1.0 |
| insertion | 1.0 |
| deletion | 1.0 |
| transposition (隣接 2 文字入れ替え) | 0.5 |
| QWERTY 隣接キー substitution | 0.7（−0.3 ボーナス） |
| 同一指 substitution | 0.6（−0.4 ボーナス） |

QWERTY 隣接：`q-w`, `w-e`, ..., `a-s`, `s-d`, ... 全 ASCII 小文字ペアを
`core/src/QwertyAdjacency.cpp`（M17 の横断項目）に静的テーブルとして持つ。隣接は §12.4.2 の定義による。
同一指は標準のタッチタイピングの割り当て（左小指 q a z、左薬指 w s x、左中指 e d c、
左人差し指 r f v t g b、右人差し指 y h n u j m、右中指 i k、右薬指 o l、右小指 p）とする。
隣接かつ同一指の組（u と j など）は小さい方の 0.6 を取り、2 つのボーナスは足さない。

`FuzzyMatch` は組み込みのローマ字表だけを使い、次のとおりに読みを挙げる。

- 編集は、英字の置き換え、英字か `'` の挿入、キーの削除、隣り合う 2 キーの入れ替えで、2 つまでとする。
  置き換えを隣接か同一指のキーに限る選択（`FuzzySubstitutions::NearKeysOnly`）を持ち、既定はすべての英字の
  置き換えとする。
- 各読みは最も安いコストで 1 回だけ挙げ、コストの昇順、同じコストはかなの順に並べる。
- `ConvertForCommit` が `input` に与える読みと、英字・記号（`zj` の「↓」など）が残る読みは挙げない。
- カスタム表のとき、`input` が空か 64 文字を超えるとき、`a`〜`z`・`-`・`'` の外の文字を含むときは空を返す。
- 探索は 20,000 状態で打ち切る。

呼び出し元は §12.4.1 の補正エンジンで、仮説を作るために `k` を 256 として呼ぶ。得た読みは §12.4.4 の辞書の
制約と §12.10 のスコアで候補になる。`FuzzyMatch` のコストで候補を直接並べはしない。`k` を 8 や 64 に絞ると、
意図した読みが仮説から落ちる。ローマ字の打ち間違え 82 件の評価では、意図した読みが上位 8 に入るのは 11 件、
上位 64 で 61 件、上位 200 で 81 件だった。

### 12.5 発動条件

打ち間違え補正は常時強制しない。発動判定は **正規化済みスコア**で行う。
元読みの変換候補の生スコアを降順に `r1 = score_top1_original`、
`r2 = score_top2_original` とする。**生スコアは正とは限らない**点に注意する
（例: `SimpleConverter` は棄却 surface から 1.0 を引くため、retry/訂正文脈で
残候補が全て棄却され `r1 <= 0` になりうる）。また **top2 が存在するとは限らない**
（候補が 1 件、または `QueryCandidatesRequest.max_candidates = 1` で 1 件に制限）。
top2 が無いときは `r2 = 0` を既定とする（拮抗相手がいない = gap は最大）。そこで
top1 で割る正規化は `r1 > 0` のときだけ行い、`s2 = clamp(r2 / r1, 0, 1)` とする。
`dict_best` は元読みの最良辞書 / Zenzai ヒットの正規化スコア（ヒットなしは 0）。

```
activate_typo_correction(reading, observed_pattern):
  if Utf8CharLength(reading) <= LEN_MIN        → false   // §12.11。既定 2 = 2 文字以下は補正しない
  // 非正規化フォールバック: 元候補なし or r1 <= 0 は「元候補が無効に弱い」
  // = まさに補正したい状況。weak を立て、s2 正規化はスキップ。
  if (no original candidates) or (r1 <= 0):
    weak = true; small_gap = false
  else:
    r2        = (top2 が無ければ 0)             // 候補 1 件 / max_candidates=1 のガード
    s2        = clamp(r2 / r1, 0, 1)
    weak      = (dict_best < S_WEAK)           // 元候補が弱い。既定 0.40
    small_gap = ((1.0 - s2) < G_GAP)           // top1/top2 が拮抗。既定 0.15（top2 無し ⇒ s2=0 ⇒ false）
  no_dict    = (dict_best == 0)                // 辞書ヒットなし
  strong_pat = (personal_pattern_confidence(observed_pattern)
                 >= minConfidenceForRanking)   // 既定 0.70（§12.14）
  return weak or small_gap or no_dict or strong_pat
```

- **非正の top1 / 候補なしのガード**: `r1 <= 0` や候補ゼロのときに `r2 / r1` を
  計算しない（ゼロ除算・符号反転で `s2` が `[0,1]` を外れ `small_gap` が誤作動
  するのを防ぐ）。この状況は元候補が事実上無効なので `weak = true` として補正を
  発動させる（訂正・retry 文脈で補正を出したい意図と一致）。
- `S_WEAK` / `G_GAP` は初期値であり M52（`typo_false_positive_rate`）で校正
  する（§12.16）。`strong_pat` のしきい値は設定 `minConfidenceForRanking`
  （§12.14）と同一値を使い、二重定義しない。
- 発動しても補正候補が第一候補になるとは限らない。順位は §12.10 のスコアと
  §12.11 の誤補正防止条件で決まる。発動は「補正 hypothesis を **生成する**
  か」だけを決める前段ゲートである。
- Host は `dict_best` を、元の読みの辞書（システム辞書・ユーザー辞書・新語）の語の辞書スコアの最大値を
  `D_FULL`（§12.16）で割って `[0, 1]` に収めた値とする。語が無ければ 0 とする。`observed_pattern` は仮説ごとに決まるので、
  `strong_pat` は仮説ごとに評価する。`weak`・`small_gap`・`no_dict` のどれも立たない読みでは、warm-up（§12.11）を
  満たし confidence が `minConfidenceForRanking` 以上の個人パターン（§12.8）に当たる仮説だけを作る。
  どの個人パターンも warm-up を満たさなければ、仮説を作らない。

### 12.6 補正モード（v2）

v1 の 3 モード（off / suggest / auto_replace）を **4 モード** に拡張:

| mode | 動作 |
|---|---|
| `off` | 打ち間違え補正を無効（v1 と互換） |
| `suggest` | 「もしかして」候補として提示（v1 互換、既定） |
| `rank` | 通常候補に混ぜるが控えめに加点（v2 で追加） |
| `aggressive` | 高信頼時のみ第一候補まで上げる（v2 で追加） |

初期設定は `suggest` または `rank` を推奨。`aggressive` は誤爆リスクが
あるため設定アプリで明示的に有効化する。

v1 の `auto_replace` モードは v2 の `aggressive` 相当として読み替える
（後方互換）。

### 12.7 表示仕様

| 条件 | 表示 |
|---|---|
| 初回補正 | ラベル表示「もしかして: ...」 |
| 同じ補正を複数回採用済み | ラベル省略可 |
| 高信頼補正 | 通常候補として自然に表示 |
| 低信頼補正 | 下位に「もしかして」として表示 |

```
1 交渉      もしかして: こうしょう
2 校章
3 高尚
```

`rank` と `aggressive` は、仮説の語（§12.4.4）を、§12.10 の `typo_score` の順（`QueryCandidates` で Zenzai の NLL による
並べ替えが有効なときはその順。`docs/neural-reranker-nll-spec.md` §B13）に第一候補の直後へ最大 `maxReadingHypotheses` 件置く。
`aggressive` で §12.11 の全ガードを満たす語（app bonus を含めない `typo_score` の順で最初のもの。NLL による並べ替えの
前に選ぶ）は、その前の第一候補に置く（§12.16 の変換し直しで、変換し直した語に置き換わるか、先頭化を取り消すことがある）。
枠の先頭の語の読みを変換し直した候補を、同じ件数の中で枠の先頭に足す（§12.16）。`aggressive` で語が先頭に出る要求では、
変換し直しを先頭に出る語の読みに使い、枠の先頭には足さない（§12.16）。
このときも `corrected_reading`（§5-3）は返さず、候補の reading を仮説の読みとする。TIP の preedit は打った読みのまま残る。
warm-up を満たし confidence が `minConfidenceForRanking` 以上の個人パターンの語は通常候補として示し、それ以外の語には
「もしかして: <読み>」を付ける。v1 の読みの組の候補（§5-2）は、`suggest` と `rank` でこれらより前の先頭に置き、
それと同じ表層の仮説の語は置かない。
M48 の `code` プロファイルでは、§12.11 のとおり仮説の語を「もしかして」枠にのみ置く。
`rank` と `aggressive` では、secure でない `QueryBatchConversion` の各 chunk にも同じ規則で仮説の語を置く（NLL による
並べ替えはせず、`typo_score` の順に置く）。
一括変換の要求は `raw_keys` を持たないので、仮説は読みの経路（§12.4.1）だけから作る。
`alt_readings` でもう一つの読みと比べる `QueryCandidates`（`docs/legacy-parity-spec.md` §5.4）では、打った読みに
仮説の語を置かない。切り替えても後ろに残す打った読みの上位の候補を、その読みの語に保つためである。v1 の読みの組は使う。

### 12.8 TypoLearningStore（v2）

M55 の v2 ストアは SQLite で持ち、本節のスキーマを基にする（DEV-1955）。v1 のストアは
`typo_corrections.tsv`（`# azookey-typo-correction-tsv escaped=1`）である。

`last_used_at` / `created_at` / `updated_at` はいずれも epoch 秒
（INTEGER、ミリ秒ではない。`docs/user-learning-enhancement-spec.md` §3.1
の `LearningStore.cpp` 単位と整合）。

#### typo_patterns

```sql
CREATE TABLE typo_patterns (
  id INTEGER PRIMARY KEY,
  observed_pattern TEXT NOT NULL,
  intended_pattern TEXT NOT NULL,
  typo_type TEXT NOT NULL,
  keyboard_layout TEXT,
  confidence REAL DEFAULT 0.5,
  accept_count INTEGER DEFAULT 0,
  reject_count INTEGER DEFAULT 0,
  last_used_at INTEGER,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);
CREATE UNIQUE INDEX typo_patterns_key ON typo_patterns
  (observed_pattern, intended_pattern, typo_type, IFNULL(keyboard_layout, ''));
```

パターンは 4 列（`observed_pattern`、`intended_pattern`、`typo_type`、`keyboard_layout`）で 1 つに決まり、
`keyboard_layout` の NULL は空と同じに扱う。この索引が無い DB は、下記 5 の破損として扱う。

#### typo_events

```sql
CREATE TABLE typo_events (
  id INTEGER PRIMARY KEY,
  observed_reading TEXT NOT NULL,
  corrected_reading TEXT NOT NULL,
  selected_surface TEXT,
  typo_type TEXT,
  pattern_id INTEGER,
  app_name TEXT,
  left_context_hash TEXT,
  event_type TEXT NOT NULL,
  created_at INTEGER NOT NULL
);
```

#### typo_settings

```sql
CREATE TABLE typo_settings (
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL,
  updated_at INTEGER NOT NULL
);
```

#### typo_reading_pairs

M35 の読みの組（§5-1・§6 の `Observe` / `Lookup` が扱う誤った読みと正しい読みの組）を v2 で持つ表。
v1 の行は読みの組だけを持ち、§12.12.1 の抽象化（ローマ字の打鍵列の上で定義する）に写せないため、
`typo_patterns` に入れずにこの表へ移す。v1 から移した組と、v2 で観測した組を同じ表に持つ。

```sql
CREATE TABLE typo_reading_pairs (
  wrong_reading TEXT NOT NULL,
  correct_reading TEXT NOT NULL,
  count INTEGER NOT NULL,
  last_updated_at INTEGER NOT NULL,
  PRIMARY KEY (wrong_reading, correct_reading)
);
```

v2 は TSV の拡張を経ずに SQLite で始める（DEV-1955）。

#### パス

v2 のファイルと移行した v1 は、v1 の論理パス（既定は `%LOCALAPPDATA%\azooKey\data\typo_corrections.tsv`。
host CLI の `--typo-store` で上書きできる。§5-1）と同じディレクトリに置き、名前は下表と次の規則で決める。
どれも `learning/include/azookey/learning/DpapiCrypto.h` の `ReadProtectedText` と `WriteProtectedText`（v2 は
`RewriteProtectedText`。下記の「保存の形」）に論理パスを渡して読み書きし、ディスク上は `<論理パス>.enc` になる。

| ファイル | 論理パス | ディスク上 |
|---|---|---|
| v1 のストア | `typo_corrections.tsv` | `typo_corrections.tsv.enc` |
| v2 のストア | `typo_learning.v2.db` | `typo_learning.v2.db.enc` |
| 移行した v1（以下「v1 の退避」） | `typo_corrections.v1.tsv.bak` | `typo_corrections.v1.tsv.bak.enc` |

- v2 の名前は、v1 の名前によらず `typo_learning.v2.db` とする。
- v1 の退避の名前は、v1 のファイル名の拡張子の前に `.v1` を入れ、末尾に `.bak` を付ける。`--typo-store` が
  `mine.tsv` なら `mine.v1.tsv.bak`、拡張子の無い `typos` なら `typos.v1.bak` である。
- v1 の退避の論理パスに `typo_corrections.tsv.bak` は使わない。M34 の平文移行が残す平文の退避と同名で、
  `WriteProtectedText` がこれを残った退避（orphan backup）とみなして保存を止めるためである。
- M34 の平文移行が残す `typo_corrections.tsv.bak`（平文）と、移行が中断して残った旧平文 `typo_corrections.tsv`
  （以下「M34 の残り」。`docs/learning-data-management-spec.md` §4.6）の中身は、本節の移行と忘却で書き換えない。
  旧平文は、v1 のストアを書くときに M34 の規則（`docs/sideload-packaging-spec.md` §9.3）で消えうる。`.bak` を消すのは
  全削除だけである（下記の「学習の削除」）。
- 各ファイルの状態は、論理パスを `ReadProtectedText` に渡した結果で決める。`Encrypted` と `Plaintext` は
  「ある」、`Missing` は「無い」、`Error` は「読めない」とする。ただし v1 のストアについて、
  `typo_corrections.tsv.enc` も平文の `typo_corrections.tsv` も無く、M34 の平文の退避 `typo_corrections.tsv.bak`
  だけがあるとき（`ReadProtectedText` は `Error` を返す）は、本節では「無い」と扱う。v1 を退避へ移した後に、
  M34 の平文の退避だけが残るためである。
- `typo_corrections.tsv.enc` か平文の `typo_corrections.tsv` を見つけた後（または、有無の確認を拒否された後）、
  読み込みが済む前に消えた v1 のストアは、`.bak` の有無によらず「読めない」とする。別の Host が移行を終えた
  ときなどに、v1 を「無い」や空とみなして、空の v2 で置き換えないためである。
- 「読めない」ファイルは、動かさず、上書きせず、消さない（全削除で消すときを除く）。

#### 保存の形

v2 のストアはメモリ上の SQLite DB として開き、ディスクへは DB 全体のバイト列として保存する。

- 保存: `sqlite3_serialize` で得たバイト列を `RewriteProtectedText`（DPAPI 暗号化、file lock、atomic replace）で書く。
- 上書きの条件: 既にある v2 のファイルを上書きするのは、復号できることを確かめたときと、このストアが最後に書いた暗号文の
  ままのときだけとする。後者は、file lock の中で読んだファイルの SHA-256 を、書いたときの値と比べて判定し、復号を省く。
  file lock を取った後で失敗した書き込みの次は、復号して確かめる。復号できないファイルは、上書きせずに保存を失敗とする。
- 読み込み: 復号したバイト列を `sqlite3_malloc64` で確保した領域へ写し、`sqlite3_deserialize` に
  `SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE` を付けて渡す。
- ディスク上に平文の DB を置かない。ジャーナル（`-journal`、`-wal`、`-shm`）も、`VACUUM` や並べ替えが使う
  一時ファイルもディスクに作らない（下記の `journal_mode` と `SQLITE_TEMP_STORE`）。`typo_events` と
  `typo_reading_pairs` は読みと表記を持つため、平文で置くと M34 の暗号化の契約を破る。
- メモリ上の平文の消去: 復号したバイト列と `sqlite3_serialize` のバッファは、使い終えたら `SecureErase` と同じく
  0 で上書きしてから解放する。SQLite が内部で確保する領域は、解放時に 0 で上書きする割り当て関数を
  `sqlite3_config(SQLITE_CONFIG_MALLOC)` で与えて消す。
- スキーマの版は `PRAGMA user_version` に持ち、本節のスキーマを 1 とする。
- 保存のたびに DB 全体を書き直す。行数が増える `typo_events` と `typo_reading_pairs` には保持上限（下記）を課す。
  確定ごとに同期保存せず、`docs/user-learning-enhancement-spec.md` §3.1.1 と同じく件数と時間で
  まとめて保存する。

#### SQLite の取り込み

- sqlite.org が配布する amalgamation（`sqlite3.c` と `sqlite3.h`）を repo の third_party/sqlite/ ディレクトリに、
  上流のバイト列のまま commit する（`.gitattributes` で改行を変換しない）。版、取得元の zip の URL と SHA256
  （sqlite.org が公表する SHA3-256 も）、各ファイルの SHA256 を、同じディレクトリの `PROVENANCE.json` に記録する。
- 既定の configure は、ネットワークに触れずに成功する（`docs/dev-infrastructure-spec.md` §1 のオフラインビルド原則）。
  そのため `docs/build-ci-spec.md` §3.1 の 2（ビルドが要る依存を opt-in の `FetchContent` で取る）ではなく、
  §3.1 の 4 によりソースを repo に置く。取得のための CMake option は設けない。
- `azookey_learning` に静的リンクし、配布物に DLL を足さない。x64・ARM64・Linux で同じソースを使う。
- 使わない機能を外して組み込む。少なくとも拡張の読み込みを外し（`SQLITE_OMIT_LOAD_EXTENSION`）、
  二重引用符の文字列リテラルを受けず（`SQLITE_DQS=0`）、一時ファイルを常にメモリに置く
  （`SQLITE_TEMP_STORE=3`）。削除した値と解放した領域を残さないため、`SQLITE_SECURE_DELETE` と
  `SQLITE_DEFAULT_PCACHE_INITSZ=0` も定義する。`sqlite3_serialize` / `sqlite3_deserialize` を含む版を使う
  （3.36 以降は既定で含む）。
- OS の `winsqlite3.dll` は使わない。版と compile option を固定できず、OS の更新に左右されるためである。
  vcpkg も使わない（`docs/build-ci-spec.md` §3.1 は vcpkg を必須にしない）。
- ライセンスは public domain（SPDX `blessing`）で、帰属表示の義務は無い。それでも配布物に含むので、
  `THIRD_PARTY_LICENSES` に同梱の節を置く。リリース SBOM の生成（`scripts/complete-release-sbom.py`）は、
  その節の `vendored:` の選択子から `PROVENANCE.json` を読んで版と zip の SHA256 を載せ、記録した SHA256 と
  ファイルが一致しないとき、記録に無いファイルがあるときに失敗する。

#### 由来の印

v2 のストアは、`typo_settings` のキー `store_origin` に作られた経緯を持つ。値は次のどれかで、v2 を初めて
保存するときに必ず書く。ただし v1 からの移行では、読み戻しの検証が済んでから書く。印の無い v2 は、
v1 からの移行の検証が済んでいないものだけである。

| 値 | 意味 |
|---|---|
| `v1_migrated` | v1（または v1 の退避）から移し、読み戻しの検証まで済んだ |
| `empty` | 移す v1 が無く、空で始めた |
| `rebuilt` | 破損から作り直した（移し直したときは `v1_migrated`） |

#### 起動時の読み込みと破損時の復旧

Host は起動時にストアを読み、次の順に判定する。状態（ある・無い・読めない）は「パス」の定義に従う。

1. v2 が無い:
   - v1 のストアがある: v1 からの移行（下記）を行う。平文の `typo_corrections.tsv` しか無いときは、
     v1 の `Load` が M34 の暗号化移行を済ませてから移す。
   - v1 のストアが読めない: v2 を作らず、v1 の既存の規則（空のストアで動き、保存を止める）に従う。
     v1 の退避があっても移さない。v2 を作ると、後で読めるようになる v1 を隠すためである。
   - v1 のストアが無く、v1 の退避がある: 退避から移す（退避は動かさない）。退避が読めないとき、または
     移すのに失敗したときは、v2 を作らず、空のストアで動いて保存を止める。この経路では「v1 のまま読む」に
     入らない（新しい v1 のストアを作ると、次の起動で退避と取り違えるため）。
   - v1 のストアも v1 の退避も無い: 空のストアで始め、印を `empty` にする。
2. v2 が読めない（復号の失敗）: 空のストアで動き、保存を止める。v2 にも v1 にも書かない（v1 と
   `docs/user-learning-enhancement-spec.md` §3.1 の v2 と同じ扱い）。
3. `sqlite3_deserialize` が失敗した、ファイルの長さが 0、または `user_version` が 0（本節の表が無い）:
   下記 5 の破損として扱う。Host は版 1 以上の DB しか書かないので、これらは破損である。
4. `user_version` が既知の版より新しい: 新しい版の Host が書いたファイルとみなし、保存を止めて上書きしない。
   既知の版より古い版（1 以上）からの移し替えは、スキーマを変えるときに本節へ足す。
5. `PRAGMA integrity_check` の結果が `ok` でない（または 3）: 暗号化したままのファイルを
   `<ファイル名>.corrupt-<epoch 秒>` へ一度だけ複写する。複写に失敗したら保存を止める。同じ名前の複写が
   既にあるときは、中身が同じなら複写済みとし、違えば複写に失敗したものとして扱う。複写の後は、
   v1 のストア、v1 の退避の順に、「ある」方から移し直す（印は `v1_migrated`。v1 のストアから移したときは
   移行の手順 5 で退避へ移す）。どちらも無いか、移し直しに失敗したときは空のストアを作り直す（印は `rebuilt`）。
   どちらかが読めないときも、読めないファイルは動かさずに次へ進む。どの場合も学習を続ける。
   破損からの作り直しは、その起動の間、診断 D-010 の warning に出す（`docs/diagnostics-compat-spec.md` §12.2）。
   ログには件数と理由だけを出し、行の内容は出さない。

以下の 6・7 は、v2 を 2〜5 で読めた後に限る。

6. 印が無い（移行の検証が済んでいない v2）:
   - v1 のストアがある: v2 を消し、v1 からの移行をやり直す。
   - v1 のストアが無い: v1 の退避から移し直す。退避が無ければ空のストアを作り直す（印は `rebuilt`）。
   - v1 のストアか、（v1 のストアが無いときの）v1 の退避が読めない: v2 も v1 の側も動かさず、空のストアで
     動いて保存を止める。
7. 印があり、v1 のストアがある（移行の手順 5 の前に止まった）: v1 の組を v2 の `typo_reading_pairs` に取り込む。
   同じ組は、`count` と `last_updated_at` をそれぞれ大きい方にする（列ごとの最大）。v2 の組は v1 から移した
   値を含むので、加算すると同じ履歴を二重に数えるためである（`docs/learning-data-management-spec.md` §4.4 の
   import は別の写しを合わせるので回数を足す）。v2 を保存してから、移行の手順 5 で v1 のストアを退避へ移す。
   - 印があり、v1 のストアが読めない: v2 を使い、v1 のストアを動かさない。その間、読みの組の忘却は
     v1 のストアへ及ぼせないので失敗として返す（全削除は読まずに消せるので行う）。
8. それ以外は v2 を使う。

判定と書き込みの時点：pipe モードの Host は、待ち受けの前に v2 を読み、ファイルを書きも動かしもせずに済む結果
（判定 2・4・8 と、判定 7 の「v1 のストアが読めない」）なら、それを使う。v2 が無い、破損している、印が無い、または
v1 のストアが残っているときは、待ち受けに成功した後、最初の接続に答える前に、判定 1 から読み直して、移行、作り直し、
取り込みを行う。待ち受けに失敗した Host がこれらを行うと、先に動いている Host がその間に保存した v2 を、v1 から作った
内容で置き換えるか、移行の失敗の片付けで消すためである。待ち受けに失敗した Host は、typo のどのファイルも書かず、
動かさない（`docs/learning-data-management-spec.md` §11.1「待ち受けの前の保存」）。stdio モードの Host は pipe を
取らないので、要求を読む前に判定と書き込みを行う。
待ち受けの前の結果を使う Host は、待ち受けの後に v2 を読み直さない。そのため、読んだ後に先の Host が保存や忘却をして終わり、
この Host が待ち受けに成功したときは、待ち受けの前に読んだ内容で v2 を保存する。

`integrity_check` は起動時に毎回、DB 全体に対して行う。`.corrupt-*` の複写は全削除で消し、忘却は複写に及ばない
（`docs/user-learning-enhancement-spec.md` §3.1 の学習ストアと同じ扱い。手順は下記の「学習の削除」）。

**既知の制約（旧版の Host への戻し）**: v2 を読めない旧版の Host に戻すと、旧版は v1 のストアだけを使う
（移行で退避へ移した後なら空から始める）。旧版で行った観測は判定 7 で v2 に取り込むが、旧版で行った
忘却と全削除は v2 に届かず、新しい Host に戻すと消した組が提示されうる。旧版の Host への戻しは本節の
対象外とし、この経路の整合は保証しない。

#### 同時書き込み

- `journal_mode` は `MEMORY` とする。ジャーナルをディスクに作らない。WAL は使わない。
- 書き込むプロセスは Host だけとする。設定アプリと `azookey_diag` は v2 のファイルを直接開かず、
  学習データの操作は Host への IPC（`docs/learning-data-management-spec.md` §4）を通す。
- 排他は `RewriteProtectedText` が取る file lock（`AcquireExclusiveFileLockForPath`）と atomic replace に従う。
  writer の一覧は `docs/learning-data-management-spec.md` §14 が持つ。
- ストアは自分のロックを持たず、読み書きの直列化は呼び出し側が行う（v1 と同じ）。

#### v1 からの移行

1. v1 を v1 の `Load` で読み、各組を `typo_reading_pairs` の行にする（`count` と `last_updated_at` は
   v1 の値をそのまま使う）。保持上限はこの段階では当てない。
2. v2 を印なしで保存する。
3. v2 を読み戻し、復号、`integrity_check`、行数の一致を確かめる。
4. 確かめられたら、印を `v1_migrated` にして v2 を保存し直す。
5. v1 のストアから移したときは、v1 のストアを v1 の退避へ移す（暗号化したまま。平文に戻さない）。
   - 退避が無い: v1 のストアを退避へ rename する。
   - 退避がある: 退避を置き換えない。退避の内容の後ろに v1 のストアの内容をそのまま足したものを退避として書き
     （DPAPI 暗号化と atomic replace）、書けてから v1 のストアを消す。退避の内容が改行で終わらないときは、
     最後の行と v1 のストアの 1 行目がつながらないよう、間に改行を 1 つ補う。v1 の parser は同じ組の後の行で前の行を
     上書きし、2 行目以降の `#` の行を読み飛ばすので、合わせた退避を読むと v1 のストアの値が勝つ。退避と
     v1 のストアの解析できない行も、バイト列のまま残る。
   - 退避が読めない: 足さず、v1 のストアも退避も動かさない（判定 7 の「v1 のストアが読めない」と同じく、
     読みの組の忘却は失敗として返す）。
   - v1 の退避から移したときは何も動かさない。

- v1 のストアから移す 1〜4 のどこかで失敗したら、v2 を書けていれば消し、その起動は下記の「v1 のまま読む」で動く。
  v2 を消せなくても、印の無い v2 は次の起動の判定 6 で消してやり直す。v1 の退避から移す途中で失敗したときは、
  判定 1 のとおり空のストアで動いて保存を止める。
- 5 だけが失敗したときは v2 を使い、次の起動の判定 7 で取り込みと 5 をやり直す。
- v1 の `Load` が解析できない行を報告したときも、読めた行で移す。v1 のストアは v1 の退避として残るので、
  解析できなかった行は退避に残る。
- 設定のモード（`typoCorrectionMode` の `auto_replace` など）の読み替えはストアの移行と別で、§12.14 が持つ。

**v1 のまま読む**: v1 のストアからの移行に失敗した起動では、Host は v1 のストアを M35 の規則（§5-1・§6）のまま
使い、v2 を持たない。

- 観測は v1 のストアに保存する。パターンと `typo_events` は保存しない。
- 忘却と全削除は v1 のストアに及ぼし（`docs/learning-data-management-spec.md` §4.2・§4.6）、v1 の退避が
  あれば下記の「学習の削除」と同じく退避にも及ぼす。
- 保持上限は当てない（v1 の `Lookup` の期限が効く）。
- 次の起動で移行をやり直す。

#### 学習の削除

一覧と忘却の id（`docs/learning-data-management-spec.md` §4.1）は次のとおり導く。

- 読みの組: チャネルを空、読みを誤った読み、表記を正しい読みとする（v1 と同じ）。移行の前後で id は変わらない。
- パターン: チャネルを `pattern`、読みを `observed_pattern`、表記を `intended_pattern` とする。
  一覧の entry の `channel` に `pattern` を出して、読みの組と見分ける。
  `typo_type` と `keyboard_layout` だけが違う行は 1 entry に畳み、`weight` を採用の回数の合計、metadata の
  `accept_count` / `reject_count` をそれぞれの合計、最終更新を `updated_at` の最大とする。

忘却（`ForgetLearningEntry`、`store` は `typo`）:

- パターンなら、該当する `typo_patterns` の行と、その `pattern_id` を持つ `typo_events` の行を消す。
- 読みの組なら、`typo_reading_pairs` の行と、`observed_reading` と `corrected_reading` が同じ組の
  `typo_events` の行を消し、v1 の退避（と、残っていれば v1 のストア）からも同じ組を除く。
- 書く順: v1 の退避と v1 のストアを先に書き戻し、成功してから v2 を保存する。書き戻しに失敗したとき、
  または v1 の退避か v1 のストアが読めないときは、v2 を変えずに忘却を失敗として返す。v2 の保存に失敗したら `save_failed` を返し、公開済みの内容を保つ
  （v1 の側からは組が除かれたままになるが、消した学習が戻る向きの不整合は生じない）。
- v1 の側の書き戻しでは、除く組の行だけを除き、解析できない行を含むほかのバイト列は保つ
  （`LearningStore` の M7 ファイルへの書き戻しと同じ。`docs/learning-data-management-spec.md` §4.2）。

全削除（`ResetLearningStore`、`store` は `typo`）: `typo_patterns`、`typo_events`、`typo_reading_pairs` の
全行を消し、v1 の退避（と、残っていれば v1 のストア）、v2 の破損時の複写（`.corrupt-*`）、M34 の残りを消す。
`typo_settings` は学習ではないので残す。次の順に処理する。

1. 読み込みに失敗して保存を止めているときは、何も変えずに `save_failed` を返す。
2. v1 の退避、M34 の残り（`docs/learning-data-management-spec.md` §4.6 の「M34 の削除順」）、v1 のストア、
   v2 の破損時の複写を消す。複写は、v2 の DB の名前に `.corrupt-` を付けたものと、暗号化したファイル（`.enc`）の
   名前に付けたものの両方を消す（判定 5 は、その時点で
   格納されていた方の名前で複写する）。失敗したら `save_failed` を返す。このとき一部だけ消えていることが
   あるが、Host が提示する内容（v2）は変わらない。
3. v2 のメモリ上の写しを空にして保存する。失敗したら、公開済みの内容を保って `save_failed` を返す。
   v1 の側は既に無いので、消した学習が破損時の移し直しで戻ることは無い。

「v1 のまま読む」起動では、v1 の退避、v2 の破損時の複写、M34 の残り（手順 2 と同じ順）を先に消し、その後で
v1 のストアを空にして保存する。どちらで失敗しても `save_failed` を返し、Host が提示する内容（v1 のストア）は失敗の前と
変わらない。
いずれの経路でも、`save_failed` の後に Host が提示する学習の内容が変わらないという
`docs/learning-data-management-spec.md` §4.6 の契約を満たす。変わりうるのは v1 の側の写し、v2 の破損時の複写、
M34 の残りだけである。

- 消した値がページの残りとして保存されないよう、`PRAGMA secure_delete` を常に `ON` にする。
  忘却と全削除の後は `VACUUM` してから保存する。
- v2 の忘却と全削除は、DB の写しを変えて保存し、保存できたときだけ写しを公開する。書く間の補正の照会と flush の
  扱いは `docs/learning-data-management-spec.md` §4.5 に従う。
- v1 の退避を削除の範囲に入れるのは、残すと破損時の移し直しで消した学習が戻るためである。
- v2 の破損時の複写を全削除の範囲に入れるのは、複写が `typo_events` を含む DB 全体を持ち、残すと全削除の後も
  学習が残るためである。忘却は複写に及ばない。暗号化した複写から 1 組だけを除くことはしない。
- M34 の残りの旧平文を v1 のストアより先に消すのは、v1 のストア（`.enc`）が無く旧平文だけが残ると、次の起動で
  `ReadProtectedText` が旧平文を v1 のストアとして読み、判定 7（v2 が無ければ判定 1 の移行）で旧平文の組を v2 に
  取り込んで、消した学習が戻るためである。`.bak` を v1 のストアより先に消すのは、途中で失敗したときに、`.enc` の無い
  `.bak`（平文の入力の履歴だけが残り、M34 が残った退避とみなして保存を止める状態）を作らないためである。
  M34 の残りの中の順（v1 のストアの `.enc` があれば旧平文、`.bak`、無ければ `.bak`、旧平文）と理由は
  `docs/learning-data-management-spec.md` §4.6 のとおりである。`.enc` が無いときに旧平文の削除だけが失敗して
  残る状態は、削除の前から旧平文を v1 のストアとして読む状態から `.bak` が消えただけであり、上の理由で避ける状態
  （消した `.enc` に代わって旧平文が v1 のストアとして読まれる状態）とは違う。

#### バックアップと export

backup の entry は `docs/learning-data-management-spec.md` §5・§5.1 が持つ。v2 の読みの組は item
`typo_corrections`（v1 の TSV）に、パターンは item `typo_patterns` に書き、`typo_events` は入れない。
どちらの item もテキストとして解析し、archive のバイト列を SQLite として開かない。

「v1 のまま読む」起動では item `typo_corrections` だけを書き、import の item `typo_patterns` は取り込まずに
skipped に数える。

#### 保持上限

`typo_events` と `typo_reading_pairs` は、それぞれ次の早く当たる方で古い行から消す。保存の直前に当てる。
印の無い v2（移行の検証の前）には当てない。

- 期間: 180 日（`created_at` / `last_updated_at` から。v1 の `Lookup` の期限と同じ）
- 件数: 10000 行（`docs/user-learning-enhancement-spec.md` §3.1.1 の `learning_max_records` と同じ）

`typo_patterns` は件数だけを上限（10000 行）とし、`updated_at` の古い行から消す。消すパターンの
`pattern_id` を持つ `typo_events` の行も消す。backup の import の merge も、表が上限に達した後の新しいキーは
取り込まずに skipped に数える（既にあるキーとの merge は続ける）。

どれも初期値であり、M52 で校正する。

`typo_events` は §12.11 の `aggressive` の第一候補化の判定（読みの組の採用履歴）にも使う。上限や忘却、
全削除で組の行が消えると、その組の仮説は第一候補にならない側に倒れる（通常の枠には置く）。backup の item は
`typo_events` を持たないので、取り込んだパターンも、その後に組の採用が記録されるまでは第一候補にならない。
Host は組ごとの採用・拒否の数を `typo_events` の全体から読み、パターンの索引とともにメモリに持つ。
`typoCorrection.recordAppName`（§12.14）が true の間は、パターンと app ごとの採用の数（§12.9 の `dominant_app`）も
同じように持ち、false にすると、typo ストアを引く次の照会で捨てる。パターンのイベントの記録と保存では、変わった分
（記録した行、保存の上限で消えた行）だけをそれぞれに反映する。反映できないものがあればそれだけを捨て、反映の途中でメモリが足りなく
なったときと、ストアの差し替え、削除、取り込みでは、すべてを捨てる。捨てたものは次の照会で全体を読み直す。途中で
止まった読み直しの結果は、その照会だけに使い、メモリに持たない。

保存で消えた行は、書き込みに失敗しても反映する。上限はメモリ上の DB に当ててから書くので、失敗した保存でも、
上限を超えた行はメモリ上の DB から消えている。保存できていない観測はメモリに残り、次の保存で書く。
v2 の忘却と全削除は、DB の写しに上限を当てて書くので、失敗しても公開済みの DB は変わらない。

### 12.9 信頼度更新

`confidence` は logit 空間で線形に積み上げ、sigmoid で `(0, 1)` に写してから
`[min_confidence, max_confidence]` にクランプする。各項は logit（対数オッズ）
単位で定義する。

```
days_idle    = max(0, (now_epoch_sec - last_used_at) / 86400)
recency_bonus = B_rec * (2 * exp(-ln(2) * days_idle / recency_half_life) - 1)
                // 値域 [-B_rec, +B_rec]。直近利用で +、放置で −。
                // recency_half_life は真の半減期: days_idle == recency_half_life
                // で exp 項が 0.5 になり recency_bonus = 0（中立）。ln(2) 係数を
                // 省くと半減期にならない（M54 §5 と同じ正規化）。
app_specific_bonus =
    B_app   if typoCorrection.recordAppName            // §12.14
            and current_app == dominant_app(pattern)   // accept 多数派 app
    else 0

raw_conf   = sigmoid(
               base
             + accept_count * accept_weight
             - reject_count * reject_weight
             + recency_bonus
             + app_specific_bonus
             )
confidence = clamp(raw_conf, min_confidence, max_confidence)
```

初期パラメータ:

| パラメータ | 値 | 意味 / 根拠 |
|---|---:|---|
| `base` | 0.0 | logit(0.5)。実績ゼロの新規パターンは中立 0.5 から始める。 |
| `accept_weight` | 0.25 | logit 増分。bonus 無しでは採用約 4 回で `minConfidenceForRanking`（0.70 ≈ logit 0.847）相当。ただし warm-up は confidence ではなく件数ゲート（§12.11、`accept_count >= typo_min_count`）で担保する。 |
| `reject_weight` | 0.45 | 拒否の logit 減分。採用の約 1.8 倍。**拒否を採用より強く**し、1 回の誤補正拒否を 2 回弱の採用で相殺する。 |
| `recency_half_life` | 60 日 | `recency_bonus` の減衰時定数。`docs/user-learning-enhancement-spec.md` §5（打ち間違えパターン 60 日）と一致させる。 |
| `B_rec` | 0.30 | `recency_bonus` の振幅（logit）。放置パターンを最大 0.30 減点。 |
| `B_app` | 0.20 | app 一致時の小さな加点（logit）。app をまたいだ過剰一般化を防ぐ弱さ。 |
| `max_confidence` | 0.95 | 上限。常に「もしかして」で覆せる余地を残す。 |
| `min_confidence` | 0.05 | 下限。完全な 0 にせず再学習の余地を残す。 |

- **拒否の重みを採用より強くする**。誤補正は IME 体験を大きく壊すため、学習は
  保守的に行う。
- **warm-up は confidence ではなく独立した件数ゲートで担保する**。`recency_bonus`
  （直近 +0.30）に `app_specific_bonus`（同 app +0.20）まで足すと、採用 2 回でも
  logit = `2×0.25 + 0.30 + 0.20 = 1.0` → `sigmoid ≈ 0.73` となり、bonus だけで
  `minConfidenceForRanking`（0.70）を越える（しきい値の判定に app の加点は入れない（下記）が、係数の
  値しだいで残りの加点だけでも起こる）。confidence の値に warm-up を
  依存させない。代わりに §12.11 の **件数ゲート `accept_count >= typo_min_count`
  （既定 3）を confidence と独立した必須条件**として課し、bonus の有無に関わらず
  3 回の採用実績を経るまで `rank` / `aggressive` に昇格させない。confidence は
  順位付けの強さを表し、件数ゲートは昇格可否を表す（役割を分離する）。
- `dominant_app(pattern)` は当該パターンの `typo_events`（§12.8）で
  `event_type='typo_accept'` が最多の `app_name`。同数・該当なしは bonus 0。Host が 1 つのパターンとして
  合算する行（`keyboard_layout` だけが違う行）は、イベントもまとめて数える。
- `app_specific_bonus` を含めた `confidence` は、`typo_score` の積の `typo_confidence`（§12.10）にだけ使う。仮説の
  生成（§12.4）、しきい値の判定と第一候補の選び方（§12.11）、`P_lowconf` の項には、含めない値を使う。app の一致で
  変わるのは枠の中の順と、その順で決まるもの（上限の内に入る語、NLL の対象の語、§12.16 で変換し直す枠の先頭の
  語）だけである。
- `current_app` は、`QueryCandidates` の要求の `app` のプロセス名を、記録するとき（§12.12）と同じ規則で正規化した
  名前とする。要求に `app` が無いとき、§12.12 で NULL にする名前のとき、`secure` か学習不許可
  （`learning_allowed = false`）の要求では加点しない。`live` の要求、区切りの変換、`QueryBatchConversion` も加点しない。
  TIP が `app` を入れる要求は、照会が `docs/app-profile-spec.md` §3.1、確定と訂正が
  `docs/user-learning-enhancement-spec.md` §4.1 に従う。
- app ごとの採用の数（§12.8）は、Host の起動後か `recordAppName` を true にした後の最初の照会が全体を読むので、その
  1 回だけ遅くなる。DEV-2635 では、モデル無しの Release build で、開発機で 1 回ずつ、条件ごとに 2 回実行して測った
  （2 回目の実行は全体に遅く、値はばらつく。以下は「1 回目 / 2 回目」の p50）。
  - 読み取りだけの時間は、イベント 100 件で 0.17 / 0.18 ms、10000 件・1000 パターンで 21 / 35 ms、10000 件・10000
    パターンで 21 / 33 ms だった（最大 80 ms）。
  - 最初の照会は、`recordAppName` が false から true で、それぞれ 3.1 → 3.8 / 4.1 → 4.4 ms、5.3 → 21.7 / 7.5 → 27.5 ms、
    33 → 45 / 77 → 83 ms になった。10000 パターンでは false でも遅い回が 50 ms を超えた（p95 55 / 269 ms）。
  - 2 回目以降の照会は 2.7〜4.3 ms だった。
- `last_used_at` は採用（`typo_accept`）で更新し、拒否（`typo_reject`）では更新しない。拒否で
  `recency_bonus` が上がらないようにするためである。採用の無いパターン（`last_used_at` が NULL）は
  `recency_bonus` を 0 とする。
- `typo_patterns.confidence` 列には `app_specific_bonus` を含めない値を、イベントと import のたびに求め直して
  持つ。app の加点は、問い合わせの時点の app で加える。
- `accept_weight` / `reject_weight` / `B_rec` / `B_app` は初期値であり M52 で
  校正する（§12.16）。`reject_weight > accept_weight` の不変条件は固定する。

#### 12.9.1 採用と拒否の記録

`accept_count` / `reject_count` と `typo_events`（§12.8）は、Host が確定の観測から次のとおり記録する。
記録の形は §12.8 のスキーマのままとし、IPC と TIP は変えない。

記録するもの:

- 採用（`typo_accept`）: 確定した語（`CommitObservation` の `chosen`、`CommitSegmentsObservation` の文節ごとの `chosen`）の
  表層と読みが、同じ接続が同じ打った読み（要求または文節の `reading`）で受けた補正の語（下記の控え）の 1 つと一致する
  とき、その語の仮説のパターンに 1 件記録する。`shown` は問わない。文節の確定では、TIP が確定した語を `shown` から
  除いて送るためである（`docs/romaji-batch-conversion-spec.md` §6.4.4）。採用は 1 回の確定（文節の確定では 1 文節）につき
  1 件までとする。
- 拒否（`typo_reject`）は次の 2 つだけとする。
  - R1: `aggressive` で第一候補に置いた補正の語が `shown` にあり、別の語を確定したとき。その語のパターンに 1 件記録する。
    確定した語が、第一候補の語と同じ読み・同じパターンの補正の語（§12.16 で変換し直した語が先頭に出たときの辞書の語など）
    なら、第一候補の補正を受け入れたので記録しない（採用だけを記録する。DEV-2406）。
  - R2: 採用を記録した確定を、`CommitCorrection`（`docs/user-learning-enhancement-spec.md` §4.1 の `undo` と `reconvert`）で
    取り消したとき。採用を記録したパターンに 1 件記録する。
- 表示しただけで選ばれなかった補正の語（`rank` の枠と「もしかして」の枠）は記録しない。表示のたびに拒否を記録すると、
  拒否の重みが採用より強いので、よく当たる汎用のパターンが表示の回数だけ下がるためである。
- v1 の読みの組の候補（§5-2）は本節の対象にしない。読みの組は `ObserveTypo` が学習する。

補正の語の控え:

- Host は、§12.7 の v2 枠の語（§12.16 の変換し直しで足した語を含む）を置いた応答について、接続と打った読みごとに、
  各語の表層、仮説の読み、§12.12.1 のパターン、`typo_type`、第一候補に置いたかを控える。控えを作るのは、`live` でない
  `QueryCandidates` の応答と、`QueryBatchConversion` の文節ごとの候補（文節の読みを打った読みとする）だけである。
  パターンを作れない仮説の語は控えない。
- 同じ接続と打った読みの控えは、上の要求の後の応答で置き換え、補正の語の無い応答では消す。取り消した要求と、ほかの要求
  （`live` の要求と live 変換を含む）では変えない。
- 控えは、要求で判る学習の条件を満たすときだけ作る。`QueryCandidates` では `secure == false` と
  `learning_allowed == true`、`learning_allowed` を持たない `QueryBatchConversion` では `secure == false` を求め、
  どちらも Host の privacy と学習の許可、SafeMode が学習を許すことを求める。secure の要求は補正しない（§12.12.2）。
- 控えは接続ごとに最大 64 件、5 分で失効させ（露出トレースの控えと同じ値）、あふれたら古いものから捨てる。
  `typoCorrection.learnPersonalPatterns`（§12.14）によらず作る。

補正後の読みで学習した確定の記録:

- Host は接続ごとに、その接続の直近の確定の観測について、控えと照合した語（下の「通常の学習との関係」で補正後の読みで
  学習した語）と、R1 を記録したときはそのパターンを持つ（以下「記録」）。語ごとに打った読み、補正後の読み、表層、採用を
  記録したときはそのパターンを持ち、ほかに要求の `observation_id` を持つ。
- 同じ接続の確定の観測のたびに作り直す。下の条件 1 を欠く観測では空にする。作り直す前の記録（1 つ前の記録）は、`undo` の
  照合にだけ、さらに次の確定の観測まで残す。確定の取り消しの後の選び直し（`docs/commit-undo-spec.md` §7）では、TIP が選び
  直した確定の観測を `undo` より先に送るためである。時間では失効させない。TIP の忘却（`docs/legacy-parity-spec.md` §7.2）と
  即 Backspace の `undo`（`docs/user-learning-enhancement-spec.md` §4.1）は、直前の確定だけを指す。
- 次の 2 つで使う。照合は直近の記録から先に行う。
  - `CommitCorrection` の `undo` で、`rejected_surface` が記録（直近か 1 つ前）の語の表層と、`reading` が語の打った読みと
    一致するとき。`reconvert` で、`target_observation_id` が直近の記録の `observation_id` と、`rejected_surface` が語の
    表層と一致するとき。`reconvert` は直前の確定に限らずどの文字列にも掛けられ、`target_observation_id` は露出トレースが
    許されたときにしか届かないので、それが無い `reconvert` は照合せず、`correction_reject` を要求の `reading`
    （逆変換の読み）の行に記録する（`docs/user-learning-enhancement-spec.md` §4.1 のまま）。
    `undo` に `target_observation_id` があるときは、記録の `observation_id` と一致することも求める。
    照合した語に採用を記録していれば R2 を 1 件記録する。ただし 1 つ前の記録と照合し、それを置き換えた確定の観測が
    同じパターンに R1 を記録していたときは記録しない（1 回の選び直しで拒否は 1 件）。どちらでも、`correction_reject` は
    補正後の読みの行に入れる（下記）。
    照合した語は記録から除かず、照合済みの印を付けて、以後の `CommitCorrection` では照合しない。忘却の照合には残す。
    即 Backspace の `undo` の後も、TIP は直前の確定の組を保持し、その組で忘却を送るためである（`docs/legacy-parity-spec.md`
    §7.2）。
  - 同じ接続の `ForgetLearningEntry`（読みと表層を指す形）が直近の記録の語の打った読みと表層に一致するとき。Host は
    補正後の読みと表層で、`LearningStore` の行、M7 ファイルの行、変換器の確定履歴を忘れる（`docs/learning-data-management-spec.md`
    §4.2 の組の忘却が消すもののうち、露出トレースを除いたもの）。TIP は打った読みで忘却を送るので、読み替えないと補正後の
    読みの行と確定履歴が残る。露出トレースの削除は送られた組のまま照らす。照合した語は記録から除く。typo ストアの
    パターンの採用は残す（パターンは語の学習ではなく、消すのは §12.8 の忘却である）。

控えと記録の扱い:

- どちらも打った読みを持つので、メモリだけに置き、ディスクとログに出さない。ログには記録した件数と event の種別だけを
  出す。
- 次のときに、どちらも消す。Host の `privacy_mode_secure` が立つとき、Host の学習の許可が外れるとき（privacy の学習の
  許可と SafeMode）、同じ接続から secure か学習不可の要求（`QueryCandidates` の `secure == true` か
  `learning_allowed == false`、`QueryBatchConversion` の `secure == true`）を受けたとき、接続が閉じたとき、ストアを
  差し替えるとき、§12.8 の忘却と全削除、`docs/learning-data-management-spec.md` §4.6 の全削除。TIP は学習不可の確定では
  観測を送らないので、記録を置き換える契機だけでは打った読みがメモリに残り続けるためである。
- 控えに無い確定（失効した、あふれた、控えを作れなかった）は、補正の語の確定として扱わない。記録せず、通常の学習は
  打った読みで入れる（既知の制約）。
- TIP が `target_observation_id` を付けるのは、露出トレース（`reranker.exposureTraceEnabled`。既定は無効、
  `docs/neural-reranker-spec.md` §8）が有効で、描画した候補窓から選んだ、文節に分かれない確定だけである。既定の設定では
  `reconvert` を照合しないので、R2 は `undo` で取り消したときだけ記録する（既知の制約）。
- 照合は `observation_id` の重複の判定（`docs/user-learning-enhancement-spec.md` §4.1）の後に行い、再送された観測では
  記録しない。

記録の条件（どれかを欠けば、採用も拒否も記録しない）:

1. 確定の学習ゲートを通る（§12.12.2。受理済み接続の `secure_flag`、要求の `secure == false` と `learning_allowed == true`、
   Host の privacy と学習の許可、SafeMode）。
2. `typoCorrection.learnPersonalPatterns` が true である。
3. ストアが記録を受け付ける（§12.12.2 の入口で止めていない）。
4. 実効の補正モードが `off` でない。

`typo_events` の行には、`observed_reading` に打った読み、`corrected_reading` に仮説の読み、`selected_surface` に補正の語の
表層（R1 では選ばれなかった補正の語の表層）を入れる。`app_name` と `left_context_hash` は §12.12 に従う。
`last_used_at` と `confidence` の更新は §12.9 のとおりである。

通常の学習との関係: 控えと照合した確定は、通常の学習（`docs/user-learning-enhancement-spec.md` §4 の `LearningStore`
の `typo_accept`、変換器の確定履歴、新語の候補）にも、打った読みではなく補正後の読み（`chosen` の読み）で入れる。打った
読みで入れると、例えば「てんき」で「電気」を確定したとき、てんき→電気 が通常の学習として強く結び付き、§12.8 の忘却と
全削除でも消えないためである。この扱いは条件 1 だけを求め、条件 2〜4 によらない。
R1 と R2 は語の否定ではないので、`LearningStore` に `typo_reject` を入れない。

記録はこのスキーマのままなので、M52 ベンチ（§12.16）は、評価行の `raw_keys` と意図した読みから仮説のパターンを作り、
`RecordPatternEvent` で採用を入れた学習済みのストアを合成して固定できる。運用で記録したストアを写す必要はない。

### 12.10 スコアリング

補正候補のスコアは、`[0, 1]` 値域の因子の積から `overcorrection_penalty`
（加法・`[0, 1]`）を引いて求める。各因子は **1.0 を中立**とし、欠ける情報
（M48 app / M57 context など未完了）は 1.0 にフォールバックする。

```
app_factor_typo = min(1.0, app_profile_weight)   // M54 §6.1 を [0,1] に丸める（下記）

typo_score = clamp(
    typo_confidence            // §12.9。[min_confidence, max_confidence]
  × dictionary_hit_score       // 補正後読みの最良候補の正規化スコア。ヒットなしは §12.4.4 で棄却済
  × context_score              // M57 ModernBERT 文脈自然度 [0,1]。M57 未使用時は 1.0
  × app_factor_typo            // [0,1]。同 app/不明=1.0、別 app=W_diff(0.8)。M48 未完了時は 1.0
  × reading_similarity_score   // = 1 - normalized_edit_distance(observed, corrected)
  - overcorrection_penalty,    // 下記
    0.0, 1.0)

overcorrection_penalty =
    P_reject     if net_reject(pattern) >= 1                  // 既定 0.50。過去に拒否
  + P_strong_top1 * max(0, s1_strength - S_STRONG)           // 既定 P=0.40, S_STRONG=0.85
  + P_lowconf    * max(0, minConfidenceForRanking - typo_confidence)  // 既定 0.50
```

- `app_factor_typo` は M54 §6.1 の `app_profile_weight`（同 app 1.2 / 別 app
  0.8 / 不明 1.0）を `min(1.0, ·)` で `[0, 1]` に丸めた typo 専用因子。**この
  因子では app 一致を加点しない**（同 app でも 1.0 = 中立にとどめ、別 app は
  0.8 に減点）。M54 の `user_score`（純粋な乗算合成で 1.2 倍まで許す）と異なり、
  ここで 1.2 を許すと §12.10 冒頭の「因子は `[0,1]`・1.0 中立」契約を破り、
  clamp 前に app 一致が補正候補を第一候補へ押し上げる隠れ boost になる。
  §12.11 の「app 一致だけで top 化させない」誤補正防止方針と整合させるため、
  上限を 1.0 に固定する。app 一致の加点は §12.9 の `B_app` だけとし、第一候補の選び方には入れない（§12.11）。
- `net_reject(pattern) = max(0, reject_count - accept_count)`（M54 §6.2 と
  同じ純拒否の考え方）。
- `s1_strength` は **元読み top1 の絶対的な確からしさ** `[0, 1]` で、元 top1 の
  `dictionary_hit_score × context_score` で定義する。§12.5 の生スコア `r1`
  （converter の生の点数で、符号も値域も保証されない）とは別物で、こちらは
  「元 top1 がどれだけ強いか」を `[0,1]` で測る。元候補なし / `r1 <= 0` のときは
  `s1_strength = 0`（元 top1 は強くない）とする。M57 文脈スコア未使用時は
  `context_score = 1.0` フォールバック。
- 係数 `P_*` / `S_STRONG` は初期値であり M52（`typo_overcorrection_rate`）で
  校正する（§12.16）。
- Host は `dictionary_hit_score` を 1 とする（§12.4.4 で語のある仮説だけが残る）。仮説の語の辞書スコアで仮説を
  並べると、層の優先度が高い語（新語辞書のカタカナ語、技術用語）が正解の読みの語を押し出すため、仮説の語の辞書
  スコアは `typo_score` に入れない。`s1_strength` は、元の top1 が
  元の読みの辞書の語ならその辞書スコア（同じ表層の語が複数あればその最大値）を `D_FULL`（§12.16）で割って `[0, 1]` に
  収めた値、そうでなければ 0 とする。
  `context_score` と `app_factor_typo` は 1.0 とする。
  個人パターンの confidence（§12.2）は、照会の時点の §12.9 の値で、app bonus を含めない。上の式の
  積の `typo_confidence` だけは、§12.9 の条件を満たすときに app bonus を含める（`P_lowconf` の項には含めない）。

### 12.11 誤補正防止条件

§12.10 の `typo_score` に加え、**順位の上限（rank cap）** を次の閾値で課す。
補正候補を第一候補に昇格できるのは `aggressive` モードかつ全ガードを満たす
ときのみとする。

| 条件（しきい値） | 処理 |
|---|---|
| warm-up 未達（`accept_count < typo_min_count`、既定 3） | 個人パターンを `rank` / `aggressive` に昇格させない（confidence・bonus とは独立の必須ゲート） |
| 元 top1 が十分強い（`s1_strength >= S_STRONG`、既定 0.85） | 補正候補を元 top1 より上にしない（rank cap = 2 位以下） |
| 補正 confidence が低い（`typo_confidence < minConfidenceForRanking`、0.70） | 「もしかして」枠のみ（rank 非混在） |
| top 候補化の信頼不足（`typo_confidence < minConfidenceForTopCandidate`、0.90） | 第一候補にしない（**`typo_score` ではなく `typo_confidence` で判定**） |
| 読みの組の採用履歴が無い（打った読みと仮説の読みの組で、`typo_events` の採用が `kTypoLeadPairMinAccepts`（既定 1）未満か、拒否が採用を上回る） | 第一候補にしない（`typo_confidence` が足りていても、通常の枠に置く） |
| ユーザーが過去に拒否（`net_reject >= 1`） | `overcorrection_penalty` で強く減点（§12.10）し top 化不可 |
| 入力が短すぎる（`Utf8CharLength(reading) <= LEN_MIN`、既定 2 = 2 文字以下） | 補正しない（§12.5 で生成前に遮断） |
| M46 で secure と判定された入力 | 補正・学習ともに無効（§12.12.1 のゲートで遮断） |
| 解決済みの M48 `profileName` が ASCII の大文字小文字を無視して `code` に一致 | `rank` / `aggressive` の仮説の語は「もしかして」枠にのみ置く。最終フィルターの後に枠の前へ置ける通常候補がなければ、枠を作らない。発動ゲートは共通とする |

- **`typo_score` と昇格ゲートの役割分離**: `typo_score`（§12.10）は候補の
  **順位付け**にのみ使い、昇格可否のしきい値判定には使わない。`typo_score` は
  capped confidence（`max_confidence = 0.95`）に `reading_similarity_score`
  （= `1 - 1/編集距離長`、実 typo では常に < 1）を掛けるため構造的に上限が低く、
  例えば 1 編集・長さ n の補正は他因子が完璧でも `0.95 × (1 - 1/n)` までしか
  伸びず、`n < 19` だと 0.90 に決して届かない。これを top 化ゲートに使うと
  通常長（3〜8 文字）の typo が `aggressive` でも昇格不能になる。したがって
  ランキング閾値（0.70）/ top 化閾値（0.90）は **`typo_confidence`**（学習で
  0.95 まで到達しうる、パターンの信頼度）に対して評価する。`reading_similarity`
  は順位付け（`typo_score`）にのみ効かせ、昇格可否は塞がない。
- `minConfidenceForRanking`（0.70）/ `minConfidenceForTopCandidate`（0.90）は
  設定スキーマ §12.14 の同名フィールドと一致させ、ここで再定義しない。両者は
  `typo_confidence` に対するしきい値である。
- app 一致だけで第一候補にしない: しきい値の `typo_confidence` は `app_specific_bonus`（§12.9）を含めない値とする。
  `aggressive` の第一候補も、app bonus を含めない `typo_score` の順で枠に入る語から選ぶので、app の一致で第一候補が
  生まれることも、別の語に変わることもない。ただし、変換の候補が 1 つも無く、第一候補にする語も無いときは、枠が
  一覧の先頭に来るので、先頭に出る語は app bonus を含めた順で決まる。
- モード別の rank cap: `suggest` = 常に「もしかして」枠（元候補を一切上書き
  しない）、`rank` = `typo_confidence >= 0.70` で通常候補に混在（ただし元 top1
  が強ければ 2 位以下）、`aggressive` = 全ガード通過時のみ第一候補化。これは
  M52 で `--typo-mode rank`（FP 率）と `--typo-mode aggressive`（overcorrection
  率）を別管理する受け入れ基準（§12.15）と対応する。
  M48 の `code` プロファイルでは、§12.11 のガードに従い仮説の語を「もしかして」枠にのみ置く。
- **読みの組の採用履歴（DEV-2406）**: 抽象化したパターン（§12.9）は、学習した打ち間違いの読みだけでなく、
  正しく打った読みにも当たる。`typo_confidence` はパターン単位の信頼度なので、それだけで第一候補にすると、
  学習していない読みでも辞書の語が元の第一候補の前に出る。そこで `aggressive` の第一候補化には、打った読み
  （`observed_reading`）と仮説の読み（`corrected_reading`）の組で `typo_events`（§12.8）を数え、採用が
  `kTypoLeadPairMinAccepts` 以上で、かつ拒否の数を下回らないことを足す（採用と拒否が同数なら先頭化できる）。
  数えるのは組のイベントで、どのパターンに記録されたかは問わない。組の履歴が無い仮説も通常の枠には置く
  （`typo_score` と表示は変えない）。`typo_reading_pairs`（v1 の組）は打ち直しの検出だけが書き、仮説の語の
  採用は `typo_events` にしか入らないので、判定には使わない。`kTypoLeadPairMinAccepts`（1）と「拒否が採用を
  上回らない」の境界は未校正の定数で、§12.16 の計測で受け入れ案を満たした値を初期値とする。

### 12.12 プライバシー（v2）

| 項目 | 仕様 |
|---|---|
| `raw_keys` | 原則長期保存しない、抽象化パターンに変換して保存 |
| `typo pattern` | 抽象化して保存（`j_insert_after_u` 等） |
| `left_context` | hash 保存を標準（SHA-256 上位 4 bytes） |
| `app_name` | `typoCorrection.recordAppName`（§12.14）で保存と加点の ON/OFF を切り替える。既定は OFF（NULL）。下記 |
| 学習停止 | 必須（`enabled = false` でストア更新せず） |
| 全削除 | 必須（M49 と連携） |
| エクスポート | JSON / CSV（M49 と連携） |
| secret apps | 補正・学習ともに無効（M46。§12.12.2） |

`app_name` の保存と利用は次のとおりとする。

- `typoCorrection.recordAppName` が true の間、§12.9.1 で記録する `typo_events` の行に、要求のプロセス名を
  `NormalizeLearningAppName`（basename を ASCII 小文字にしたもの）で正規化して入れる。R1 と採用は確定の要求の、R2 は
  `CommitCorrection` の要求のプロセス名を使う。ウィンドウクラス、タイトル、フルパスは保存しない。
- false の間と、要求にアプリが無いときは NULL を入れる。
- 正規化した名前が 260 バイトを超えるか制御文字を含むときは、その行の `app_name` だけを NULL にし、イベントは記録する。
- 記録するかどうかは §12.9.1 の記録の条件 1〜4 で決まり、このキーは条件を足さない。
- 通常の学習ストアの行には、true の間もアプリ名を残さない（`docs/user-learning-enhancement-spec.md` §4.4）。
- true の間は、照会の要求のアプリを同じ規則で正規化し、`typo_score` の加点（§12.9 の `B_app`）にも使う。正規化した
  名前はログに出さない。
- false に戻しても、既存の行の `app_name` は消さない。§12.8 の保持上限、忘却、全削除で行ごと消える。残った行は、
  false の間は加点に使わず、true に戻すとまた数える。
- `typo_events` は backup に入らない（§12.8）。

#### 12.12.1 `raw_keys` のパターン抽象化スキーム

`raw_keys`（生の打鍵列）は **メモリ上で抽象化トークンへ変換した直後に破棄し、
永続化・ログ出力しない**。`typo_patterns.observed_pattern` /
`intended_pattern`（§12.8）に保存するのは原文ではなく抽象化トークンである。

抽象化は §12.4.1 Weighted Edit Graph が出力する編集操作列から構成する:

```
align(observed, intended) → 編集操作の列（各操作は 1 文字単位）
各操作を次のトークンに写す（prev は直前の文字、なければ '^'）:
  insertion(c, prev)      → "<c>_insert_after_<prev>"   例 "j_insert_after_u"
  deletion(c, prev)       → "<c>_delete_after_<prev>"
  substitution(a → b)     → "<a>_sub_<b>"               例 "z_sub_x"
  transposition(a, b)     → "<a><b>_swap"               例 "ts_swap"
observed_pattern  = 上記トークンを連結（複数編集時は '+' 区切り）
intended_pattern  = observed_pattern の各編集を補正の向きに反転したトークン列
```

- prev は、編集の直前に打ったキー（読みの側の仮説では直前の文字）とする。同じキーが続く中の余分と抜けは、
  連なりの最後に置く。`kiggou`（意図は `kigou`）は `g_insert_after_g`、`ketei`（意図は `kettei`）は
  `t_delete_after_t` になる。
- 反転は insertion と deletion を入れ替え、`<a>_sub_<b>` を `<b>_sub_<a>` に、`<a><b>_swap` を
  `<b><a>_swap` にする。`j_insert_after_u` の intended_pattern は `j_delete_after_u` である。
  observed_pattern が決まれば intended_pattern も決まる。
- 読みの側の仮説（§12.3 の表の組の置き換え）は、かなのトークン（`か_sub_が`）で表す。

プライバシー上の不変条件:

- トークンは **1 文字 + 直前 1 文字の局所コンテキスト**のみを含み、単語全体や
  原文の読みを復元できない。
- 抽象化アルファベットは `[a-z]` 打鍵・かな・ローマ字正規化記号に限定する。
  この集合外の文字（数字・記号・貼り付け由来の任意文字列）を含む `raw_keys`
  は **抽象化せず破棄**し、パターン化しない。これによりパスワードや貼り付け
  文字列を誤って取り込まない。
- `left_context` は §8 と同じく SHA-256 上位 4 bytes の hash で保存する
  （`docs/user-learning-enhancement-spec.md` §8.1 と同一算出式）。
- ストア（`learning/` の `TypoLearningStore`）は、`observed_pattern` と `intended_pattern` の両方について、
  上のトークンの文法、§12.13 の `raw_keys` の文字集合、編集 3 つまでという長さを検査し、外れた値を保存しない。
  補正エンジン（§12.4）は、1 つの仮説の編集を 2 つまでとし、`intended_pattern` を上の反転で作る。

#### 12.12.2 M46 secure 抑止との連携タイミング

M46 の実効 secure 判定に基づく抑止は **検出時点で評価する fail-closed**
とし、TIP（検出）と host（蓄積・適用）の二段で遮断する。M46 のプライバシー判定の
判定主体と二段ゲートの分界は `docs/privacy-and-secure-input-spec.md` §5.1.1 を
正典とし（前面アプリ由来の判定は TIP 側、host は fail-closed の二次ゲート）、
本節はそれを M55 の経路へ適用する。

**protocol v1 の学習イベント契約**: TIP は secure 判定をイベント時に評価し、
`learning_allowed` を `!secure`、グローバル privacy の学習許可、app profile の
private 禁止、学習経路固有の条件から決める。batch では学習対象でない確定を除外する。

Host は `ObserveTypo` / `CommitObservation` / `CommitSegmentsObservation` ごとに、
受理済み接続の `secure_flag`、非 secure かつ学習許可の Host 設定、当該イベントの
`secure == false` と `learning_allowed == true` をすべて要求する。
欠落・型不正は安全側の既定値で学習を拒否する。直近の `QueryCandidates` の
フラグを観測イベントへ流用しない。TIP は secure 遷移で保留観測をクリアする。

**M55 の補正適用に関する設計契約**: 補正候補の `Lookup` は学習と別軸とし、
private の学習停止を理由に予測を停止しない。secure 中は検出スナップショット、
`raw_keys` 送信、補正適用を停止する。M55 の適用ゲートは当該要求の secure 判定を
消費する経路として定義する。Host の候補要求処理は、`QueryCandidates.secure` が true の要求（欠落・型不正を
含む。§12.13）を、v1 の読みの組も含めて補正せず、その `raw_keys` も使わない。Host の `privacy_mode_secure` が
立っている間は、どの要求も補正しない。`QueryLiveConversion` と `QueryBatchConversion` も、それぞれの要求の `secure` で
同じに扱う。`learning_allowed` は補正適用の判定に用いない。要求の secure で補正を止める
この規則は、Host が要求の secure を補正の判定に用いず TIP が補正読みを捨てるとした DEV-1956 の決定を、
DEV-2149 で改めたものである。

privacy 対応 TIP は handshake に `secure_flag` を広告し、毎 `QueryCandidates` /
`ObserveTypo` / `CommitObservation` / `CommitSegmentsObservation` に
`secure` と `learning_allowed` を載せる。学習ゲートは広告済みでも欠落・型不正を拒否する。

v2 のストアは、呼び出し側が secure の間に学習を止める入口を持つ。止めている間は、読みの組の観測と
パターンのイベントを拒む。保存、忘却、全削除、import は止めず、通常どおり成功・失敗を返す（import は保存できれば
`status = success` を返す。`docs/learning-data-management-spec.md` §4.5）。拒んだ観測はメモリに入らないので、
secure の間の観測はディスクに書かない。保存の契機（同 §11 の flush、モデルロード境界、終了時）も止めないので、
止める前に観測して未保存のままの内容と、止めている間に import した内容は、止めたまま Host が終了しても
同 §11.1 の終了経路の区分どおりに保存する。
Host の学習ゲートに重ねる最後の段で、ゲートの代わりにはしない。起動時の読み込み（§12.8 の移行を含む）と
import の merge は学習ではないので止めない。
Host はこの入口を、公開した `privacy_mode_secure`（解析できない `settings.json` で fail-closed に立つものを含む）に
連動させ、起動時と `UpdateConfig` のたびに当てる。この学習の停止は要求ごとの `secure` には連動させない。
要求ごとの `secure` は補正の適用を止める判定であり（上の「M55 の補正適用に関する設計契約」）、学習の停止とは別である。
停止を観測とパターンのイベントの受け付けに限るのは、保存まで止めると、止めたまま終了したときに止める前の観測と
import の内容を失い、import に `io` を返す例外と解除の時点で保存する特例が要るためである。DEV-2149 で決めた
secure の間の「書込みの停止」を、DEV-2224 で学習の停止と読み替えたものである。

### 12.13 IPC（protocol v1 の加算的拡張）

v1 の `ObserveTypo` IPC に加え、既存 `QueryCandidates` の payload に
optional フィールドを追加する（エンベロープ schema 自体は変更しない）。payload の正典は
`ipc/include/azookey/ipc/Payloads.h` の `QueryCandidatesRequest` である（wire key は C++ のメンバ名と同じ）。
次の例は optional フィールドをすべて並べたもので、TIP の要求は `typo_correction_mode` を持たない（下記）:

```json
{
  "version": 1,
  "request_id": 300,
  "type": "QueryCandidates",
  "trace_id": "018fd2c2-...",
  "payload": {
    "reading": "こうしょう",
    "raw_keys": "kousyou",
    "left_context": "...",
    "app": {},
    "typo_correction_mode": "rank",
    "secure": false,
    "learning_allowed": true
  }
}
```

| フィールド | 型 | 意味 | 欠落時・不正時 |
|---|---|---|---|
| `raw_keys` | string | 打鍵したキーの列（ローマ字入力は小文字の英字）。TIP が送るのはローマ字入力の打鍵だけ。ひらがなは Host が受け取れる値で、かな入力の打鍵は送らない | 空。補正の手がかりを持たない（v1 動作） |
| `typo_correction_mode` | string（`off` / `suggest` / `rank` / `aggressive`） | 要求が求める補正モード（§12.6） | 空。Host 設定の実効値（§12.14）に従う（v1 動作） |

両フィールドは optional で、空なら wire に出さない。`MessageType` は既存 `QueryCandidates` のまま
再利用し、新規 enum 値は追加しない。M40 互換性ルールに従い、**`raw_keys` /
`typo_correction_mode` が**未指定のときは v1 動作に fallback する。

- **`raw_keys` の境界検証**: Host の parse（`ParseQueryCandidatesRequest`）は、`"secure": false` を
  明示した要求の `raw_keys` だけを残し、`secure` の欠落・型不正・`true` の要求では捨てる。
  `kMaxRawKeysBytes`（256 バイト）を超えるものと、§12.12.1 の文字集合（`a`〜`z`、`-`、`'`、
  ひらがな U+3041〜U+3096、長音符 U+30FC）の外の文字を 1 つでも含むものは、切り詰めずに全体を捨てる。
  送り手の codec（`BuildQueryCandidatesRequest`）も、secure の要求には `raw_keys` を載せない。
- **capability**: Host は Handshake 応答の capabilities に `raw_keys` を入れる。TIP は `raw_keys` を
  広告した Host にだけ `raw_keys` を送り、secure の入力では送らない（§12.12.2）。capability は要求を
  組み立てる時点の接続の Handshake で判定する。
- **TIP が送る値**: 打鍵ごとの `QueryCandidates` と変換窓の `QueryCandidates` に、打鍵したキーを小文字に
  して載せる（`QueryLiveConversion`・`QueryBatchConversion`・絵文字 trigger の要求には載せない）。キーが
  読みを綴る間だけで、カスタムローマ字表、文字集合の外（句読点は打った `,` などを保つので外れる）、上限を
  超えるときは送らない。TIP は `raw_keys` をログに出さない。
- **`typo_correction_mode` の値**: 4 値以外（v1 の `auto_replace` を含む）と文字列以外は未指定として parse する。
  TIP は設定を参照しない（§3）ので、TIP の要求はこのフィールドを持たない。
- **要求値は Host の実効値を上回らない**: Host は `typo_correction_mode` を補正の判定に使わず、Host 設定から
  決まる実効値（§12.14）で変換する。`raw_keys` は、実効値が `rank` か `aggressive` の要求で §12.4.1 の打鍵の
  経路にだけ使い、補正のモードを変えない。要求値を使う経路を足すときも、要求値で補正を強めない。Host の
  実効値が `off`（設定または SafeMode）のときと secure の要求のときは、要求値は Host の実効値を変えない。
- **先頭文節の要求**: 残りの読みを持つ先頭文節の要求は、Host の実効値によらず補正しない（`docs/segment-editing-spec.md` §5.3）。
- **互換**: protocol version は 1 を維持する。

| 組み合わせ | 挙動 |
|---|---|
| 新しい TIP と古い Host | 古い Host は capability `raw_keys` を広告しないので、TIP は `raw_keys` を送らない。古い Host は両フィールドを未知のキーとして読み飛ばす |
| 古い TIP と新しい Host | 古い TIP は両フィールドを送らない。Host は空として parse し、打鍵の経路の仮説を作らずに Host の実効値（§12.14）で変換する。`secure` を載せない要求は secure として parse するので、補正しない（§12.12.2）。`secure` を載せない `QueryLiveConversion` / `QueryBatchConversion` も同じ |
| 新しい TIP と新しい Host | TIP は secure でない要求に `raw_keys` を載せる。Host は境界検証を通ったものだけを保持し、実効値が `rank` か `aggressive` のとき打鍵の経路の仮説に使う |

> privacy フラグの欠落・型不正は `secure = true` /
> `learning_allowed = false` として parse する。これは parse エラーではない。
> 学習イベントの Host ゲートはこの値で拒否する。候補要求のフラグ伝達と
> M55 補正適用の責務は §12.12.2 の区別に従う。

- 両フラグは protocol v1 の加算的フィールドである。Host の候補要求処理では
  `secure` だけを補正適用の判定に使う（§12.12.2）。学習イベントでは当該イベントの値を検査する。
- **フィールド存在規約**: `secure_flag` を広告する TIP は毎 `QueryCandidates` /
  `ObserveTypo` / `CommitObservation` / `CommitSegmentsObservation` に
  `secure` と `learning_allowed` を載せる。
  フィールド欠落は capability 広告の有無だけで推定せず、当該要求ごとに検査する。
  欠落・型不正時の既定は `secure = true` / `learning_allowed = false` とする。
  Host の学習許可は受理済み接続の `secure_flag` と両フラグの許可を必要とする。

M55 の `raw_keys` 抑止・補正適用停止は §12.12.2 の設計契約に従う。

訂正候補だけを問い合わせる `QueryCorrections`（`MessageType` の値だけがあり、Dispatcher のハンドラを
持たない。`docs/ipc-persistence-hardening-spec.md` §6.3）は M55 が所有する（DEV-1959）。上の
`QueryCandidates` の加算的フィールドは補正の手がかりを運ぶだけで、`QueryCorrections` の payload と
ハンドラは M55 の補正エンジンの実装で定める。

#### `ObserveTypoRequest` への per-event `secure` / `learning_allowed`

`ObserveTypo` は fire-and-forget で対応する `QueryCandidates` を持たないため、
§7 の v1 `ObserveTypoRequest` が持つ `secure = true` と
`learning_allowed = false` のイベント単位の契約を v2 でも維持する。
同じイベント単位の契約を `CommitObservationRequest` と
`CommitSegmentsObservationRequest` にも適用する。protocol version は 1 を維持する。
古い TIP と新しい Host では学習を拒否し、新しい TIP と古い Host では TIP の抑止を維持する。
`ObserveTypoRequest` のフィールドと欠落時の既定は §7 の表のとおりである。

- `secure` / `learning_allowed` は当該イベントで判定した値であり、
  TIP は `!secure`、private / custom の学習許可、学習経路の条件を使う。
- Host は受理済み接続の `secure_flag`、非 secure かつ学習許可の Host 設定、
  `secure == false` かつ `learning_allowed == true` で蓄積可否を判定する。
  直近の候補要求から推定しない。
- 欠落・型不正は parse 成功と安全側の既定値に解決し、学習ゲートで拒否する。

### 12.14 設定スキーマ拡張

v2 は nested `typoCorrection.*` に集約する。型・既定・範囲の正典は `settings/mvp-settings.schema.json` の
`typoCorrection` であり、v1 の root `typoCorrectionMode` / `typoMinCount`（§8）も残す:

```json
{
  "typoCorrection": {
    "enabled": true,
    "mode": "suggest",
    "learnPersonalPatterns": true,
    "recordAppName": false,
    "keyboardLayout": "auto",
    "maxReadingHypotheses": 3,
    "minConfidenceForRanking": 0.70,
    "minConfidenceForTopCandidate": 0.90,
    "disableInSecretApps": true
  }
}
```

| キー | 既定 | 意味 | 不正な値のとき |
|---|---|---|---|
| `typoCorrection.enabled` | `true` | false は `mode` によらず補正も学習もしない（実効値 `off`） | 既定 |
| `typoCorrection.mode` | `suggest` | §12.6 の 4 モード。あれば root の `typoCorrectionMode` より優先する | 未設定と同じ（下の migration） |
| `typoCorrection.learnPersonalPatterns` | `true` | false は `ObserveTypo` の蓄積と §12.9.1 の採用と拒否の記録だけを止め、学習済みの補正は使い続ける | 既定 |
| `typoCorrection.recordAppName` | `false` | true は §12.9.1 で記録する `typo_events` の行に `app_name` を残し、照会の要求のアプリが一致するパターンの順位を加点する（§12.9）。false は NULL で、加点もしない（§12.12） | 既定 |
| `typoCorrection.keyboardLayout` | `auto` | §12.4.2 の配列。値は `auto` だけ | 既定 |
| `typoCorrection.maxReadingHypotheses` | `3` | 1 つの読みから作る §12.2 の補正 hypothesis の上限（1〜8）。§12.4.4 の辞書の制約の後に数える。`rank` / `aggressive` で §12.7 の枠に置く語数の上限でもあり、§12.16 の変換し直しで足す候補もこれに数える | 既定 |
| `typoCorrection.minConfidenceForRanking` | `0.70` | §12.5・§12.11 のしきい値（0〜1） | 既定。2 つの大小が逆（等しいを含む）なら両方を既定 |
| `typoCorrection.minConfidenceForTopCandidate` | `0.90` | §12.11 のしきい値（0〜1） | 同上 |
| `typoCorrection.disableInSecretApps` | `true` | M55 の適用ゲートが secure の入力で補正を止める（§12.11・§12.12.2）。schema は `false` を拒否する。Host の候補要求処理はこのキーを読まず、secure の要求と `privacy_mode_secure` の間は常に補正を止める（§12.12.2） | Host は `false` を読んでも `true` として扱う |

信頼度の 2 キーを除き、各キーは単独で既定へ戻り、不正な値が他のキーを巻き込まない。`typoCorrection` が
オブジェクトでなければ全体を無いものとして扱う。

**v1 互換性**: v1 設定 `typoCorrectionMode`（root レベル、3 値 enum）を持つ
設定ファイルを読む。`SettingsStore` は読み込みのたびに次の順で `typoCorrection.mode` を決める:

1. v2 の `typoCorrection.mode` が 4 値のどれかならそれを採用
2. v2 が未設定・空・不正で、v1 root `typoCorrectionMode` が 3 値のどれかなら値を読み、
   `auto_replace` を `aggressive` に読み替えて採用（§12.6 と整合）
3. 両方未設定なら既定値 `suggest`

`typoCorrection.enabled` が false なら、決まった mode によらず実効値は `off` とする。SafeMode
（`docs/host-availability-spec.md` §8.5.3）は migration の後で `enabled` / `mode` / `learnPersonalPatterns` / `recordAppName` を
止める側へ上書きするので、どちらのキーからも補正は戻らない。

**engine への反映**: Host の `ApplyRuntimeSettingsToEngineConfig` は、実効値の 4 値をそのまま
`EngineConfig::typo_correction_mode` に渡し、`maxReadingHypotheses` と信頼度の 2 キー、`recordAppName` も渡す。engine は v1 の
`auto_replace` を `aggressive` と読む。v1 の読みの組を、`rank` は `suggest` と、`aggressive` は `auto_replace` と
同じに当てる。`rank` と `aggressive` は、v1 の読みの組が読みを置き換えないとき、§12.4 の仮説も作る（§12.7）。

**書き出し**。Host の migration は読み取り時に適用する。「辞書」ペインはファイルが解決する実効値を
「しない」「『もしかして』で示す」「通常の候補にも加える」「条件を満たせば第一候補にする」の 4 選択肢で示す。
`typoCorrection.enabled` が false のときは「しない」と表示する。モードを変えた保存では、選択値を
`typoCorrection.mode` に書き、旧版用 root `typoCorrectionMode` には `off` / `suggest` / `rank` / `aggressive` に
対応して `off` / `suggest` / `suggest` / `auto_replace` を書く。root にキーがなく対応値が `suggest` なら省略する。
旧版の Host は省略時に `suggest` を使う。`off` 以外へ変えたときは、既存の `typoCorrection.enabled` の false を
true に戻す。モードを変えない保存では、両方のモードキーと `enabled` を維持する。

ペインでは `learnPersonalPatterns`、その直下の `recordAppName`（`learnPersonalPatterns` が false の間は無効）と
「補正候補の上限」（`maxReadingHypotheses`）も編集する。
「詳細設定」には「通常候補に加える確信度」と「第一候補にする確信度」を置く。上限は 1〜8 の整数、確信度は
それぞれ 0〜1 の数値を受け付ける。確信度を変更したときは、保存直前のファイルに今回の変更を合わせ、欠落値には
既定値を使う。通常候補の確信度が第一候補の確信度以上なら保存を拒む。各項目は変更した値が既定と異なるか、キーが
既にファイルにあるときに書く（`docs/settings-app-spec.md` §3.7）。`learnPersonalPatterns` は Host の
`ObserveTypo` の蓄積と §12.9.1 の記録を切り替える（§12.9.1 の記録の条件 2）。`recordAppName` は §12.12 の
`app_name` の保存と、§12.9 の `B_app` の加点を切り替える。

v1 root key は M55 を含むリリースから 3 マイナーバージョンの間は読み込み、
その後のリリースで削除する（deprecation warning を CHANGELOG に記載）。
M48 §6 の `promptPrefixByApp` と同じ段階的廃止ポリシー。

### 12.15 M55 受け入れ条件

受け入れ条件の定義の正典は [`plans/windows-port-roadmap.md`](../plans/windows-port-roadmap.md)
の M55 節とする。本書は補正の判定式・定数・スキーマ・v1 からの読み替え規則を定義し、
受け入れ条件を複製しない。

**実装上の留意点**: typo 補正指標は補正有効モードで採取する
（`conversion-quality-benchmark-spec.md` §7・§14）。`--typo-mode off` での値は受け入れにも
§12.16 の校正にも用いない。baseline はモード別に管理する。

### 12.16 補正定数と M52 校正の対応

§12.5 / §12.9 / §12.10 / §12.11 の定数は **式の形を本書で確定し、係数は初期値
として与える**。係数は M52 ベンチ（`conversion-quality-benchmark-spec.md`）の
モード別指標で校正する。`--typo-mode off` の値は校正にも受け入れにも用いない
（§12.15）。

| 定数 | 既定 | 不変条件（校正で破ってはならない） | 校正に用いる指標（モード） |
|---|---:|---|---|
| `accept_weight`（§12.9） | 0.25 | `reject_weight > accept_weight` | `typo_correction_top5_accuracy`（rank） |
| `reject_weight`（§12.9） | 0.45 | 同上 | `typo_false_positive_rate`（rank） |
| `B_rec` / `recency_half_life`（§12.9） | 0.30 / 60 日 | `recency_half_life` は `user-learning-enhancement-spec.md` §5（typo 60 日）と一致 | top5 accuracy（rank） |
| `B_app`（§12.9） | 0.20 | `0 <= B_app < accept_weight×3` | app 別 FP 率（rank） |
| `S_WEAK`（§12.5） | 0.40 | `0 < S_WEAK < 1` | `typo_false_positive_rate`（rank） |
| `G_GAP`（§12.5） | 0.15 | `0 < G_GAP < 1` | 同上 |
| `LEN_MIN`（§12.5/§12.11） | 2 | `LEN_MIN >= 2`。`Utf8CharLength(reading) <= LEN_MIN` を遮断するため 2 文字以下は補正しない（文字数 = UTF-8 コードポイント、§5-1） | FP 率（rank） |
| `P_reject`（§12.10） | 0.50 | 拒否済みパターンを top 化させない強さ | `typo_overcorrection_rate`（aggressive） |
| `P_strong_top1` / `S_STRONG`（§12.10/§12.11） | 0.40 / 0.85 | `S_STRONG` は強い元 top1 の下限 | `typo_overcorrection_rate`（aggressive） |
| `P_lowconf`（§12.10） | 0.50 | — | overcorrection 率（aggressive） |
| `minConfidenceForRanking`（§12.14） | 0.70 | `< minConfidenceForTopCandidate` | FP 率（rank） |
| `minConfidenceForTopCandidate`（§12.14） | 0.90 | `> minConfidenceForRanking` | overcorrection 率（aggressive） |
| `kTypoLeadPairMinAccepts`（§12.11） | 1 | `>= 1`。拒否が採用を上回る組は先頭化しない。設定キーではない | clean の押し出しと typo top1（aggressive、学習済みストア） |
| `D_FULL`（§12.5/§12.10） | 1.4 | `D_FULL > 0`。頻度が最大の Sudachi の語の辞書スコア（頻度 + 層の優先度 + 完全一致の加点 + カテゴリの補正 − 1。カテゴリの補正が 1 の語で 1.0 + 0.30 + 0.10 + 1 − 1）に合わせ、その語で `dict_best` と `s1_strength` が 1 になる | top5 accuracy（rank）、overcorrection 率（aggressive） |
| `personal_cost_reduction`（§12.4.1） | 0.5 | `0 <= personal_cost_reduction <= 1` | top5 accuracy（rank） |
| `HYP_MAX_READING` / `HYP_MAX_KEYS`（§12.4） | 10 / 20 | `HYP_MAX_READING > LEN_MIN`。読みがこのコードポイント数を、または `raw_keys` がこのキー数を超えると、`rank` / `aggressive` でも仮説を作らず v1 の読みの組だけを引く。設定キーではない | 候補表示の p95 と top5 accuracy（rank） |
| `HYP_NLL_ENABLED`（§12.7、`docs/neural-reranker-nll-spec.md` §B13） | 有効 | 設定キーではなく、`reranker.nllRerankEnabled` に連動させない。DEV-2308 の計測で目標に届いたので有効にした | top5 accuracy（rank）、FP 率（rank）、overcorrection 率（aggressive）、候補表示の p95 |
| `HYP_NLL_TOP_N`（同） | 3 | `1 <= HYP_NLL_TOP_N <= 16`（`nllTopK` と同じ範囲）。評価と同じデータで選んだ値で、目標に対する余裕は 1 件分（同 §B13） | top5 accuracy（rank）、候補表示の p95 |
| `HYP_NLL_BUDGET_MS`（同） | 30 | 5〜60（`nllBudgetMs` と同じ範囲）。超えたら全か無かで `typo_score` の順に戻す。breaker は持たない | 候補表示の p95 |

- **受け入れ判定に用いる指標**: `typo_correction_top5_accuracy`（rank）/
  `typo_false_positive_rate`（rank）/ `typo_overcorrection_rate`（aggressive）。
  閾値は roadmap M55 の受け入れ条件を正典とする（§12.15）。
- 校正は係数の数値のみを動かし、本表の不変条件・式の形・モード別の rank cap
  （§12.11）は固定する。SQLite/TSV スキーマ（§12.8）を変える結果が出た場合は
  M55 範囲外とし別 M で扱う。
- 学習済みのパターンにだけ効く定数は、空の学習ストアで採る M52 ベンチでは効かない。該当するのは
  `accept_weight` / `reject_weight` / `B_rec` / `B_app` / `P_reject`、`minConfidenceForTopCandidate`、warm-up の
  `typo_min_count`（§12.11）。これらは、§12.9.1 の `RecordPatternEvent` で採用と拒否を入れたストアを
  `azookey_bench --typo-snapshot`（`conversion-quality-benchmark-spec.md` §7）で固定して測る。`B_app` は、ベンチが
  `app_name` を渡さないので測らない。DEV-2233 の測定（受け入れ構成、評価データの 39 行・27 パターンを学習）の結果から、
  表の既定を据え置く。
  - `rank` では、どの採用・拒否・経過日数でも top1、FP 率、clean の行は空のストアと変わらなかった。top5 は空のストアの
    44% に対し、採用だけのストアで 45〜46%（`minConfidenceForRanking` を超えると 46%）だった。学習させる行は空のストアで
    正解が top5 に入る行なので、伸びは順位の上昇と、合算したパターンが他の行に効く分に限られる。拒否が採用を上回る
    ストア（採用 3・拒否 4）では、§12.10 の拒否の減点で、空のストアで出ていた正解まで外れて 18% に下がった。これは
    拒否されたパターンを上げない設計どおりの効きとして、既定の判断には含めない。
  - `aggressive` では、パターンごとに `minConfidenceForTopCandidate` をまたぐか（採用 8 回の直後で 0.909）どうかで
    結果が分かれた。全パターンに同じ回数を入れたストアでは、どの値でもまたいだかどうかの 2 通りの結果だけが出た。
    値を動かしても、先頭に出るまでの採用回数が変わるだけである。
  - `typo_min_count` は `minConfidenceForRanking` と同時にまたがり（採用 2 回の直後で 0.690）、単独の効きは分離していない。
  運用での校正は、`typo_accept` / `typo_reject` を記録する経路（§12.9.1）で行う。
- **aggressive の先頭化と clean の押し出し（DEV-2406）**: 抽象化したパターン（§12.9）は、学習した打ち間違いの
  読みだけでなく、正しく打った読みにも当たる。パターンの信頼度だけで先頭化すると、元の第一候補が `S_STRONG` に
  届かない一般語のとき、その前に仮説の辞書の語がそのまま出る。DEV-2233 の測定では、採用 8 回の `aggressive` で
  clean の top1 が 94% から 52%（clean の 42 行が 2 位へ押し出された）に、typo の top5 が 44% から 34% に下がった。
  `typo_overcorrection_rate` は clean の正解が候補から消えた行だけを数えるので、この押し出しを数えない。
  そこで先頭化を、読みの組の採用履歴がある仮説に限り（§12.11）、先頭化する語の読みを変換し直す（下の箇条）。
  DEV-2406 の測定（受け入れ構成、`--typo-snapshot` の採用 8 回。評価データの学習 39 行、学習していない 61 行）では、
  次のとおりだった。旧来の経路は、DEV-2406 より前の、パターンの信頼度だけで先頭化し、先頭化した語を変換し直さない
  経路を指す。
  - `aggressive` の clean の top1 は 94%（押し出し 0 行、FP 0 件）、typo の top1 / top5 は 30% / 46% だった。
    `--typo-hyp-nll typed` では 30% / 54% だった。学習していない 61 行の top5 は 7 行（typed では 15 行）で、
    空のストア（5 行、typed では 14 行）を下回らなかった。行ごとに記録したストア（`--typo-learn-count row`）では、
    typo の top1 / top5 は 42% / 46%（学習した 39 行はすべて top1）で、clean の押し出しは 0 行だった。
  - 半分だけ学習させたストア（`--typo-learn-split half`）でも clean の押し出しは 0 行だった。学習していない 78 行の
    top5 は 24 行（typed では 30 行）で、空のストア（22 行、typed では 30 行）を下回らなかった。拒否が勝つストア
    （採用 3・拒否 4）と、採用 8 回から 30 日・60 日経ったストアでは、`minConfidenceForTopCandidate` に届かず
    先頭化しないので、旧来の経路と全行で同じ結果だった。経過日数の後も先頭化するストア（採用 10 回から 30 日、
    採用 12 回から 60 日）では、採用 8 回と同じ結果だった（旧来の経路では押し出し 42 行）。
  - 空のストアの `rank` / `aggressive`、採用 8 回の `rank`、空のストアの `suggest` は、旧来の経路と全行で同じ結果だった。
  - 旧来の経路と比べて typo の top5 から外れた行は、採用 8 回で 3 行（typed では 4 行）、半分学習で 1 行（typed では
    4 行）あった。組の採用履歴が無い仮説の語は先頭化せず §12.7 の枠の先頭に残るので、旧来の経路でその語が先頭化して
    枠の先頭を空け、次の語の変換し直しが正解に当たっていた行が元に戻るためである。空のストアと比べて外れた行は、
    typed の 1 行（美味しい。採用 8 回の `rank` の typed でも外れる）だけだった。
  - 遅延は、同じマシンで旧来の経路と交互に 5 周ずつ測り、各周の p95 の中央値を比べた。採用 8 回の typo の p95 は
    39.8 ms（typed では 42.8 ms）で、clean は旧来の経路より +0.4 ms（+1.6 ms）、全体は +2.1 ms（+2.5 ms）だった。
    clean の p50 は約 2 ms 延びた。延びたのは旧来の経路で先頭化していた 46 行（行ごとの差の中央値 +1.9 ms、
    typed では +3.1 ms）で、その他の行は変わらなかった。行ごとの記録（`--typo-learn-count row`）では typed の
    全体が +3.5 ms だった。先頭化した行の再変換の回数と打ち切りは、DEV-2406 の比較用の build で数えた
    （先頭化した typo 26 行の再変換はすべて成功した）。
- 空のストアには v1 の組も個人パターンも無く、`rank` で補正の候補が第一候補にならないので、`rank` の
  `typo_false_positive_rate` は変換の候補が 0 件の読みを除いて 0 となる。FP 率を指標とする定数（`S_WEAK`、`G_GAP`、`LEN_MIN`、
  `minConfidenceForRanking`）も、ベンチの FP 率では校正できない。
- **長い入力（既知の制約）**: 仮説は打った読み全体に対して作り（§12.4.1）、`HYP_MAX_READING` / `HYP_MAX_KEYS` を超える
  入力では作らない。文節単位の仮説（打鍵と読みを文節の区切りで対応付け、文節ごとに仮説と辞書の引き（§12.4.4）を行う形）は
  持たず、上限も引き上げない。上限の近くでは仮説の生成と最大 256 回の辞書の引きが候補表示の遅延を延ばし、その間、変換の
  状態のロックを持つためである。また、上限を超える長さでは `FuzzyMatch` の 256 件から意図した読みが漏れやすくなる（§12.4.6）。
  上限を超える長さの行を M52 の評価データに足し、長い入力での効果を測れるようになったときに見直す。Zenzai の NLL による
  並べ替え（`docs/neural-reranker-nll-spec.md` §B13）の計測も、上限の内の入力だけで採った。
- `rank` / `aggressive` では、v2 枠（§12.7）を置いたあと、枠の先頭の語の読みを 1 回だけ変換し直し、その第一候補を
  枠の先頭に足す。足すのは、その候補がまだ候補に無く（枠の先頭の語そのものを含む）、かなだけで書かれていないときだけとする。
  足した候補は先頭の語と同じ「もしかして: <読み>」の表示を持ち、枠は `maxReadingHypotheses` 語に保つ（あふれた
  末尾の語を外す）。かなだけの候補を足さないのは、誤った読みのかながそのまま正解を top5 から押し出すためである。
  変換し直しは元の変換と同じ時間予算で打ち切り、失敗したときは枠を変えない。Zenzai が fallback の変換器の候補で
  答えたとき（`zenzai-degraded`、`zenzai-deadline-fallback`）も失敗として扱う。変換の第一候補の後ろ（先頭に出た語が
  あればさらにその後ろ）の最初の語を枠の先頭とする。変換の候補が無いときは、先頭（先頭に出た語があればその後ろ）の
  語を枠の先頭とする。先頭に出た語も `maxReadingHypotheses` の語数に数える。
- `aggressive` で語が先頭に出るときは、1 回の変換し直しを枠の先頭ではなく先頭に出る語の読みに使う（DEV-2406）。
  その第一候補を、先頭に出る語の読みと補正の印を付け、「もしかして」の表示なしで先頭に置く。先頭に出るはずだった
  辞書の語は、変換の第一候補のすぐ後ろに移す。ほかの読みの補正の語に同じ表層があれば先頭へ寄せて 1 つにし、
  `maxReadingHypotheses` の語数を保つ（あふれた末尾の語を外す）。採用・拒否の記録（§12.9.1）では、先頭に置いた語を
  先頭の補正として扱い、後ろへ移した辞書の語を確定したときは R1 を記録しない。変換し直しが失敗したとき
  （上の箇条と同じ扱い）、かなだけで書かれているとき、打った読みの変換の候補と同じ表層のとき（第一候補に限らない）は、
  先頭化を取り消す。変換の第一候補が先頭のまま残り、辞書の語はその後ろに置く。変換の候補と同じ表層の語は、
  打った読みのつもりで確定することが多い。これを先頭の補正の採用として記録すると、読みの組の採用履歴（§12.11）が
  増えて先頭化が自らを強めるため、取り消す。
  変換の候補が無い要求で取り消したときは、辞書の語が先頭に残るが、先頭の補正としては扱わない。
  かなだけの判定は同じ表層の判定より先に当てるので、変換し直しが先頭に出る語と同じかなだけの表層を返したときも
  先頭化を取り消す（かなだけで書かれた辞書の語が、そのまま先頭に出ることはない）。
  変換し直しが先頭に出る語と同じ表層を返したときは、その語をそのまま先頭に置く。どの場合も枠の先頭は変換し直さず、
  変換し直しは 1 要求につき 1 回に保つ。
- M55 の受け入れでは `typo_correction_top5_accuracy` の目標を 40% とする（roadmap M55）。M55 は合格基準 v1
  （`conversion-quality-benchmark-spec.md` §9）の 85% の例外で、85% は M53〜M57 完了時点の目標として残す。学習済みストアでの評価
  （DEV-2233、上の箇条）では学習による伸びが最大 2 ポイント（採用だけのストア。拒否が勝つストアでは下がる）だったので、残りは Zenzai の NLL による読みの仮説の順位付け
  （DEV-2308、`docs/neural-reranker-nll-spec.md` §B13。既定で有効）で扱う。`aggressive` の clean の押し出しは、
  M55 の受け入れ条件には含めず、上の箇条の DEV-2406 の測定で扱う。
- 変換し直しは第一候補だけを読むので、Zenzai には 1 候補（単一の beam）を求め、元の変換と同じ instruction profile を
  渡す。時間予算の打ち切りで beam が途中で切れたとき（`unfinished`）も失敗として扱う。受け入れ構成
  （`conversion-quality-benchmark-spec.md` §7）の `rank` での DEV-2234 の採取（2 回）では、変換し直しの 1 回分が遅延に
  乗り、typo の p50 / p95 は 25.0 / 40.7〜42.1 ms、clean の p50 / p95 は 22.1 / 54.1〜54.6 ms、
  `typo_correction_top5_accuracy` は 44% だった。変換し直しをしない同じ build では、typo が 13.3〜13.5 / 25.3〜28.4 ms、
  clean が 15.4〜15.6 / 50.5〜50.7 ms、4 候補を求めた変換し直しでは typo の p95 が 70.6〜73.2 ms だった。typo は合格
  基準 v1 の `latency_p95_ms` 50 ms 以下に収まる。clean の p95 は変換し直しをしなくても 50 ms を超えるので、M55 では
  これを受け入れる。
