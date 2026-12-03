# 週次監査の repo 固有追加項目と管制塔改善パイロットの経緯

- 種別: 決定記録
- 日付: 2026-12-03
- 関連 Issue: DEV-1890、DEV-1869、DEV-2291
- 結論の正典: [`linear-conventions.md`](../linear-conventions.md) §13
- 移設元: `docs/linear-conventions.md` §13 の「週次監査の repo 固有追加項目」の各節と「管制塔改善パイロット」の節（commit `61c9b918` 時点）。原文をそのまま移設した

## 採否

- 監査項目のうち共有コアが持つもの（共有コア 0.11、DEV-1869）は、§13 から除いた。spec-first の 4 項目、保留理由の失効、Linear と main の突合は共有コア §11 が持つ。アーカイブ衛生は共有コア §3.2-9 と `dolquis/agent-ops` の `scripts/linear-audit.py` の check 11、`agent:codex-impl` と人間ゲートの同居は共有コア §9 と check 12、「親 Done への巻き込み一括 Done 検出」の 1・3・4 項目めは check 13・14 が持つ。check 14 が見るのは親子の組で、親子でない関連 Issue の一括 Done は対象にしない。
- 「親 Done への巻き込み一括 Done 検出」の 2 項目め（未完了のまま維持すると書いた直後の無記録 Done）は、共有コアにも repo の Delta にも項目を置かない。共有コア §11 の「Done なのに検証ノート欠落」と check 14 で拾う。
- 管制塔改善パイロットの 1・4 は共有コア §12・§3.2 が持つ。5 は、tracking が Codex の Candidate Queue に現れた場合の点検を共有コア §11 が持つ。`type:tracking` への `agent:codex-*` の付与そのものの禁止は共有コアに無いので、改訂後の §13 に 1 行残す。
- パイロットの 2（Project Status の判定基準）、3（Milestone 運用）、6（マージ済み In Review の滞留監査）、7（対応表の状態列廃止）は、repo の規則として残さない。2 の停止理由と再開条件は共有コア §3.2-7 が持つ。3 は起票時の Milestone 設定が守られていなかった。6 は `Merged` の状態と `linear-audit.py` の check 1・2 が代替する（24 時間という目標値は引き継がない）。7 は本 repo に対応表の文書が無い。
- パイロットの 8（Maintenance exception）は、§13「Issue の無い PR（保守の例外）」として残し、ブランチ名規約と PR テンプレートの欄との関係を加える。

## 移設した原文

本文中の `§` は、移設元の `docs/linear-conventions.md` の節を指す。

### 週次監査の repo 固有追加項目（spec-first 分業の担保）

共有コア §11 の週次 control tower audit チェックリストに加えて、本 repo では設計（`agent:claude-design`）/ 実装（`agent:codex-impl`）分業（§2 / §7.1）の spec-first 規律を次の項目で点検する:

- [ ] `agent:codex-impl` のフィーチャー（`kind:feature`。Phase 4 完了までは旧 `Feature` / `enhancement` も対象）が、対応する `docs/*-spec.md` 節（または roadmap の該当 M 節）で当該サブ課題の難所（IPC payload / JSON schema・境界値・アルゴリズム・責務境界）を確定する前に In Progress 以降へ入っていないか（未着手の課題だけでなく、既に In Progress の課題も対象）。spec が未確定のまま実装着手していないか。
- [ ] 専用 `agent:claude-design` 課題を持たないフィーチャーでも、tracking / 比較レポート / roadmap 節 / `docs/*-spec.md` のいずれかで難所が上流確定され、実装課題からアンカー参照されているか。
- [ ] 波（wave）分割されたフィーチャー（例 M62-A/B/C/D、モデルライフサイクル A〜D）で、先行波の spec だけが書かれ後続波が未確定のまま実装着手していないか（just-in-time spec が波ごとに守られているか）。
- [ ] ユーザーから見える既定の挙動を新たに決める `kind:bug`（既存仕様からの逸脱を直すのではなく、未定義だった既定値・状態遷移を確定する修正）が、対応する `docs/*-spec.md` 節を確定する前に In Progress 以降へ入っていないか。`kind:feature` と同じ spec-first 規律の対象とする。

