---
kind: spec
milestones: [M60, M62-B]
canonical_for: ["ローマ字入力中インライン英単語候補"]
---

# ローマ字入力中インライン英単語候補 仕様（追加機能 / M60）

本書は azooKey-Desktop Windows 版の「ローマ字入力中インライン英単語候補（Inline
English Candidate in Romaji Input）」機能を定める。`plans/windows-port-roadmap.md` の
M60 が本書を参照する。本書は機能仕様（IPC payload・設定項目・ユーザー可視挙動）の
正典であり、進捗・状態は持たない（状態の正典は Linear。
運用規約は `docs/linear-conventions.md` を参照）。

関連 spec:

- `docs/legacy-parity-spec.md` … 候補ウィンドウ（§1.3）、ライブ変換（§2）、
  カスタムローマ字テーブル（§5）。本機能は候補生成・確定動線を土台にする。
- `docs/legacy-parity-spec.md` §3.9（ラベル付き候補・`CandidateTag::English`）。
  英単語候補の識別・バッジ表示に再利用する。
- `docs/romaji-batch-conversion-spec.md` … §4.1（生ローマ字バッファの保持）。
  本機能は生ローマ字を reading と別フィールドで送る同じ方針に従うが、バッファは別に持つ（§4.1）。

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§8、§10〜§11 | M60 |
| §9 | M60 の対象外（将来課題） |
| §3・§4.3 | M60。M62-B の英字リライターもこの素材と固定順を使う |

## 1. 目的（と背景）

日本語ローマ字入力中に、**英数モードへ切り替えることなく**英単語を入力できるように
する。ユーザーがローマ字で `apple` と打つと、かな漢字候補（あっぷる / アップル …）に
加えて英単語候補（`apple` / `Apple` …）を候補列へ注入し、ユーザーが選べば英単語が
そのまま確定する。

これは azooKey 本家 `ConvertRequestOptions.englishCandidateInRoman2KanaInput`
（`legacy/Core/Sources/Core/InputUtils/SegmentsManager.swift`、macOS 版では
`false` で無効）に相当する機能の Windows 版実装である。Windows 版は Swift の
`KanaKanjiConverterModule` を使わず独自 C++ core + Zenzai 構成のため、同等機能を
再実装する。

## 1.1 スコープと非目標

- **スコープ: 候補注入のみ（1 語単位）。** 生ローマ字バッファ 1 つ（語の区切りまで）に
  対して英単語候補を生成し、候補列へ注入する範囲を本書の対象とする。
- **非目標（将来課題）: 連続英文タイプ。** スペースを含む複数語の英文を Japanese モードの
  まま連続入力する体験（語間スペース処理・文単位英語予測）は本書の対象外。将来、
  `requireEnglishPrediction`（legacy）相当の英語予測や M58 一括変換との統合として
  別マイルストーンで検討する（§9）。1 文節になる一括変換へ 1 語の英単語候補を加える範囲は
  本書が持つ（§4.1.1）。
- **非目標: 自動モード切替・自動言語判定。** 英単語を検出して英数 IME へ自動で切り替える
  ことはしない。あくまで「追加候補」をユーザーが明示的に選ぶ方式（azooKey と同じ）。
  文中の英単語をライブ変換と第 1 候補で自動的に英字にする機能は、本書の素材を再利用する
  別マイルストーン M63 が持つ。M63 の機能仕様の正典は `docs/mixed-english-auto-conversion-spec.md`
  であり、本書の §2・§4.1・§4.3 の規則は、M63 の設定（`mixedEnglishAutoConversion`）が OFF の
  composition に適用する。M63 の設定が ON の composition では、同 spec の規則が優先する。
- **非目標: 英語スペル訂正・補完。** 辞書ゲーティング（§4.2）を超えるスペル補正や
  単語補完は対象外（将来課題）。
- **既定 OFF。** 既定 OFF で、有効化時のみ候補を注入する。OFF のとき候補生成・確定の
  挙動は一切変えない。

## 2. 設計原則

- **生ローマ字バッファを基にする。** TIP は、本機能が有効なとき、かなバッファとは別に
  **打鍵どおりの生ローマ字（印字可能 ASCII、Shift の大文字を保つ）**を持つ（§4.1）。
  生ローマ字を reading と分ける方針は `docs/romaji-batch-conversion-spec.md` §4.1 と同じだが、
  小文字で持つ M58 のバッファとは共有しない。英単語候補はこの生ローマ字を素材に生成する。
- **決定的ベースライン + 辞書品質向上の二層。** まず生ローマ字そのもの + 大文字化
  バリアント（決定的・辞書不要）を必ず提示できるベースラインとし、英単語辞書による
  ランキング・ゲーティングを上位品質レイヤとする（SimpleConverter → Zenzai と同じ
  段階導入方針）。辞書が無くても最低限の英単語入力が成立する。
- **日本語候補を妨げない。** 英単語候補は**追加候補**であり、明確な英語意図シグナルが
  ない限り日本語候補より上位に出さない。誤って英単語が第一候補を奪わない（§4.3）。
  この原則は M63 の設定が OFF の composition に適用する。ON の composition で確度の高い英単語を
  第 1 候補にする規則は `docs/mixed-english-auto-conversion-spec.md` §8 が持つ。
- **既定 OFF・後方互換。** OFF のとき候補生成・rerank・確定を一切変えない。

## 3. 候補生成の素材

大小と幅のバリアントは、生ローマ字 `r` そのものではなく `lower(r)` を基準に生成する。

`r` は Shift 併用打鍵を保持する（§4.2 の `s_case` がこれをシグナルに使う）。`r` を基準にすると
`Apple` と打ったときに小文字形が 1 つも出ず、下表の 4 形（半角小文字、半角全大文字、全角小文字、
全角全大文字）が成立しない。`lower(r)` を基準にすれば、打鍵の大小によらず同じ 6 形が出る。

`apple`、`Apple`、`APPLE` のいずれを打鍵した場合も、生成しうる英単語候補は次のとおりである。

| 種別 | 例 | 生成条件 |
|---|---|---|
| 半角小文字 | `apple` | 常時（決定的ベースライン。`lower(r)`） |
| 半角先頭大文字 | `Apple` | `inlineEnglishCaseVariants` ON |
| 半角全大文字 | `APPLE` | `inlineEnglishCaseVariants` ON |
| 全角小文字 | `ａｐｐｌｅ` | `fullWidthEnglishCandidate` ON（macOS 版 `legacy/` の `fullWidthRomanCandidate` に相当。Windows 版の設定キーとしては読まない） |
| 全角先頭大文字 | `Ａｐｐｌｅ` | `fullWidthEnglishCandidate` ON かつ `inlineEnglishCaseVariants` ON |
| 全角全大文字 | `ＡＰＰＬＥ` | `fullWidthEnglishCandidate` ON かつ `inlineEnglishCaseVariants` ON |
| 生ローマ字そのもの | `aPPle` | `r` が上の 6 形のいずれとも表層形が一致しないとき |
| 辞書一致語 | `iPhone` | `inlineEnglishDictionary` ON（品質レイヤ） |

`aPPle` のような打鍵は上の 6 形のどれとも一致しないため、打った文字列そのものを選べるように
`r` を候補へ加える。`apple` や `APPLE` のように 6 形のいずれかと一致する打鍵では、重複除去
（§4.3）によってこの行は現れない。

全候補に `CandidateTag::English`（X-2-3）を付与し、候補 UI で `[英]` バッジを出せる
ようにする。

M62-B（`docs/candidate-rewriter-spec.md` §18）が挙げる英字の 4 バリアント（半角の小文字、
半角の大文字、全角の小文字、全角の大文字）は、上表の 半角小文字、半角全大文字、全角小文字、
全角全大文字 の 4 行に対応する。先頭大文字の 2 行は、それに加えて本書が持つ形である。

M62-B の英字分はここへ統合し、TIP ローカルに別経路の英字候補生成を置かない。同じ打鍵に対して
2 つの経路が候補を注入すると、順序と重複除去をどちらが決めるかが定まらないためである。M62-B が
受け持つのはカタカナ分だけである。

## 4. 注入・ランキング・ゲーティング

### 4.1 注入対象の経路

- **候補ウィンドウ（M5）**: `StartConversion`（Space）で候補列に英単語候補を注入する
  （主経路）。
- **ライブ変換（M14）/ 予測（M15）**: 注入しない。Host は `QueryCandidates` の `live = false`
  の要求にだけ英単語候補を足す。ライブ変換は第 1 候補を使い、英単語は第 1 候補を
  取らない（§4.3）ため、注入しても表示が変わらない。M63 の設定が ON の composition では、
  `QueryLiveConversion` に生ローマ字を載せ、確度の高い英単語をライブ変換で英字にする
  （`docs/mixed-english-auto-conversion-spec.md` §5・§9）。

TIP は、`inlineEnglishCandidates` が true で、Handshake 応答の capabilities に
`english_candidates` があるときだけ、`raw_romaji` と `english_candidates` を送る。

- 生ローマ字はユーザー入力そのものである。secure の入力（`docs/privacy-and-secure-input-spec.md`
  §4・§5 の判定）では、TIP は `raw_romaji` と `english_candidates` を送らない。
- Host は、`secure` が true の `QueryCandidates` 要求（`secure` の省略を含む）では、`raw_romaji` と
  `english_candidates` を無視し、英単語候補を作らない。TIP の送信抑止と Host の無視の二重の
  防御にする。M63 の同じ規則は `docs/mixed-english-auto-conversion-spec.md` §9.4 にある。

- 生ローマ字は、通常の（一括変換でない）composition で打鍵した文字を、Shift の大文字のまま
  持つ（`s_case` のため）。小文字で持つ M58 の `batch_raw_romaji` とは別に持つ。
- 送るのは `live = false` の `QueryCandidates` だけである（M63 の設定が ON の composition では、
  `QueryLiveConversion` にも送る。`docs/mixed-english-auto-conversion-spec.md` §9.1）。生ローマ字をローマ字かな変換した
  結果が `reading` と一致しないとき（Backspace で消したかなの打鍵、記号、Unicode 入力、
  読みの補正など）は、どちらのフィールドも送らない。Backspace でかなを消したときは、
  次の打鍵の前に、残りが preedit と一致するまで生ローマ字を末尾から削る。
- 照合のローマ字かな変換には、composition が始めたときの TIP の表を使う。`inputStyle` が `default` なら内蔵
  ローマ字表、`azik` なら AZIK の内蔵表、`custom` ならカスタム表である（`docs/input-style-spec.md` §5）。
  かな入力（`kanaJis`・`kanaUs`）の composition には生ローマ字が無いので、どちらのフィールドも送らない（同 §6）。
- 打鍵ごとの問い合わせは `live = true` のため、そのキャッシュには英単語候補が入らない。
  そのため有効時の Space は、このキャッシュを使わず、`live = false` の問い合わせの応答を
  待って候補ウィンドウを開く。記号・絵文字リライター有効時の Space と同じ経路である。
- 一括変換（M58）の Space は `QueryBatchConversion` を送る。英単語候補は、一括変換の結果が
  1 文節になる `neural` の要求にだけ加わる（§4.1.1）。

#### 4.1.1 一括変換（M58）での注入

