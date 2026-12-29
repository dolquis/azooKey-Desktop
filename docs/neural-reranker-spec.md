---
kind: spec
milestones: [M56]
canonical_for: ["Tiny Neural Reranker"]
---

# ニューラルリランカー仕様

対象リポジトリ: dolquis/azooKey-Desktop
関連: `plans/windows-port-roadmap.md` M52 / M53 / M54 / M55 / M57、
      `docs/conversion-quality-benchmark-spec.md`（M52）、
      `docs/observability-spec.md` §7.7（M51 trace）、
      `docs/modernbert-ja-scoring-spec.md`（M57）、
      `docs/neural-reranker-nll-spec.md`（Track B）、
      `docs/zenzai-inference-spec.md`

## 0. 2 トラックと本書の範囲

「候補を並べ替える（生成しない）」層には、独立した 2 つのリランカートラックがある。
本書は Track A を定め、Track B は `docs/neural-reranker-nll-spec.md` が定める。
両者は**別モデル・別実装・別スケジュール**であり、一方の完了を他方の前提にしない。

| トラック | 章 | 対象 | スコア源 | 前提 |
|---|---|---|---|---|
| **Track A: Tiny Neural Reranker**（M56） | §1〜§14 | 全ソースの候補 | ONNX MLP + 手作り特徴量 | M52 + M53 + M54 + M55 |
| **Track B: NllScorer 型ニューラルリランク**（DEV-413。`docs/neural-reranker-nll-spec.md`） | §B1〜§B13（別文書） | 辞書由来候補のみ（§B13 は M55 の打ち間違えの仮説の語） | ロード済み Zenzai の系列 NLL | M8（Zenzai 配線）のみ（§B13 は M55 も） |

- 章番号は分離する。他ドキュメントからの既存参照（`neural-reranker-spec` §4 /
  §7 / §9 等）はすべて Track A を指す。Track B は `docs/neural-reranker-nll-spec.md` の
  `§B<n>` で参照する。
- Track B の Release 測定記録は `docs/decisions/2026-09-08-nll-release-measurement.md` にある
  （結論の正典は `docs/neural-reranker-nll-spec.md` §B12）。
- 両トラックの接点は**スコア統合レイヤのみ**（`docs/neural-reranker-nll-spec.md` §B6）。Track B は Track A の
  `features_v1` 契約（§5.2）を変更しない。

## 0.1 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §0 | 共通（2 トラックの構成） |
| §1〜§11 | Track A（M56） |
| §12 | Track A（M56）。受け入れ条件の正典は roadmap の M56 節 |
| §13〜§14 | Track A（M56） |
| §B1〜§B12 | `docs/neural-reranker-nll-spec.md`（Track B。節→M 対応は同書） |

---

## 1. 目的（Track A）

Zenzai / 辞書 / ユーザー辞書 / 補正候補から得た**候補を、文脈と各種
特徴量で並べ替える**。生成は行わず、候補選択に専念する。M52 ベンチで
top1 を baseline 比 +3% 以上 / p95 latency 悪化 +10ms 以内を目標。
この「+3%」の定義は [`conversion-quality-benchmark-spec.md`](conversion-quality-benchmark-spec.md) §7 にある。

## 2. 設計原則

- **生成しない**: 既存 Zenzai / 辞書出力を入力として、score を出すのみ
- **軽量**: 推論 timeout 10〜20ms、CPU 優先
- **fallback**: 失敗時は reranker なしで返す（IME 入力を止めない）
- **学習データはローカル**: 確定 / 訂正履歴を使う、クラウド送信なし
- **embedding 源を実行時条件に従属させない**: v1 は embedding を入力に
  使わず手作り特徴量で完結させる（§4.1 で決定）。embedder を M57
  ModernBERT に依存させない（CPU-only / 未配置でも reranker が同一 shape で
  動く）

## 3. アーキテクチャ

候補生成と重複除去の後、NLL を適用する経路では NLL の後、`ApplyRerankerOrRaw` の前に
TinyNeuralReranker を適用する。`ExtractFeaturesV1` が最大 30 候補の生信号を §4 の
順に並べ、MLP が候補ごとのスコアを返す。既存の学習加点は `ApplyRerankerOrRaw` で行う。

同じ表層を重複除去する際は、既存の順位規則で代表候補を選ぶ。生の辞書スコアと
Zenzai の平均 logprob は別々に保持する。各スコア、typo confidence、ラティスの
文節数は、代表候補に値があればその値を使い、欠損していればもう一方の値を引き継ぐ。
flag は論理和を取る。重複除去後の `candidate_length` は代表候補の表層から算出する。

## 4. 入力特徴量

| 特徴 | 型 | 例 | 出所 |
|---|---|---|---|
| `left_context_embedding` | vector<128> | 文脈 embedding | §4.1 |
| `reading_embedding` | vector<128> | こうしょうする | §4.1 |
| `candidate_embedding` | vector<128> | 交渉する | §4.1 |
| `zenzai_score` | float | -1.82 | Zenzai の生の平均 logprob |
| `dictionary_score` | float | 0.64 | 辞書検索のスコア（§5.4） |
| `user_frequency` | float | 0.25 | M54 |
| `recency_score` | float | 0.41 | M54 |
| `typo_confidence` | float | 0.82 | M55 |
| `app_profile_score` | float | 0.0 | v1 は 0.0 固定 |
| `candidate_length` | int | 4 | 表層の Unicode コードポイント数 |
| `segment_count` | int | 2 | ラティスの文節数、それ以外は 1 |
| `is_named_entity` | bool | false | 辞書カテゴリ bit 1、2、3、4、7 のいずれか |
| `is_user_dict` | bool | false | 出所に `LayerId::User` を含む |
| `is_neologism` | bool | false | 辞書カテゴリ bit 9 |
| `is_typo_corrected` | bool | true | M55 |

合計入力次元: 128 × 3（embeddings）+ scalar 8（zenzai / dictionary /
user_frequency / recency / typo_confidence / app_profile /
candidate_length / segment_count）+ flag 4（bool を 0/1 で符号化）=
**396 次元**。これは embedding を含めた **v2 契約**であり、ONNX 入力
shape は `features_v2 = [batch, 396]`。

