# M56 オフライン学習

[ニューラルリランカー仕様](../../docs/neural-reranker-spec.md) §4〜§6 の学習ツール。
作業はリポジトリのルートで実行し、出力には `build/tiny-reranker/` 以下の新しいディレクトリを指定する。

## 人工データで確かめる

```powershell
$trainer = 'reranker/training/tiny_reranker.py'
$trainingOutput = 'build/tiny-reranker'
uv run --no-config --locked --script $trainer fixture --output-dir "$trainingOutput/fixture"
uv run --no-config --locked --script $trainer synthesize --queries "$trainingOutput/fixture/queries.jsonl" --candidates "$trainingOutput/fixture/candidates.jsonl" --output-dir "$trainingOutput/dataset"
uv run --no-config --locked --script $trainer train --dataset-dir "$trainingOutput/dataset" --output-dir "$trainingOutput/models"
uv run --no-config --locked --script $trainer verify --model-dir "$trainingOutput/models"
uv run --no-config --locked --script $trainer check-reproducibility --dataset-dir "$trainingOutput/dataset" --output-dir "$trainingOutput/repeat"
```

`fixture` は人工の候補信号を C++ の `ExtractFeaturesV1` と同じ規則で 12 要素の fp32 特徴量に変換する。
Python と C++ のテストは [共通の期待値](../tests/features_v1_golden.json) を使う。

`synthesize` は `bench/data/` の評価 JSONL を照合用の SHA256 に変換する。
読みと期待表層・許容表層、左文脈と読み、または混在入力の評価で明示された読みが重なる変換機会を除外する。
誤打学習の snapshot は、`observed_reading`・`corrected_reading` と `selected_surface` を照合キーにする。
操作試験の文は、文節ごと（左文脈はそれまでの文節の表層まで）と文全体を照合キーにする。
除外件数は `synthesis.json` の `counts.m52_overlaps` に記録し、最終データに重複が残れば作成を止める。
評価セットの内容は指紋と照合キーだけを保存する。
ラベルには表示順の先頭 9 件から正例 1 件、負例を最大 8 件使う。§6.2 のキーで多数決し、同数は除外する。
holdout は作品単位で固定する（Tatoeba は 1 文を 1 作品と数える）。両分割に現れる変換機会は両側から除外し、`counts.cross_split_opportunities` に件数を記録する。

`train` は LightGBM と GELU 付き 2 層 MLP を学習する。
標準化は学習分割の先頭 6 特徴から推定し、ONNX 内で実行する。
両モデルの入出力は fp32 の `features_v1` [batch, 12] と `rerank_score` [batch, 1]。
メタ情報には `model_version`、`feature_schema`、学習入力の `dataset_sha256` を持たせる。
比較用の v0 `tiny_reranker_v0.onnx` には、onnxmltools が実際に出力する標準 opset 9 と
`ai.onnx.ml` opset 1 を引き継ぐ。変換時に指定する標準 opset 15 は上限である。
配布候補の v1 `tiny_reranker.onnx` は標準 opset 20 を使う。
各モデルの SHA256 と domain ごとの opset は `receipt.json` に記録し、v0 のメタ情報にも
`opsets` を持たせる。`verify` はモデルを ORT 1.32.0 の CPU EP で検査する。
`check-reproducibility` は異なる `PYTHONHASHSEED` を指定した二つのプロセスで学習し、モデルと receipt の SHA256 を照合する。
学習分割で値が一定の入力列は、v1 の第 1 層の重みを 0 にする（仕様 §5.4）。receipt には、その列と値
（`zeroed_inputs`）、v0 の feature importance（`v0_importance`）、`synthesis.json` の内容を記録する。
commit するのは `models/` の v1、receipt（`tiny_reranker.receipt.json`）、Tatoeba の寄稿者一覧
（`tiny_reranker.tatoeba-contributors.tsv`）と、学習時の除外 `m52_training_exclusions.json`（次節）である。
v0 は比較用で commit しないので、`verify` は v0 が無ければ v1 だけを検査する。
ツールの出力名は `receipt.json` と `tatoeba-contributors.tsv` で、`tiny_reranker.` を付けて `models/` に置く。
コーパスの帰属表記はルートの `THIRD_PARTY_LICENSES` にある。