一括変換の文節は、Host が読みを句読点か固定長で区切った chunk であり
（`docs/romaji-batch-conversion-spec.md` §7）、各候補は chunk 全体の変換である。
TIP は生ローマ字を要求単位でしか送らず、Host は chunk ごとの生ローマ字を持たない。
inputStyle=custom の表は TIP にだけあり、読みには句読点が足されうるため、Host は
生ローマ字を chunk に割り振れない。そのため、英単語候補は要求全体が 1 文節になる場合に限る。
1 語の英単語は常にこの場合に当たる。

- TIP は、`inlineEnglishCandidates` が true、Handshake 応答の capabilities に
  `english_candidates` がある、解決後の mode が `neural`、論理バッチのサブリクエストが 1 件、
  入力が secure でない（§4.1）、の全部を満たすときだけ、`QueryBatchConversionRequest.english_candidates` を true にする
  （§6.7）。素材は同じ要求の `raw_romaji`（M58 の `batch_raw_romaji`）である。
- Host は、`mode` が `neural`、`english_candidates` が true、`raw_romaji` が空でない、
  読みが 1 chunk、`secure` が false（§6.7）、の全部を満たすときだけ、その文節の候補を
  `max_candidates` で切り詰めた後に英単語候補を §4.3 の規則で加える。
- かなの候補が 1 件も無いときは加えない（英単語が第 1 候補になるため）。`ai-cleanup` は、
  `neural` へ fallback した場合も対象外とする。
- capabilities に `english_candidates` を持っていても、一括変換に英単語候補を配線していない
  Host は、このフィールドを無視する。その場合、英単語候補は何も示さずに出ない。新しい
  capability は設けない。
- 確定と学習は §5・§6.4 と同じである。1 文節の確定は `CommitObservation` で、English タグの
  候補は `reading` を生ローマ字に置き換えて送る。

制約:

- M58 の `batch_raw_romaji` は小文字で持つため、`s_case` は常に 0 になる。Shift で打った
  大文字は英語意図スコアに寄与しない。
- 句読点を含まない短い文（例: `kyouhaiitenkidesune`）も 1 文節になる。この場合、文全体の
  `lower(r)` が英単語候補として加わる。英語意図スコアは低いので、通常入力と同じく日本語候補の
  後ろに並ぶ。

### 4.2 ゲーティング（いつ出すか）

あらゆるローマ字に英単語候補を出すと雑音になる（例: `ko` で英語を出さない）。host 側で
生ローマ字 `r` から**英語意図スコア** `english_intent ∈ [0,1]` を算出し、注入可否と順位を
決める。

シグナル（各 `[0,1]`）:

| シグナル | 定義 |
|---|---|
| `s_dict` | 英単語辞書に `lower(r)` がヒット = 1、else 0（`inlineEnglishDictionary` OFF 時は常に 0） |
| `s_nonkana` | `r` を `RomajiKanaConverter` で完全にかな分解できず ASCII 残余が出る = 1、else 0 |
| `s_cluster` | `lower(r)` が英語特有の子音連続（`th` `ck` `wr` `ght` `ph` `wh`）を 1 つでも含む = 1、else 0 |
| `s_len` | `clamp((len(r) - inlineEnglishMinLength) / 4, 0, 1)`（長いほど英語らしい） |
| `s_case` | `r` が大文字を含む（Shift 併用打鍵）= 1、else 0 |

合成（重みは既定。bench M52 / 実機で調整。本式が既定の正典）:

```text
english_intent = 0.40*s_dict + 0.25*s_nonkana + 0.15*s_cluster
               + 0.10*s_len  + 0.10*s_case
```

注入可否（gating）:

```text
if !inlineEnglishCandidates:           英単語候補なし
if len(r) < inlineEnglishMinLength:     英単語候補なし（既定 2）
else:
    半角小文字 lower(r) 候補は常に生成可（順位は §4.3）
    半角の先頭大文字 / 全大文字は inlineEnglishCaseVariants ON 時
    全角小文字は fullWidthEnglishCandidate ON 時
    全角の先頭大文字 / 全大文字は fullWidthEnglishCandidate と inlineEnglishCaseVariants が共に ON 時
    生ローマ字 r そのものは、上のどの形とも表層形が一致しないとき（例: aPPle）
    辞書一致語（追加候補・score 上乗せ）は inlineEnglishDictionary ON 時
```

辞書非搭載（`inlineEnglishDictionary=false`）でも `s_dict=0` のまま他シグナルで
ベースライン動作する（生ローマ字 + 大文字化は出せる）。

### 4.3 順位（日本語を奪わない）

本節の順位は M63 の設定が OFF の composition に適用する。ON の composition の順位は
`docs/mixed-english-auto-conversion-spec.md` §8 が持つ。

```text
threshold_promote = inlineEnglishPromoteThreshold（既定 0.6）
if english_intent >= threshold_promote:
    英単語候補を日本語第 1 候補の直後（index 1 付近）へ昇格
else:
    英単語候補を日本語候補群の後ろ（固定下位。例: 上位 5 件の後）へ
自動選択はしない（第 1 候補を英単語へ置換しない。ユーザー明示選択時のみ確定）
順位安定化: 同一 r では順位を固定（マッスルメモリ）。english_intent はしきい値を
           跨いだときのみ段階的に順位が変わる（連続値での微振動で順位を動かさない）
```

英単語候補は `max_candidates` で切り詰めた後の候補列に加える。そのため応答の件数は
`max_candidates` を超えうる（辞書語 5 件・学習語 8 件・生ローマ字・6 形まで）。

候補内の英語形の並び（固定順）:

```text
（辞書一致語があればその surface を先頭に置く）
（生ローマ字 r が下の 6 形のいずれとも一致しなければ、次に r 自体を置く）
半角小文字 → 半角先頭大文字 → 半角全大文字 → 全角小文字 → 全角先頭大文字 → 全角全大文字
（全角の 3 件は fullWidthEnglishCandidate ON 時。うち大小 2 件は inlineEnglishCaseVariants も
 ON のときだけ生成する。半角側をすべて出してから全角側を出す）
（重複除去は表層形で行い、この固定順で先に現れたものを残す）
```

辞書一致語は `lower(r)` 由来の 6 形を差し替えず、別の候補として先頭へ置く。辞書 surface が
`iPhone` のような独自の大小を持つとき、差し替えにすると小文字形が候補から消え、§3 の 4 形の
契約が崩れるためである。辞書 surface が 6 形のいずれかと一致する場合は、重複除去でこの行が
消え、順位の上乗せ（`s_dict`）だけが残る。

エッジ:

- ローマ字未確定（`RomajiKanaConverter` に pending がある。例: `n` 終端）でも、`raw_romaji`
  にその ASCII を含めて英単語素材にする。
- 記号/数字混在は `s_nonkana` に寄与しうるが、英字を 1 文字も含まない純記号/純数字列は
  `inlineEnglishMinLength` と「英字含有」チェックで除外する。

#### 4.3.1 かなと ASCII 英字が混在するモデル候補の除外

`apple` を打つと `ple` は組み立てられず、`p` が ASCII のまま `preedit_kana_` に残る
（`あっpぇ`。`RomajiKanaConverter` の挙動で、`Flush()` しても読みは変わらない）。この
読みを Zenzai が変換すると、`あっpエ` / `アッpえ` のような、かなと ASCII 英字が 1 つの表層に
混ざった候補が出る。Host は、読みに ASCII 英字（`A-Z` / `a-z`）が残っている要求について、
`source = model` の候補のうち表層にかな（U+3041〜U+30FF）と ASCII 英字の両方を含むものを
落とす（`DropMixedKanaAsciiModelCandidates`）。

- 対象は `source = model` の候補だけである。辞書・ユーザー辞書・英単語候補・学習・
  フォールバックの候補は、混在していても残す。
- かなだけ、ASCII 英字だけ（`Apple`）、漢字と英字（`林檎apple`）の表層は残す。かなと英字の
  混在だけが、読みの崩れたローマ字をモデルが取り込んだ形であるためである。
- 読みに ASCII 英字が無い要求では何も落とさない。
- M63 が読みに入れた英語区間の英字は、ASCII 英字の有無の判定から除く
  （`docs/mixed-english-auto-conversion-spec.md` §7）。
- `english_candidates` の有無に依らず掛ける。Space の候補一覧が `live = false` で作られる
  経路（`inlineEnglishCandidates` が OFF の場合を含む）でも、同じ読みが Zenzai に渡るためである。
- `QueryLiveConversion` の経路にも同じ規則で掛ける。

### 4.4 英単語辞書フォーマット（`inlineEnglishDictionary`）

辞書は品質レイヤ（§4.2 の `s_dict` と順位上乗せ）に使う。非搭載でもベースライン
（生ローマ字 + 大文字化）は動作する。

**ファイル形式**: TSV、UTF-8（BOM 許容）。M17 カスタムローマ字テーブルと同流儀
（`docs/legacy-parity-spec.md` §5.1）。1 行 1 エントリ:

```text
# english-words.tsv (UTF-8, BOM 許容)
# 行頭 # はコメント、空行は無視
# <surface>\t<frequency>\t[flags（カンマ区切り・任意）]
the	22038615
apple	542316
Apple	118242	proper
GitHub	30551	proper,tech
NASA	8123	acronym
```

| 列 | 必須 | 内容 |
|---|---|---|
| `surface` | ○ | 表示する英語表層（大小文字を保持。例 `Apple` / `GitHub` / `NASA`） |
| `frequency` | ○ | 出現頻度（正整数）。`s_dict` 判定と `score` 上乗せ・候補順に使う |
| `flags` | 任意 | カンマ区切り。`proper`（固有名詞・先頭大文字 surface を優先）/ `acronym`（全大文字）/ `tech`（技術語・M48 で boost 連携） |

**ルックアップ**: 入力 `raw_romaji` を lowercase したものをキーに引く（`apple` →
`apple`）。同一 lower キーに複数エントリを許す（`apple` 一般 / `Apple` 固有）。ヒット時は
**頻度降順**で複数 surface を返し（候補に出すのは上位 5 件まで）、§4.3 の候補並び・順位に反映する。`flags` は大文字化
バリアントの既定優先度に影響する（`proper` は先頭大文字、`acronym` は全大文字を上位に）。
具体的には、そのキーの辞書エントリのどれかに `acronym` があれば半角の 3 形を
「全大文字 → 小文字 → 先頭大文字」、`proper` があれば「先頭大文字 → 小文字 → 全大文字」の
順にする。全角の 3 形の順は変えない。`tech` は M48 のタグ連携の予約で、順位には使わない。

**配置と設定**:

- 既定パス: `%LOCALAPPDATA%\azooKey\dict\english-words.tsv`。
- 設定 `inlineEnglishDictionaryPath` で上書き可。
- 同梱辞書: MSI は初期辞書を `<インストール先>\data\english-words.tsv`（Host の exe と同じフォルダの
  `data`）に置く。設定が既定値の文字列（`%LOCALAPPDATA%\azooKey\dict\english-words.tsv`）のままで、
  既定パスの TSV も `.bin`（§4.5）も無いときは、この TSV を辞書の TSV として読む。展開済みのパスや
  区切り文字の違う同じ場所を設定に書いたときは、既定値とはみなさない。ファイルの有無を確かめられない
  とき（アクセス拒否など）は、無いとはみなさず既定パスを使う。ユーザーが既定パスに TSV か `.bin` を
  置くと、次の照会からそちらを使う。
  設定で別のパスを指定したときは、そのパスに辞書が無くても同梱辞書は読まない（辞書なし）。
  同梱辞書が無い・読めないときは辞書なしで動く。
- `inlineEnglishDictionary == true` のときのみロード。