v1（§5.2 Option C 採用）は 3 種類の embedding（合計 384 次元）を
**入力に含めず**、scalar 8 + flag 4 = 12 次元の `features_v1` を入力
shape とする（`[batch, 12]`）。FeatureExtractor は ONNX メタ情報
`model_version` で v1 / v2 を切り替える（§5.2 と整合）。

v1 の `app_profile_score` は **0.0** に固定する。M48 のタグ加点は
`ApplyRerankerOrRaw` の後に行われるため、特徴抽出の時点では供給されない。

### 4.1 Embedding 供給元（決定）

**決定（DEV-112 で固定）**: M56 の範囲（v0 → v1）では **embedding を入力に
含めない**。3 種類の embedding（`left_context` / `reading` / `candidate`）の
供給方式は **Option C（手作り特徴量で代替）を v1 で採用**し、**Option A
（独立小型 encoder）を v2 以降の拡張として段階導入**する。**Option B
（M57 ModernBERT 共用）は embedder としては不採用**とする。

検討した選択肢:

**Option A**: 独立小型 encoder
- 自前の char-level CNN または BERT-tiny（〜10MB ONNX）
- 学習データから fine-tune、ロード時間短、独立に最適化可能
- → **v2 以降で採用**（§10）

**Option B**: ModernBERT 共用（M57 と並存）
- M57 の ModernBERT-Ja を embedder として再利用
- → **不採用**（理由は下記）

**Option C**: 計算により回避（手作り特徴量）
- embedding ベクトルを使わず、§4 / §5.2 の既存 **12 次元 `features_v1`**
  （scalar 8 + flag 4）のみで構成する。これらは `candidate_length` /
  `segment_count` / `typo_confidence` など**それ自体が手作り特徴量**であり、
  v1 はこの 12 次元に固定する（embedding 代替の追加次元は導入しない）。
- char n-gram / reading-candidate edit distance などの追加手作り特徴量は
  **v1 範囲外**。導入する場合は `features_v1.x` として次元を versioning し、
  ONNX schema（input 名・shape）を更新する（後方互換は §5.2 の version 切替に従う）。
- ONNX は最小 MLP のみ（embedder 不要）、推論軽量、CPU で完結
- → **v1 で採用**（§5.2 / §10）。v1 の入力は 12 次元固定

**Option B（ModernBERT 共用）を不採用とする理由**（M57 spec と整合）:

1. **CPU で動作するとは限らない**: M57 は ModernBERT を許可した実行 EP でのみロードし、
   CPU EP は計測ゲートに合格するまで許さない
   （`docs/modernbert-ja-scoring-spec.md` §4.0 順 3 / §6.3）。M56 reranker は
   §2 のとおり **CPU 優先で常時動作**する前提のため、embedder を ModernBERT に
   従属させると CPU-only 環境で embedding 特徴が常に欠損する。
2. **常時ロードされない**: M57 は ambiguity ゲート・RSS ロードゲート・circuit
   breaker により**条件付きにしか起動しない**（`docs/modernbert-ja-scoring-spec.md` §4.0 / §6.1）。embedder の
   可用性が実行時条件に左右されると、M56 の特徴量パイプラインが非決定的になり、
   M52 ベンチの再現性（baseline +3%）を測れない。
3. **配置フェーズが異なる**: M57 は v1.0 後トラックで、モデルは同梱せず、利用者が手元で変換して
   配置する（`docs/modernbert-ja-scoring-spec.md` §6）。M56 を M57 配置に従属させると M56 単独で acceptance を
   満たせない（roadmap M56 の前提は M52 / M53 / M54 / M55 のみで M57 を含まない）。
4. **IME の embedder として過剰**: 70M BERT を rerank の embedding 供給に常用する
   のは latency / メモリの面で IME に不釣り合い。

この決定により、**M56 の embedding 源は実行時条件（backend / RSS / M57 配置）に
依存しない**。v1 は §5.2 の 12 次元 `features_v1` のみで成立し、ModernBERT の
有無に関わらず同一の入力 shape で動く。v2 で Option A の独立小型 encoder を導入する
際も、ModernBERT とは独立した自前 encoder を用い、M57 とは結合しない（§10 / §14）。

> M57 との関係は**スコア統合のみ**（§9 の `modernbert_score` weight）に留める。
> M57 は final_score の 1 項であって M56 の embedding 供給元ではない。2 段 rerank
> （M57 が ambiguous 候補だけ精査）は §14 の将来拡張であり、embedder 共用とは別物。

段階導入の詳細は §10 のモデル変遷で扱う。

## 5. モデル

### 5.1 候補

| 案 | 内容 | 段階 |
|---|---|---|
| LightGBM | 特徴量ベースの GBDT、CI で再現性高い | v0（baseline 用） |
| MLP reranker | 軽量 NN、ONNX 化 | v1（採用） |
| Mini Transformer | 文脈・読み・候補を直接入力 | v2（将来） |
| ModernBERT fine-tuned reranker | 高品質だが重い | M57 と統合 |

### 5.2 v1 MLP 構造

- 入力: §4 から **128 次元 embedding 3 つを除いた** 12 次元
  （scalar 8 + flag 4 = 12）。Option C を採用するため §4 の 396 次元
  契約とは別の v1 専用 input shape を持つ
- ONNX 入力名: `features_v1`（fp32、shape `[batch, 12]`）。`features_v2`
  （shape `[batch, 396]`、embedding 込み）は v2 以降で導入
- 隠れ層: 2 層、各 64 ユニット、GELU
- ONNX 出力名: `rerank_score`（fp32、shape `[batch, 1]`）
- パラメータ数: 5,057（バイアス込み）。fp32 で約 20 KB

runtime FeatureExtractor は v1 / v2 で別ビルダーを持ち、ONNX のメタ情報
`model_version`（`v1` / `v2`）から入力形を切り替える。両者を同時に
ロードする場合は version ごとに別 session を保持する。

### 5.3 ONNX export

PyTorch / scikit-learn で学習したモデルを ONNX に export する。Host は
`reranker.tinyNeuralModelPath` の明示パス、`%LOCALAPPDATA%\azooKey\models\tiny_reranker.onnx`、
Host 実行ファイルに隣接する `models/tiny_reranker.onnx` の順に解決する。
明示パスは絶対パスに限る。無効な場合は他のパスを探索せず `load_failed` とする。
明示パスが空の場合は、既定の候補のうち最初に見つかる通常ファイルを使う。

### 5.4 特徴量の重要度と重み付け（決定）

