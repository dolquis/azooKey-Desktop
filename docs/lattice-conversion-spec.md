---
kind: spec
milestones: [M65, M66]
canonical_for: ["モデル非経由のラティス変換"]
defers_to: [docs/azdic-physical-layer-spec.md §15.5, docs/conversion-quality-benchmark-spec.md §14.1]
---

# モデル非経由のラティス変換 仕様

対象リポジトリ: dolquis/azooKey-Desktop
対応マイルストーン: M65（変換品質トラック）
関連: `docs/azdic-physical-layer-spec.md`（`.azdic` の形式と取り込み）、
      `docs/zenzai-inference-spec.md`（§4.2.2 辞書ラティス制約付きデコード、§7.4 劣化モード）、
      `docs/neural-reranker-nll-spec.md`（NLL 再ランクの候補集合）、
      `docs/conversion-quality-benchmark-spec.md`（測定構成）、`docs/licensing-policy.md`

ラティス変換が無いとき、Zenzai を通らない経路の候補源は、辞書層の読み全体の完全一致
（`docs/auto-word-registration-spec.md` §14）と `SimpleConverter` だけになる。どちらも読みを語に分割しないので、
助詞を含む文は変換されない。本書は、辞書層の語と
連接コストからラティスを作り、コストの小さい順に N 件の経路を出す変換を定める。経路は語の列と文節の区切りを
持ち、文節の伸縮と部分確定、ユーザー辞書の活用対応の土台になる。

## 節とマイルストーンの対応

| 節 | マイルストーン |
|---|---|
| §1〜§12（下の行を除く） | M65 |
| §7.3 の語の境目の制約と先頭の区間の候補の取り出し、§11 のその試験 | M66（`docs/segment-editing-spec.md` §5.3 の供給元） |

## 正典範囲

本書が正典であるもの: ラティスの構築、コストと補正項、N-best の探索、区切りの制約と文節のまとめ、
エンジン上の位置づけと score 帯、連接情報の入手元と ID 空間、性能とメモリの予算、モデル無効構成の測定方法。

本書が委ねるもの:

| 主題 | 正典 |
|---|---|
| `.azdic` の任意 section `CONN`・`CMAT` のバイト配置と検証 | `docs/azdic-physical-layer-spec.md` §15.5 |
| SudachiDict からの連接情報の取り込み規則 | `docs/azdic-physical-layer-spec.md` §15.12 |
| ベンチの CLI と baseline の互換キー | `docs/conversion-quality-benchmark-spec.md` §7・§14.1 |
| Zenzai の劣化時の規則 | `docs/zenzai-inference-spec.md` §7.4 |
| 受け入れ条件 | `plans/windows-port-roadmap.md` M65 |

## 1. 目的と範囲

目的は次の 3 つである。

- モデル未ロード、劣化、deadline で Zenzai の途中結果が無いときに、文を語に分割した候補を出す。
- Zenzai が動いているときに、NLL 再ランク（`docs/neural-reranker-nll-spec.md` §B5）へ渡す辞書由来の候補を、
  読み全体に一致する語以外にも広げる。
- 文節の区切りを持つ変換結果を、区切りを指定した再変換の供給元にする。

範囲に含めないもの:

- Zenzai の辞書ラティス制約付きデコード（`docs/zenzai-inference-spec.md` §4.2.2）。本書のラティスは構造を共有できる
  形にする（§4.5）が、デコードそのものは同 spec が定める。
- IPC の変更。区切りを指定した再変換の要求は `docs/segment-editing-spec.md` §5 が定める。
- ユーザー辞書の品詞と活用の展開。本書は ID の無い語の扱いだけを定める（§8.3）。
- 確定履歴による連接コストの学習。

## 2. 用語

| 用語 | 意味 |
|---|---|
| ノード | 読みの区間 `[begin, end)`（正規化済み読みの code point 位置）に一致した 1 語。表層、左 ID、右 ID、語コスト、品詞を持つ |
| 左 ID・右 ID | 連接 ID。ノードが前の語とつながるときは左 ID、次の語とつながるときは右 ID を使う |
| 連接コスト | 前のノードの右 ID と次のノードの左 ID の組に対するコスト。連接行列から引く |
| 経路 | 読みの先頭（BOS）から末尾（EOS）までノードをつないだ列 |
| 経路コスト | §5.1 の式で求めるコスト。小さいほど良い |
| 連接の変種 | 同じ（読み, 表層）が持つ、異なる（左 ID, 右 ID, 語コスト, 品詞）の組。`.azdic` の 1 エントリが `CONN` に 0 個以上を持つ。0 個のエントリは §8.3 の既定 ID で使う |
| ID 空間 | 連接 ID の番号体系。連接行列と、各層の `CONN` が同じ ID 空間に属するときだけ組み合わせられる |
| lattice_core | ラティスだけが読む辞書ファイル `lattice_core.azdic`。かなだけの語、連接行列、品詞の表を持つ（§8.2） |

## 3. エンジン上の位置づけ

### 3.1 置き場所

ラティスは `IConverter` の実装にしない。`InferenceEngine::QueryCandidates` が、辞書層の完全一致を引くのと同じ
`state_mutex_` の区間で `DictionaryStore` を前方一致（`LookupMode::CommonPrefix`）で引き、ラティスを作る。
`DoubleArrayTrie` は持ち主が問い合わせを直列化する契約で、外から注入した変換器からは辞書層が見えないためである。
`SimpleConverter`、`ZenzaiModelConverter`、`IConverter` は変えない。`SimpleConverter` は引き続き
identity・長音・鉤括弧の候補、`Learn` / `Forget` / `Contains`（M36-A の新語判定）、`--mock-dict` を受け持つ。

ラティスの構築と探索は core の部品とし、辞書の問い合わせは語彙のインターフェース越しに受ける。部品は
`learning` に依存しない。エンジンが `DictionaryStore` と lattice_core をそのインターフェースへつなぐ。

### 3.2 段階 1: モデルを通らない経路

次のどれかに当たる要求で、ラティスの N-best を候補に足す。

- active converter が `SimpleConverter` である（モデル未ロード、ロード失敗、SafeMode）。
- Zenzai が `fallback_->Convert` の結果を返した。変換結果の `debug_info` に `zenzai-degraded` または
  `zenzai-deadline-fallback` が付く場合である（`docs/zenzai-inference-spec.md` §7.4）。
- エンジンが変換中の例外を受けて `SimpleConverter` で変換し直した（同 §7.1）。