**ロードと性能**:

- 初回利用時に読み込む。TSV は §4.5 の `.bin` へコンパイルして参照し、以後は `.bin` を mmap する。
- 想定規模は数万〜十数万語。10 万語 × 平均 16 B 表層 + 頻度で数 MB 程度を目安とする。
- `.bin` の `frequency` は 32 bit のため、TSV の頻度が `UINT32_MAX` を超えるときは `UINT32_MAX` に
  飽和させる。surface が 65,535 バイトを超える行は不正行としてスキップする。
- パース失敗行（列不足、頻度が正の整数でない、surface が UTF-8 でない）はスキップする
  （M17 と同流儀）。同一 `surface` 完全一致の重複は **ファイル末尾の定義を優先**（M17 と揃える）。
- エントリは 200,000 件で読み込みを打ち切る。読み込みでメモリ確保に失敗した場合も
  辞書なしで動く。
- 読み込みのたびに、結果・件数・スキップ行数・打ち切りの有無だけをログに出す（語と
  パスは出さない）。スキップや打ち切りがあれば warning とする。
- ホットリロード: Host は英単語候補を作るたびにファイルの更新時刻を確かめ、変わって
  いれば読み直す（進行中の preedit は触らない）。ファイルが無い・読めない・64 MiB を
  超えるときは辞書なしで動く（`s_dict = 0`）。

**配布元・ライセンス**: バンドルする初期辞書 `data/english-words.tsv` は、次の 3 出典から
`scripts/english_words_porter.py` が決定的に生成する。帰属とライセンス全文はルート
`THIRD_PARTY_LICENSES` の「英単語辞書」節に置く。上流のデータ生成パイプラインはクライアント
実装の範囲外（M36-B と同方針）。

| 出典 | 用途 | ライセンス |
|---|---|---|
| SCOWL / ESDB hunspell `en_US` rel-2026.02.25 size 60 | 語彙。`.dic` / `.aff` を porter が展開する | LicenseRef-SCOWL |
| Google Books Ngram v3 English 1-grams 20200217 | 頻度 | CC-BY-3.0 |
| GitHub linguist v9.7.0 `languages.yml` と自作の語 | 技術語（`tech`） | MIT |

- 表層は ASCII 英字だけにし、`NOSUGGEST` の語は除く。ローマ字として読める英単語は除外しない。
- 頻度は 1990〜2019 年の出現数の合計 `count` を `1 + floor(4096 * log2(1 + count))` に写す
  （順序を保存し、`2^31` 以下）。Ngram に一致しない語は 1 とする。Ngram は大小文字を区別するので、
  SCOWL の表層と完全一致するものだけを数える。
- `tech` は linguist の言語名と別名（type が programming・markup・data のもの）と自作の語に付ける。小文字形が SCOWL の一般語である linguist の語（`be`、`make` など）には付けない。
- `proper` / `acronym` は、同じ小文字キーの小文字形が無いか、その語の Ngram 出現数（元の値）が小文字形の10 倍以上のときだけ付ける。Ngram は大小文字を区別し、文頭の語が大文字形を押し上げるためである。これで `in` / `it` / `or` では小文字形が先頭に出て、`NASA` は大文字形が先頭に出る。
- 行は頻度の降順、同順位は表層の昇順に並べる。件数は 200,000 以下、サイズは 64 MiB 以下とする。
- 取得物の URL、サイズ、SHA-256 は porter に固定する。Ngram の集計（約 13.4 GB）は手元で一度だけ
  行い、CI と `cloud-setup.sh` では再生成しない。集計結果の SHA-256 は TSV のヘッダに残す。

**M53 辞書層との関係**: M60 は独立した軽量英単語辞書として始め、将来 M53
（`docs/auto-word-registration-spec.md` の DictionaryStore 再設計）に吸収・統合してよい。
本書は「ヒット有無と頻度で gating / 順位に寄与する」契約のみを正典とする。

### 4.5 辞書バイナリ形式（コンパイル済みキャッシュ）

§4.5〜§4.8（`.bin`・差分 overlay・同時実行制御・追加語の journal）は、§4.4 の TSV 辞書の後に追加する
拡張である。TSV だけでも §4.2〜§4.4 の契約は満たせる。

§4.4 の TSV は**編集可能なソース**、本節の `.bin` は**起動高速化・低メモリのための
コンパイル済みキャッシュ**。起動時の TSV パースを避け、mmap で必要ページのみ読み込む
（M25 mmap ロードと整合）。

**ファイル構成**（全オフセットはファイル先頭からの絶対値。**リトルエンディアン固定**。
Windows x64 / ARM64 とも LE）:

```text
ヘッダ（32 B）
  off  size  field
  0    4     magic     = 'A','Z','E','D'（azooKey English Dict）
  4    4     version   (uint32) = 1
  8    4     entry_count (uint32)
  12   4     flags     (uint32; bit0 = records がキー昇順ソート済み)
  16   4     records_offset (uint32)
  20   4     strings_offset (uint32)
  24   4     generation (uint32; コンパクションごとに +1。reader の base 追従に使う。§4.7)
  28   4     content_hash (uint32; この base の全内容ハッシュ。**base 生成者**〔build / 再コンパイル /
              コンパクション〕が書き込む。定義は §4.6「base_fingerprint / content_hash の定義」)

レコード配列（entry_count × 20 B、キー（lower）昇順 → 同キー内 frequency 降順）
  off  size  field
  +0   4     key_offset     (string pool 内・lowercase キー先頭)
  +4   2     key_len        (バイト長)
  +6   2     surface_len    (バイト長)
  +8   4     surface_offset (string pool 内・表示表層)
  +12  4     frequency      (uint32)
  +16  1     flags          (bit0 proper, bit1 acronym, bit2 tech)
  +17  3     pad            (0)

string pool（strings_offset 以降）
  全キー・全表層の UTF-8 バイト列（連結。NUL 終端なし、長さは len フィールド）
```

**ルックアップ**: 入力 `raw_romaji` を lowercase 化し、レコード配列を**キーで二分探索**。
比較は string pool のバイト列で行う。同一キーのレコードは連続し frequency 降順なので、
ヒット位置から同キーの run を走査して複数 surface を頻度順に得る（§4.3 の並びへ反映）。

**ビルド / キャッシュ運用**:

- host は TSV と同ディレクトリの同名 `.bin`（拡張子のみ差替え。例
  `english-words.tsv` → `english-words.bin`）を参照する。
- **優先順**:
  1. `.bin` が存在し妥当（`magic`/`version`/サイズ/`content_hash` OK）で、かつ **TSV が無い、または
     `.bin` の mtime が TSV の mtime と一致** → `.bin` を mmap（**TSV 不在は `.bin` 単体ロードの正規
     ケース**）。
  2. そうでなく **TSV が存在** → TSV をパースし、書込可能なら `.bin` を再生成してキャッシュ。
  3. **どちらも無い** → 英単語辞書は無効（辞書なし。生ローマ字 + 大文字化のベースラインは動作）。
- `.bin` の mtime は、元にした TSV の識別として使う。`.bin` の再生成（2）とコンパクション（§4.6）は
  `english-words.lock` の下で一時ファイル + `MoveFileEx` により原子置換し、置換後の `.bin` の mtime を
  パース時に観測した TSV の mtime に設定する。TSV の編集でも、古い日付の TSV への差し替え
  （robocopy・バックアップからの復元）でも mtime が一致しなくなり、再生成される。同じ mtime のまま
  サイズだけが変わった TSV は、host の実行中に限り再生成する（再起動をまたぐと、mtime が同じで
  中身だけ違う差し替えは検出しない）。`generation` は直前の妥当な `.bin` の値 + 1（無ければ 1）。
- 書込みは、一時ファイルへ書いて flush → 一時ファイルの mtime を TSV の mtime に設定して読み戻す →
  `MoveFileEx` で置換、の順で行う（rename は mtime を保つ）。mtime を設定できない、または丸められて
  一致しない（AV・インデクサとの共有違反、FAT / SMB の時刻解像度）ときは置換せず、live の `.bin`
  （コンパクションなら旧 base と overlay）をそのまま残す。
- ロックの下で `.bin` の書込みを試みて失敗したとき（一時ファイルの書込み・flush・mtime 設定・置換の
  いずれか。一時的な失敗も含む）は、TSV をメモリから使い、同じ TSV（mtime / サイズ）の間は再生成を
  再試行しない。その間に別 host が有効な `.bin` を書いても、TSV が変わるまで自分のメモリ上の base を
  使い続ける（限界）。メモリから使っている間は overlay へ追記しない（op はメモリ内差分に残す）。
- ロックを取れずに TSV をメモリから使ったとき（書込みは試みていない）は、次に追記する writer が
  ロックを取れた時点で `.bin` を作り直し、op を overlay へ永続化する。読み取りだけでは作り直さない
  （書込み不可のフォルダで読み取りのたびに TSV を再パースしないため）。
- host は英単語候補を作るたびに TSV の mtime / サイズ、`.bin` ヘッダ、overlay ヘッダを確かめ、
  変化があれば上記の順で読み直す（§4.4 のホットリロード）。
- `.bin` の `entry_count` は 400,000（TSV の上限 200,000 + 追加分）までとし、超えるものは破損として
  扱う。コンパクションはこの上限を超えるマージをしない（overlay を保持する）。
- **バンドル配布時はビルド済み `.bin` のみを同梱してよい（TSV 同梱は不要）**。TSV 無し +
  妥当な `.bin` は上記 1 でロードされる。
- 同梱辞書（§4.4）を読むときは、その TSV を書き換えず、その隣にも何も書かない（インストール先は
  書き込めない）。`.bin`・overlay・journal・lock は既定パスのフォルダに
  `english-words.bundled.bin` / `.bundled.delta.bin` / `.bundled.added.bin` / `.bundled.lock` として置く。
  名前を分けるのは、ユーザーが既定パスに置いた `.bin`（TSV の無い `.bin` 単体）と取り違えないため
  である。フォルダが無ければ作り、作れないときは TSV をメモリから使う。上の優先順と mtime の照合は
  同梱の TSV に対して行うので、MSI の更新で TSV が変わると `.bin` を作り直す。
- 同梱辞書を使っている間の実行時の追加・削除（§4.6〜§4.8）は `.bundled.*` に残る。ユーザーが既定
  パスに辞書を置いて切り替わると、それらは新しい辞書には引き継がれない。
- 設定が既定値のときは、§4.8 の取り消し（Rejected になった語）と、学習データの全削除での実行時の
  追加の消去を、使っている側に加えて、使っていない側（既定パスのユーザーのファイルか `.bundled.*`）
  にも掛ける。使っていない側は、journal か overlay があるとき（有無を確かめられないときを含む）だけ
  対象にする。切り替えの前後で、消したはずの語が戻らないようにするためである。
- 既定パスの TSV を「削除してから書き直す」形で保存すると、その間の照会だけ同梱辞書へ切り替わり、
  次の照会で既定パスの辞書へ戻る（どちらもストアを作り直す）。
- オフラインのコンパイルツール（`tools/` 等、実装時に配置）でも TSV→`.bin` を生成可能とする。

**バージョニング・堅牢化**:

- `magic` 不一致 / `version` 不一致 / サイズ不整合の `.bin` は破棄し、**TSV があれば**再生成、
  **TSV が無ければ辞書無効**（ベースライン動作）。