§4 の 12 次元（v1）/ 396 次元（v2）の特徴量について、**個々の重みは手動で
固定しない**。決定方針を以下に固定する:

- **v0（LightGBM）を feature importance の基準器とする**: v0 baseline で
  gain / split ベースの feature importance を算出し、低寄与特徴の除外候補・
  正規化方針の根拠とする。importance は M52 ベンチ成果物として残す
  （roadmap M56 の v0 / v1 比較レポートに含める）。
  v0 はオフライン評価で使用し、Host の推論は v1 を使う。
  公開コーパスで学習した v0 と v1 の比較は
  [decisions/2026-12-23-tiny-reranker-corpus-comparison.md](decisions/2026-12-23-tiny-reranker-corpus-comparison.md) に記録している。
- **v1（MLP）の重みは学習で決定する**: 隠れ 2 層 × 64 unit の重みは学習データ
  （§6）から学習し、手動調整しない。特徴の寄与は学習後の ablation（特徴を
  1 つ落として再評価）で確認し、roadmap M56 の比較レポートに記す。
  学習分割で値が一定だった入力列は重みを学習できないので、export のときに
  `重み × その値` を第 1 層の bias へ移して重みを 0 にし、推論でどの値が来ても出力が変わらないようにする。
  これは重みの調整ではなく、学習していない入力を無効にする処理である。列は学習データから判定し、
  列名と値を receipt に記録する。bundled v1 で重みが 0 になる列は、
  `models/tiny_reranker.receipt.json` の `zeroed_inputs` にある 8 列である。
- **特徴量の正規化を ONNX に焼き込む**: scalar 特徴（`zenzai_score` /
  `dictionary_score` / `user_frequency` / `recency_score` / `typo_confidence` /
  `app_profile_score`）は学習データ統計から推定した per-feature 標準化
  （z-score または min-max）を ONNX グラフ内に持たせ、runtime では生値を入力する。
  学習データで標準偏差が 0 の特徴には平均 0、スケール 1 を使い、入力値をそのまま通す。
  正規化統計はモデルと一緒に versioning する。flag / int 特徴
  （`candidate_length` / `segment_count` / 4 つの bool）は正規化せず素の値
  （bool は 0 / 1）を入力する。
- **生スコアの尺度**: `zenzai_score` は生成時の総 logprob を対象トークン数で
  割った値。`dictionary_score` は `DictionaryCandidates` が受け取る
  `DictionaryEntry::score` の値。どちらも Host で標準化や再スケールは行わない。
  Engine が直接作るユーザー辞書候補の `dictionary_score` には、語の明示スコアを使い、
  省略時は `user_word_default_score` を使う。
  `user_frequency` と `recency_score` は Host が供給する `UserSignals` の値を使う。
- **学習由来の 2 特徴量**: 候補生成時点のスナップショットから、候補の
  `(reading, surface)` に一致する、かなの学習チャネルの全 app 行（大域行を含む）を取る。
  行 `i` の `f_i` を `ln(1 + commit_count_i)`、`r_i` を
  [ユーザー学習強化仕様](user-learning-enhancement-spec.md) §5 の半減期と
  `last_updated_epoch_sec_i` による時間減衰とする。半減期を選ぶカテゴリは候補の
  `category_mask` から取得し、基準時刻は候補生成時の epoch 秒とする。

  ```text
  user_frequency = Σ f_i
  recency_score = (Σ f_i × r_i) / user_frequency   （user_frequency > 0）
  ```

  一致する行が無いか分母が 0 なら両方とも 0.0 とする。app 補正と訂正ペナルティは
  この 2 特徴量に含めない。Host は同じ集約関数で推論と露出トレースに値を供給する。
  bundled v1 の合成露出では両特徴量を 0 とするので、v1 の第 1 層はこの 2 列の重みが 0 になる。
- **欠損特徴の既定値**: Zenzai の平均 logprob が無い場合や有限でない場合は
  `zenzai_score` を −10.0 とする。
  `dictionary_score`、`user_frequency`、`recency_score`、`typo_confidence` は
  欠損時に 0.0。文節数と flag の既定値はそれぞれ 1 と false。
  `app_profile_score` は §4 のとおり 0.0 に固定する。
- **score 統合の重み（§9）は別レイヤ**: §9 の `final_score` 係数は reranker
  内部重みとは別に、LightGBM / logistic regression で学習する。M56 reranker は
  `tiny_score` を出力するのみで、`final_score` 係数の校正は M52 ベンチの責務。

## 6. 学習データ

正例・負例・強負例の採否は §6.2 で定める。以下は公開コーパスから生成する
bundled 学習データの概念例である。個人の露出トレースのフィールドは §6.1 に定める。

```json
{
  "left_context": "明日の会議では価格について",
  "input": "こうしょうする",
  "candidate": "交渉する",
  "features": { ... },
  "label": 1
}
```

公開コーパスから合成する訂正ペアの概念例も同じデータ源を使う。bundled v1 では合成しない。

```json
{
  "left_context": "明日の会議では価格について",
  "input": "こうしょうする",
  "rejected_candidate": "校章する",
  "accepted_candidate": "交渉する",
  "label_strength": "strong_negative"
}
```

### 6.1 データ収集

#### 個人の露出トレース

- **記録対象**は、確定直前に連続して描画されたネイティブ候補窓の行のうち、
  単一の `CommitObservation` に対応する Host 応答の行とする。
  複数文節の確定、予測、英語の候補、TIP のローカル候補、TSF がアプリに描画を委ねた候補窓は対象外とする。
  TIP は当該の行集合が描画された時刻を取得し、同じ行集合の再描画ではその時刻を維持する。
  表示行が変わるか一度閉じた窓を表示し直したときは、新たな描画時刻を使う。
- **照合**には Host が発行する応答 ID と、最終応答の候補配列内の位置を使う。
  TIP は表示行の参照を UI を閉じる前に確保し、確定に成功したときに送る。再送でも参照と時刻は同じ値を使う。
  既存学習が使う `shown[]` の契約を保ち、露出は描画した行の参照から確定する。
  wire の任意フィールドと欠落時の扱いは [TSF・Host アーキテクチャ](windows-tsf-host-architecture.md)「露出トレースの任意フィールド」に従う。
