# 変換品質評価データ

`kana_kanji_eval.jsonl` は通常変換と文脈付き同音異義語、`typo_eval.jsonl` は
打ち間違えと、それに対応する正常入力の評価に使います。
各ケースの `provenance` は `authored` です。コーパスやユーザー入力ログからの
転用はなく、データのライセンスは [DATA-LICENSE.md](DATA-LICENSE.md) の CC0 です。
`PROVENANCE.json` が必要になる条件は
[評価仕様 §13.3](../../docs/conversion-quality-benchmark-spec.md#133-出典-manifestbenchdataprovenancejson)
を参照してください。

ケースの形式、件数、代表性、重複判定は
[評価仕様 §4・§11](../../docs/conversion-quality-benchmark-spec.md) に従います。
`conversion_quality_smoke.jsonl` は CTest 用の小さな入力で、フル評価の入力とは別です。

`typo_learned_snapshot.jsonl` は評価ケースではなく、`typo_eval.jsonl` を学習済みの打ち間違えストアで評価するときの
スナップショットです（[評価仕様 §7](../../docs/conversion-quality-benchmark-spec.md#7-cli)）。
`typo_eval.jsonl` の typo ケースごとに、正解の表層を書く補正の語のパターンを持ちます。読みと表層は
`typo_eval.jsonl` のケースと、補正が作った仮説の読みから来ます。`typo_eval.jsonl` か補正の仮説の作り方を変えたら、
受け入れ構成（同 §7）の `--typo-mode rank` に `--typo-snapshot-build bench/data/typo_learned_snapshot.jsonl` を
付けて作り直してください。見出しの `eval_dataset_sha256` が評価データと合わないと、`--typo-snapshot` は止まります。

`model_comparison_supplement_eval.jsonl` は、モデルを比べる評価
（[推論仕様 §2.4.3](../../docs/zenzai-inference-spec.md)）で `kana_kanji_eval.jsonl` に足す入力です。
`docs/copilot-pc-backend-spec.md` §4.2 の 20 入力（`p42_*`）と、数字・記号を含む読み（`numsym_*`）を
本リポジトリで書き起こしました。品質ゲートと baseline には入れません。

`mixed_english_eval.jsonl` は M63 の日英混在の分割器の品質ゲート
（[評価仕様 §4.4](../../docs/conversion-quality-benchmark-spec.md#44-日英混在の分割器ケース形式m63)）の入力です。
混在文と、ローマ字として読める英単語を含む文は本リポジトリで書き起こし、日本語だけの文は
`kana_kanji_eval.jsonl` の入力をローマ字に書き直したものです。英単語辞書は同梱の
`data/english-words.tsv` をパスで参照し、このディレクトリには写しません。Shift で打っていない
英単語の期待する表層は、その辞書の最頻の表層（spec §6.4）に従うので、辞書を更新したら
`python3 scripts/generate_mixed_english_eval.py` で評価セットと保留セットを作り直してください
（`--check` は作り直しが要るときに exit 1）。`mixed_english_holdout.jsonl` は重みの調整に使わない
保留セットで、ゲートには入れず、重みを変える PR で同じ評価器の値を記録します。CTest
`azookey_mixed_english_quality_gate` が次のように実行します。

```powershell
./build/windows-debug/bench/azookey_mixed_english_eval.exe --data bench/data/mixed_english_eval.jsonl --dictionary data/english-words.tsv
```

`conversion_coverage_eval.jsonl`（通常変換）と `typo_contrast_eval.jsonl`（打ち間違い系）は、
[評価仕様 §16.3](../../docs/conversion-quality-benchmark-spec.md#163-入力群と対例) の主群・副群・対例を
見るためのケースです。名前の `_eval` を `_holdout` に替えた 2 ファイルは保留例で、値を選ぶのには使いません。
`interaction_eval.jsonl` は[同 §16.5](../../docs/conversion-quality-benchmark-spec.md#165-軸-2-確定までの修正操作) の
操作試験の文で、`azookey_bench --eval` の入力ではありません。`azookey_interaction_eval` で流します
（[同 §16.7](../../docs/conversion-quality-benchmark-spec.md#167-集計表と一覧)）。
5 ファイルはどれも本リポジトリで書き起こした `authored` のケースで、品質ゲートと baseline の入力には含めません。
これらの `input` は TIP が既定の設定で Host に送る読みの形にします。記号は
[TIP の全角記号の表](../../docs/tsf-deep-integration-spec.md#35-oem-記号キーと明示句読点) の字にし、
数字の間の `.` と `/`（テンキー）は半角のままにして、読みの先頭に数字を置きません。

`noun_frequency_holdout.jsonl` は、名詞の出現回数の表の採否に使う保留例です（[ラティス仕様 §10.3](../../docs/lattice-conversion-spec.md#103-補正項の校正)）。
同音の名詞、旧字体や異体字を持つ語、対照の文の 3 群を持つ `authored` のケースで、値を選ぶのには使わず、
品質ゲートと baseline の入力には含めません。`input` の形は上のケースと同じです。
同音の名詞の群も含め、`left_context` と `right_context` は全件空にしています。同音の名詞を選ぶ手がかりは
入力の中の語だけで、`bare`（単語だけ）と `word_particle`（単語と助詞）の印がある入力には手がかりがありません。

このディレクトリの評価データを足すか変えて CTest `reranker_m52_exclusion_check` が失敗したら、Tiny Reranker の
学習時の除外とのずれを `reranker/training/m52_known_gaps.json` に登録してください（手順は
[学習ツールの README](../../reranker/training/README.md)）。

## 評価の実行

リポジトリのルートから、ビルド済みの `azookey_bench` を使います。
以下は PowerShell で CPU fallback の再現性を測る例です。
モデルを指定しないため、実モデルの品質評価には使いません。
出力先の `build/quality-eval/` は先に作成してください。

```powershell
$bench = './build/windows-release/bench/azookey_bench.exe'
New-Item -ItemType Directory -Force build/quality-eval | Out-Null
foreach ($dataset in 'kana_kanji_eval', 'typo_eval') {
    & $bench --eval "bench/data/$dataset.jsonl" --backend cpu --typo-mode off --iterations 30 --output "build/quality-eval/$dataset.first.json" --per-case "build/quality-eval/$dataset.first.jsonl"
    if ($LASTEXITCODE -ne 0) { throw "First evaluation failed: $dataset" }
    & $bench --eval "bench/data/$dataset.jsonl" --backend cpu --typo-mode off --iterations 30 --output "build/quality-eval/$dataset.second.json" --per-case "build/quality-eval/$dataset.second.jsonl" --baseline "build/quality-eval/$dataset.first.json"
    if ($LASTEXITCODE -ne 0) { throw "Second evaluation failed: $dataset" }
}
```

再現性の判定では、集計 JSON の互換キー、精度系指標の差と、per-case JSONL の
`candidates` の順序を比較します。latency とメモリ使用量は一致判定から除外します。
判定の正典は [評価仕様 §14](../../docs/conversion-quality-benchmark-spec.md#14-baseline-安定性基準再現性) です。
データを変更したら baseline を採取し直してください。

個別のカテゴリには `--category general` / `homophone` / `typo` / `typo_clean` を指定します。
通常変換の2カテゴリには `kana_kanji_eval.jsonl`、打ち間違えの2カテゴリには
`typo_eval.jsonl` を使います。フィルタごとに baseline を分けてください。
`typo_clean` は正常入力を補正してしまう割合の分母にのみ使うため、
集計 JSON の `by_category` には出ません。対象ケースは per-case JSONL で確認します。
M52 の `off` で得た typo 指標は、補正有効モードの精度を表しません（評価仕様 §7）。