モデル未ロードの要求では、辞書の完全一致と同じロック区間でラティスを作る。モデル経路から落ちた要求では、
変換の後に `state_mutex_` を取り直して作る。どちらも、合成（`DedupMergedCandidates` 以降）の前に候補へ足す。
モデル経路から落ちた要求（`zenzai-degraded`、`zenzai-deadline-fallback`、例外）のラティスは、変換器の deadline
（`docs/zenzai-inference-spec.md` §8.2 の Zenzai の予算）を引き継がない。その予算は使い切っているか、落ちた理由と
関係しないためである。代わりに、作り始めた時刻から最大 15 ms（§9 の 32 code point の p95 予算）を deadline とし、
要求の `cancel` を引き継ぐ。要求自身が期限を持つとき（`ConversionContext` に渡す期限。
`docs/mixed-english-auto-conversion-spec.md` §10 の追加の変換の期限など）は、その残りを超えない。残りが無ければ
ラティスを作らない。Zenzai の予算 600 ms とこの 15 ms の和は、候補窓用 `QueryCandidates` の timeout 750 ms
（`docs/host-availability-spec.md` §8.5.2）に収まる。33〜64 code point の読みも同じ上限で打ち切り（§6.4）に入りうる。
長い読みの予算は、ラティスの部品とエンジン組み込みの実装の実測で決める。

段階 1 はエンジンの内部設定で切り替えられ、既定で有効とする。利用者向けの設定キーは持たない。ベンチの
`--lattice off`（§10.1）はこの内部設定を使う。

既定の読みと比べるもう一方の読みの照会（`docs/legacy-parity-spec.md` §5.4）は、どちらの読みも読み全体が語
（辞書層、ユーザー辞書、確定した自動語の完全一致）でないときだけ段階 1 を受け、経路は上位
`InferenceEngine::kAmbiguousReadingLatticePaths`（3）件と §3.5 の N の小さい方とする。時間の上限と要求の期限は、
上に定めた規則による。どちらかの読みが語なら、もう一方の読みにラティスを作らない（DEV-2101）。

### 3.3 段階 2: Zenzai が動いているとき

Zenzai が正常に候補を返した要求で、ラティスの上位 k 件を `SystemDictionary` の候補として足し、NLL 再ランクの
候補集合（`docs/neural-reranker-nll-spec.md` §B5）に入れる。段階 2 は既定で無効とし、エンジンの内部設定
（`LatticeConfig.with_model`）で切り替える。利用者向けの設定キーは持たない。M65 の受け入れ条件は段階 2 を含まない。

有効にしたときの規則は次のとおりとする。

- 対象: 段階 1 の内部設定（§3.2）が有効で、live 変換でなく、モデルから落ちておらず、NLL 再ランクを試みる要求。
  読みを言い換えたもう一方の読みの照会（DEV-2101）では足さない。breaker（`docs/neural-reranker-nll-spec.md` §B8）が
  開いている要求でも経路を探し、採点されないので全部外す。先頭文節の要求（`docs/segment-editing-spec.md` §5.3）では、
  段階 1 と違って残りの読みをつながず、活用語の経路（`docs/user-dictionary-pos-spec.md` §5）と同じく要求の読み
  （先頭文節の読み）だけでラティスを探す。
- 時間: 段階 1 のモデル経路から落ちた要求と同じく、探し始めた時刻から最大 15 ms とし、要求の期限の残りを超えない（§3.2）。
  打ち切りは §3.6 の `lattice_conversion` に出る。
- 件数: k（内部設定の既定 4）と、§3.5 の N の小さい方。モデルや辞書の候補と同じ表層の経路は足さない。
- `score`: i 位の経路を `max(0.1, a − 0.01·i)` とする。a は、帯 best（既定）ではモデルの最上位の score − 0.01、
  帯 lowest ではモデルの最下位の score とする。モデルの 1 位より下に置き、`docs/zenzai-inference-spec.md` §7.5 の
  score 統合と矛盾させない。
- `debug_info`: `lattice-model;rank=<i>`。
- NLL が採点しなかった経路は、再ランクの後に外す。NLL が予算を超えたり失敗したりした要求の候補は、段階 2 が無効のときと
  同じになる（`docs/neural-reranker-nll-spec.md` §B7 の all-or-nothing）。NLL が成功した要求では、足した経路も
  `SystemDictionary` として NLL の対象（同 §B5 の上位件数）と減点の基準（同 §B6.2）に入るので、既存の辞書の候補の
  補正も変わりうる。

段階 2 は既定で有効にしない（DEV-2102）。理由は次の 4 つである。

- top1 は変わらないが、これは構造上の結果である。NLL は `Model` の候補を採点せず、補正は 0 以下なので、モデルの最上位の
  直下に置いた経路は 1 位になれない。順位を決めるのは NLL ではなく帯である。
- 帯 best では、経路がほぼ 2 位に入り top3 を下げる（k = 2〜5 で −0.85〜−2.1pp）。帯 lowest では順位が動かず、
  遅延と常駐（+25 MB）だけが増える。
- NLL を試みる要求が増え（off の 960 から 2190〜2360 へ。全 2360 要求）、長い読みで NLL の予算（20 ms）を超える。
  超過した要求の割合は k = 2 で 3%、k = 4 で 32%、k = 5 で 43% だった。超過が 3 回続くと breaker
  （`docs/neural-reranker-nll-spec.md` §B8）が開き、以後は段階 2 を含まない要求でも NLL が止まる。breaker を外して
  要求ごとに測っても、p50 は +6〜18 ms、p95 は +19〜35 ms になった。
- 次の変種も採らない。(a) 段階 2 を予算と breaker の計上から外す案は、要求ごとの測定がそのまま当てはまり、品質が良くならない。
  (b) 読みの長さに上限を置く案は、超過が 7〜12 字から始まる一方で top5 を改善した唯一のケースが 16 字なので、損失だけが残る。
  (c) NLL の予算を広げる案は、長い読みにも経路が残る方向で、top3 が下がり遅延が増える。

改善の余地があるのは、帯ではなく NLL で順位を決める形（`Model` の候補も NLL で採点する）である。これは
`docs/neural-reranker-nll-spec.md` §B5 の対象集合を変える別の設計になる。段階 2 の配線は既定で無効のまま残し、
`azookey_bench` の `--lattice-with-model` と `--lattice-band`（`docs/conversion-quality-benchmark-spec.md` §7）で
再計測できる。