この点検は「難しい仕様を実装時に codex が雰囲気で決める」状態を構造的に防ぐためのもの。カテゴリラベルが `kind:bug` でも、決めるものが既定値や状態遷移であれば実質は仕様策定であり、同じ規律が要る（例 DEV-738: composition 中の OEM 記号キーの既定字種と状態遷移は起票時点で未定義で、`docs/tsf-deep-integration-spec.md` §3.5 が新設されるまで正典が無かった）。設計/実装分業は共有コア（§2 / §7.1）に属するため、本追加項目は origin（`dolquis/agent-ops`）での共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 週次監査の repo 固有追加項目（アーカイブ衛生）

共有コア §11 に加えて、本 repo では次を点検する:

- [ ] 未完了（Backlog / Todo / In Progress / In Review）のままアーカイブされた Issue がない（アーカイブは Done / Canceled / Duplicate に限る。検出したら復帰または Canceled / Duplicate として明示クローズする）

アーカイブされた課題は通常のビュー・Cycle・Project 集計から消えるため、未完了のままアーカイブすると「Linear が状態の正典」という管制塔の前提が崩れる（DEV-663 で検出された再発防止項目）。本項目も共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 週次監査の repo 固有追加項目（保留理由の失効検出）

共有コア §11 に加えて、本 repo では次を点検する:

- [ ] 「前提となる仕組みが無い」ことを理由に In Review / Todo で保留されている Issue のうち、その仕組みを用意する Issue が既に Done になっているものがないか
- [ ] テストギャップ・CI ギャップを解消する Issue を Done にするとき、そのギャップを保留理由に挙げている Issue を逆参照して判定をやり直したか

検証メモは書いた時点の前提を固定するが、その前提は他 Issue の着地で失効しうる。失効しても検証メモは自動更新されないため、保留が惰性で続く。DEV-543 は「CI に pin モデルの実ロードジョブが無い」ことを Done 保留の理由にしていたが、この前提は DEV-547（当該 CI ジョブの追加）の着地時点で失効していた。にもかかわらずメモは更新されず、9 日間 In Review に留まった。ギャップ解消側の Issue には必ず「そのギャップを理由に保留されている Issue」が存在するため、Done 遷移時の逆参照を規律として持つ。本項目も共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 週次監査の repo 固有追加項目（実装課題と人間ゲートの分離）

共有コア §11 に加えて、本 repo では次を点検する:

- [ ] `agent:codex-impl` の実装 Issue に `gate:human-required` が同居していないか（分離テスト §7.1.1 に該当するなら `Human Gate: …` へ分割し、実装側からラベルを外す）

共有コア §11 の分割漏れ検出は `agent:claude-*` との同居のみを見ており、`agent:codex-impl` との同居を拾わない。しかし §7.1.1 の分離テストは担当エージェントではなく**人間作業の性質**（実機・実データ計測など）で分割要否を決めるため、実装 Issue でも同じ規律が要る。むしろ実装 Issue のほうが PR マージを伴うぶん、§7.1.3 が挙げる事故（マージで Issue が Done 化し未達の人間ゲートを飛び越える）に近い。

2026-08-10 の点検では 6 件（DEV-91 / 178 / 181 / 217 / 443 / 444）が該当し、いずれも本文に「実機 Win11 確認」を明記したまま `agent:codex-impl` と同居していた。分割して DEV-757〜762 を新設し、実装側からラベルを外した。本項目も共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 週次監査の repo 固有追加項目（親 Done への巻き込み一括 Done 検出）

共有コア §11 に加えて、本 repo では次を点検する:

- [ ] 親 Issue を Done にした前後の短い時間帯（目安 5 分以内）に、子 / 関連 Issue が複数まとめて Done へ遷移していないか。該当する場合、各 Issue が個別の検証メモまたは対応 PR を持つか
- [ ] 直前のコメントが「未完了のまま維持する」「別課題で追跡する」と明記した Issue が、その直後に無記録で Done 化されていないか
- [ ] `startedAt` が null（In Progress を一度も経ていない）まま Backlog / Todo から直接 Done になった `type:implementation` Issue がないか
- [ ] **子 Issue を Done にした直後（目安 1 分以内）に、その親 Issue も無記録で Done へ遷移していないか**（automation 起因の逆方向の巻き込み。下記）

共有コア §11 の「Done なのに検証ノート欠落」は Issue を単体で見るため、一括誤 Done の**同時性**を拾えない。
検証メモが 1 件でも付いていれば個別チェックは通過してしまい、同じバッチで巻き込まれた無記録の兄弟 Issue が残る。

