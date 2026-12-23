---
kind: policy
canonical_for: ["第三者資産 attribution と採用手順、ビルドツールの利用条件"]
---

# ライセンス・第三者資産 attribution 規約

azooKey-Desktop（Windows 版）へ第三者由来のデータ・コードを同梱する際の attribution
規約。集約表記の実体はルート [`THIRD_PARTY_LICENSES`](../THIRD_PARTY_LICENSES)、本書は
その**運用規約の正典**である。

## 適用範囲

- 対象: 保守対象の Windows 実装ツリー（`core/` `ipc/` `tsf-tip/` `inference-host/`
  `learning/` `settings/` `bench/` `scripts/` など）が**再配布**する資産。
- 対象: 利用者が上流から取得して手元で変換するモデル（下記「取得して手元で変換するモデル」）。
- 対象外: `legacy/`（未保守の macOS 実装・参照資産）。
- 対象外: リポジトリ同梱のエージェントツール（`.claude/skills/` `.agents/skills/`）。
  このうち**第三者（外部）由来は `.claude/skills/doc-coauthoring` のみ**で、同ディレクトリ
  in-place の `NOTICE.md` / `LICENSE`（Apache-2.0 © Anthropic, PBC）を出典として保持する
  （バイパス禁止）。他のスキル（`tsf-tip-development` `tsf-ipc-protocol` 等の repo ネイティブ、
  および `japanese-tech-writing` `argument-gap-edit` `japanese-doc-workflow` 等 本組織
  `dolquis/agent-ops` を origin とする共有スキルのベンダリングコピー）は本プロジェクト自身の
  ものであり、第三者ライセンス義務を持たないため集約対象外とする。
- ビルド時のみ取得しソースツリーへ含めない依存（`FetchContent` の llama.cpp /
  GoogleTest 等）は「未同梱」として `THIRD_PARTY_LICENSES` に区別して記載する。
  配布物（base MSI）への同梱段階の再配布 attribution は
  [`sideload-packaging-spec.md`](sideload-packaging-spec.md) が扱う。
- ビルド時のみの依存のうち、ライセンスとは別に利用条件への同意を要するものは
  「ビルドツールの利用条件」で扱う。

### 取得して手元で変換するモデル

利用者が上流から取得し、自分の端末で変換するモデルは、再配布する資産と区別する。
上流の出典、固定 revision、ライセンス、著作権表記、派生元と変換手順への参照を `THIRD_PARTY_LICENSES` に記録する。

`sbintuitions/modernbert-ja-70m` については、上流の MIT（Copyright (c) 2025 SB Intuitions）と、
tokenizer と語彙が `sbintuitions/sarashina2-13b` に由来することを記す。
重み、tokenizer、変換・量子化したモデルは同梱・配布・再ホストしない。配布を検討する場合は、
新たな Human Gate で学習データの来歴、tokenizer の利用条件、配布時の帰属を確認し、配布の可否を判断する。

## 三層 attribution モデル

第三者資産（特に派生・再ポートしたデータ）は、次の三層で出典を保持する。

1. **ファイルヘッダ**: 同梱ファイル先頭に「由来元 + ライセンス + `THIRD_PARTY_LICENSES`
   への参照」を記す。機械可読形式（JSON / YAML / TSV）はコメント行、または隣接する
   `*.license` ファイル・ヘッダ行で表現する。
2. **集約ファイル**: ルート `THIRD_PARTY_LICENSES` に資産ごとの節を追加し、SPDX 識別子・
   原著作権表記・全文（必要なライセンス）・格納パス・派生の有無を集約する。
3. **再生成注記**: 原典から変換・再ポートしたデータは「原典 + 変換手順（スクリプトまたは
   手順書）」を残し、逐語コピーでないことと再現方法を明示する。

## データ採用ワークフロー

1. 採用可否を判定する（ライセンス互換性・配布条項・来歴の明確さ）。
   MIT / Apache-2.0 / BSD-2-Clause / BSD-3-Clause / CC0 / CC-BY-2.0（FR） / CC-BY-3.0 / CC-BY-4.0 / 権利主張なし（PD 相当）は同梱可、
   コピーレフト・来歴不透明は不可（`plans/windows-port-roadmap.md` の配布ガード方針に整合）。
