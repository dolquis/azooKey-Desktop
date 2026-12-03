# AGENTS.md instructions

原則として日本語で回答してください。

## 最優先の安全規則

- ユーザーの未コミット変更を勝手に戻さない。同じファイルで交差する場合は差分を確認し、最小限の編集にする。
- 作業開始時、進捗確認時、PR 前に `git status -sb` を確認する。remote の進捗・PR のマージ判定・レビュー base の確定前には `git fetch origin` を行い、`main` と `origin/main`、作業ブランチと `origin/main` の差を切替なしで確認する。同じ取得済み snapshot 内のローカル検証では繰り返さず、別作業からの再開や remote 更新の通知後は再取得する。
- secret、credential、token、`.env` を編集、検索 index 化、commit しない。生成物、DB / cache、検索 index は手編集・commit せず、許可されたツールの通常実行による生成・更新と区別する。CodeGraph の新規 index 作成はユーザー判断とする。ローカル設定はユーザーが依頼した範囲で整備できるが、commit 対象にしない。
- `main` へ直接 push しない。新規 PR は Draft とし、通常は `dolquis/<repository-name>` の `main` 向けに作成する。base / head の repository と branch、compare 範囲を確認し、同じ head の PR を重複作成しない。
- フォーク元や upstream への PR、`legacy/` の変更は、実行前にユーザーへ確認する。
- 実機確認、管理者権限、署名などの Human Gate を CI の成功で代替しない。
- TIP 登録は人間が実行する。例外として、checkpoint で復元できる検証専用の Hyper-V VM 内に限り、エージェントが開発登録を実行してよい。条件と範囲は `docs/handoff/hyper-v-tip-verification.md`「エージェントへの委任」に従い、その結果を Human Gate の合格とみなさない。

## 対象と正典

- 開発対象は Windows 版 azooKey-Desktop。主な保守領域は `tsf-tip/`、`inference-host/`、`core/`、`ipc/`、`learning/`、`settings/`。
- `legacy/` は macOS / Swift の参照資産であり、Windows 版の仕様判断には `docs/*-spec.md` を優先する。
- 状態、進捗、優先度、担当、サイクル、課題追跡の正典は Linear（workspace `dolquis` / team `Dev`）。GitHub Issues は mirror とする。
- 機能仕様の正典は対応する `docs/*-spec.md`、マイルストーン定義、依存関係、受け入れ条件の定義、リスクは `plans/windows-port-roadmap.md`、ビルドとテストの標準手順は `README.md`、テスト一覧は `docs/test-inventory.md`、停止時の切り分けは `docs/debugging.md` とする。
- Linear のラベル、状態遷移、GitHub 連携、週次監査は `docs/linear-conventions.md` を参照する。repo 固有差分は同文書の Project Delta に置く。
- ルートの README、AGENTS、CLAUDE を変更するときは `azookey-doc-governance` を使う。`docs/` と `plans/` では各ディレクトリの `AGENTS.md` に従う。

## 調査と実装

- 不明点が結果を大きく変える場合は確認する。軽微な判断は既存実装、仕様、リポジトリの慣習に従う。
- 確認前に依頼、承認済み会話、Issue、spec、ADR、既存契約を照合する。外部挙動、schema、受入条件を変える未決事項は具体案と影響を示して確認し、回答に依存しない作業は進める。契約内の実装や仕様へ戻す修正は根拠を示して続行する。
- 承認済み範囲の調査・実装・検証と変更起因の修正は継続する。確認待ちや権限拒否では該当操作だけを保留し、独立した作業を進める。拒否された操作を別ツールや経路で迂回しない。
- 非自明な変更では、編集前にスコープ、予定ファイル、検証方法、主なリスクを短く整理する。
- 最小差分を基本とし、無関係なリファクタリング、整形、rename、メタデータ更新を混ぜない。
- 文字列検索・局所編集は Read / Edit / `rg` を使う。symbol の宣言・実装・参照・診断・rename・削除は、Serena が利用可能で有効な場合に優先し、軽微な検索だけのために初期化しない。
- `.codegraph/` があり CodeGraph が利用可能で、構造や影響範囲が不明なら先に使う。結果は実ファイルとテストで確認する。
- Serena を使う場合は初回に `initial_instructions` → `get_current_config` で対象の絶対パス・言語を確認する。未表示なら利用可能なツール探索で確認し、使えない場合は `rg`・実ファイル・関連テストで代替する。一時 worktree / checkout は登録しない。
- Context-Mode が利用可能で有効なら大量の文書・検索結果・diff・ログの整理に使う。利用不能なら範囲を絞った実ファイル・diff の確認へ切り替える。要約だけで完了を判断せず、重要箇所は実ファイル、最新 diff、関連テストで確認する。
- 公開 API、schema、永続化、認証、権限、安全設計、データ削除、課金、通知、外部連携では、構造と参照元と関連文書を確認してから変更する。
- GitHub 操作は各ハーネスで利用可能な GitHub 連携を優先し、必要に応じて `gh` CLI を使う。