測定の条件: Release（llama.cpp 入り）、CPU、スレッド数は製品の既定。モデルは `ggml-model-Q5_K_M.gguf`（SHA-256
`29c223d4c23327b80fd13ebb5ab2555057a46317997d5da391584ffbef0db673`）。辞書は `dictbuild/build_bundled.py` の同梱辞書 20260723
（bundle SHA-256 `acb33c5c33548de126f19d122a2f4af6b311008cb0f6d0674269f32bc9654cf4`）。データは `bench/data/kana_kanji_eval.jsonl`
（dataset SHA-256 `85b1a2a16495ddae45dcaf731b178c5ba13c42f713702e0fb6a2a6772143e5f9`）。引数は `--nll on --lattice on --typo-mode off
--iterations 10` に `--lattice-with-model 2|4|5 --lattice-band best|lowest` を足した。breaker が働く測定は commit bda1e302 で、
要求ごとの測定は 9e27876e の内容で `--nll-breaker per-request` を足した。

段階 2 とは別に、読みがユーザー辞書の展開形に当たる要求で 1 件を足す活用語の経路は、`docs/user-dictionary-pos-spec.md` §5 が定める。

### 3.4 score 帯、source、debug_info

段階 1 で足す候補は次のとおりとする。

- `score`: i 位（1 始まり）の経路について `1.0 − min(0.9, (cost_i − cost_1) / C)`。値は `[0.1, 1.0]` に入る。
  C は経路コストの尺度で、lattice_core の `META` に置き、M52 で校正する（§10.3）。
- `source`: `CandidateSource::SystemDictionary`。
- `reading`: 要求の読み全体。
- `debug_info`: `lattice;rank=<i>`。
- `tag`: 付けない。`AssignHeuristicTags` と `ApplyTagBoosts` は他の候補と同じに掛かる。

この帯は、ユーザー辞書の既定（1.5）と学習で足した候補（1.2）より下にある。1 位は `SimpleConverter` の identity
（0.6）より上に来る。辞書の完全一致の候補（`docs/auto-word-registration-spec.md` §14.11 の `dictionary_score`）は、
帯を変えずにそのまま合成する。その score は頻度の高い語で 1.0 を超えるので、読み全体に一致する語はラティスの 1 位より
上に来うる。1.0 以下の語はラティスの候補の間に入る。同じ表層の候補は `DedupMergedCandidates` が 1 つに畳む。
`UserDictionary` の候補は score によらず残り、それ以外は score の高い方が残る。

### 3.5 live 変換と件数

live 変換（`ConversionContext::live`）では N = 1 とする。それ以外の N は既定 8 とし、要求の `max_candidates` が
小さければそちらに合わせる。8 は NLL 再ランクの `nllTopK` の既定と同じ値である。

N = 8 で読み全体を探す段階 1 の照会（モデル未ロードの要求と、モデル経路から落ちた要求）では、後ろの 2 件を
代替の経路（§6.2）とし、前の 6 件はコスト順の経路のまま残す。コスト順の上位は、1 位の経路と同じ区間で別の語を選んだ
経路（「今日はいい転記です」に対する「今日はいい天気です」）より先に、区切りの違う経路で埋まることがある。代替の経路は、
語を 1 つ替えた候補を候補窓に残すためにある。N が 8 未満の要求、もう一方の読みの照会（§3.2）、先頭文節の要求
（`docs/segment-editing-spec.md` §5.3）、段階 2（§3.3）、活用語の経路（`docs/user-dictionary-pos-spec.md` §5）は、
代替の経路を持たない。

### 3.6 縮退

| 状況 | 挙動 |
|---|---|
| lattice_core が無い、`docs/azdic-physical-layer-spec.md` §15.5 の (1)〜(3) で拒否された、または同 (4) で無効にされた（`CMAT` か lattice_core 自身の `CONN` の違反） | ラティスを作らない。候補は段階 1 の前と同じになる |
| ある層が `CONN` を持たない | その層の語は §8.3 の既定 ID で使う |
| lattice_core 以外のある層の `CONN` が `docs/azdic-physical-layer-spec.md` §15.5 の (4) の検査に通らない（構造の破損、品詞の添字が範囲外、ID が `CMAT` に無い、`connection_space` が lattice_core と違う） | その層の `CONN` だけを使わず、§8.3 の既定 ID で使う。層の完全一致・前方一致・予測は続ける |
| 読みが 64 code point を超える | ラティスを作らない |
| 探索中に cancel または deadline に達した | §6.4 のとおり、1 位だけを足すか、ラティスの候補を足さない。後ろ向き A* の後、代替の経路（§6.2）を足している途中なら、A* が返した経路を足し、縮退として扱わない |

`CONN` の検査は、ラティス変換が lattice_core と各層を読み込むときに層ごとに 1 回だけ行い、結果は層を読み込み
直すまで変えない。問い合わせの途中で検査して状態を変えることはしない（§6.3 の決定性のため）。

表の 1 行目は、lattice_core の `META.lattice`（`docs/azdic-physical-layer-spec.md` §15.12）のキーが欠けるか、形や値が
同節と合わないときも含む。たとえば、補正項か既定の語コストが 16 bit の符号付き整数に収まらない、`P_node` と他の補正項
1 つの和が 16 bit に収まらない、C が正の整数でない、代表 ID が `CMAT` で引けない、`名詞-普通名詞-一般` の代表 ID が無い、
などである。

問い合わせの途中で層が `docs/azdic-physical-layer-spec.md` §15.5 の (2) の検査で無効になったときと、出力する経路の
表層が UTF-8 として不正なときは、その要求にラティスの候補を足さない。次の要求からは、無効になった層を除いてラティスを作る。
無効になったのが lattice_core 自身なら、表の 1 行目によりラティスを作らない。

どの縮退も、理由をログに残し、Host を止めない。ログには読みと表層を入れない（`docs/observability-spec.md` §7.6）。
lattice_core の読み込みの結果は同梱辞書の読み込みと同じ `static_dictionary_load`（`layer` が `lattice_core.azdic`）に、
層の `CONN` を使わないことは `lattice_connections`（`layer` と `result=unused`）に出す。要求ごとの縮退は
`lattice_conversion` の `result` に出す。値は、語彙の失敗と不正な表層が `failed`、64 code point を超える読みと不正な読みが `rejected`、
前向き Viterbi の前の打ち切りが `aborted`、1 位だけを足した打ち切りが `truncated` である。要求そのものが cancel された
ときは、その要求は候補を返さないので出さない。

## 4. ラティスの構築

### 4.1 入力

入力は `NormalizeReading()` で正規化した読みである。位置は code point で数える。

### 4.2 ノード

各開始位置 i について、次の語彙を `CommonPrefixSearch` で引く。

- 静的層（`base_lexicon`、`sudachi_lexicon`、`neologd_lexicon`、`named_entity_lexicon`、`technical_terms_lexicon`
  のうち有効なもの）
