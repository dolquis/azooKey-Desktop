# 同梱辞書でシステム辞書の予算を測った記録

- 種別: 測定記録
- 日付: 2026-12-25
- 関連 Issue: DEV-2598、DEV-412
- 結論の正典: [`azdic-physical-layer-spec.md`](../azdic-physical-layer-spec.md) §15.9

配布物に入れる `.azdic` を `azookey_dictionary_bench` で読み、spec §15.9 の予算のうち、ロード、2 つの検索、常駐 RSS の増分を測った記録である。同梱の合計サイズは `dictbuild/check_bundle.py` が検査するので、ここでは扱わない。

## 結果

| 項目 | 予算 | 実測（5 回のうち最も悪い値） | 判定 |
|---|---|---|---|
| 層 1 つのロード | 20 ms 以下 | p95 2.08 ms、最大 3.66 ms（`sudachi_lexicon`） | 予算内 |
| `CommonPrefixSearch` の p95（16 文字以内、warm） | 0.2 ms 以下 | 0.0005 ms（一致のあったキーだけでも同じ） | 予算内 |
| `PredictiveSearch` の p95（4 文字、32 件、warm） | 0.5 ms 以下 | 0.024 ms。一致のあったキーだけでは 0.093 ms | 予算内 |
| 常駐 RSS の増分 | 40 MB 以下 | 26.9 MB（5 回とも同じ） | 予算内。ただし上限は次の節のとおり |

時計の分解能は 0.0001 ms なので、`CommonPrefixSearch` の値は 2 桁目以降に意味が無い。

`PredictiveSearch` は、1,319 個のキーのうち 281 個で一致があり、6 個が 32 件の上限に達した。一致のあったキーの p99 は 0.26 ms、最大は 1.95 ms だった。最大値は予算の対象ではない。

## 常駐 RSS の増分の内訳

評価データの読みを一通り検索し、見つかった語のエントリを読んだ後の値である（単位 MB）。

| セクション | 全ページが載ったとき | 検索の後 | エントリを読んだ後 |
|---|---|---|---|
| `TRIE` | 28.0 | 12.9 | 12.9 |
| `KEYS` | 3.0 | 1.9 | 1.9 |
| `EIDX` | 5.5 | 0 | 2.7 |
| `ENTS` | 19.0 | 0 | 4.5 |
| `STRS` | 11.0 | 0 | 4.8 |
| `SIDX` | 2.4 | 0 | 0 |
| `META` | 0.04 | 0.04 | 0.04 |
| 計 | 68.9 | 14.8 | 26.9 |

`technical_terms_lexicon` は全体で 0.01 MB なので、表では `sudachi_lexicon` に含めた。

- 載る量は、検索した読みの種類とともに増える。評価データは 236 件で、長く使った Host の値ではない。
- 索引（`TRIE` と `KEYS`）だけなら、全ページが載っても 31.0 MB で予算に収まる。
- 全セクションの全ページが載ると 68.9 MB で、予算を超える。検索だけでこうなることは確かめていないが、Microsoft Defender が Host のメモリを走査した後に、ワーキングセットが約 96 MB 増えた観測がある（DEV-2364。`lattice_core` と `CONN` も含む値）。

spec の表は「trie イメージのページインのみ」と書いており、索引のセクションだけを指すのか、`.azdic` 全体を指すのかを決めていない。上の判定は、広いほうの `.azdic` 全体（`CONN` を除く）で行った。

## 条件

| 項目 | 値 |
|---|---|
| ソース | `09e7121a6651`（`origin/main`）に `azookey_dictionary_bench` を足したもの |
| build | `windows-release` preset |
| マシン | Intel Core i7-12700KF（20 論理コア）、RAM 64 GB、NVMe SSD、Windows 11（26300）、電源プランは「バランス」 |
| 層 | `sudachi_lexicon`（622,165 エントリ、79,994,438 バイト）、`technical_terms_lexicon`（14 エントリ、8,696 バイト） |
| `sudachi_lexicon` の SHA256 | `5456ac3a5ceaf22d2f13b246a01de765cb690453a6a804405a5bff025d33829a` |
| `technical_terms_lexicon` の SHA256 | `6314615081d1f2534d59af35e8fa93a2cb29eaba8bce888c31a310ab6f5e46c1` |
| キー | `bench/data/kana_kanji_eval.jsonl` の 236 件の読みから、`CommonPrefixSearch` 用 1,631 個、`PredictiveSearch` 用 1,319 個 |
| 回数 | ロードは 50 回、検索は時間を取らない 1 周の後に 20 周。これを別プロセスで 5 回 |

VM を止め、ビルドが動いていないことを確かめてから、1 本ずつ直列に流した。それ以外の負荷の有無は確かめていない。後で、別の作業が CPU を 4〜5 コア分使っている間に 2 回測ったときは、ロードの p95 が 3.28 ms、一致のあったキーだけの `PredictiveSearch` の p95 が 0.095 ms で、予算内のままだった。

## 手順

```powershell
azookey_dictionary_bench.exe --dict-dir <同梱辞書のディレクトリ>
```

キーの切り出し方と、常駐量の数え方は spec §15.9 が定める。

## 限界

- 1 台のマシンでの値で、性能の低い PC では測っていない。
- ロードは OS のファイルキャッシュに載った状態である。PC を起動した直後の値ではない。
- 検索の時間は索引の探索だけで、見つかった語のエントリを読む時間を含まない（spec の「trie 単体」に合わせた）。