2. データを azooKey 形式へ再ポートする（逐語コピーせず、原典準拠で変換）。
3. 三層 attribution を付す（上記）。
4. `THIRD_PARTY_LICENSES` の該当節・追記テンプレートに沿って追記する。
5. 配布ガードに載せる。静的辞書層は release workflow が MSI 構築前に
   `dictbuild/check_bundle.py` で、帰属欠落と同梱不可の pack の混入を検査する
   （`docs/auto-word-registration-spec.md` §14.10）。

変換モデル zenz の出力を特徴量として学習に使ったモデルは、zenz の派生物とせず、使った zenz の版と用途を来歴と `THIRD_PARTY_LICENSES` に書く。

## ライセンス別の要点

- **BSD-3-Clause（Mozc 由来 `symbol.tsv` / `emoji_data.tsv`、© Google）**: 原著作権表記と
  第 3 条項（名前による推奨・保証の禁止）を含む全文を保持する。派生データにも表記を継承する。
- **BSD-2-Clause（japanese-usage-dictionary 由来の同音異義語の注記）**: 原著作権表記と全文を保持し、派生データにも表記を
  継承する。採用例: DEV-2034（`docs/homophone-notes-spec.md` §8）。
- **Unicode License v3（CLDR）**: CLDR データ条項に従い、出典バージョンと Unicode 表記を保持する。
- **CC-BY-3.0（Google Books Ngram の頻度。英単語辞書 `english-words.tsv` の頻度源）**:
  Creative Commons Attribution 3.0 Unported。CC-BY-4.0 と同じく帰属表示を条件に再配布・改変を
  認めるが、4.0 と条文が異なる（3.0 §4(b) は帰属の掲示を求め、§5 は保証の否認、§6 は責任の制限を
  定める）ため、4.0 の全文では代替できない。
  - 帰属表示: 原著作者（Google）、作品名（Google Books Ngram Viewer / Google Books Ngram Dataset）、
    入手元 URI、ライセンスへの参照（URI または全文）、改変の旨を `THIRD_PARTY_LICENSES` に記す。
    派生した頻度値を含むデータファイルのヘッダにも出典とライセンスを記す。
  - 全文: `dictbuild/notices/CC-BY-3.0.txt` に置き、配布物へ同梱する。
  - 頻度の集計値は元データの改変（Adaptation）として扱い、元データを逐語では再配布しない。
  - 採用例: 英単語辞書の出典決定（DEV-1594）。
- **CC-BY-2.0（FR）（Tatoeba の日本語文。Tiny Neural Reranker の学習コーパス）**:
  Creative Commons Attribution 2.0 France。帰属表示を条件に再配布・改変を認める。条文はフランス語で
  フランス法を準拠法とするフランス版であり、CC-BY-3.0 や 4.0 の全文では代替できない。
  SPDX の識別子が無いため `LicenseRef-CC-BY-2.0-FR` と書く。
  - 帰属表示: 原著作者（文の寄稿者の Tatoeba ユーザー名）、入手元 URI、ライセンスの URI または写し
    （§4(a)）、改変の旨を `THIRD_PARTY_LICENSES` と学習の receipt に記す。寄稿者は文の id との対で
    一覧ファイルに置き、`THIRD_PARTY_LICENSES` から参照する。
  - 全文: `reranker/training/notices/CC-BY-2.0-FR.txt` に置く。配布物には
    `THIRD_PARTY_LICENSES` に書くライセンスの URI で条件を伝える。
  - 文の抜粋と読みの付与、モデルの学習は改変として扱い、文を逐語のコーパスとしては再配布しない。
  - 版: 取得元の export は URL に版が無いため、取得日と SHA-256 で固定する。
  - 採用例: Tiny Neural Reranker の学習コーパス（DEV-2153、DEV-2228）。
- **Apache-2.0（SudachiDict）**: `NOTICE` の継承が必要。内包 UniDic（BSD-3-Clause）の
  ライセンス連鎖も併記する。standalone NEologd は同梱せず別 DL pack とする方針
  （`plans/windows-port-roadmap.md` M53）。