## 学習時の除外と評価データ

commit 済みのモデルは、`m52_training_exclusions.json` の照合キーに当たる変換機会を除いて学習した。
このファイルは学習時の `m52-exclusions.json` で、本文を含まない SHA256 だけを持つ。
その後に `bench/data/` へ足した文は除外に入っていない。学習データは repo に無いので、重なるかは分からない。
`scripts/check_reranker_m52_exclusions.py` は、今の `bench/data/` の行のうち除外に無いキーを持つものを、
ファイル名と件数で示す。`m52_known_gaps.json` に理由つきで登録したファイルは警告になり、
未登録のファイルと、登録した内容から変わったファイルは失敗になる。Tiny Reranker の評価値を読むときは、
示された件数のケースを学習に含まれた可能性があるものとして扱う。

評価データを足すか変えて検査が失敗したら、`m52_known_gaps.json` の項目を足すか置き換え、`reason` に
追加した PR や Issue を書く。学習し直しは要らない。今のデータに合わせた内容は次で出る。

```powershell
python -B scripts/check_reranker_m52_exclusions.py --print-known-gaps
```

検査は、学習時の一覧の SHA256 が receipt の `m52_exclusions_sha256` と一致することも確かめる。
モデルと receipt を学習し直して差し替えるときは、その dataset の `m52-exclusions.json` を
`m52_training_exclusions.json` に置き、`m52_known_gaps.json` を今のデータに合わせる。

除外は `bench/data/` 直下の `*.jsonl` だけを読む。検査は、サブディレクトリと、それ以外の拡張子で
評価データでないと登録していないファイルを失敗にする。

## 公開コーパスの入力

`sources.json` の `corpora` は許可リストである。青空文庫は著作権が切れた作品を 1 作品ずつ `PD` で、
Tatoeba は日本語文の export 1 件を `CC-BY-2.0-FR` で記録する。各資産は `id`、`url`、`revision`、
`sha256`、`license`、`notice` を固定し、ZIP の資産はテキストの `member` も固定する。
SudachiDict core の ZIP は `reading_dictionary` に記録する。
`feature_model` は `zenzai_score` の計算に使う GGUF の版、SHA256、ライセンス、用途を記録する。
`fetch` はキャッシュを照合し、`fetch --download` で取得する。
`reading_dictionary` の ZIP はキャッシュの `asset-sudachidict-core-20260723.zip` に自分で置く。
Tatoeba の export と青空文庫の ZIP の URL は版を持たず、上流が差し替わると SHA256 が一致しなくなる。
再現には取得したキャッシュが要るので、`--cache-dir` で repo の外の場所を指定して保管する。

青空文庫の作品は `select` で選ぶ。作品・人物の著作権フラグが無く、新字新仮名で、ルビ版の ZIP がある作品から、
1 作者 1 作品で作品 ID の SHA256 順に 300 作品を取り、取得して `sha256` と `member` を固定する。

```powershell
uv run --no-config --locked --script $trainer select --list <list_person_all_extended_utf8.zip> --revision <取得日> --cache-dir <cache> --output-dir <dir>
```

出力の `sources.json` は、青空文庫の行を置き換えた manifest である。

`sources.json` の 300 作品を選んだ一覧は次の版である。

- URL: `https://www.aozora.gr.jp/index_pages/list_person_all_extended_utf8.zip`
- 取得日: 2026-12-22
- SHA-256: `a615fa6ddb6ef3e0ad598337f5d08f1570c3d2aa51cc5d43a62998ca904905be`

`sources.json` の内容は hash で receipt に結び付くので、一覧の版はここと `THIRD_PARTY_LICENSES` に記録する。
上流は一覧を差し替えるので、選定を同じ結果でやり直すには取得した一覧が要る。

### 抽出

`prepare --cache-dir <cache> --output-dir <dir>` は `queries.jsonl`（`id`、`work`、`left_context`、
`input`、`chosen`）、除外した数の `extraction.json`、`tatoeba-contributors.tsv` を作る。
抽出の単位は、Sudachi の品詞で内容語と付属語をまとめた文節で、1 query は 1〜3 文節（6:3:1）を含み、
読みは 30 文字以内とする。読みは青空文庫のルビを優先し、残りは Sudachi で読む。
外字、くの字点、ルビ記法の崩れた行と、英数字や読みの決まらない語を含む文節は使わない。
青空文庫は作品ごとに最大 75 query、Tatoeba は寄稿者のいる文から 20,000 文を取って各 1 query とする。
標本はいずれも id の SHA256 順で決まる。