- lattice_core
- 可変層（`user_dictionary`、`auto_words`、`app_specific_dictionary`）
- ユーザー辞書の展開形の索引（`docs/user-dictionary-pos-spec.md` §4.6）

可変層は `DictionaryStore` の有効な語彙と、有効な `auto_words` の確定語を引く。確定語は `AutoWordStore` の公開済みの表から、
正規化した読みとその alias キーで前方一致を引く。`Confirmed` だけをノードにし、忘却や却下で `Rejected` になった語は次の変換から除く。
語コストと連接 ID はそれぞれ §5.3 と §8.3 に従う。

`max_results` は 0（無制限）で呼ぶ。上限に達した `CommonPrefixSearch` は短いキーから埋めて打ち切り、打ち切りを
知らせない（`docs/azdic-physical-layer-spec.md` §15.4）。ラティスでは長い語ほど落ちるためである。alias キー
（`docs/azdic-physical-layer-spec.md` §15.3）の一致は、完全一致と同じに扱う。

一致した 1 エントリは、連接の変種ごとに 1 ノードになる。ノードの品詞と表記の種別（§5.2）は、変種の `attr`
（`docs/azdic-physical-layer-spec.md` §15.5。品詞の添字と、表層がカタカナだけか・上流の正規化形と別表記かの印）から
取る。変種の無いエントリは、§8.3 の既定 ID、`ENTS` の `cost` と `pos_id` で 1 ノードになり、表記の種別は表層の
文字から決める。複数の層が同じ（読み, 表層, 左 ID, 右 ID, 品詞, 表記の種別）を持つときは、補正項（§5.2）を
足した後のコストが小さい 1 ノードに畳む。

探索の間、ノードは（層, エントリの index, 変種の index）と区間、ID、コストだけを持つ。表層の文字列は、出力する
経路について最後に組み立てる。`ReadEntries` の文字列の複写と UTF-8 の検証が、構築の主なコストになるためである。

### 4.3 未知語ノード

各位置に、読みの 1 文字をそのまま表層とする未知語ノードを 1 つ置く。どの位置からも経路が必ずあるようにする
ためである。左 ID と右 ID は `名詞-普通名詞-一般` の代表 ID（§8.3）、語コストは 0 とし、コストは §5.2 の
補正項 P_unk と P_node だけが掛かる。

### 4.4 BOS と EOS

BOS の右 ID と EOS の左 ID は 0 とする。SudachiDict の連接行列は ID 0 を文頭・文末に使う。

### 4.5 構造の共有

ラティスは、ノードの列（区間、ID、語コスト、エントリの参照）と、位置ごとの開始・終了ノードの索引として持つ。
探索（§6）はこの構造を読むだけで書き換えない。`docs/zenzai-inference-spec.md` §4.2.2 の制約付きデコードは、
同じ構造を経路の候補として読める。

## 5. コスト

### 5.1 経路コスト

経路 `n_1 … n_k` のコストを次の式で求める。

```
cost = Σ_{t=1..k} ( word_cost(n_t) + penalty(n_t) )
     + connect(0, left(n_1))
     + Σ_{t=1..k-1} connect(right(n_t), left(n_{t+1}))
     + connect(right(n_k), 0)
```

`connect(r, l)` は連接行列の値で、前のノードの右 ID r と次のノードの左 ID l から引く。和は 32 bit 符号付き整数で
計算する。語コストと連接コストは 16 bit で、補正項（§5.2）は 1 ノードあたり 16 bit の範囲に収まる値とするので、
64 code point の読みで溢れない。

### 5.2 補正項

SudachiDict の語コストと連接コストは、形態素解析のために学習された値である。解析では表層が与えられるので、
同じ語の漢字表記とカタカナ表記は競合しない。変換では読みから表層を選ぶので、両者が同じ読みで競合する。補正なしの
試作では、カタカナ表記の異表記が経路の多くを占めた。そこで次の補正項を足す。

| 補正項 | 掛ける対象 | 初期値 |
|---|---|---|
| P_kata_variant | `CONN` の変種の `attr` で bit 14 と bit 15 がともに 1 の語。表層がカタカナだけで、上流の正規化形が別の表記の語である。漢字・かなで書く語のカタカナ表記と、カタカナ同士の異表記（`コンピューター` の正規化形が `コンピュータ` のような語）の両方を含む | 6000 |
| P_kata_own | `attr` で bit 14 が 1、bit 15 が 0 の語。表層がカタカナだけで、正規化形が表層と同じ語（外来語など、カタカナで書く語）である | 0 |
| P_node | すべてのノード（1 語ごと） | 3000 |
| P_unk | 未知語ノード（1 文字ごと） | 20000 |

「カタカナだけ」の文字集合は、`docs/azdic-physical-layer-spec.md` §15.5 の bit 14 の定義に従う。`CONN` を持たない語は
上流の正規化形を持たないので、表層がその文字集合だけからなれば P_kata_own を掛ける。

`penalty(n)` は、そのノードに当たる補正項の和である。値は lattice_core の `META` に置く。カタカナ表記の罰金を 2 つに
分けるのは、外来語を罰しないためである。試作ではカタカナだけの表層すべてに 6000 を掛けたが、評価データに外来語が
ほとんど無いので、その値は外来語への影響を測れていない。初期値は M52 で校正し直す（§10.3）。補正項を変えても
`.azdic` の形式は変わらない。

### 5.3 可変層の語コスト

可変層の語は語コストを持たない。lattice_core の `META` が持つ既定の語コスト（`名詞-普通名詞-一般` の語コストの
中央値を初期値とする）を使う。ユーザー辞書の `value` と学習の加点は、ラティスのコストに入れない。それらは合成の
段階で、別の候補の score として効く。

## 6. N-best の探索

### 6.1 前向き Viterbi

状態を（終了位置, 右 ID）とし、BOS から各状態への最小コストを求める。同じ状態に入る経路は、それより先の
コストが同じになるので、最小の 1 本だけを残せば 1 位の経路は正しい。区切りの制約（§7.3）があるときは、
状態に最後の語の種別（接頭辞・未知語・その他の 3 値）を足し、制約を遷移の可否として掛けたまま前向きの計算をする。

### 6.2 後ろ向き A*