- **特徴量とハッシュ**は候補生成時に保持する。Host は §7 の適用点での上位 30 件を上限として、
  `ExtractFeaturesV1` の 12 次元ベクトルを保持する。候補ごとのベクトルと
  `learning::ContextHash` で算出した `left_context_hash` を応答 ID に結び付ける。
  保持する応答の件数と有効期間に上限を設け、照合できなくなった場合は記録を見送る。
  文脈ハッシュは [ユーザー学習強化仕様](user-learning-enhancement-spec.md) §8.1、M54 の 2 特徴量は本書 §5.4 に従う。
  適用点の後に追加される Host 候補（英語、絵文字、句読点、typo 補正など）や 31 件目以降の候補など、
  生成時のベクトルを保持していない表示行はトレースから除外する。残った行に選んだ候補が無ければ確定を記録しない。
  確定時の学習更新を特徴量へ混ぜない。v1 の `typo_confidence` と `is_typo_corrected` は、補正候補が
  適用点より後に加わるため、推論・トレースともに既定値の 0.0 と false を使う。
- **記録の許可**は `reranker.exposureTraceEnabled` が true かつ既存の `LearningAllowed` が真の場合に限る。
  Host は候補要求と、確定・訂正の受理時に判定する。確定と訂正は `observation_id` が非空で、
  既存の重複排除を通った分を記録する。訂正は `target_observation_id` も非空でなければならない。
  opt-in を解除したときは、保留中のレコードと応答 ID に結び付けた一時保持を破棄する。
  Host の学習許可を解除したときは、保留中のレコードの保存を止める。
  保存済みのスナップショットは、opt-in の解除後も期限切れの処理や全削除で消えるまで保持する。

露出トレースに正例・負例・強負例の根拠を保持する。1 件の確定レコードは
`observation_id`、`left_context_hash`、`reading`、`chosen_surface`、
表示順の `shown_surfaces[]` と対応する `features[]`、`shown_at_ms`、`commit_ts` を持つ。
`shown_surfaces[]` と `features[]` は長さと順序をそろえ、同じ添字で同じ候補を表す。
確定時刻 `commit_ts` は `CommitObservation.timestamp_ms` に由来し、表示時刻と同じ
Unix epoch ミリ秒で保持する。`dwell_ms = commit_ts - shown_at_ms` を §6.2 の滞留時間判定に使う。

訂正レコードは `observation_id`、元確定の `target_observation_id`、元確定の `reading`、
`event_type`、`rejected_surface`、`correction_ts` を持つ。
`correction_ts` は `CommitCorrection.timestamp_ms` の Unix epoch ミリ秒とする。
Host は保存済みまたは保留中の確定レコードに元確定の ID が一致する場合に限って訂正を記録する。
読み、表記、時刻の近さによる照合は行わない。
undo は `event_type=correction_reject` の 1 レコードとする。再変換による別表記への置換は、
`rejected_surface` と `accepted_surface` を持つ `event_type=correction_accept` の 1 レコードとする。
元確定は書き換えずに保持し、正例の取り消しは §6.2 のラベル付けで行う。

#### 保存と削除

- Host は解決済み学習パスと同じディレクトリの `reranker_trace.jsonl.enc` に保存する。
  既定は `%LOCALAPPDATA%\azooKey\data\reranker_trace.jsonl.enc` とする。
  JSONL 全体を単一のスナップショットとしてユーザースコープ DPAPI で暗号化し、既存の atomic replace で更新する。
  平文へのフォールバックは設けず、チャンクのローテーションは行わない。
- 付随ファイルは atomic replace の途中の一時ファイルと破損時の退避ファイルを指す。
  復号または解析に失敗した場合は、元の暗号化ファイルを
  `<ファイル名>.corrupt-<epoch 秒>` に退避してから空のトレースで始める。
  退避に失敗したら保存を止め、元ファイルを保つ。
  作り直す前に元ファイルを暗号化したまま保全する点は、
  [typo 学習ストアの復旧規則](typo-correction-learning-spec.md) §12.8 の解析破損時と同じとする。
- 保持上限は 10,000 レコード、暗号化後 16 MiB、30 日とする。件数は確定・訂正をそれぞれレコード単位で数える。
  起動時・保存時・定期処理で期限切れを除き、件数または容量が上限を超える分は古いレコードから落とす。
  期限と上限は opt-in や学習の許可にかかわらず適用する。レコードの新旧には `commit_ts` または `correction_ts` を使う。
- 保留キューは件数・バイト数に上限を設け、Host が背景でまとめて保存する。暗号化とファイル I/O は
  変換のロックの外で行い、同じ保存先への更新と削除を直列化する。保存に失敗したら直前のファイルを保つ。
  バッチの保存が確定する前にクラッシュすると、未保存分が失われることがある。
- 設定アプリでの集計表示、忘却、全削除、ZIP の範囲は
  [学習データ管理仕様](learning-data-management-spec.md) §3・§4.2・§4.6・§5 に従う。

#### 学習データの用途

- 個人ユーザーの学習データを **送信せず**、ローカルで reranker を個人 fine-tune（v2 で検討）。
  Zenzai 本体の個人 fine-tune は採らない（`docs/zenzai-inference-spec.md` §9.4）。
- bundled モデルは公開コーパスから生成する（青空文庫の著作権が切れた作品と Tatoeba の日本語文。
  帰属表記は [ライセンス規約](licensing-policy.md) に従う）。
  M52 §11 と同じく CC BY-SA / GFDL 系（Wikipedia 等）は採用しない。
  bundled 生成では露出（chosen / shown）を公開コーパスの正解 + distractor 候補から
  **合成的に構成**する（実ユーザーの露出トレースは使わない）。

### 6.2 ラベリングプロトコル（決定）

正例・負例・強負例の定義と採否条件を以下に固定する。曖昧な収集はノイズになり
M52 ベンチの精度評価を歪めるため、採否条件まで spec で固定する。

| ラベル | 定義 | 採否条件 |
|---|---|---|
| 正例（`label`=1） | 同一変換機会でユーザーが確定した候補 | 候補ウィンドウに**表示された**こと。個人データでは、元確定 ID に結び付く undo または時刻窓内の別表記への置換があれば除外 |
| 負例（`label`=0） | 同一機会で表示されたが選ばれなかった候補 | 個人データでは、露出トレース（§6.1）の `shown_surfaces[]` を源とする。1 機会あたり負例は表示順の上位 N（既定 `trainNegativesPerSample`=8）まで |
| 強負例（`label_strength`=`strong_negative`） | 訂正イベントで reject され別候補へ訂正された候補 | 個人データでは、露出トレース（§6.1）の訂正レコードと、元確定 ID が一致する確定レコードを使う。時刻差が `0 <= correction_ts - commit_ts <= correctionWindowMs`（既定 10000）の場合に限る |