- 破損 `.bin` で起動を妨げない（TSV があれば フォールバック、無ければ辞書無効）。`.bin` 生成
  不可（書込権限なし等）でも TSV パースで動作する（キャッシュは最適化であり必須ではない）。

**設定**: 新規キーは増やさない。`.bin` パスは `inlineEnglishDictionaryPath`（§7）から
拡張子差替えで導出する。コンパイルキャッシュの無効化が要る場合の内部フラグは実装時に定める。

**M53 辞書層との関係**: 大規模化時は LOUDS trie 等のより高密度な索引（azooKey 本家辞書系
で実績）への移行余地がある。M53 DictionaryStore が同形式 or 上位形式を採用する場合は
本節フォーマットを統合・置換してよい。

### 4.6 辞書の差分更新（増分コンパイル）

§4.5 の base `.bin` は不変・ソート済み・mmap。実行中の追加（M36 新語自動取得の英単語、
ユーザー追加）や TSV の小変更で**全再コンパイルを避ける**ため、オーバーレイ方式の差分更新を
定義する（append-only + 周期コンパクション。学習ストアの追記方式と同系の LSM 的構成）。

**構成**:

- **base**: `english-words.bin`（§4.5）。読み取り専用 mmap。
- **overlay（差分）**: サイドカー `english-words.delta.bin`。base への追加 / 更新 / 削除の op 列。
  小さく保ち、起動時に**メモリ内ソート索引**へ読む（後述。overlay ファイル自体は二分探索しない）。

**overlay フォーマット**（LE 固定。**末尾追記可能な自己完結フレーム列**。base の §4.5 形式とは
別物で、別個の string pool は持たない）:

```text
ヘッダ（16 B 固定）
  0  4  magic = 'A','Z','E','O'（azooKey English Overlay）
  4  4  version (uint32) = 1
  8  4  base_fingerprint (uint32; 適用先 base ヘッダの content_hash をコピーした値。§4.6「定義」)
  12 4  op_count (uint32)

op フレーム列（ヘッダ直後 = オフセット 16 から、op_count 個が連続。到着順 append-only）
  各フレームは可変長・自己完結（文字列はフレーム内にインライン。別 string pool を参照しない）:
  +0  1   op            (0 = upsert, 1 = delete[tombstone])
  +1  1   flags         (bit0 proper, bit1 acronym, bit2 tech)
  +2  2   key_len       (uint16, バイト長)
  +4  2   surface_len   (uint16, バイト長; delete でも 0 以上可)
  +6  4   frequency     (uint32)
  +10 …   key bytes     (key_len、UTF-8 lowercase キー)
  …       surface bytes (surface_len、UTF-8 表層)
  → 次フレームは直後（フレーム長 = 10 + key_len + surface_len）に続く
```

> overlay は**到着順の自己完結フレーム列**で、フレーム内に key/surface をインラインに持つ
> （別 string pool を持たない）。これにより**末尾に 1 フレーム追記するだけ**でよく、固定長
> レコード配列 + 後置 string pool（追記すると文字列領域が次レコード位置を侵食する）という
> base 形式の流用バグを避ける。reader は**オフセット 16 から op_count 個のフレームを長さ
> 計算で順に辿る**（`10 + key_len + surface_len`）。キー順にはソートしない（同一
> `(lower_key, surface)` に複数フレームが現れうる＝後勝ち）。**ファイル上の二分探索はしない**
> （下記のメモリ内索引で引く）。

**`base_fingerprint` / `content_hash` の定義**:

`content_hash` は base の全内容に対する **32-bit ハッシュ**（FNV-1a 等）。対象は base の
`version` + `entry_count` + `generation` + **全レコード配列 + 全 string pool**（構造フィールド
〔magic/flags/offsets/`content_hash` 自身/予約〕を除く全実体）。**base 生成者**（build ツール /
TSV 再コンパイル / コンパクション）が算出して **base ヘッダ offset 28（§4.5）に書き込む**。
overlay ヘッダの `base_fingerprint` は、その overlay が対象とする **base の `content_hash` を
コピーした値**（同一なら一致）。

- **基本方針**: base 自身が `content_hash` をヘッダに持つので、**reader / writer は base を
  全走査せずヘッダの 4 byte を読むだけ**で base の同一性を判定できる（フルハッシュ算出は base
  生成時の 1 回のみ）。overlay の妥当性は `overlay.base_fingerprint == 現 base header.content_hash`
  で判定する。
- **「先頭レコードのみ」や「count だけ」では不十分**: 同一 `version`/`entry_count`/`generation`
  で先頭が不変でも後方エントリだけ差し替えた base 再生成（**コンパクション外での再バンドル /
  TSV 再コンパイル**）も、全内容ハッシュなら `content_hash` が変わって検出できる（古い overlay の
  tombstone/upsert が新 base へ誤適用されるのを防ぐ）。
- 32-bit は事故的不一致検出が目的（敵対的衝突は非対象）。衝突を嫌う場合は `generation` 併用で
  更に弁別できる。
- `content_hash` を欠く（旧式・手製・破損）base はフィールドが 0 / 不整合になり、現 overlay と
  不一致扱い → overlay は破棄され base のみで動作（安全側）。

**メモリ内索引（overlay の読み取り構造）**:

- host は overlay の op を**到着順に再生**して **`(lower_key, surface)` → 最新 op**（upsert か
  tombstone）の**ソート済みインメモリ索引**を構築する（後の op が前を上書き＝後勝ち）。
- 索引はキーで二分探索 / ハッシュ引きできる（lookup が速い）。overlay 追記時は当該
  `(lower_key, surface)` の索引エントリを差分更新する（全再生は不要）。
- overlay はコンパクション（§4.6 末・§4.7）で上限を超えないため索引は小さく保たれる。

**ルックアップ統合**:

- 入力キー（lowercase）で **base はファイル上で二分探索、overlay はメモリ内索引で引く**
  （overlay ファイルは二分探索しない）。
- overlay の **`upsert` は base を上書き**（同一 `(lower_key, surface)` を同一視）、**`delete` は
  tombstone** として base のヒットを隠す。
- 同キー複数 surface は base + overlay をマージし、tombstone を除外して frequency 降順で返す。

**書き込み（増分）**:

- **実行時追加（M36 英単語 / ユーザー追加・削除）**: overlay に op を**追記するのみ**。base は
  触らない（全再コンパイル不要）。追記は単一ライタ（host）で行う。
- **TSV 小変更**: 既定は base 再コンパイル（§4.5）。**増分モード（任意）**では、保存済み TSV
  スナップショットとの行差分を取り、変更分のみ overlay へ反映して base 再コンパイルを
  コンパクションまで遅延する。

**コンパクション（base への取り込み）**:

- トリガ: append 後の `op_count` が「64 と base `entry_count` の 10% の大きい方」を超えたとき、
  または明示要求。
- 動作: base + overlay をマージして**新 base を一時ファイルへ書き、rename で原子置換**、
  overlay を**新 base の `base_fingerprint` + `op_count=0` で初期化**。読み取りは mmap ポインタ
  swap で無停止。**正確な順序（generation を rename 前の新 base に先行書込し、overlay 初期化
  〔fingerprint 更新含む〕は新 base が durable になった後）は §4.7**。
- 失敗時は旧 base + overlay を維持（部分書き込みを採用しない）。
- TSV があり base の mtime が TSV の mtime と一致しないときはコンパクションしない（次の読み取りで
  TSV から再コンパイルされる。古い base を現在の TSV の mtime で置き換えると TSV の編集が隠れるため）。
  置換後の base の mtime は、ロック下で観測した TSV の mtime に設定する（§4.5）。
- 現 base 向けの overlay を全部読めない（`op_count` に満たない、または 64 MiB を超える）ときは
  コンパクションしない。追記も、64 MiB を超えた overlay を再初期化せずに失敗させ、その op は
  メモリ内差分に残す（永続化済みの op を消さないため。読み取り側は当該 overlay を読み捨てる）。
- メモリ内差分（§4.7 権限なし / ロック不可）は永続化した op の後に再生する。同じ
  `(lower_key, surface)` の op がのちに永続化されたら、メモリ内の古い op は捨てる（後勝ちを保つ）。
- writer は `english-words.lock` を取ってから現 base を確定させる（ロック待ちの間に別 host が
  コンパクションしても、その新 base へ追記する）。

**整合・堅牢化**:

- overlay の `base_fingerprint` が現 base と不一致（base が TSV から再生成された等）のときの扱い:
  **reader は当該 overlay を読み捨てる**（base のみで動作）、**writer は最初の append 前に overlay
  ヘッダを再初期化**してから追記する（§4.7「attach 前の fingerprint 検査」）。これにより
  stale な差分が現 base へ誤適用されず、かつ不一致 overlay へ追記して後で失う事故も防ぐ。
- TSV を編集・差し替えて base を TSV から作り直すと、overlay は fingerprint 不一致で読み捨て・再初期化され、
  コンパクションで base に取り込んだ op も TSV からの再コンパイルで base からは消える。実行時に追加・削除して
  overlay へ永続化した op（M36 の英単語、ユーザーの追加・削除）は §4.8 の journal にも書かれ、再コンパイルで
  TSV に重ねて再生される。メモリ内差分（ロック不可・権限なしで永続化しなかった op）は journal に書かれず、
  新しい base に重ねて再生されて再起動まで残る。確定した英単語の再提示は §5 の English 学習チャネルが
  別ファイルに持つので、TSV の編集では消えない。
- overlay 破損 → 破棄して base のみで動作（差分は最適化であり必須でない）。
- 書込権限が無い環境では overlay を作らず**メモリ内差分のみ**（再起動で消える）。
- reader は base を read-only mmap、overlay 反映はメモリ上で COW ポインタ swap。

**連携**:

- **M36-A/B**: 確定した英単語を overlay の `upsert` として注入する。対象と条件は §4.8「M36 の確定語の配線」。
- **M53 辞書層**: 同じ base + overlay + コンパクション方式を共有・統合してよい。

### 4.7 overlay の同時実行・ロック

通常は 1 ユーザーセッションに inference-host が 1 つだが、再起動の重なり・複数 TIP
クライアント・将来のアプリ別 host 等で**複数プロセスが同じ辞書ファイルに触れうる**。
2 層のロックで整合を保つ。

**(A) プロセス内（host 内のワーカスレッド間）**:

- 読み直し（TSV パース・ロック待ち・再 mmap）と append / コンパクションは更新用の mutex で
  直列化する。lookup が使うスナップショット（base + overlay 索引の不変オブジェクト）は別の短い
  ロックの下でポインタだけを差し替える。更新中に lookup が来たら、待たずに直前のスナップショットで
  答える（初回ロードだけは完了を待つ）。
- 読み直しで TSV から base を作り直すとき（読み取り、またはロックを取れなかった writer の読み直し）は、
  `english-words.lock` を 1 回だけ試し、待たない。取れなければ TSV をメモリから使う（§4.5 の
  「ロックを取れずに TSV をメモリから使ったとき」）。ロックを待つのは、overlay へ追記・
  コンパクションする writer だけである（(B)）。
- base 差し替え（コンパクション）は新 mmap を作ってから**ポインタを atomic swap**し、
  旧 mmap は参照が抜けてから unmap（読み取りは無停止）。

**(B) プロセス間（複数 host）**:

- **ライタロック**: `english-words.lock` を `LockFileEx`（排他）で取得してから overlay の
  append / コンパクションを行う。取得は 10 ms 間隔で試し、500 ms で諦める（ロック不可として
  下記「権限なし / ロック不可」の扱いになる）。TSV から `.bin` を作り直す書込みも同じロックの下で
  行う。ロックを取った writer はそのロックの下で作り直し、読み取り、またはロックを取れなかった
  writer の作り直しは (A) のとおり 1 回だけ試して待たない。reader はロック不要（下記コミット規約で安全に読む）。
- **attach 前の fingerprint 検査（必須前提・overlay を書く全操作に適用）**: ライタは overlay を
  書く操作（**append / コンパクション**）に入る前に、現 live base ヘッダの `content_hash`（§4.5
  offset 28 を read。フル走査不要）を、overlay ヘッダの `base_fingerprint` と照合する。**不一致なら
  操作前に overlay ヘッダを再初期化**する（コンパクション §4.7 step 4 と同じ順序: **先に `op_count=0` を flush** →
  `SetEndOfFile` で stale フレーム truncate → **その後 `base_fingerprint` を現 base 値に更新**。
  fingerprint を先に書くと旧フレームが新 base に valid 化される窓ができるため）。これは (a) コンパクションのクラッシュ分岐で
  overlay が旧 fingerprint のまま残った場合、(b) コンパクション外の base 再生成（再バンドル / TSV
  再コンパイル）後に古い overlay が残った場合に、**stale な差分が現 base へ誤適用される / 追記語が
  後の reload で不一致破棄されて失われる**事故を防ぐ。とくに**コンパクションは stale overlay を
  マージしてはならない**（再初期化後は実質 base のみから新 base を作る）。stale フレームを捨てて
  よい理由: それらは別 base 向けの差分であり（クラッシュ分岐では既に新 base へマージ済みのため
  冪等に失える）、現 base へ適用すると誤上書き/誤隠蔽になるため破棄が正しい（reader 側も §4.6 で
  不一致 overlay を読み捨てる）。
- **append コミット規約（クラッシュ安全）**: 排他ロック下で（上記 fingerprint 検査・必要なら再初期化の後）
  1. op フレーム（ヘッダ + key/surface インライン。§4.6）を末尾へ 1 つ書く、2. `FlushFileBuffers`、
  3. **最後に**ヘッダ `op_count` を +1（4 byte の整列書き込み＝原子的）、4. flush、5. ロック解放。
  reader は**先に `op_count` を読み、その件数ぶんのフレームだけをオフセット 16 から長さ計算で
  順に辿ってメモリ内索引へ再生する**（§4.6。後勝ち）。ライタが途中でクラッシュしても
  `op_count` 超の半端フレームは辿られず無視される（次のライタは `op_count` 個のフレームを
  歩いて末尾オフセットを求め、そこへ `SetEndOfFile` で truncate して回収する。フレームは
  可変長のため固定 `recsize` 計算ではなく**フレーム走査で末尾を決める**）。
- **コンパクション規約（原子置換・generation 先行永続化）**: 排他ロック下で
  1. base + overlay をマージした新 base を一時ファイルへ書く。**このときヘッダ `generation` に
     「旧 base の `generation` + 1」を、`content_hash` に新 base の全内容ハッシュ（§4.6）を
     書き込んでおく**（merged データと新 generation/content_hash を一体で持たせ、後追いの別書き込みに
     しない）。
  2. `FlushFileBuffers`（一時 base を durable 化）。
  3. `MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH)` で原子 rename（新 generation 入りの新 base が
     live になる）。
  4. **新 base が durable になった後で初めて** overlay ヘッダを**初期化し直す**。**書き込み順が重要**:
     (a) **先に `op_count=0` を書いて flush**（＝空状態を publish）、(b) ヘッダ末尾へ `SetEndOfFile`
     で truncate（stale フレーム破棄）、(c) **その後で `base_fingerprint` を新 base ヘッダの
     `content_hash`（手順 1 で書込済）に更新**して flush。
     - **順序の理由**: `base_fingerprint` を先に新値へ書くと、`op_count` がまだ旧値（非0・旧 base
       フレームを指す）の窓で overlay が「新 base に valid」に見え、lock-free reader が旧 op を新 base へ
       適用して**誤候補を返す**。`op_count=0` を先に publish すれば、その窓では fingerprint が新旧
       どちらでも replay 0 件＝空 overlay となり安全（旧 fingerprint 中は reader が不一致破棄、
       いずれにせよ空）。
     - 逆に「`base_fingerprint` を旧値のまま `op_count` だけ 0」も不可（次の append が reload 後に
       不一致破棄され追記語を失う）。だから両方更新しつつ**空状態を先**に出す。
  5. ロック解放。
  - クラッシュ地点別の安全性:
    - rename 前（手順 1–2 中）にクラッシュ → 旧 base（旧 generation）+ overlay 健全。読みは
      旧 base + overlay で正しい。一時ファイルは破棄。
    - rename 後・overlay 初期化前/途中（手順 3–4 間）にクラッシュ → 新 base（新 generation・
      merged 済み）が live。reader は現 base ヘッダ再読込で `generation` 変化を検出し再 mmap、overlay は
      **fingerprint 不一致（旧 base 値のまま）か `op_count=0`（4a 完了後）**のどちらでも空/破棄として
      安全に読まれる（その op は既に新 base へ取り込み済みなので欠落なし）。次のライタは
      **attach 前の fingerprint 検査**（上記）で overlay を再初期化してから追記するため、
      残存 overlay のまま追記して後で失う事故は起きない。
  - 失敗時は一時ファイルを捨て旧 base + overlay を維持（部分置換しない）。**overlay を先にクリア
    してから新 base / generation を永続化する順序は採らない**（クリア後・新 base 永続化前の
    クラッシュで新規学習語が失われ、generation 不変のため lock-free reader が旧 base のまま
    取りこぼすため。本順序の核心）。
- **reader の base 追従（置換検出）**: `MoveFileEx` で base が置換されても、reader が保持中の
  mmap は**旧 file object のビューのまま**で `generation` も変わらない（置換は別ファイル実体に
  なるため、保持マッピングを見ても気づけない）。よって reader は**保持 mmap のヘッダではなく、
  現在の base ファイルをパスから読み直して**追従する:
  - lookup バッチの境で、現 base ファイルを**開き直して 32 B ヘッダだけ読む**（`generation` と
    **`content_hash`**〔§4.5 offset 28〕）。保持中マッピングの値と異なれば、**現ファイルを新規に mmap
    して swap**し
    overlay を読み直す（`base_fingerprint` 不一致の overlay は §4.6 のとおり破棄）。ヘッダ 32 B
    read は安価。
  - もしくは `FindFirstChangeNotification` / `ReadDirectoryChangesW` で当該ディレクトリの変更通知を
    受け、通知時のみ上記の再オープン・再 mmap を行う（ポーリング回避）。
  - **共有モード**: 全プロセスは base / overlay を **`FILE_SHARE_READ | FILE_SHARE_WRITE |
    FILE_SHARE_DELETE`** で開く。`FILE_SHARE_DELETE` が無いと writer の `MoveFileEx`
    （REPLACE_EXISTING）が共有違反で失敗する。`FILE_SHARE_DELETE` 付きでも、置換先に開いた
    ハンドルが残っていると `MoveFileEx` は `ERROR_ACCESS_DENIED` で失敗する。reader は mapping
    を作ったらファイルハンドルを閉じ（view は旧ファイルを保持し続ける）、ヘッダ read のハンドルも
    読んだら閉じる。writer は一時的な `ERROR_ACCESS_DENIED` / 共有違反を短い予算内で再試行する。
- **読み取りの一貫性（seqlock 的リトライ）**: lock-free reader は base 置換 / overlay 再初期化と
  競合しうる。例: reader が `MoveFileEx` 直前に base ヘッダを sample し旧 mmap を保持したまま、
  compaction step 4a で `op_count=0`（`base_fingerprint` はまだ旧値の窓）を読むと、「旧 base に対する
  空 overlay」を受理し、旧 overlay にしか無かった更新（新 base へマージ済みだが reader 未 remap）を
  取りこぼす。これを**読み取り後の再チェック・リトライ**で防ぐ:
  1. 現 base ヘッダ（`generation`/`content_hash`、パスから read）を snapshot `S1` とし、保持 mmap が
     `S1` と一致するよう必要なら remap する。overlay ヘッダ（`base_fingerprint`/`op_count`）も読む。
  2. base + overlay から結果を計算する。
  3. **計算後に base ヘッダを再 read（`S2`）し、`S2 != S1`（base が置換された）または overlay の
     `base_fingerprint`/`op_count` が変化していれば、読み取りが compaction / 再初期化境界を跨いだと
     判断して手順 1 からリトライ**する（compaction は稀なので有界リトライで収束）。
  - これにより reader は compaction 境界を跨いだ不整合な結果（クリア済み overlay × 旧 base）を返さない。
    通常 append（`op_count` 増加）でも同様にリトライしうるが、追記はユーザー打鍵レートで稀なため
    実害は無い。snapshot は 32 B ヘッダ + overlay ヘッダの read のみで安価。
- **権限なし / ロック不可**: overlay ファイルを開けない・ロックできない環境では、当該
  host は**メモリ内差分のみ**で動作し永続化しない（再起動で消える）。base は read-only で
  常に読める。

**まとめ**: 「単一ライタを file lock で保証」「append は frame→`op_count` の順（op_count 最後）／
reinit・clear は `op_count=0`→fingerprint の順（空状態を先に publish）」「rename による原子置換 +
generation 先行永続化」「writer は書込前に fingerprint 不一致 overlay を再初期化」「reader は
lock-free + 現 base ヘッダ（パス再読込）で置換を検出し再 mmap + **読み取り後再チェックの seqlock
リトライ**で compaction 境界跨ぎを排除」により、複数 host でも破損・取りこぼし・部分読み・
stale 適用を起こさない。

### 4.8 追加語の journal と M36 の確定語

実行時の追加・削除を TSV の再コンパイルをまたいで保つため、overlay とは別に journal を置く。
overlay とコンパクションの構成（§4.6・§4.7）は変えない。journal はコンパクションで base に混ぜない。

**ファイル**: `english-words.added.bin`（base と同じディレクトリ・同じ stem）。16 B のヘッダの後に、
§4.6 の overlay と同じ op フレームが到着順に続く。

```text
ヘッダ（16 B 固定、LE）
  0  4  magic = 'A','Z','E','J'（azooKey English Journal）
  4  4  version (uint32) = 1
  8  4  reserved (uint32) = 0（base に依存しないので fingerprint を持たない）
  12 4  op_count (uint32)
```

**書込み**:

- `Upsert` / `Remove` は、`english-words.lock` の下で overlay へ追記できたときだけ、続けて同じ op を
  journal へ追記する。ロック不可・権限なし・メモリ上の base でメモリ内差分に残した op は journal にも書かない。
- 追記の順序は overlay と同じ（フレーム → flush → `op_count` + 1 → flush）。`op_count` を超える半端な
  フレームは次の writer が truncate する。
- `op_count` が「256 と一意エントリ数の 2 倍の大きい方」を超える追記では、`(lower_key, surface)` ごとに
  最新の op だけを残した journal を一時ファイルへ書き、`MoveFileEx` で原子置換する。新しい journal も
  同じ方法で作る。
- 一意エントリは 10,000 件までとする。新しいエントリを足すと超える op は journal へ書かず、overlay にだけ
  残す。delete も同じ扱いで、満杯のときに新しいエントリの delete は journal に残らないので、次の TSV の
  再コンパイルで削除した語が戻りうる。既にあるエントリの op は書く。TSV の上限 200,000 件と合わせても base の上限 400,000 件（§4.5）を
  超えない。