- **Public Domain Mark 1.0（NDL Ngram Data の出現回数。`sudachi_lexicon` の語コストの補正）**: 国立国会図書館が
  権利主張なしで公開する雑誌資料の n-gram 頻度である。SPDX の識別子が無いため `LicenseRef-PDM-1.0` と書く。
  - 配布元の利用のお願いに従い、加工したことを記す、国立国会図書館が加工したかのような書き方をしない、
    データが自由に二次利用できる旨の表記を保つ。出典は `dictbuild/sources/ndl_magazine_frequency.tsv` の
    ヘッダ、`THIRD_PARTY_LICENSES`、辞書の `ThirdPartyNotices.txt` に置く。
  - 前処理の置き換え表 `ngram_analyzer.json`（ndl-lab/ndlngramviewer_v1、CC-BY-4.0）と n-gram の元データは
    リポジトリにも配布物にも入れず、URL と SHA256 で固定する。
  - 採用例: 名詞の語コストの補正（`docs/lattice-conversion-spec.md` §8.6）。

## ビルドツールの利用条件

配布物へ同梱しないビルドツールのうち、ライセンスとは別に利用条件への同意を要するものを記録する。
ライセンス表記は他のビルド時のみの依存と同じく `THIRD_PARTY_LICENSES` に置き、本節は同意の
記録場所と条件だけを持つ。本節は [`sideload-packaging-spec.md`](sideload-packaging-spec.md) §4.1 と
[`pkg/msi/README.md`](../pkg/msi/README.md) から参照される。

- **WiX Toolset（`WixToolset.Sdk`、MSI ビルド専用）**: ソースコードのライセンスは MS-RL。
  nuget.org が配布するバイナリには Open Source Maintenance Fee（OSMF）EULA が適用され、
  WiX 7 は同意を示さないビルドを `WIX7015` で拒否する。同意は `pkg/msi/azooKey.wixproj` の
  `AcceptEula` に EULA ID で記録する。
  - 料金は、WiX を収益活動に使い、かつ年間総収入が US$10,000 以上の利用者に課される。
    どちらかを満たさない利用者には課されない。該当するかどうかの判定と支払いは、同意の主体である
    dolquis が行う。fork して MSI をビルドする利用者は、自身の条件で同じ判定を行う。
  - WiX のメジャー版を上げるときは、<https://docs.firegiant.com/wix/osmf/> で EULA ID と条件を
    確認し直す。
  - `pkg/msi/Package.wxs` は WiX 拡張の custom action を使わないため、MSI に WiX のコードは入らない。
    WiX 拡張（`WixToolset.*.wixext`）を追加してその custom action を MSI へ含める場合は、
    `THIRD_PARTY_LICENSES` の記載を MS-RL に従う再配布 attribution へ改める。

## 正典の対応

| 対象 | 正典 |
| -- | -- |
| 集約 attribution の実体 | ルート `THIRD_PARTY_LICENSES` |
| attribution 運用規約（本書） | `docs/licensing-policy.md` |
| 取得して手元で変換するモデルの扱い | `docs/licensing-policy.md`「取得して手元で変換するモデル」 |
| ビルドツールの利用条件と同意の記録場所 | `docs/licensing-policy.md`「ビルドツールの利用条件」 |
| 評価データ（`bench/data/`）のライセンス宣言 | `docs/conversion-quality-benchmark-spec.md` §13 / §14（CC0 / PD / authored 限定） |
| 配布物への同梱・再配布 attribution | `docs/sideload-packaging-spec.md`（Phase 7） |
| Release 成果物の SBOM / provenance | `docs/sideload-packaging-spec.md` §4.4（**attribution の正典ではない**。下記注記） |
| M62-C/D・M53 の定義・受け入れ条件 | `plans/windows-port-roadmap.md` |
| 状態・進捗・課題トラッキング | Linear（team `Dev`） |

本書と `THIRD_PARTY_LICENSES` は、配布経路の spec（`docs/msix-packaging-spec.md` §1.6.2、
`docs/zenzai-gpu-route.md`「配布ライセンス」）から attribution の正典として参照される。

> **SBOM は attribution の代替ではない。** Release 成果物には SBOM（SPDX）が添付される
> （`docs/sideload-packaging-spec.md` §4.4）。syft の出力に、CMake の pin（ONNX Runtime の prebuilt を含む）、NuGet lock、
> 同梱 MSVC runtime のバージョンとハッシュを使ってビルド依存を補完する。
> 第三者資産の列挙とライセンス表記の正典は、本表のとおりルート `THIRD_PARTY_LICENSES`
> のままであり、SBOM の依存・ライセンス対応も同ファイルの `sbom` 注記から生成する。
> ビルド入力の宣言はバイナリの網羅解析ではない。再配布条件の確認も別途必要となる。