追加の採否・整形ルール:

- **重複排除**: dedup キーは文脈源によって使い分ける。
  - **個人の露出データ**: 候補生成時に算出した `left_context_hash` を使い、
    `(left_context_hash, reading, candidate)` をキーとする。§6.1 で定める 4-byte ハッシュは
    衝突し得るため、集約は近似とする。
  - **bundled コーパス生成（§6.1）**: 公開コーパスから生成するため raw 文脈が
    得られる。`(normalize(left_context), input, candidate)` を使う。
  - 集約後、label を多数決でまとめ、出現回数を frequency 系特徴の補強に使う。
    bundled v1 の `user_frequency` と `recency_score` は本書 §5.4 のとおり 0 とする。
- **滞留時間ゲート**: 候補ウィンドウ表示から確定までが極端に短い（誤確定の疑い、
  既定 `minDwellMs`=120 未満）サンプルは正例から除外する。判定には露出トレース
  （§6.1）の `dwell_ms = commit_ts - shown_at_ms` を用いる（`shown_at_ms` を
  持たない bundled 合成データでは本ゲートを適用しない）。
- **セッション境界**: bundled コーパス生成では `left_context` をその確定時点の
  **確定済みテキスト**とし、後続編集の影響を混ぜない（§7 推論時の context 定義と
  一致させる）。個人データでは、表示した候補を生成した要求の `left_context_hash` を
  確定レコードに結び付ける（§6.1）。確定時に文脈を取り直さない。
- **クラス不均衡**: 正例 1 に対し負例が多くなるため、学習時に負例をサブサンプル
  （または class weight）で調整する。比率は M52 ベンチで校正する。
- **強負例の loss 重み**: 強負例は通常負例より大きい loss 重み（既定 2.0）を与える。
  値は M52 ベンチで校正する。
- **secure 除外**: §13 のとおり M46 secure 中は学習データを**収集しない**
  （正例・負例・訂正イベントすべて）。
- **bundled と個人の分離**: bundled モデルは §6.1 の公開コーパス由来の合成露出だけを使う。
  個人の確定・訂正レコードは、候補生成時の `left_context_hash` に基づく露出データとして
  ローカル fine-tune（v2 で検討）に用途を限る。

> 上記の `trainNegativesPerSample` / `correctionWindowMs` / `minDwellMs` /
> 強負例 loss 重み・class weight は**オフライン学習パイプラインのパラメータ**
> であり、runtime 設定（§8 の `settings/mvp-settings.schema.json`）には登録しない。

## 7. 推論仕様

| 項目 | 仕様 |
|---|---|
| 入力候補数 | 最大 30 |
| 出力 | rerank_score per candidate |
| timeout | 既定 15ms（範囲 10〜20ms、`tinyNeuralTimeoutMs`、範囲外は clamp） |
| fallback | 失敗時は reranker なしで返す（candidate 順序維持） |
| 適用経路 | 通常・ライブ・混在変換、予測、訂正（secure 要求を除く） |
| backend | ONNX Runtime の CPU EP（§7.3） |
| バッチ | 適用直前のスコア順で最大 30 件を選び、1 forward で処理。同点は入力順で決め、31 件目以降の加算は 0 |

### 7.1 失敗 fallback

- ONNX load 失敗 → reranker 無効化、log 記録、続行
- 推論 timeout → 当該リクエストの rerank skip、log 記録、続行
- 入力 NaN/Inf 検出 → 当該候補だけ skip、他は継続

上記の失敗はいずれも**要求単位の fallback**であり、M47 の健康状態機械
（`docs/host-availability-spec.md` §8.5.1）は遷移させない。reranker の失敗で
`HealthEvent::ModelFailed` を発火せず、`DegradedModel` / `RecoveringModel` にも入らない。
`ModelFailed` を発火するのは Zenzai モデルのロード失敗だけである。Host は落ちない。

`Health` への現れ方は次のとおり。

- reranker の失敗は状態機械の状態を変えない。`QueryDiagnostics.fallback_state`
  （状態機械の状態と設定から決まる）と §8.5.4 の劣化表示（Zenzai を使えない旨）は
  reranker の失敗では出ない。
- 既存の `learning::Reranker` 経路（`ApplyRerankerOrRaw`）が例外を握り潰して raw 候補を
  返すときは、汎用の `last_error_` に固定の理由語を記録する。`Health.last_error` は
  `last_error_` を `model_runtime_error_` より優先して返すため、この値は Health の
  `last_error` に出る。`HealthPayload.status` は `last_error` があればモデルがロード済みまたは
  パス設定済みのとき `degraded`、モデル未ロードかつパス未設定なら `error` になる。
  これは `last_error` から決まる粗い表示値であり、状態機械の遷移ではない。
- Zenzai 由来の NLL スコアラの runtime 失敗だけは、`docs/neural-reranker-nll-spec.md` §B8 のとおり `model_runtime_error_` へ
  `nll-scorer:<reason>` をミラーする（`nll-scorer:infer_error` など。§B8 の `reason`）。
  これに対し、Track A（tiny reranker）の §7.2 の `reason` 群（`timeout` / `infer_error` など）は
  構造化ログとベンチの `tiny_reranker` の集計に使い、Health へはミラーしない。

### 7.2 timeout / 失敗の閾値（決定）

- **timeout 既定値**: `tinyNeuralTimeoutMs` = **15ms**（範囲 10〜20ms、範囲外は
  clamp）。v1 MLP（12 次元・隠れ 64×2）の 30 候補一括 forward は CPU でも通常
  1〜2ms で完了するため、timeout は**病的な stall（ONNX session の一時的ハング等）
  に対する安全弁**であり、通常 path の p95 を支配しない。これにより roadmap M56 の
  「p95 latency 悪化 +10ms 以内」を脅かさない。
  開始時に要求の deadline までの残り時間が tiny の timeout より短ければ、forward を始めずにスキップする。
  watchdog は期限後の出力を破棄し、実行中の forward に停止を通知する。
  要求の deadline が先に来るか同時ならスキップし、tiny 自身の timeout が先に来た場合に限って
  `timeout` として数える。前の forward がまだ実行中なら新しい forward は始めない。
  前の要求が tiny 自身の timeout で終わった場合は、新しい要求も `timeout` として数える。
  取り消しや要求の deadline で終わった場合は、まだ実行中の forward の開始から tiny 自身の timeout に
  達するまではスキップし、達した後は新しい要求ごとに `timeout` として数える。スキップは失敗回数に含めない。
  このスキップは下記の fallback reason にも含めない。