- 読めない journal（magic・version の不一致、`op_count` 分のフレームが無い）は、次の writer が
  `english-words.added.bin.corrupt.<UNIX ミリ秒>` へ改名して残し、新しい journal を始める。overlay と違い
  journal は再コンパイル後に op を持つ唯一のファイルなので、再初期化で消さない。64 MiB を超える journal と、
  存在するのに開けない・読めない journal（アクセス拒否、共有違反、I/O エラー、通常のファイルでない）は壊れているとはみなさず、
  その追記を失敗させる。新しい journal を作るのは、journal が存在しないときだけである。

**再コンパイルでの適用**: TSV から base を作るとき、TSV のレコードに journal を重ねる。
`(lower_key, surface)` ごとに journal の最新の op が決める。

- delete は、TSV に同じ語があっても隠す。TSV へ語を書き戻しても、実行時に削除した語は隠れたままである。
- upsert は、TSV に同じ語が無いときだけ足す。TSV にあれば TSV の frequency と flags を使う。
- journal は `english-words.lock` を取った後に読む。無い journal と解析できない journal は何も足さない（解析できない
  journal は次の writer が退避する）。一意エントリが 10,000 件を超える journal は、最初の 10,000 件だけを使う。
- 存在するのに開けない・読めない journal（アクセス拒否、共有違反、I/O エラー、通常のファイルでない、64 MiB 超）は
  無いものとして扱わない。TSV だけの base をメモリから使い、`.bin` を書かず mtime も設定しない。ロックを取って
  次に追記する writer が journal を読めたときに base を作り直す（§4.5 の「ロックを取れずに TSV をメモリから
  使ったとき」と同じ扱い）。journal が読めない間は、同じ TSV（mtime / サイズ）を再びコンパイルしない。
  別 host がその TSV から書いた有効な `.bin` が現れたら、それを使う。

実行時の削除を解除するには、同じ語を再び upsert するか、`english-words.added.bin` を削除する
（削除すると、実行時に追加した語も次の再コンパイルで消える）。

**クラッシュ地点と損失範囲**:

- overlay の `op_count` 更新前: op は残らない（§4.7 と同じ）。
- overlay 確定後・journal 確定前: op は overlay にあり、次に TSV から再コンパイルするまで有効で、そこで失われる。
- journal のフレームの途中: `op_count` を超える半端なフレームは読まれず、次の writer が truncate する。
- journal の書き直しの途中: 元の journal が残る。書き直し用の一時ファイル（`english-words.added.bin.tmp.*`）が残ることがある。

**対象外**: TSV が無く `.bin` だけを差し替えた（再バンドルした）場合、journal は適用しない（TSV から base を
作るときだけ適用する）。

**学習データの全削除での消去**: journal は平文で、AutoWord の確定から派生した英字語を持つ。学習データの全削除の
`auto_word`（`docs/learning-data-management-spec.md` §4.6）は、AutoWord の表を空にして保存した後、
実行時の追加・削除を英単語辞書のファイルからも消す。`english-words.lock` の下で次の順に行う。

1. 新しい base を作る。TSV があれば、journal を重ねずに TSV だけからコンパイルし、TSV の mtime を付ける。
   TSV が無く `.bin` だけの構成では、現在の base に一致する overlay の delete だけを重ね（upsert は重ねない）、
   journal で最新の op が upsert の `(lower_key, surface)` を除く。overlay の upsert はすべて実行時の追加なので捨てる
   （journal が満杯・書込み失敗で overlay にだけ入った語も消える）。overlay の delete は journal から外した取り消し
   （下記「却下での取り消し」）なので残す。実行時の upsert は辞書に無かった語だけを書く（下記「M36 の確定語の配線」）ので、
   この除外は base にもともとあった語を消さない。
2. base を原子置換し、overlay を新しい base の `content_hash` で再初期化する（base が無ければ overlay を削除する）。
3. journal を削除する。
4. `english-words.added.bin.corrupt.*`、`english-words.added.bin.tmp.*`、`english-words.bin.tmp.*` を削除する。

- どの手順で失敗しても、それより後のファイルは変えずに全削除を `save_failed` で返す。journal は手順 3 まで
  残るので、再試行は同じ語を消す。手順 2 の後の失敗では、辞書からは語がすでに消えている。
- ロックを 500 ms で取れない、TSV を読めない、存在する journal を読めない、TSV が無い構成で存在する base を読めないときも
  `save_failed` を返し、ファイルを変えない。
- この Host のメモリ内差分は捨てる。他の Host のメモリ内差分（§4.7「権限なし / ロック不可」）は、その Host の
  再起動まで残る。他の Host がファイルから読んでいる base と overlay は、ヘッダの変化で追従する（§4.7）。
- `.bin` だけの構成で次の語は、追加語として区別できない。journal に記録されないままコンパクションで base に入った語
  （journal が満杯・書込み失敗のときの追加語）と、解析できない journal にあった語は除けない。再バンドルした `.bin` に
  もともとあった語は、journal に upsert があれば除かれる。
- 新しい base の mtime を TSV の mtime に設定して読み返せないファイルシステム（FAT、一部の SMB 共有など）では、
  TSV がある構成の消去が毎回 `save_failed` になりうる。
- `inlineEnglishDictionary` が無効でも、`inlineEnglishDictionaryPath` のファイルを消す。
- 全削除と確定の交差: Host は AutoWord の全削除の保存に成功するたびに世代を 1 進める。確定の 3 経路と backfill は、
  Confirmed を保存する前に世代を読み、upsert の直前（辞書の更新 mutex の下）で世代が変わっていれば書かない。
  消去も同じ mutex の下で行うので、全削除より前に確定した語の upsert は、消去の前に着くか取り消される。
  AutoWord の表を空にした後、英単語辞書の消去の前に新たに確定した語は、消去で辞書から消える。次の起動の backfill で戻る。

**M36 の確定語の配線**:

- 対象は、Host の中で AutoWord（`docs/auto-word-registration-spec.md`）が Confirmed に変わる 3 経路である。
  `ResolveNewWord` の confirm で状態が変わって保存できたとき、確定観測のマイニングが自動昇格して保存できたとき、
  トレンド語の取り込み（auto_promote）で Confirmed になって保存できたとき。マイニングは純 ASCII の表層を
  候補にしない（auto-word-registration-spec §4-3）ので、今の条件ではこの経路から英単語は入らない。
- 条件は、`inlineEnglishDictionary` が有効で、表層が ASCII 英字だけからなり、`inlineEnglishMinLength`
  以上の長さであること。キーは `lower(surface)` で、AutoWord のかなの読みは使わない。
- 辞書（base と overlay）に同じ `(lower_key, surface)` が既にあれば書かない。無ければ frequency 1、
  flags なしで upsert する。同じキーの辞書語より上に来ない（§4.3）。
- 確定ごとに 1 回書く。`ResolveNewWord` の応答（`ok` / `changed`）は書込みの結果に左右されない。
- 書くたびに RuntimeLogger のイベント `english_dictionary_upsert` を 1 件残す。項目は `source`
  （`new_word_resolve` / `mining` / `trending` / `backfill`）と `result`（`persisted` / `journal_reset` /
  `journal_full` / `journal_failed` / `memory_only` / `dropped` / `cancelled`）で、`persisted` と `cancelled`
  以外は warning とする。`cancelled` は全削除との交差で取り消した upsert である。語は記録しない。
- English 学習チャネル（§5）の確定は対象外とする。§5 が別ファイルに持ち、再提示する。

**却下での取り消し**: Host の中で AutoWord が Rejected に変わったとき（`ResolveNewWord` の reject、
`ForgetLearningEntry` の `auto_word`）、状態を保存できて変化があれば、確定で足した語を辞書から取り消す。
`inlineEnglishDictionary` の有効・無効は問わず、表層が ASCII 英字だけの語を対象とする。辞書は表層だけで引くので、
同じ表層の別の読みが Confirmed のまま残っていれば取り消さない。この判定は辞書の更新 mutex の下で行い、
同じ表層の別の読みの確定と交差しても、確定した語を辞書から欠かさない。

- `english-words.lock` の下で、journal の `(lower_key, surface)` の最新の op が upsert のときだけ取り消す。
  TSV や同梱 `.bin` の語、journal が満杯で overlay にだけ入った語は、実行時の upsert として区別できないので変えない。
- TSV に同じ語が無ければ、overlay に delete を追記する（コンパクション済みの base の語も隠す）。続けて journal から
  その `(lower_key, surface)` の op を除いて原子置換する。journal に delete を残さないので、後で TSV にその語が入れば、
  次の再コンパイルで TSV の語が出る。
- overlay に書けなければ、メモリ内差分に delete を置いて再起動まで隠し、journal は変えない。journal はその語を実行時に
  足したことを示す唯一の記録で、全削除と次の TSV 再コンパイルがそれを使う。
- TSV に同じ語があれば、overlay に書かず journal の op だけを除く。辞書には TSV の語が出続ける。
- この Host のメモリ内差分にある同じ語の upsert は、ファイルの状態によらず捨てる。
- ロックを取れない、journal を読めない、journal を書き直せないときは取り消さない。overlay への追記の後に journal の
  書き直しで止まると、journal に upsert が残り、次の TSV 再コンパイルで語が戻る。同じ語をもう一度却下しても状態は
  変わらないので、次の起動の backfill が取り消しをやり直す（下記「起動時の取り込み」）。
- 確定の 3 経路と backfill の upsert は、辞書の更新 mutex の下で、その表層の Confirmed がまだ残っていることを確かめてから
  書く。取り消しも同じ mutex の下で行うので、却下より前に始まった登録が却下の後に語を足すことはない。
- 応答は取り消しの結果に左右されない。RuntimeLogger のイベント `english_dictionary_retract` を 1 件残す。項目は
  `source`（`new_word_resolve` / `forget`）と `result`（`retracted` / `memory_only` / `not_added` / `failed`）で、
  `memory_only` と `failed` は warning とする。語は記録しない。
- `newwords reject --offline` は Host を通らないので取り消さない。

**起動時の取り込み（backfill）**: 配線より前に Confirmed になっていた語と、`newwords confirm --offline` で確定した語を
辞書へ入れる。

- Host は起動のたびに、IPC の transport を所有した後、safe mode でなければバックグラウンドのスレッドで 1 回行う。
  起動の経路はロックの待ちと辞書のロードを待たない。終了時は語の間で止めてスレッドを待つ。
- AutoWord の Confirmed の語を複写し、確定の 3 経路と同じ条件（有効・ASCII 英字・長さ・辞書に無い語）で upsert する。
  辞書にある語は書かないので、取り込み済みの記録は持たない。
- 続けて、AutoWord の Rejected の語のうち、journal の最新の op が upsert のもの（途中で止まった取り消し）を、
  「却下での取り消し」と同じ手順で取り消す。候補は journal をロックなしで読んで選び、取り消すかはロックの下で決める。
- 1 回の起動で行う upsert と取り消しは合わせて 256 件までとし、残りは次の起動で行う。
- 終えたら RuntimeLogger のイベント `english_dictionary_backfill` を 1 件残す。項目は Confirmed の件数 `confirmed` と
  upsert と取り消しを試みた件数 `attempted` で、語は記録しない。取り消しは `english_dictionary_retract`（`source` は
  `backfill`）も残す。