2026-08-16 の点検では DEV-767（`gate:human-required`）と DEV-768 が、親 DEV-674 の Done 遷移と同一秒（`14:12:49`）に無記録で Done 化されていた（DEV-772）。
DEV-674 の検証メモ自身が「DEV-767 は未完了のまま維持します」と明記した直後の遷移であり、コメント本文と状態遷移が食い違っていた。
その後の調査で DEV-768 の変更は `origin/main` に存在しないことが確認され、両者とも Todo へ差し戻した。
同種の一括誤 Done は 2026-06-11 にも発生しており（DEV-124 派生 8 件）、DEV-15 の再発防止策だけでは検出できていない。

3 項目目の `startedAt` 検査は、遷移時刻に頼らず単体で判定できる補助線として持つ。
`type:implementation` の Issue が実装フェーズを経ずに完了することは通常なく、巻き込み Done の機械的な指標になる。

4 項目目は**逆方向の巻き込み**を拾う。
1〜3 項目目はいずれも「親を Done にして子が巻き込まれる」向きを前提としており、**子の完了が親を自動 Done 化する**経路を検出できない。
これは人間やエージェントの操作ミスではなく Linear 側の自動遷移であり、操作者に自覚がないぶん記録が残らない。

2026-08-21 に DEV-555 で観測した。
唯一の子である DEV-765 を Done にした 375 ms 後に、親の DEV-555 が Done へ遷移している。
DEV-555 は pipe DACL の AppContainer capability ACE を扱う未解決の `kind:bug` で、検証メモも無かった。
Todo へ差し戻し、経緯を当該 Issue へ記録した。

この向きは、子を 1 件しか持たない親で特に起きやすい。
最後の子を閉じた瞬間が親の自動完了条件を満たすためである。
検出は 1〜3 項目目と同じく遷移時刻の近接で行うが、**親子関係の向きを逆に見る**点だけが違う。

以上 4 項目も共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 週次監査の repo 固有追加項目（Linear の状態と main の実体の突合）

共有コア §11 に加えて、本 repo では次を点検する:

- [ ] **方向 A（Done だが成果物が main に無い）** 直近サイクルで Done へ遷移した `type:implementation` Issue について、本文の受け入れ条件が名指しするファイル / ジョブ / フラグが `origin/main` に実在するか。`startedAt` が null のまま Done になった Issue は重点対象とする（既存の一括誤 Done 検出と同じ signal を使い回せる）
- [ ] **方向 B（成果物はあるが課題が開いたまま）** 未 Done の実装 Issue のうち、本文の「現象」が現行 `origin/main` で再現しないもの（対応するテストが存在する、当該コードが書き換わっているなど）がないか
- [ ] 検出時の扱い: 方向 A は元 Issue を復帰させず**新規 Issue として再起票**し、元 Issue を related で参照する（Done の履歴を書き換えない）。方向 B は検証メモを添えて Done / Canceled へ遷移させる
- [ ] 点検はサンプリングでよく、全 Done Issue の全数確認は求めない（監査コストが実装コストを超えないこと）

既存の点検項目はいずれも Linear の中だけを見ており、Issue の記述と repo の実体が一致しているかを問わない。
検証メモ欠落の検出（共有コア §11 および DEV-772）が見るのはメモの有無であって、メモが指す成果物の実在ではない。
アーカイブ衛生と一括誤 Done 検出が見るのは status と遷移時刻であり、これも repo を参照しない。
そのため、Done の記録が残ったまま成果物だけが存在しない状態は、どの項目にもかからずに残り続ける。