- **ロード中の要求はスキップ**: ONNX のロードは背景の thread で行い、変換の要求を待たせない。
  ロードが終わるまでに来た要求は上記と同じスキップとし、失敗回数にも fallback reason にも含めない。
- **ロード失敗は即時無効化（breaker とは別経路）**: ONNX load 失敗時は §7.1 の
  とおり当該セッションで reranker を**即時無効化**し、`reason=load_failed` で
  fallback する。使えるセッションが残らず後続のリクエスト失敗を生まないため、
  circuit breaker の連続カウントには**載せない**。次回モデル再ロード（設定変更・
  Host 再起動）で再評価する。
- **連続失敗の circuit breaker**: **runtime の失敗**（推論例外 `infer_error` /
  timeout `timeout`）が**連続 `tinyNeuralFailureThreshold` 回**に達したら、当該
  セッションで reranker を**無効化**し（runtime 状態）、以降は fallback（candidate
  順序維持）で返す。次回モデル再ロード / セッション再初期化で再有効化する。これは
  M57（`docs/modernbert-ja-scoring-spec.md` §5.4）の circuit breaker と同じ runtime
  安全パターンであり、ユーザー設定 `tinyNeuralEnabled` とは独立した内部フラグである。
  連続失敗は要求単位で数え、予測の最初のバッチが失敗したら次のバッチを実行せず、どちらかが失敗した要求では両方の加算を破棄する。
  `load_failed`（上記）と `invalid_input`（下記、入力起因）は breaker に載せない。
  閾値は既定 3、範囲 1〜10 とし、範囲外は clamp する。
- **部分適用**: 入力 NaN / Inf を含む候補は当該候補のみ skip し、他候補には rerank を
  適用する（§7.1）。全候補が skip された場合は `reason=invalid_input` で順序維持して
  返す（circuit breaker の連続失敗にはカウントしない＝入力データ起因のため）。
- **fallback は失敗ではなく既定パス**: 上記いずれの fallback も
  `tiny_used=false, reason=<load_failed | timeout | infer_error | invalid_input | secure_mode | circuit_open | disabled>`
  を構造化ログに記録する。M52 ベンチはこのログの行から理由ごとの件数と `tiny_reranker.fallback_rate`
  （`docs/conversion-quality-benchmark-spec.md` §6.3）を集計する。各 reason の意味:
  - `load_failed`: ONNX ロード失敗による即時無効化（上記）
  - `timeout` / `infer_error`: runtime 失敗（circuit breaker にカウント）。
    `infer_error` は breaker が開く前の単発推論例外にも用いる（M57 §5.4 と整合）
  - `invalid_input`: 全候補が NaN / Inf で skip（入力起因、breaker 対象外）
  - `secure_mode`: M46 secure による抑止（§13。ユーザー設定 off の `disabled` とは
    区別し、プライバシー監査・fallback 分析で識別可能にする。M57 §9 の
    `secure_mode` と整合）
  - `circuit_open`: circuit breaker 作動中（runtime 状態）
  - `disabled`: ユーザー設定 `tinyNeuralEnabled=false`

### 7.3 推論ランタイム（決定）

M56 の `tiny_reranker.onnx` と M57 の `modernbert-ja-70m` の ONNX モデルは、同じ推論ランタイムで Host が動かす。
本節を両者の正典とし、M57 固有の実行 EP の条件は `docs/modernbert-ja-scoring-spec.md` §6.3 が持つ。
比べた候補と根拠は [decisions/2026-11-20-onnx-runtime-for-reranker.md](decisions/2026-11-20-onnx-runtime-for-reranker.md) にある。