- 取り込むのは起動時だけである。Host の稼働中に `--offline` で確定した語は、ファイルに残っていれば次の起動で取り込む。

## 5. 確定と学習

- 英単語候補を確定したとき、surface = 選んだ英語形（`apple` / `Apple` …）。
- 学習（`CommitObservation`）の reading は**生ローマ字（半角英字、例 `apple`）**とする。
  再度同じローマ字を打ったときに学習で英単語候補が再提示されるようにするため。かな
  （`あっぷる`）を reading にすると、かな漢字学習と混線するため避ける。
- 学習の格納先は、かな漢字学習とは別ファイルの English チャネルとする。
  - 形式は `LearningStore` と同じ（DPAPI 保護の TSV）。ファイルは
    `UserDataPaths::english_learning_path`（学習 TSV と同じディレクトリの
    `english_learning.tsv`）。かな漢字の学習と同じく、保存は v2 形式で同じディレクトリの
    `english_learning.v2.tsv` に行い、`english_learning.tsv` は移行元として読むだけである
    （`user-learning-enhancement-spec.md` §3.1）。
  - キーは `lower(r)`。`Apple` と打って確定しても、次に `apple` と打ったときに同じ
    記録を引く。
  - 振り分けの条件は §6.4。English チャネルの記録は、かな漢字の候補・予測・逆変換・
    未知語マイニング・変換器の学習のいずれにも入らない。
  - 確定のたびに保存する（かな漢字学習のバースト保存には乗らない）。
  - M63 は、このチャネルに負の観測の行を足す（読みが `¬` で始まる重み 0 の行。形式は
    `docs/mixed-english-auto-conversion-spec.md` §11）。読みがキーに一致しないので、次の再提示には
    出ない。
- 再提示: English チャネルが `lower(r)` に持つ surface（重み順に 8 件まで）を、辞書一致語の直後（生ローマ字と
  6 形の前）に並べる。辞書を無効にしていても、過去に確定した語は再び候補に出る。
- 保存の契機と手順は `docs/learning-data-management-spec.md` §11.1 に従い、English チャネルのロックの外で書く。
  記録や複製でチャネルのロックを取れないときに届いた候補要求は、ロックを待たずに学習済み語を省いて
  候補を返す（その 1 回だけ再提示が欠ける）。M63 の抑制の判定（打鍵ごと）もロックを待たず、そのキーを最後に引いた・
  記録したときの結果を使う。

## 6. IPC プロトコル

新 `MessageType` は追加しない。既存 `QueryCandidates`
（`ipc/include/azookey/ipc/Messages.h` / `Payloads.h`）をオプションフィールドで拡張する。
すべての追加フィールドは**任意・後方互換**とし、既存 `Payloads.cpp` の流儀
（Build = `o.emplace(...)`、Parse = `GetString/GetBool/GetUInt().value_or(既定)`）に従う。

### 6.1 `CandidateField` に `tag` を追加

`CandidateField` の `tag`（`uint8`）は X-2-3 の候補タグで、M48（`docs/app-profile-spec.md` §7）
が導入する。M60 は英単語候補に `English = 4` を付ける。

| field | 型 | 既定 | 説明 |
|---|---|---|---|
| `tag` | uint8 | `0`（None） | `docs/legacy-parity-spec.md` §3.9 の `CandidateTag`。英単語候補は `English = 4` |

`CandidateToJson` / `CandidateFromJson` 追記（規約例）:

```cpp
// CandidateToJson（0 = None は省略）
if (c.tag != 0) o.emplace("tag", j::Value(static_cast<uint64_t>(c.tag)));
// CandidateFromJson（後方互換: 省略時と uint8 範囲外は 0 = None）
const auto tag = v.GetUInt("tag").value_or(0);
c.tag = tag <= 0xFF ? static_cast<uint8_t>(tag) : 0;
```

`tag` の追加は `QueryCandidatesResponse` / `CommitObservationRequest`（`chosen` / `shown[]`）
など `CandidateField` を含む全 payload に波及するが、既定 0 で後方互換。

### 6.2 Request（`QueryCandidatesRequest` 拡張）

既存フィールド: `reading` / `left_context` / `max_candidates` / `live`。追加:

| field | 型 | 既定 | 説明 |
|---|---|---|---|
| `raw_romaji` | string | `""` | 生ローマ字（英単語候補の素材）。`reading` とは別フィールド |
| `english_candidates` | bool | `false` | `inlineEnglishCandidates` を伝搬。TIP は §4.1 の条件のときだけ true にする |

```jsonc
{
  "reading": "あっぷる",
  "left_context": "",
  "max_candidates": 10,
  "live": false,
  "raw_romaji": "apple",          // 追加
  "english_candidates": true       // 追加
}
```

`raw_romaji` は本機能の核。`reading` には生ローマ字を入れず別フィールドに分離する
（かな漢字変換の入力を汚染しないため。M58 §4.2 と同原則）。Build/Parse 規約:

```cpp
// Build（空文字 / false は省略する）
if (!p.raw_romaji.empty()) o.emplace("raw_romaji", j::Value(p.raw_romaji));
if (p.english_candidates) o.emplace("english_candidates", j::Value(true));
// Parse（後方互換）
p.raw_romaji         = v->GetString("raw_romaji").value_or(std::string());
p.english_candidates = v->GetBool("english_candidates").value_or(false);
```

Host は、同じ要求の `secure` が true（省略時を含む）のとき、`raw_romaji` と `english_candidates` を
無視する（§4.1）。応答には英単語候補が無く、かなの候補は `english_candidates` が false の要求と
同じになる。

### 6.3 Response

英単語候補は `QueryCandidatesResponse.candidates[]` に `tag = English(4)` を付けて
混在させる（§6.1）。M59 の任意 `segments[]` は句読点を伴うライブ変換用であり、
英単語候補の識別には使わない。M63 の設定が ON の要求では、`segments` の `tag` が日英の区間を
示す（`docs/mixed-english-auto-conversion-spec.md` §9.2）。1 語の英単語候補の識別は、M63 でも
候補の `tag` で行う。

```jsonc
{
  "candidates": [
    { "surface": "アップル", "reading": "あっぷる", "score": 0.80, "source": "model",     "tag": 0 },
    { "surface": "apple",   "reading": "apple",   "score": 0.55, "source": "heuristic", "tag": 4 },
    { "surface": "Apple",   "reading": "apple",   "score": 0.50, "source": "heuristic", "tag": 4 }
  ],
  "partial": false
}
```

英単語候補の `reading` には**生ローマ字**を入れる（§5 の学習方針と一致。確定時に
`reading=apple` で学習し、再入力で再提示するため）。

### 6.4 確定時学習（`CommitObservationRequest`）

payload は §6.1 の `tag` 追加以外**変更しない**。英単語候補を確定したとき:

```text
CommitObservationRequest{
  reading = raw_romaji,          // 例 "apple"（かな "あっぷる" ではない）
  chosen  = { surface:"Apple", reading:"apple", source:"...", tag:4 },
  ...
}
```

`reading` を生ローマ字にすることで、かな漢字学習（`reading="あっぷる"`）と学習空間を
分離する（混線させない。§5）。host は次の両方を満たす確定だけを English チャネルへ
振り分ける。

- `chosen.tag == English`
- `reading` が空でなく、空白を含まない印字可能 ASCII だけで構成される（生ローマ字）

`tag == English` は M48 が surface 形式からも付与する（`docs/app-profile-spec.md` §7）。
そのため、かな読みの辞書候補（読み `あいふぉん` の `iPhone`）も `tag:4` を持ちうる。
こうした確定は、かな読みなので通常チャネルで学習する。

英単語確定が**文の一部（multi-segment）**の場合は、当該文節を `ObservedSegment`
（`reading=生ローマ字`、`chosen.tag=English`）として
**`CommitSegmentsObservation`**（`docs/romaji-batch-conversion-spec.md` §6.4）に含めて送る。
単発の英単語確定は上記の単発 `CommitObservation` を使う。

TIP は、`chosen.tag == English` で、`chosen.reading` が上の生ローマ字の条件を満たすときに、
観測の `reading` を `chosen.reading`（Host が §6.3 で入れた生ローマ字）に置き換える。
単発の確定と各文節に同じ規則を適用する。capabilities に `english_candidates` が無い Host には
置き換えず、かなの `reading` のまま送る。

### 6.5 staleness・Cancel

候補生成経路のため、既存 M10 の staleness / Cancel（`CancelPayload.target_request_id`）を
そのまま使う。追加経路は無い。

### 6.6 payloads_test 期待値（`ipc/tests/payloads_test.cpp`）

- `CandidateField` round-trip で `tag` が保存される。`tag` を欠く JSON のパースで `0`（None）。
- `QueryCandidatesRequest` round-trip で `raw_romaji` / `english_candidates` が保存される。
  欠落 JSON で `""` / `false` の既定（後方互換）。
- 英単語候補（`tag=4`、`reading=生ローマ字`）を含む `QueryCandidatesResponse` の往復。
- `QueryBatchConversionRequest` の `english_candidates` が往復で保存される。false は wire に
  出さない。欠落 JSON と bool 以外の値で `false`。

### 6.7 一括変換（`QueryBatchConversionRequest` 拡張）

新 `MessageType` は追加せず、`QueryBatchConversionRequest`
（`docs/romaji-batch-conversion-spec.md` §6.1）に任意フィールドを 1 つ足す。生ローマ字は既存の
`raw_romaji` を使う。

| field | 型 | 既定 | 説明 |
|---|---|---|---|
| `english_candidates` | bool | `false` | §4.1.1 の条件のとき TIP が true にする。false は省略する |

英単語候補は、応答の唯一の `segments[0].candidates[]` に、§6.3 と同じ形（`tag = English(4)`、
`reading = 生ローマ字`）で加わる。応答の形は変えない。旧 Host はこのフィールドを無視し、
旧 TIP は送らないので、どちらの組み合わせでも挙動は変わらない。

一括変換の英単語候補を secure の入力から守るため、`QueryBatchConversionRequest` は M63 で省略可能な
`secure` を持つ（`docs/mixed-english-auto-conversion-spec.md` §9.1・§9.4）。

| field | 型 | 既定 | 説明 |
|---|---|---|---|
| `secure` | bool | `true` | 入力欄が secure か。TIP は secure でない入力の要求にだけ false を載せる。true は省略する |

TIP は secure の入力では `english_candidates` を true にせず、`raw_romaji` も載せない（読みの分割には
生ローマ字を使う）。secure でない入力の要求には `secure = false` を載せる（§4.1）。Host は `secure` が true（省略時と bool 以外の値を含む）の要求に英単語候補を加えない。
`secure` を送らない旧 TIP と新しい Host の組み合わせでは、一括変換に英単語候補が出ない。

## 7. 設定スキーマ

実装時に `settings/mvp-settings.schema.json` へ以下を追加する
（`additionalProperties:false` を維持。`description` に対応 M を記載する既存流儀に
合わせる）。schema の正典は `settings/mvp-settings.schema.json` とし、下表はその要約である。
Host は `inlineEnglishCandidates` を要求の `english_candidates` から受け取り、残りの
6 キーを `EngineConfig::english` として使う。Handshake 応答の capabilities
`english_candidates` で、Host が対応版であることを示す。TIP は `inlineEnglishCandidates` を
設定ファイルから読み（設定の監視で再読込する。欠落・読めない値は false）、§4.1 の条件で要求に載せる。

