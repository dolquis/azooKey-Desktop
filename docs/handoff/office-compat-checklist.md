---
kind: runbook
canonical_for: ["Office（Word / Excel / Outlook）の手動チェックリスト（O-01〜O-10）"]
---

# Office 手動チェックリスト

Word / Excel / Outlook で azooKey の入力が成立するかを、人が打鍵と目視で確かめるためのチェックリスト。
Office は UI Automation の信頼性が低いため、compat runner では自動化しない（[`../diagnostics-compat-spec.md`](../diagnostics-compat-spec.md) §13.2 の `manual`）。

- 本書は確認項目と、項目に固有の操作だけを持つ。結果の記録先と、対象外のアプリの扱いは同 spec §13.3.1 に従う。
- 実施する環境は開発機（`env:dev-machine`）とする。前提、登録、中止の条件、後始末は [`dev-machine-verification.md`](./dev-machine-verification.md) §4〜§6 に従う。
- 検証メモの環境欄は同 §7、様式は [`human-gate-batch-runbook.md`](./human-gate-batch-runbook.md) Part C に従う。

## 1. 準備

1. 検証 zip は Release 構成で作る。O-10 は Release 構成でだけ判定できる。
2. Word、Excel、Outlook のバージョンと表示スケールを控える。
3. 新しい空の文書、ブック、メールの下書きを使う。既存の文書や受信メールは開かない。下書きは送信せず、確認の後に破棄する。
4. 打鍵する文字列は `nihongo`（未確定「にほんご」、確定「日本語」）に固定する。O-07 だけは §3 の文字列を使う。任意の文章、実在の宛先、秘密情報は入力しない。

## 2. チェック項目

「対象」列のアプリごとに確かめる。

| ID | 対象 | チェック項目 | 期待 |
|---|---|---|---|
| O-01 | Word / Excel / Outlook | 本文（Word 段落 / Excel セル / Outlook 本文）で `nihongo`→Space→Enter | 「日本語」確定、文字化けなし |
| O-02 | Word / Excel / Outlook | 候補ウィンドウがキャレット付近に出る | キャレット下に出て、セル / 行移動に追従 |
| O-03 | Excel | セル編集（F2）と数式バーの双方で composition が成立 | 双方で確定できる |
| O-04 | Excel | 未確定中の矢印キーが preedit 内移動になる | preedit 内で動く（確定後はセル移動） |
| O-05 | Word | オートコレクト / オートフォーマットが composition を破壊しない | preedit 中は介入しない |
| O-06 | Outlook | 宛先（To / Cc）欄と本文の双方で入力できる | 双方で確定できる |
| O-07 | Word / Excel / Outlook | 絵文字 / サロゲートペア確定後の表示（C-007 相当） | 正しく表示される |
| O-08 | Word / Excel / Outlook | ESC で composition 破棄 / Backspace で 1 文字戻る（C-002 / C-003 相当） | preedit が消える / 1 文字戻る |
| O-09 | Word / Excel / Outlook | Host kill 中の入力（C-010 相当） | 固まらず DegradedSimple で継続 |
| O-10 | Word / Excel / Outlook | Release 既定で本文がログ / 成果物に残らない（[`../observability-spec.md`](../observability-spec.md) §7.6） | 残らない |

## 3. 項目に固有の操作

- **O-07**: 設定 `emojiRewriter` を有効にし、`sushi`（読み「すし」）を変換して候補列の後ろにある絵文字 🍣 を選び、確定する（[`../candidate-rewriter-spec.md`](../candidate-rewriter-spec.md) §10.2）。確かめた後、設定を元に戻す。
- **O-09**: 人が `azookey_inference_host` を終了し、直後から打鍵を続ける。supervisor が Host を起動し直すので、復帰した後に O-01 をもう一度行い、通常の変換へ戻ることも確かめる。
- **O-10**: `AZOOKEY_LOG` を設定しない状態では、ログファイルが作られないことを見る。続けて `AZOOKEY_LOG=1` を設定して Host と対象アプリを起動し直し、O-01 を行う。TIP と Host のログに増えた行を `nihongo`、`にほんご`、`日本語` で検索し、どれも見つからないことを確かめる。採取の手順と出力先は [`../debugging.md`](../debugging.md)「ログ収集」に従う。

## 4. ほかの確認との分担

Word / Excel / Outlook を対象に含む確認でも、次の観点は本書で判定しない。

| 観点 | 扱う場所 |
|---|---|
| preedit の下線と配色 | [`m3_display_attribute_checklist.md`](../../compat-test/m3_display_attribute_checklist.md)（DEV-365） |
| 候補 UI の描画責務（`pbShow`） | [`m5_uiless_pbshow_checklist.md`](../../compat-test/m5_uiless_pbshow_checklist.md)（DEV-153） |
| 個別の不具合の再確認 | 各課題（DEV-1933、DEV-2123、DEV-2132、DEV-2351、DEV-2355 など） |

本書の項目で期待と違う挙動を見つけたら、上の課題と同じ現象かを確かめ、重ならなければ新しい課題にする。