方向 A は 2026-08-21 の洗い出しで 3 件見つかっており、単発の事故ではない。
DEV-471（`CI: pre-commit 一式の独立品質ゲート（quality.yml）`、Priority High）は 2026-07-05 の作成から約 2 時間後に Done となり、`startedAt` は null のままだった。
洗い出しの時点で `.github/workflows/quality.yml` は存在せず、CI に pre-commit / gitleaks の実行も 1 件も無かった。
High 優先度の CI 秘密走査が約 1 か月半のあいだ誰にも所有されないまま放置され、DEV-827 として再起票して初めて追跡対象へ戻った（その後、pre-commit は `windows.yml` の `quality` ジョブ、gitleaks は `secret-scan.yml` として入った）。
DEV-473（`bench: --json 出力と p95/p99 回帰検知`）は Done かつ archived だったが、洗い出しの時点で `bench/live_bench.cpp` / `bench/zenzai_bench.cpp` に `--json` / `--output` が無く、DEV-829 として再起票した。
このずれ自体は DEV-604 が 2026-07-20 の時点で本文に記録していたが、監査の定型点検に無いため tracking Issue の本文に留まっていた。
DEV-469（`CI: sanitizer プリセット（ASan/UBSan）と nightly 実行`）も同様に Done / archived で成果物が無く、DEV-606 が follow-up として起票し直してから実装が入っている（PR #233）。

方向 B は、既に直っている Issue が Todo に残って triage のたびに再評価コストを払う状態を指す。
DEV-72（`LearningStore: reading に raw tab を含むと Save でフィールド境界が壊れる`）が実例で、`learning/src/LearningStore.cpp` の `EscapeTsvField` / `UnescapeTsvField` / `SplitKey` によりエスケープ済み形式が実装され、`learning/tests/learning_test.cpp` が reading への tab / backslash 混入の往復と旧形式からの移行まで検証している。
方向 A ほど害は大きくないが、放置すると Todo が「着手すべき作業」の一覧として信用できなくなる。

以上 2 方向も共有コア §11 への昇格候補とし、昇格までは本 Delta を暫定の正典とする。

### 管制塔改善パイロット（暫定運用規則、2026-08-08〜）

「Linear 開発モデル改善提案（2026-08-03）」のレビューで採用した規則を、本 repo と
`dolquis/QC_Compass` の 2 repo で先行運用する。4 週間の検証後、実証された規則のみ
共有コア 0.6 として origin（`dolquis/agent-ops`）へ昇格させる。昇格までは本 Delta を暫定の正典とする。

1. **動的状態は Status Update へ** — Current focus / Next AI Tasks / Next checkpoint / Health は
   Project description に書かず、週次の Project Status Update に記録する。description は静的な
   運用契約（責務・Human Gate 分類・正典リンク・Stage map）のみを持つ。
2. **Project Status の判定基準** — 非 tracking の Issue が実際に In Progress（または今週開始予定）の
   ときのみ Project を In Progress とする。停止中は Planned へ戻し、最新 Status Update に停止理由と
   再開条件を書く。
3. **Milestone 運用** — active stage と next stage の Milestone を維持し、design / implementation Issue は
   起票時に Milestone を設定する（Ready 条件に追加）。tracking の進捗計算は子 Issue で行う。
   期限（target date / due date）は実際に判定・実行する日にだけ設定し、超過したまま放置しない
   （再設定するか撤去し、理由を Status Update に書く）。
4. **Cycle 規律** — `type:tracking` と、今週実行しない `gate:human-required` Issue は Cycle に入れない。
5. **ラベル整合** — `type:tracking` に `agent:codex-*` を付けない（tracking の agent は
   `claude-design` / `claude-review`、またはなし）。
6. **merged + In Review の滞留監査** — 週次監査で「関連 PR がマージ済みなのに In Review のままの
   非ゲート Issue」を列挙し、検証メモ記入 → Done 遷移で 24 時間以内に解消する。
   自動 Done への変更は行わない（§7.1.3 の維持が前提）。
7. **対応表の状態列廃止** — GitHub ↔ Linear Mapping 文書へ動的状態（Issue 状態・PR マージ状態・
   Issue / PR 一覧）を手動転記しない。規約と例外の記録のみを置く。スナップショットが必要なら
   Linear / GitHub API からの生成物とする（生成物を手編集しない）。
8. **Maintenance exception** — Dependabot / 軽微な CI・docs 保守 / 緊急対応 / ユーザー明示の単発保守は
   Linear Issue なしの PR を許可し、PR 本文に区分・理由・製品挙動への影響・後追い起票の要否を
   記録する。製品挙動・仕様・Human Gate に影響する場合は後追いで起票する。

週次監査の追加点検項目（監査 CLI 導入までは手動）: merged + In Review 24 時間超の非ゲート件数 /
tracking + `agent:codex-*` 件数 / `agent:claude-*` + `gate:human-required` 同居件数 /
description 内の期限切れ checkpoint・Done 済み Next task 件数。いずれも 0 を目標とする。