EOS から BOS へ向けて経路を伸ばし、前向きの最小コストを残りの見積もりに使う。前向きの計算と後ろ向きの
展開が同じ状態と同じ遷移の可否を使うので、見積もりは制約の有無にかかわらず実際のコストと一致し、取り出す順が
経路コストの順になる。表層が同じ経路は畳み、表層の異なる経路が N 件そろうまで続ける。取り出しの回数は 64 × N を
上限とする。取り出しは、BOS に達した経路 1 本を 1 回と数える。これとは別に、部分経路を含めたヒープからの取り出しの
総数を 64 × N × (n + 1)（n は読みの長さ）で打ち切る。どちらかの上限で止めたときは、それまでに取り出した経路を §6.3 の
順に並べて返す。コストの同じ経路の途中で止めたときは、取り出した分だけを並べる。1 本も無ければ前向き Viterbi の 1 位を返す。

`LatticeQuery::alternative_paths` の A（既定 0。§3.5 の照会で 2）が 1 以上のとき、探索の後で、探索が返した経路の
前の N − K 件（K = min(A, N − 1)）だけを残し、残りの枠を代替の経路にする。返った経路が N − K 件に満たないときは、
返った経路をすべて残す。代替の経路は、1 位の経路の自立語（§7.1。付属語、接頭辞、未知語ノードを除く）それぞれについて、
その語と同じ読みの区間を持ち表層の異なるノード i を探し、i ごとに、i を通る経路のうちコストが最小の 1 本とする。
コストは、BOS から i までの前向きの最小コストと、i の後ろから EOS までの最小コストの和である。後者は、EOS から BOS へ
向けた 1 回の計算でノードごとに求める。i を通る最小の経路が複数あるときは、i より前を前向き Viterbi（§6.1）が
残した経路とし、i より後を、コストが同じなら構築順（§6.3）の早いノードを次に採る経路とする。表層が UTF-8 として
正しくない代替の経路は採らない。置き換えは次の順に行う。

1. 代替の経路を（経路コスト、表層、ノードの列）の順に並べる。
2. 残した経路と表層が同じものを除き、表層の異なるものを K 件まで採る。後ろ向き A* が同じ表層の経路を、残さなかった
   件として返していれば、その経路を採る。
3. 合わせて N 件に満たなければ、後ろ向き A* が返し残さなかった経路のうち、表層の重ならないものを順に足す。

区切りの制約（§7.3）を持つ探索、先頭の区間の候補の取り出し（§7.3）、活用語の経路の探索
（`docs/user-dictionary-pos-spec.md` §5.2）、§6.4 の打ち切りで返す結果には足さない。取り出しの上限で止めた探索には足す。
代替の経路を足している途中で `cancel` が立つか `deadline` に達したときは、代替を足さず、後ろ向き A* が返した経路を
そのまま返す。

### 6.3 同点の扱い

経路コストが同じ経路は、表層の UTF-8 バイト列、次に区切りの位置の列で順序を決める。M52 の baseline は
同じ入力で同じ順位を返すことを求める（`docs/conversion-quality-benchmark-spec.md` §14.2）。

区切りの位置の列は、文節の境界の位置（0 と n を除く）の昇順の列で、辞書順に比べる。表層・コスト・区切りの位置が
同じ経路は、語の境目の位置の列、語ごとの（左 ID, 右 ID, 品詞）の列、最後に語のノードの構築順（開始位置、語彙、エントリ、変種の順）の列の辞書順で
決める。表層で畳むときは、この順で最初の経路の語と文節を残す。§6.4 の打ち切りで返す 1 位は、後ろ向き A* が 1 位を確定させていればその経路、確定させる
前なら前向き Viterbi の経路とする。後者は、同点の経路があると打ち切らない探索の 1 位と異なりうる。打ち切りは時刻に
依存するので、この違いは同じ入力で同じ順位を返す求めの対象外とする。

代替の経路（§6.2）を含む結果は、残した経路を上の順に並べ、その後ろの件を経路コスト、次に表層の UTF-8 バイト列の順に
並べる。後ろの件は表層がすべて異なるので、この 2 つで順序が決まる。

### 6.4 打ち切り

`ConversionContext::cancel` が立つか `deadline` に達したら、前向き Viterbi が終わっていればその 1 位だけを返す。
終わっていなければ何も返さない。後ろ向き A* が終わった後、代替の経路（§6.2）を足している途中で止まったときは、§6.2 に従う。

## 7. 区切りの制約と文節

### 7.1 文節のまとめ

経路の語の列を、自立語にその後ろの付属語を付けたまとまりに分ける。

- 付属語: 品詞 1 が `助詞`・`助動詞`・`接尾辞` の語、または品詞 2 が `非自立可能` の語。
- 接頭辞（品詞 1 が `接頭辞`）は、後ろの自立語と同じ文節に入れる。
- 未知語ノードは自立語として扱う。続く未知語ノードは同じ文節にまとめる。

文節の先頭自立語は、文節で最初の自立語か未知語ノードの語とする。自立語も未知語ノードも含まない文節（経路の先頭の
付属語の並びや、自立語が続かない接頭辞）は先頭自立語を持たず、§7.4 の写しではその文節の `head_pos` を `Unknown` とする。

語の品詞はノードの品詞（§4.2）とする。`CONN` の変種は `attr` の品詞の添字で `META.conn_pos_table`（品詞 1〜4 と
活用型・活用形）を指し、変種の無い語は `ENTS.pos_id` で `META.pos_table` を指す。品詞を持たない可変層の語は
自立語とする。

### 7.2 結果型

ラティスの部品は、`Candidate` とは別の内部の結果型を返す。結果型は経路ごとに、語の列（読みの区間、表層、
左 ID、右 ID、品詞の index）と、文節の区間の列を持つ。品詞の index は lattice_core の `META.lattice.pos_names` の
添字で、その表に無い品詞の語と未知語ノードは index を持たない。文節は、区間に加えて語の範囲と先頭自立語（§7.1）の
位置を持つ。エンジンは結果型から `Candidate` を作り、§3.4 の値を入れる。`Candidate` に文節のフィールドは足さない。
代替の経路（§6.2）も同じ形で返す。文節は §7.1 で経路の語からまとめ、コストはその経路の経路コスト（§5.1）とする。

### 7.3 区切りの制約

探索は制約を受け取れる。制約は、読みの code point 位置の集合 3 つからなる。位置は 1 以上 n − 1 以下（n は読みの
長さ）とする。位置 0 と n は常に文節の境界なので制約に含めず、範囲外の位置を含む制約は呼び出し側の誤りとして空の結果を返す。

- 区切る位置: 文節の境界がここに必ず来る。
- 区切らない位置: 文節の境界がここに来てはならない。
- 語の境目: 語の境目がここに必ず来る。そこが文節の境界かどうかは問わない。