| 項目 | 決定 |
|---|---|
| ランタイム | Microsoft が配布する ONNX Runtime（ORT）を、C API で使う。同梱する ORT で使う実行 EP は CPU EP だけとする。GPU / NPU の EP は、R2 の再開後に Windows ML の ORT へ移してから使う（下の行、M57 は `docs/modernbert-ja-scoring-spec.md` §6.3）。DirectML EP は入れない（DirectML は Microsoft が新しい機能を足さない maintenance mode にある） |
| Zenzai の R2 との関係 | R2（`docs/copilot-pc-backend-spec.md` §4.1 の ONNX Runtime GenAI + Windows ML）が止まっている間は、ランタイムを共有しない。R2 を再開した後も、同梱する素の `onnxruntime.dll` は MSI に残す。Host は 1 つのプロセスで ORT を 1 つだけ読む。Windows ML の ORT を読める Host（OS build が 26100 以上で、Windows App SDK の bootstrap に成功した Host）は、M56 と M57 の CPU EP を含め、すべて Windows ML の ORT で動かす。読めない Host（26100 未満、bootstrap の失敗）は、素の ORT を読み、CPU EP だけを使う。どちらを読むかは Host が最初に ORT を使うときに決め、そのプロセスの間は変えない。Windows ML の ORT は ORT と同じ API を持つので、どちらでも推論の呼び出しは変えない |
| 依存の取り込み | ORT の公式の prebuilt を、URL と SHA256 で固定して取得する（`docs/build-ci-spec.md` §3.1 の 3）。取得は opt-in の `AZOOKEY_FETCH_ONNXRUNTIME`（既定 OFF）で行う。取得しない build の reranker は推論の実体を持たず、有効にしても `load_failed` で fallback する。既定の dev の configure は OFF のままとし、ネットワークに触れない。release 系の preset（`windows-release` と、それを継承する preset）は ON にし、OFF で上書きすると configure を失敗させる（Vulkan の preset が llama.cpp を要求するのと同じ扱い）。Linux の build は取得に対応せず、推論の実体を持たない。NuGet restore を CMake に足すことと vcpkg は採らない。ORT のソースビルドは、テレメトリの無効化が効かないと確認した場合の切り替えに限る（同節「テレメトリ」行） |
| x64 / ARM64 | x64 と ARM64 の両方の prebuilt を固定する。取得元は ORT の GitHub release の zip とする。版、zip の SHA256、取り出す `onnxruntime.dll` と第三者表記の SHA256 は `cmake/OnnxRuntime.cmake` に固定し、configure のたびに取り出したファイルを照合する。ARM64 の配布物への同梱は M27 の出荷に合わせる |
| 配布 | `onnxruntime.dll` を base MSI の `azookey_inference_host.exe` の隣に置く。base MSI は約 6 MB 増える（1.32.0 の x64 で 45.5 MB から 51.4 MB。DLL の展開後は約 21 MB）。M56 のモデルの配置は §5.3 に従う。M57 のモデルは同梱せず、利用者が手元で変換して配置する（`docs/modernbert-ja-scoring-spec.md` §6）。base MSI の内容は `docs/sideload-packaging-spec.md` §4.1・§4.4、配布チャネルごとの同梱物の表は `docs/msix-packaging-spec.md` §1.6 と `docs/copilot-pc-backend-spec.md` §8.3 が持つ。`onnxruntime.dll` は MSVC runtime の DLL（`msvcp140_1.dll` を含む）を import するので、Host の隣の `onnxruntime.dll` も `scripts/check-app-local-runtime.ps1` の検査対象とする |
| 読み込み | `onnxruntime.dll` を import library でリンクせず、実行時に `LoadLibraryExW` で読む。Host の隣の絶対パスと `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR \| LOAD_LIBRARY_SEARCH_DEFAULT_DIRS` を渡し、ORT の入口 `OrtGetApiBase` を `GetProcAddress` で得る（ORT の C API はこの関数が返す表だけを入口にする）。import しないので delay-load の仕組みは要らない。絶対パスで読むのは、Windows の `System32` に別の版の `onnxruntime.dll` があり、名前だけで読むと取り違えるためである。`LOAD_LIBRARY_SEARCH_APPLICATION_DIR` だけを渡すと、依存 DLL の探索から `System32` が外れるため、`DEFAULT_DIRS` を合わせて渡す（Microsoft Learn の `LoadLibraryExW`）。Host は ORT の env を作った直後、他のスレッドが ORT を使う前に `OrtApi::DisableTelemetryEvents` を 1 回呼ぶ。DLL の読み込み時と env 作成時には、API で止められない最小の初期化イベントが ETW に出る場合がある。DLL が無い、要求する API の版を返さない、session を作れないときは Host を落とさず、reranker を無効にする |
| 寿命と終了 | DLL と env はプロセスの終了まで解放しない。session は、それを使う forward が終わった後にだけ解放する。timeout した forward には `OrtApi::RunOptionsSetTerminate` で打ち切りを要求するが、ORT はグラフのノードの間でしか打ち切らないので、forward が残ることを前提にする（残っている間の要求の扱いは §7.2）。reranker を破棄するときは、実行中の forward に打ち切りを要求し、forward とロードの終わりを合わせて最長 100 ms だけ待つ。それでも終わらなければ session を解放せずにプロセスを終える |
| fallback | 上の読み込みの失敗は、§7.1 と §7.2 の `reason=load_failed` に含める（M57 は `docs/modernbert-ja-scoring-spec.md` §4.0 順 4 の `not_loaded`）。原因の内訳（DLL が無い、API の版が合わない、など）は構造化ログ `tiny_rerank` の `load_error` にだけ出し、`reason` の値の集合と IPC・設定は変えない |
| BackendSelector | M24 の `BackendSelector`（Zenzai の backend の判定）には加えない。reranker は自分のロードの成否で使えるかを決める |
| テレメトリ | 同梱する ORT の受入検証（DEV-2154 PR-2）では、実機で `Microsoft.ML.ONNXRuntime` provider の ETW を取得し、`DisableTelemetryEvents` の呼び出し後に session を作成して推論を実行し、同 provider のイベントが出ないことを確かめる。無効化が効かないと確認した場合は、ソースから `--no_telemetry` を指定してビルドする方式に切り替え、決定記録を改める。経緯は [decisions/2026-12-04-onnx-runtime-telemetry.md](decisions/2026-12-04-onnx-runtime-telemetry.md) を参照する |
| ライセンス | ORT は MIT License（© Microsoft）。prebuilt に同梱される第三者表記（ThirdPartyNotices）は、固定した版の全文を MSI の `ThirdPartyNotices.txt` へ引き継ぐ（連結の方法は `docs/sideload-packaging-spec.md` §4.1）。`THIRD_PARTY_LICENSES` には同梱の節を置き、リリース SBOM は `scripts/complete-release-sbom.py` が pin と DLL の SHA256 を照合して `MIT` で宣言する。ORT の版を上げるときは第三者表記も全文を差し替える。表記の範囲は DEV-2174 の決定による |
| opset | ONNX export の opset は、固定した版の ORT が読める範囲で、M56 は学習パイプラインが、M57 は変換スクリプト（`docs/modernbert-ja-scoring-spec.md` §6.4）が 1 つの値に固定する。ORT の版を上げるときは、固定した opset を読めることと latency を確かめる（`docs/build-ci-spec.md` §3.4 の比較項目） |
| 量子化 | M56 のモデルは fp32 とする。M57 の量子化は `docs/modernbert-ja-scoring-spec.md` §6.3（ロードする量子化）と §6.4（作り方）に従う |
| スレッド数 | ORT の intra-op / inter-op のスレッド数は明示して設定し、ORT の既定（全コア）は使わない。llama.cpp の推論スレッド数（`docs/copilot-pc-backend-spec.md` §6.2）と合わせて論理コア数を超えない値にする。M56 は intra-op、inter-op とも 1 とする（v1 の MLP を 30 候補で動かす計測では、2 と 4 に増やしても速くならない）。M57 の CPU EP の値は `docs/modernbert-ja-scoring-spec.md` §6.3 の計測ゲートで決める |

## 8. 設定スキーマ

`settings/mvp-settings.schema.json` の `reranker` ブロックの既定値:

```json
{
  "reranker": {
    "tinyNeuralEnabled": false,
    "tinyNeuralModelPath": "",
    "tinyNeuralTimeoutMs": 15,
    "tinyNeuralFailureThreshold": 3,
    "exposureTraceEnabled": false
  }
}
```