| キー | 型 | 既定 | 説明 |
|---|---|---|---|
| `inlineEnglishCandidates` | boolean | `false` | M60: 日本語ローマ字入力中に英単語候補を候補列へ注入する |
| `inlineEnglishCaseVariants` | boolean | `true` | M60: 先頭大文字 / 全大文字バリアントも候補に出す |
| `fullWidthEnglishCandidate` | boolean | `false` | M60: 全角ローマ字候補も出す |
| `inlineEnglishMinLength` | integer (≥1) | `2` | M60: 英単語候補を出す生ローマ字の最小長 |
| `inlineEnglishPromoteThreshold` | number (0.0–1.0) | `0.6` | M60: `english_intent` がこの値以上で英単語候補を上位化（§4.3） |
| `inlineEnglishDictionary` | boolean | `false` | M60: 英単語辞書によるランキング・ゲーティングを有効化（品質レイヤ。OFF でも生ローマ字 + 大文字化は出せる） |
| `inlineEnglishDictionaryPath` | string | `%LOCALAPPDATA%\azooKey\dict\english-words.tsv` | M60: 英単語辞書 TSV のパス（§4.4）。ホットリロード対応 |

## 8. テスト計画

- **候補生成** (`core/tests` or host テスト): 大文字化バリアント生成（`apple` →
  `Apple` / `APPLE`）、全角バリアント生成（`ａｐｐｌｅ` と、大小バリアント併用時の
  `Ａｐｐｌｅ` / `ＡＰＰＬＥ`）、最小長ゲーティング、英語意図ヒューリスティック
  （`xyz` 等の非日本語ローマ字判定）。
- **大文字打鍵での 6 形の成立** (同上): `Apple` / `APPLE` / `aPPle` の打鍵でも
  `lower(r)` 基準で §3 の 6 形が出ること（`apple` が必ず含まれること）。`aPPle` では
  生ローマ字そのものの行が加わり、`apple` / `APPLE` では重複除去で消えること。
  §4.3 の固定順で先に現れた表層形が残ること。
- **辞書一致語との共存** (同上): 辞書 surface（`iPhone` 等）が先頭に付き、`lower(r)` 由来の
  6 形が消えないこと。辞書 surface が 6 形のいずれかと一致する場合は重複せず順位上乗せだけが
  効くこと。
- **順位** (host テスト): 弱シグナル時に英単語候補が日本語上位候補より下に来ること、
  自動選択されないこと、強シグナル時のみ上位化されること。
- **辞書 TSV** (`core/tests` or host テスト): TSV パース（surface/frequency/flags）、
  lower キー・頻度降順ルックアップ、同一キー複数 surface、不正行スキップ、末尾優先の重複。
- **辞書バイナリ** (同上): TSV→`.bin` 生成と round-trip（ルックアップ結果が TSV と一致）、
  `magic`/`version` 不一致・破損 `.bin` で TSV フォールバック、`.bin` が TSV より新しい
  ときに `.bin` 経路、古いときに再生成。
- **差分更新** (同上): overlay の `upsert` が base を上書き、`delete` tombstone が base ヒットを
  隠す、**到着順（非ソート）の op をメモリ内索引へ再生して後勝ち解決**（同一
  `(lower_key,surface)` の複数 op）、base+overlay マージの frequency 降順、コンパクション後の
  新 base がマージ結果と一致、`base_fingerprint` 不一致で overlay 破棄、overlay 破損時に
  base のみで動作。
- **同時実行** (host テスト): `op_count` を最後に更新する append でクラッシュ時に半端レコードが
  無視される（`op_count` 超を信用しない）、rename によるコンパクション原子置換、ロック不可時に
  メモリ内差分のみで動作（§4.7）。
- **reinit の書込順** (host テスト): overlay 再初期化が **`op_count=0` を先に publish→ truncate→
  `base_fingerprint` 更新**の順であること。`base_fingerprint` を先に書く実装だと「新 fingerprint +
  旧 `op_count`>0 + 旧フレーム」の窓で reader が stale op を新 base へ適用してしまう回帰を、
  その窓を再現して検出する（§4.7）。
- **base 置換の検出** (host テスト): 別ライタが `MoveFileEx` で base を置換した後、reader が
  **保持 mmap のヘッダではなく現 base ファイルを開き直して** `generation` / **`content_hash`** 変化を
  検出し再 mmap すること（保持 mmap だけ見る実装は置換に気づかず旧 base を出し続ける回帰を防ぐ）。
  **同一 `generation` でも `content_hash` 差で置換を検出**できること。base/overlay を
  `FILE_SHARE_DELETE` 付きで開くこと（無いと `MoveFileEx` が共有違反で失敗）。
- **読み取り一貫性（seqlock リトライ）** (host テスト): reader が base ヘッダ sample 後・結果計算後の
  再チェックで、compaction による base 置換 / overlay 再初期化（`op_count=0`）を跨いだ読み取りを
  検出してリトライし、「クリア済み overlay × 旧 base」で**更新を取りこぼした stale 結果を返さない**
  こと（再チェックなし実装の回帰を防ぐ。§4.7）。
- **コンパクションのクラッシュ安全** (host テスト): 新 base に generation を**先行書込**してから
  rename し、**overlay 初期化は新 base の durable 後**に行う順序で、rename 後・overlay 初期化前の
  クラッシュでも新 base（新 generation）から学習語が失われないこと。overlay 未クリアの op 再適用が
  冪等であること（§4.7）。
- **append 前 fingerprint 検査** (host テスト): overlay が**現 base と不一致な `base_fingerprint`**
  （コンパクションのクラッシュ残存 / base 再生成後）の状態で append すると、ライタが追記前に
  overlay を再初期化（新 fingerprint + `op_count=0` + truncate）してから追記し、その追記語が
  reload 後も残ること（再初期化せず追記すると後で不一致破棄される回帰を防ぐ。§4.7）。
- **コンパクション後の overlay fingerprint** (host テスト): コンパクションが overlay の
  `base_fingerprint` を**新 base の値に更新**すること、更新後に append → reload しても fingerprint
  一致で overlay が破棄されず追記語が残ること（旧 fingerprint のまま `op_count=0` だけにすると
  reload で破棄される回帰を防ぐ。§4.7）。
- **base 再生成の検出（全内容 content_hash）** (host テスト): base を**同一 `version`/`entry_count`/
  `generation`・先頭レコード不変で後方エントリだけ差し替え**て再生成すると base ヘッダの
  `content_hash` が変わり、`overlay.base_fingerprint` と不一致で overlay が破棄されること
  （先頭/件数のみのハッシュなら見逃す回帰を防ぐ。§4.6）。`content_hash` が base ヘッダから読めること。
- **追加語の journal** (host テスト): journal の最新の op がエントリを決め、delete が TSV の語を隠し、
  upsert が TSV の frequency を上書きしないこと。overlay へ追記した op が TSV の再コンパイル後も残り、
  コンパクションが journal を変えないこと。ロック不可のとき journal を書かないこと。追記の半端な
  フレームが無視されて回収されること、書き直しが最新の op だけを残し、途中で失敗しても元の journal が
  残ること、10,000 件で新しいエントリを書かないこと、読めない journal を退避して新しく始めること（§4.8）。
- **M36 の確定語** (host テスト): `ResolveNewWord` の confirm とトレンド語の auto_promote で ASCII 英字の
  語が frequency 1 で辞書に入り、reject・既存の語・英字以外・短い語・辞書無効では入らないこと（§4.8）。
- **IPC** (`ipc/tests/payloads_test.cpp`): `QueryCandidates` の `raw_romaji` /
  `english_candidates` フィールド、候補 `tag` の build/parse 往復。`QueryBatchConversion` の
  `english_candidates` の往復と欠落時の既定（§6.6）。`QueryBatchConversion` の `secure` が欠落・型違いで
  secure になり、false のときだけ wire に出ること（§6.7）。
- **一括変換の Host** (`inference-host/tests/dispatcher_test.cpp`): 1 文節の `neural` 要求で、
  `max_candidates` で切り詰めた後に英単語候補が加わること。フラグなし、2 文節以上、
  `ai-cleanup` では加わらないこと（§4.1.1）。
- **TIP** (`tsf-tip/tests/onkeydown_preedit_test.cpp`): Space の `live = false` 問い合わせに
  打鍵どおりの生ローマ字（Shift の大文字を含む）と `english_candidates` が載ること。
  打鍵ごとの問い合わせには載らないこと。Backspace で消したかなの打鍵が生ローマ字から除かれること。
  設定または capability が無いときに送らないこと。英単語の確定（単発・文節）が
  reading=生ローマ字で観測され、かな読みの English タグ候補はかなの reading のままであること。
  一括変換の Space では、§4.1.1 の条件のときだけ `QueryBatchConversion` に
  `english_candidates` が載り、サブリクエストが 2 件以上のときと `ai-cleanup` では載らないこと。
  一括変換で英単語候補を確定すると reading=生ローマ字で観測されること。
- **学習** (`learning/tests`): 英単語確定で reading=生ローマ字として記録され、かな漢字
  学習と混線しないこと。再度同じローマ字で英単語候補が再提示されること。
- **手動 / 実機（Win11、`gate:human-required`）**: Japanese モードのまま `apple` を打つと
  候補列に `apple` / `Apple` が現れ、選択すると英数モード切替なしで英単語が確定する。
  `ko` 等では英単語が第一候補を奪わない。OFF で英単語候補が一切出ない。

## 9. 将来課題（本書の対象外）

- **文中の英単語の自動英字化（M63）**: 日本語と英単語が混ざったローマ字の文を、区間ごとに
  日英へ打ち分けてライブ変換と第 1 候補に反映する。機能仕様は
  `docs/mixed-english-auto-conversion-spec.md`、定義・受け入れ条件・リスクは
  `plans/windows-port-roadmap.md` の M63 が持ち、本書 §3〜§5 の素材を再利用する。
- **連続英文タイプ**: スペースを含む複数語の英文を Japanese モードのまま連続入力する
  体験。語間スペース処理・文単位英語予測（`requireEnglishPrediction` 相当）・M58
  一括変換との統合が必要。1 語の英単語候補を一括変換の 1 文節へ加える範囲は §4.1.1 が持つ。
  2 文節以上の一括変換で文節ごとに英単語候補を出すには、文節ごとの生ローマ字が要る。
- **英語スペル補正・補完**: 辞書ゲーティングを超える補正・補完。
- **アプリ別の英語優先度**: M48（アプリ別入力プロファイル）で、コードエディタ等では
  英単語タグを boost する（`docs/app-profile-spec.md` の候補タグ重みと接続）。

## 10. 受け入れ条件（M60）

M60 の受け入れ条件は `plans/windows-port-roadmap.md` の M60 に定義する（本書は仕様、
roadmap は受け入れ条件の「定義」、達成状態は Linear）。

## 11. 参照

- 英語候補オプション 旧実装: `legacy/Core/Sources/Core/InputUtils/SegmentsManager.swift`
  （`englishCandidateInRoman2KanaInput` / `fullWidthRomanCandidate` / `requireEnglishPrediction`）
- 候補生成・確定動線: `docs/legacy-parity-spec.md` §1.2・§1.3
- ラベル付き候補（English タグ）: `docs/legacy-parity-spec.md` §3.9
- 生ローマ字を reading と分ける原則: `docs/romaji-batch-conversion-spec.md` §4.1。TIP 側の保持は本書 §4.1