位置 p が文節の境界になるのは、p が語の境目で、p から始まる語が自立語・接頭辞・未知語のどれかであり、
かつ p で終わる語が接頭辞でなく、両側がともに未知語でもないときである（§7.1）。この判定は、遷移の両端の語と
状態が持つ最後の語の種別（§6.1）だけで決まる。区切る位置と語の境目をまたぐノード、区切る位置で境界にならない遷移、
区切らない位置で境界になる遷移を探索から外す。語の境目は遷移の可否に掛からないので、語の境目だけの制約では
§6.1 の状態に語の種別を足さない。

先頭の区間 `[0, p)` の候補を求める探索（語の境目 p を 1 つだけ持つ制約）では、位置 p より後ろを、p で終わる語の
右 ID ごとの最小コストの続きに置き換える。後ろの区間 `[p, n)` について、p で終わる語の右 ID r ごとに、r からの連接と
EOS までの最小コストの和 B(r) を求める。そのうえで `[0, p)` を、EOS への連接 `connect(r, 0)` の代わりに B(r) を使う
読みとして §6 のとおり探索し、表層で畳む。後ろの区間の経路の違いで取り出しを消費しないので、§6.2 の取り出しの上限
64 × N 回は、先頭の区間の経路だけに掛かる。§3.4 の i 位は畳んだ後の順位とし、cost_i はその経路のコスト
（B を含む）とする。同点の順序は §6.3 を先頭の区間の表層に当てて決める。§6.2 の部分経路の取り出しの上限
64 × N × (n + 1) の n は p と読む。語の境目がちょうど 1 つでない制約、または区切る位置・区切らない位置を併せ持つ制約で
先頭の区間の候補を求める探索は、呼び出し側の誤りとして空の結果を返す。

区切りを指定した再変換は、この制約付きの探索を供給元にする。文節の伸縮と部分確定は、先頭文節の終わりを語の境目と
して渡す（`docs/segment-editing-spec.md` §5.3）。利用者が選ぶ区切りは「きょう|は」のように助詞の前にも来うるので、
文節の境界の制約にすると、助詞を未知語ノードにした経路しか残らないためである。区切る位置と区切らない位置を使う操作は、
その操作を定める spec が決める。

### 7.4 SegmentPos との対応

文節の末尾の語と先頭の自立語の品詞は、lattice_core の品詞名の表を通して `SegmentPos`
（`core/include/azookey/core/SegmentPos.h`）へ写せる。ラティスの品詞は UniDic 系の名前（`名詞-普通名詞-一般`、
`動詞-一般` など）なので、対応表は `docs/dynamic-punctuation-spec.md` §7.2.2 の「UniDic 系の品詞名」が持つ。
同表は左 ID・右 ID ではなく、ノードの品詞 1〜4 を引く。

## 8. 連接情報と ID 空間

### 8.1 入手元とライセンス

連接行列は SudachiDict の `matrix.def` を使う。語彙（`small_lex` と `core_lex`）と同じ ID 空間に属するためである。
SudachiDict の上流の `LEGAL` は、`matrix.def.zip` を UniDic の一部と明記している。帰属は、既存の
`dictbuild/notices/sudachidict-legal.txt`（UniDic の BSD-3-Clause 全文を含む）と Apache-2.0 の連鎖で足り、
`docs/licensing-policy.md` の同梱可能な範囲に入る。BSD-3-Clause の第 3 条（名称による推奨の禁止）を守る。

`matrix.def.zip` は SudachiDict の版ごとの置き場ではなく、raw 配布の直下に 1 本だけある。そのため版ではなく
SHA256 で固定する。取得経路、固定値、`THIRD_PARTY_LICENSES` と `META` への記載は
`docs/azdic-physical-layer-spec.md` §15.12 が定める。

### 8.2 lattice_core

lattice_core は `.azdic` v1 の器を使う辞書ファイル `lattice_core.azdic` で、同梱辞書の `dict` ディレクトリに
置く。`DictionaryStore` の層としては登録しない。ラティスだけが読むので、かなだけの語が完全一致・予測・`Contains` の
結果に入らない。持つものは次のとおりとする。

- かなだけの語（表層が読みと同じひらがなの語）の `ENTS` と `CONN`。`sudachi_lexicon` が取り込まない語である
  （`docs/azdic-physical-layer-spec.md` §15.12）。
- 連接行列の section `CMAT`。ID を詰めた密な行列と、元の ID から詰めた添字への表を持つ。
- `META` 直下の `connection_space`（§8.4）と `conn_pos_table`（`CONN` の `attr` の品詞の添字が指す品詞の文字列表）。
- `META` の `lattice` オブジェクト: 品詞の表（品詞 1〜4 と活用型・活用形の組から代表の左 ID・右 ID へ）、品詞名の表、
  補正項の値（P_kata_variant・P_kata_own・P_node・P_unk を別々に。§5.2）と C の値（§3.4）、可変層の既定の
  語コスト（§5.3）。

### 8.3 ID の無い語

連接 ID を持たない語には、品詞の文字列から代表の ID を与える。

| 語の出どころ | 品詞の文字列 | 与える ID |
|---|---|---|
| `CONN` を持たない静的層（`base_lexicon`、`technical_terms_lexicon` など） | `META.pos_table` の品詞（UniDic 系） | 品詞の表で一致する組の代表 ID。無ければ `名詞-普通名詞-一般` |
| `neologd_lexicon` | mecab-ipadic 系の品詞 | 固有名詞の人名と地名（`地域`）は区分を保って UniDic 系（`名詞-固有名詞-人名-*`・`名詞-固有名詞-地名-*`）へ写す。UniDic に組織名の区分は無いので、組織名と一般の固有名詞は `名詞-固有名詞-一般` に写し、組織名の区分は連接 ID では保たず `category_mask`（`company_org`）で保つ。それ以外は `名詞-普通名詞-一般` |
| 可変層 | 持たない | `名詞-普通名詞-一般` |

代表 ID は、SudachiDict の語彙でその品詞に最も多く現れる（左 ID, 右 ID）の組とする。品詞 1〜4 だけが分かり活用型・
活用形が分からない語では、品詞 1〜4 が一致する行のうち、活用形が `終止形-一般` の行（活用しない品詞では活用形が `*` の行）
で最も多い組を使う。同数なら（左 ID, 右 ID）の小さい方を採る。ID は品詞と活用型・活用形の組より細かく分かれるので、
代表 ID は一意な対応ではない。ユーザー辞書の `cid` / `mid`（`learning/include/azookey/learning/UserDictionary.h`）
は別の ID 空間（Mozc 系）に属するので、ラティスの ID として読まない。品詞を持つユーザー辞書の語と展開形の ID は、
上の表の可変層の行によらず、`docs/user-dictionary-pos-spec.md` §4.5 が品詞の表を使って定める。