- `tinyNeuralEnabled`: 既定は **OFF**。Track B の `nllRerankEnabled`（`docs/neural-reranker-nll-spec.md` §B9）と同じく、
  リランク層は roadmap M56 の受け入れ条件（M52 ベンチの top1 と p95 の閾値）を
  満たしたことを確認したうえで、既定 ON への切替を別途判断する。**既定 OFF のとき
  ONNX セッションを生成せず**、候補列・`final_score`・`debug_info`・レイテンシは Track A
  導入前と等価であること（§11 の回帰対象）。ユーザー設定 OFF による非適用は
  `reason=disabled` で記録する（§7.2）。
- `tinyNeuralTimeoutMs`: 範囲 10〜20（§7.2）。範囲外は clamp。
- `tinyNeuralModelPath`: 明示パス、ユーザー領域、同梱モデルの順に解決する（§5.3）。
  明示パスは絶対パスに限る。無効なら `load_failed` とし、ほかの候補は探索しない。
- `tinyNeuralFailureThreshold`: §7.2 の circuit breaker 閾値。既定 3、範囲 1〜10。
  範囲外は clamp。
- `exposureTraceEnabled` は露出記録の明示的な opt-in を表す bool で、既定は false。
  true でも §6.1 の学習許可を要する。推論の `tinyNeuralEnabled` とは独立し、
  設定アプリの学習候補タブにスイッチを置く。
- `reranker.modernbert*`（`modernbertEnabled` / `modernbertTimeoutMs` 等）は M57 が使う。
  キー・既定値・範囲の正典は `docs/modernbert-ja-scoring-spec.md` §7。
- §6.2 の学習パイプラインパラメータ（`trainNegativesPerSample` /
  `correctionWindowMs` / `minDwellMs` 等）はオフライン用であり、本 runtime schema
  には登録しない。

## 9. スコア統合

M56 は適用点の候補スコアに上限付きの項を加える。`score_before_tiny` は、候補生成・統合と、
条件を満たす経路の NLL 補正を反映したスコアとする。

```
score_after_tiny = score_before_tiny + 0.15 * clamp(rerank_score, 0, 1)
```

係数 0.15 は tiny 項の初期重みを引き継ぎ、v1 の sigmoid 出力による加算を最大 0.15 に収める。
非適用時の加算は 0 とする。加算後に既存の `ApplyRerankerOrRaw` とタグ加点を行う。
M57 を適用する場合は `0.05 * normalize(modernbert_score)` を加える。適用条件と fallback は
`docs/modernbert-ja-scoring-spec.md` §4 と §8 に従う。重みの校正には M52 ベンチを使う。

本節は `final_score` 式の正典であり、`docs/modernbert-ja-scoring-spec.md` §8、
`docs/zenzai-inference-spec.md` §7.5、`docs/app-profile-spec.md` §7、`docs/neural-reranker-nll-spec.md` §B6.3 から参照される。

## 10. モデル変遷（段階導入）

| 段階 | モデル | embedding | M52 KPI 目標 |
|---|---|---|---|
| v0 | LightGBM（手作り特徴量） | なし | baseline 比 +1% |
| v1 | MLP（手作り特徴量） | なし | baseline 比 +3% |
| v2 | MLP + 独立小型 encoder | Option A | baseline 比 +4% |
| v3 | Mini Transformer | Option A | baseline 比 +5% 以上 |

本 M56 は **v0 → v1** までを範囲とし、v2 以降は将来 M に分離する。embedding を
使う v2 / v3 でも embedder は §4.1 の決定どおり **Option A（独立小型 encoder）**を
用い、M57 ModernBERT 共用（Option B）は採らない。

## 11. テスト

- unit: §4 の特徴名と並び、共有 golden JSON の 12 要素、重複候補の生信号の保持、
  NaN / Inf と欠損値の扱い
- unit: 既定 OFF（`tinyNeuralEnabled=false`）で ONNX セッションを生成せず、候補列・
  `final_score` が Track A 導入前と等価（§8）
- unit: ランタイムなし、ロード失敗、secure 要求での fallback
- unit: 最大 30 件の選定・同点順、加算の上限、出力の件数不一致や非有限値での全件 fallback
- unit: timeout 時の fallback
- unit: 連続失敗で circuit breaker が開き、再ロードで閉じる（§7.2）
- unit: ロード中の要求のスキップと、ロード中の設定変更、ロード失敗の内訳（§7.2 / §7.3）
- unit: 学習ストアの非 0 の `user_frequency` / `recency_score` が、変換・予測・訂正の各経路で forward の入力に届く
- unit: 実物の ORT で小さな `features_v1` モデルを推論し、schema・`model_version` の不一致を拒否し、
  打ち切りと、forward 中・ロード中のプロセス終了が安全なこと（ORT を取得した Windows の build だけで実行）
- integration: M52 ベンチで top1 +3% / p95 latency +10ms 以内
- unit: M55 から値が渡らない場合は `typo_confidence`=0.0、
  `is_typo_corrected`=false
- snapshot: ONNX schema 固定（input / output 名）

## 12. M56 受け入れ条件

受け入れ条件の定義の正典は [`plans/windows-port-roadmap.md`](../plans/windows-port-roadmap.md)
の M56 節とする。本書は特徴量・モデル構造・学習データ・timeout と fallback を定義し、
受け入れ条件を複製しない。

## 13. プライバシー

- M46 secure 中は reranker を無効化（学習データへの影響を避ける）。fallback は
  `reason=secure_mode` で記録し（§7.2）、ユーザー設定 off の `disabled` と区別する
- 学習データは個人ローカルでのみ収集（クラウド送信なし）
- 露出トレースは §6.1 の opt-in と学習許可を両方満たすイベントに限る。secure 中や
  `learning_allowed` が false のときは、確定・訂正とも新しいレコードを受理しない。
  生の左文脈はトレースと書き込みキューに保持せず、派生ハッシュだけを使う。
  読み、表記、文脈、payload をトレースの診断ログに出さず、結果コードと件数等のメタデータに限る。
- bundled モデルは公開コーパス由来のみ

## 14. 将来拡張（M56 範囲外）

- v2 以降の embedding 強化
- Mini Transformer 化
- reranker の個人 fine-tune（プライバシーを保ったまま。Zenzai 本体の個人 fine-tune は
  `docs/zenzai-inference-spec.md` §9.4 で採らないとした）
- M57 ModernBERT との 2 段 rerank（M57 が ambiguous 候補だけ精査）