### 候補生成

`synthesize` の候補は、Host の変換エンジンを既定設定で呼ぶ `dumper/` のツールで作る。
製品のビルドとは別に configure し、llama.cpp が要る。同梱辞書は `dictbuild/build_bundled.py` で作る。
Host の API の変更で壊れたことに気づくため、root の構成でも
`-DAZOOKEY_BUILD_RERANKER_DUMPER=ON`（既定 OFF。llama.cpp が要る）で target `azookey_reranker_dump` を build できる。

```powershell
python dictbuild/build_bundled.py --output <dict> --cache <dict-cache>
cmake -S reranker/training/dumper -B build/reranker-dumper -G Ninja -DCMAKE_BUILD_TYPE=Release -DAZOOKEY_FETCH_LLAMA_CPP=ON -DAZOOKEY_FETCH_WIL=ON
cmake --build build/reranker-dumper --target azookey_reranker_dump
build/reranker-dumper/azookey_reranker_dump.exe --queries <queries.jsonl> --output <candidates.jsonl> --model <zenz の GGUF> --dict-dir <dict>
```

出力の各行は `id`、表示順の `candidates`、Tiny Reranker を掛ける直前の候補を `score` の順に上位 30 件とった `pool` を持つ。
候補は `surface`、仕様 §4 の順の `features` 12 要素、Host の `score`、`source` である。
`pool` の候補は、Host が 9 件に切った後の最後のフィルタで落とすかどうかの `dropped` も持つ。
Zenzai の推論が Host の期限（600 ms）を超えた query は `deadline_skipped` を付けて候補を空にし、
`synthesize` が数えて除く。Zenzai が fallback の候補を返した query も `degraded_skipped` として同じく除く。
期限超過はマシンの負荷に左右されるので、`candidates.jsonl` の SHA256 は
実行のたびに変わりうる。学習の再現は、receipt に記録した `candidates_sha256` のファイルから行う。

### ラベル・学習・評価

```powershell
uv run --no-config --locked --script $trainer synthesize --queries <queries.jsonl> --candidates <candidates.jsonl> --manifest reranker/training/sources.json --feature-model <zenz の GGUF> --dict-dir <同梱辞書のディレクトリ> --engine-revision <Host の commit> --output-dir <dataset>
uv run --no-config --locked --script $trainer check-reproducibility --dataset-dir <dataset> --output-dir <repro>
uv run --no-config --locked --script $trainer evaluate --dataset-dir <dataset> --queries <queries.jsonl> --candidates <candidates.jsonl> --model-dir <repro>/first --output-dir <eval>
```

`synthesize` は `--feature-model` の SHA256 が manifest の `feature_model` と一致することを確かめ、
その版と用途を receipt に写す。`--manifest` は `queries.jsonl` の隣の `extraction.json` と照合し、
辞書の SHA256 と Host の commit も receipt に記録する。

`evaluate` は holdout の query で、元の順位と、`pool` を Host の式（仕様 §9）で並べ替えて表示する 9 件の順位を、
top-1 と MRR で比べる。正解が 9 件から外れた query は、順位なしとして数える。
コーパス別の値、先頭が元の順位の先頭と同じ割合（`same_top1`）、`user_frequency` と `recency_score` を
変えたときに順位が動いた数、特徴を 1 つ落とした ablation も `evaluation.json` に出す。

## 試験

```powershell
uv run --no-config --locked --script reranker/training/tiny_reranker.py test
uv run --no-config --locked --script reranker/training/tiny_reranker.py typecheck
python -B scripts/tests/test_tiny_reranker.py
python -B scripts/tests/test_check_reranker_m52_exclusions.py
python -B scripts/check_reranker_m52_exclusions.py
```

標準ライブラリで実行した場合は、学習依存が欠けていればモデル検証を理由付きで skip する。
`python -B` の 3 行は CTest にも登録してあり、学習依存を入れずに走る。
Sudachi のテストには人工の辞書と tokenizer の mock を使う。