### 8.4 ID 空間の識別

lattice_core と各層の `META` は `connection_space` を持つ。値は `sudachidict-matrix:` に `matrix.def.zip` の SHA256 を
続けた文字列とする。ラティスは、lattice_core と値が一致する層の `CONN` だけを使う。連接行列の入手元を替えるとき
（§8.5）は、この値を変えて全層を作り直す。

### 8.5 前提が崩れたときの代案

M52 のモデル無効構成で、ラティスが受け入れ条件の top1 と CER に届かない場合は、次の順で検討する。

1. ラティスを候補の生成に限り、順位はモデルと NLL 再ランクに任せる（段階 2 を主にする）。モデルを通らない経路では、
   N-best を辞書の完全一致の候補より下の帯に置く。モデルありの構成で段階 2 を測った結果は §3.3 にある。
2. 変換用の語コストを推定し直す。コーパスの来歴とライセンスを `docs/licensing-policy.md` の手順で審査する。
   読みが同じ名詞どうしの順を直す推定は §8.6 が定める。
3. 連接情報の入手元を替える（Mozc 系の連接表、AzooKeyKanaKanjiConverter の辞書と連接データなど）。どちらも採否の審査が要る。
   形式は §8.4 の `connection_space` で入手元を区別するので、`CONN` と `CMAT` の配置は変えずに済む。

### 8.6 名詞の語コストの補正

SudachiDict の語コストは、読みが同じ名詞の間で、出現の少ない表記を多い表記より安くしている組を含む。ラティスは
安い方の経路を選ぶので、`dictbuild/dictbuild.py` は、出現回数の少ない表記の語コストを上げてから `sudachi_lexicon` の
`CONN` を作る。

**変える値**。`sudachi_lexicon` の `CONN` の語コストだけを変える。`ENTS`、lattice_core の `ENTS` と `CONN`、`CMAT`、
`connection_space` は変えない。辞書の完全一致・前方一致・予測・逆引きは `ENTS` を読むので、順が変わるのは
ラティスの経路だけである。

**対象**。次のすべてを満たす `CONN` の行を対象とする。

- `conn_pos` が `名詞,普通名詞,` で始まる。
- 表層が漢字（`々`・`〆`・`ヶ` を含む）だけからなる。
- 同じ読み（正規化キー）に、上の 2 つを満たす表層が 2 つ以上ある。

**式**。同じ読みの対象の表層のうち最大の出現回数を `top`、その表層の出現回数を `count` として、次の値を語コストに
足す。結果は `CONN` の語コストの上限（32767）で切る。

```
added = min(2100, round(700 * ln((top + 10) / (count + 10))))
```

`added` は 0 以上で、どの語も安くしない。`top` は読みごとに違うので、同じ表層でも読みによって値が違う。

定数は次のとおりとする。

| 定数 | 値 | 根拠 |
|---|---|---|
| 尺度 | 700 | SudachiDict の連接行列は UniDic の尺度である。UniDic 2.1.2 の `dicrc` は `cost-factor = 700` を定め、MeCab のコストは重みに `-cost_factor` を掛けた値なので、出現回数の比の自然対数に 700 を掛けると同じ尺度になる。SudachiDict の語コストと出現回数の対応からは、この係数を推定できない |
| 平滑化 | 10 | 出現回数の表の配布元は、総出現頻度がおおむね 10 未満の値は取りこぼしがあり、正確でない可能性があるとする |
| 上限 | 2100 | 出現回数の比が e³（約 20 倍）を超える差は区別しない。件数の極端な差が経路全体の順を左右しないようにする。調整用のケース（§10.3）では、2800 や上限なしと結果が変わらない |

**出現回数の表**。`dictbuild/sources/ndl_magazine_frequency.tsv` は、国立国会図書館の NDL Ngram Data（雑誌資料の
1〜5gram）から、対象の表層と同じ文字列のキーの 1970 年以降の出現回数を表層ごとに持つ。表層は、配布元が n-gram を
作るときの前処理（踊り字の展開、NFKC と case folding、`ngram_analyzer.json` の文字の置き換え）を通してから引く。
データに無い表層の回数は 0 とする。表を作るのは `dictbuild/extract_ndl_frequency.py` で、上流の 2 ファイル
（約 41 GB の n-gram と `ngram_analyzer.json`）はリポジトリに置かず、URL と SHA256 を
`dictbuild/sources/ndl_magazine_frequency.metadata.json` に固定する。ライセンスは `docs/licensing-policy.md` と
`THIRD_PARTY_LICENSES` に従う。

順を決めるのに必要な表層が表に無ければ、辞書のビルドはエラーになる。SudachiDict の版を上げるときは、表も作り直す。

この補正は、漢字だけの普通名詞どうしの順を直すもので、語の区切りは直さない。「きょうはいいてんきです」の区切りの
誤りは DEV-2640 で扱う。

## 9. 性能とメモリの予算

構築と探索の遅延の予算は、§3.5 の段階 1 で読み全体を処理する時間を対象とし、§6.2 の代替の経路の計算を含む。

| 項目 | 予算 |
|---|---|
| 構築と N-best（N = 8、A = 2、読み 16 code point、warm、Release、1 スレッド）の p95 | 5 ms 以下 |
| 同（読み 32 code point）の p95 | 15 ms 以下 |
| lattice_core のロード（mmap とヘッダの検証） | 20 ms 以下 |
| `docs/azdic-physical-layer-spec.md` §15.5 の (4) の連接情報の検査（ロード時、層ごとに 1 回、O(変種数)） | 実装の実測で決める。層のロードと同じスレッドで走り、変換の要求の経路では走らない |
| ラティスによる常駐 RSS の増分（連接行列、`CONN`、lattice_core のページイン） | 30 MB 以下 |

RSS の 30 MB は、`docs/azdic-physical-layer-spec.md` §15.9 の「常駐 RSS 増分 40 MB 以下」とは別の枠とする。連接行列は
ランダムに読むので、ほぼ全ページが常駐する前提で見積もる。同梱物のサイズは、lattice_core と `CONN` を含めて
§15.9 の「同梱 `.azdic` 合計 120 MB 以下」に収める。

予算を超えたら、次の順で縮める。

1. 連接行列で内容が同じ行と列を 1 つにまとめる（`CMAT` の添字表が同じ添字を指すだけで、配置は変わらない）。
2. 連接コストを 8 bit に量子化する。`CMAT` の配置が変わるので、`docs/azdic-physical-layer-spec.md` §15.5 を
   改訂してから行う。