対象 checkout の識別と出力の絞り方は `docs/handoff/agent-tooling-setup.md` に従う。

## ローカルサブエージェント

ローカル分担の共通規約は `docs/linear-conventions.md` §2.1 が正典である。azooKey の agent 定義への対応（分割レベル、touched path からの route、snapshot 契約、返却形式、分担例）は `docs/handoff/agent-orchestration.md` が持ち、agent の所有と権限はそこから `.claude/agents/MANIFEST.md` へ辿る。Claude Code 固有の使い分けは `CLAUDE.md`「サブエージェントの使い分け」が持つ。

## セルフレビューと PR

- リポジトリ内ファイルを変更したら、利用可能な場合は、最終報告、stage、commit、push、PR 作成または更新の前に `pre-pr-self-review` を使う。
- 同一の差分・base・検証条件に対するレビューとテスト結果は再利用し、編集や条件変更があれば影響範囲を再確認する。レビューの深さは変更のリスクに合わせ、判断基準と利用不能時の代替は `docs/handoff/agent-orchestration.md`「分割レベル」と「parent-only fallback」に従う。
- Skill の利用可否にかかわらず、レビュー範囲は通常 `origin/main` との merge-base から作業ツリーまでとし、未追跡ファイルも確認する。既存 PR やユーザーが別 base を指定した場合はそれに従う。
- push または PR 更新前に全差分を内容まで確認し、debug 用コード、生成物、secret の混入と必要な build / test / lint の結果を点検する。
- 変更起因または変更範囲内の問題は修正して検証を再実行する。無関係な既存問題は勝手に直さず、必要なら Linear へ記録する。
- 実行できなかった検証、失敗、既存失敗は、理由と影響範囲を最終報告と PR 本文に記載する。
- 新規 PR は利用可能な場合は `create-draft-pr` を使う。使えない場合も同じ head の既存 PR、base / head の repository と branch、compare 範囲を確認し、`gh pr create` では `--repo dolquis/<repository-name> --base main --head <branch-name> --draft` を明示する。
- 通常のマージ方法はノーマルマージとする。Ready 状態の既存 PR を無理に Draft へ戻さない。

## Linear とレビュー指摘

- 管制塔に委任されたローカル Codex の実行は、その指示に従い branch・commit・PR・Linear を操作しない。
- 当該作業で修正しないレビューまたは監査の問題は、Linear の該当 Project に起票し、file / symbol、現象、影響、推奨修正、Priority、`repo:*`、`area:*`、担当 `agent:*` を記録する。人間専任課題では `gate:human-required` を付け、`agent:*` を省略できる。
- ブランチ名は `dolquis/dev-<番号>-<slug>` とする。Draft PR 作成時に Linear を In Review、マージ時に Merged とし、検証メモを記載してから Done にする（Merged を省略できる条件は `docs/linear-conventions.md` §13）。
- PR 本文から対応する DEV 課題と GitHub mirror を相互参照する。Human Gate や検証メモ待ちの課題には `Fixes` を使わない。
- Codex Cloud の assign、delegate、mention は、人間の明示許可なしに行わない。

## Skill の配置

- Claude Code は `.claude/skills/`、Codex は `.agents/skills/` を読む。同名 Skill が複数表示されたら配置先を確認し、この repo の作業には repo 内の版を選ぶ。repo 内に無ければ global 配置を使う。共有 Skill は `dolquis/agent-ops` を正典とし、product repo では直接改訂せずベンダリングする。
- 両ツリーは本文と `references/` を同期し、ハーネス固有 frontmatter だけ差異を許す。`doc-coauthoring` などの Claude 専用 Skill は `.claude/skills/` のみに置く。
- Claude Code 専用の path 別規則は `.claude/rules/` に置く。Codex は起動時に repo ルートから作業ディレクトリまでの `AGENTS.md` を読む。そこから下位ディレクトリを編集するときは、対象パス上の指示ファイルも確認する。rules は `AGENTS.md` と各ディレクトリの規則への入口に留め、本文を再掲しない。
- Skill の区分、origin、取り込み revision は `.claude/skills/MANIFEST.md` が正典。repo 固有 Skill の routing 表は `scripts/check_skill_references.py` が実体と突合する。
- ベンダリングした共有 Skill の本文・`references/` と、`scripts/docs-lint.py`、`scripts/check_agent_instruction_size.py`、`.claude/hooks/git-push-guard.py`、`.claude/hooks/agent-readonly-guard.py`、`scripts/check_agent_definitions.py`、`.claude/hooks/subagent-snapshot.py`、`.codex/hooks/post-edit-docs-lint.py`、それらのテスト、`.claude/hooks/post-edit-docs-lint.py` をこの repo で編集しない。repo 側の編集は silent fork になる。変更は origin で行い配布し直す。`.docs-lint.toml`、`.docs-lint-baseline.json`、`scripts/check_agent_definitions.toml` はこの repo が持つ。