構築と探索の時間は `azookey_lattice_bench` の `lattice_build_search` で N = 8、A = 2 の行を測る。
`--max-p95-ms-16 5 --max-p95-ms-32 15` を指定すると、この条件の 16・32 code point の行だけを予算と比較する。
表と `--output` で出力する JSON の各測定行では、`n` と `a` で探索の引数を確認できる。
変換全体の遅延は M52 の `latency_*` で見る（`docs/conversion-quality-benchmark-spec.md` §6.3）。

## 10. モデル無効構成の測定

### 10.1 構成

M52 のベンチを、モデルを指定せず、同梱の辞書を読ませて回す。ラティスの有無だけを変えた 2 つの構成を比べる。

| 構成 | ラティス | 共通の指定 |
|---|---|---|
| A | 無効（`--lattice off`） | `--eval bench/data/kana_kanji_eval.jsonl --dict-dir <同梱辞書> --backend cpu --typo-mode off --iterations 30` |
| B | 有効（`--lattice on`） | 同上 |

モデルを指定しないので `--nll` は付けない（`--nll` には `--model` が要る）。B で lattice_core を読めないときは、
ベンチはエラーで止まる（A と同じ結果のまま測定が通らないようにする）。

モデルを通る経路への影響は、同じ構成に `--model` を足した 2 つ（`--lattice off` と `--lattice on`）で比べる。
段階 1 はモデルが正常に返した要求の候補を変えないので、差はモデルが落ちた要求だけから生じる。

CLI の正典は `docs/conversion-quality-benchmark-spec.md` §7、baseline の互換キーは同 §14.1 である。

### 10.2 指標

`top1_accuracy`、`exact_match_rate`、`cer`、`top5_accuracy`、`latency_p95_ms`、`latency_p99_ms` を A と B で並べる。
`top5_accuracy` は N ≥ 5 で採る。あわせて、`expected` がカタカナを含むケースだけの `top1_accuracy` を A と B で並べる。
カタカナ表記の罰金（§5.2）が外来語を壊していないかを、この部分集合で見る。受け入れの閾値は
`plans/windows-port-roadmap.md` M65 が定める。

この部分集合を比べられるように、`bench/data/kana_kanji_eval.jsonl` は外来語を含む文のケースを 30 件以上持ち、
構成 A の baseline はそれらを含めて採る。ケースは自作（`provenance` は `authored`）とし、
置き場所とカテゴリは `docs/conversion-quality-benchmark-spec.md` §4・§5・§11 に、出典とライセンスは同 §13 と
`bench/data/DATA-LICENSE.md` に従う。ケースを足すと `eval_dataset_sha256` が変わるので、A と B は足した後の
同じデータで採る。

### 10.3 補正項の校正

補正項（§5.2）と C（§3.4）は、評価ケースの半分で選ぶ。半分は、ケースの `id` を UTF-8 で SHA-256 した先頭バイトが
偶数のケースとする。受け入れの判定は全件で行い、校正に使った半分と残りの半分の値も添える。P_kata_variant と
P_kata_own は別々に校正する。校正の結果は
lattice_core の `META` に入るので、`dictionary_bundle_sha256` が変わり、baseline は採り直しになる
（`docs/conversion-quality-benchmark-spec.md` §14.1）。

名詞の語コストの補正（§8.6）の対象・式・定数は、半分に分けず、調整用の全件（`bench/data/kana_kanji_eval.jsonl`、
`bench/data/conversion_coverage_eval.jsonl`、`bench/data/model_comparison_supplement_eval.jsonl`）で選ぶ。
`bench/data/conversion_coverage_holdout.jsonl` は選ぶのに使わず、採否の判断にだけ使う。表や定数を変えると
`sudachi_lexicon` の内容が変わるので、同じく `dictionary_bundle_sha256` が変わる。

### 10.4 定期採取

品質 workflow は同梱辞書を生成し、§10.1 のモデル無効構成 A / B を定期採取する
（`docs/conversion-quality-benchmark-spec.md` §10）。定期採取に入っていない構成は、`dictbuild/build_bundled.py` の
`--cache` に置いた上流アーカイブから手元で辞書を作って測り、結果を PR に記録する。

## 11. テスト計画

| 対象 | 試験 |
|---|---|
| core のラティス部品 | 小さな語彙と行列の fixture で、1 位の経路が全列挙の最小と一致する。N-best がコスト順で、表層が重複しない。同点の順序が決まっている。区切りの制約に合わない経路が出ない。語の境目の制約に合わない経路が出ず、語の境目を 1 つ持つ制約で取り出した先頭の区間の候補が、全列挙した経路から先頭の区間の表層ごとに最小コストを取ってコスト順に並べたものの上位 N 件と一致する。後ろの区間に経路が 64 × N を超えてあっても、先頭の候補が N 件そろう（M66）。未知語ノードだけの読みでも経路が出る。代替の経路（§6.2）が全列挙から同じ規則で求めたものと一致し、区切りの制約・先頭の区間・活用語の探索では足されない。cancel と deadline で §6.2・§6.4 のとおり返る |
| `.azdic` の読み出し | `CONN` を持つファイルを、`CONN` を知らない reader が読める。`CMAT` の破損で lattice_core だけが無効になる。ある層の `CONN` が azdic spec §15.5 の (4) の検査に通らないとき、読み込み時にその層の `CONN` だけが使われなくなり、層の完全一致・前方一致・予測は続く。検査の結果が問い合わせの途中で変わらない |
| dictbuild | 連接の変種が `CONN` に残り、同じ入力から 2 回作った lattice_core がバイト単位で一致する。名詞の語コストの補正（§8.6）が対象の行の `CONN` だけを式のとおり上げ、`ENTS` を変えず、表の欠けと壊れを拒否する。出現回数の抽出が、前処理と 1970 年以降の集計を満たす |
| エンジン | §3.2 の各条件で N-best が足され、それ以外では足されない。score、source、debug_info が §3.4 のとおり。N = 8 の段階 1 の照会で後ろの 2 件が代替の経路になる（§3.5）。§3.6 の各縮退で従来の候補が返る |
| ベンチ | §10.1 の A と B が同じ入力で同じ順位を返す（`docs/conversion-quality-benchmark-spec.md` §14.2） |

試験の一覧の正典は `docs/test-inventory.md` である。

## 12. 受け入れ条件

M65 の受け入れ条件は `plans/windows-port-roadmap.md` M65 が定める。測定の構成と校正の手順は §10 に従う。
