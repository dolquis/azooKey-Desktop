---
kind: spec
milestones: [M49]
canonical_for: ["学習データ可視化とバックアップ"]
---

# 学習データ可視化・バックアップ 仕様

対象リポジトリ: dolquis/azooKey-Desktop
対応マイルストーン: M49（プライバシー / モデル管理 / 学習データ UI トラック）
関連: `plans/windows-port-roadmap.md` M7 / M9 / M30 / M34 / M35 / M36-A / M55、
      `docs/typo-correction-learning-spec.md`、
      `docs/auto-word-registration-spec.md`、
      `docs/privacy-and-secure-input-spec.md`

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§3 | M49 |
| §4.1〜§4.4 | M49 |
| §4.5・§4.6 | 共通 |
| §5〜§10 | M49 |
| §11・§12 | 共通 |
| §13 | 共通。Debug CLI の `userdict` は M9 の移行措置（§13 本文） |
| §14 | 共通 |
| §15 | M30（Persona 表示。表示は §3 の「入力の傾向」タブ） |

## 1. 目的

ユーザーが azooKey の学習内容を **確認・削除・バックアップ・復元** できる
ようにする。透明性をユーザー体験として提供し、学習機能への信頼を担保
する。

## 2. 対象データ

| データ | 既定パス | 由来 M | 暗号化 |
|---|---|---|---|
| `learning.tsv` | `%LOCALAPPDATA%\azooKey\data\learning.tsv` | M7 | M34 で `.enc` |
| `learning.v2.tsv` | `%LOCALAPPDATA%\azooKey\data\learning.v2.tsv`（M54 の v2 形式。暗号化された移行元 `learning.tsv.enc` は v2 保存・読み戻し検証後に削除する） | M54 | M34 と同じ `.enc` |
| `user_dict.json` | `%LOCALAPPDATA%\azooKey\data\user_dict.json` | M9 | M34 で `.enc` |
| `typo_corrections.tsv` | `%LOCALAPPDATA%\azooKey\data\typo_corrections.tsv` | M35 | M34 で `.enc` |
| `typo_learning.v2.db` | `%LOCALAPPDATA%\azooKey\data\typo_learning.v2.db`（M55 の v2 形式。SQLite の DB 全体を暗号化して保存する。移行した v1 は `typo_corrections.v1.tsv.bak.enc` として残す。`docs/typo-correction-learning-spec.md` §12.8） | M55 | M34 と同じ `.enc` |
| `auto_words.tsv` | `%LOCALAPPDATA%\azooKey\data\auto_words.tsv` | M36-A | M34 で `.enc` |
| `english_learning.tsv` | `%LOCALAPPDATA%\azooKey\data\english_learning.tsv` | M60（英単語候補の確定。`docs/inline-english-candidate-spec.md` §5） | `learning.tsv` と同じ `.enc` |
| `english_learning.v2.tsv` | `%LOCALAPPDATA%\azooKey\data\english_learning.v2.tsv`（`learning.v2.tsv` と同じ v2 形式。移行と M7 形式の削除の規則も同じ） | M60 | `learning.tsv` と同じ `.enc` |
| 露出トレース | `%LOCALAPPDATA%\azooKey\data\reranker_trace.jsonl.enc`（解決済み学習パスと同じディレクトリ） | M56 | ユーザースコープ DPAPI（[ニューラルリランカー仕様](neural-reranker-spec.md) §6.1） |

プロセス終了時にこれらのデータが保存される範囲は §11 で定める。

## 3. UI（設定アプリ 学習データタブ）

```
[学習データ]

タブ:
  [学習候補] [ユーザー辞書] [タイプミス補正] [新語候補] [入力の傾向] [バックアップ]

検索: [__________________]

読み        候補       最終使用       タグ     操作
にほんご    日本語     2026-05-27    [学]     [忘却]
ぜんざい    Zenzai     2026-05-26    [辞]     [忘却]
こうしょう  交渉       2026-05-25    [典]     [忘却]

[全削除]
```

操作:

- **検索**: reading / surface の部分一致
- **忘却**: 個別エントリを忘れる（ストアごとの規則は §4.2）
- **エクスポート**: 各ファイルを DPAPI で暗号化した ZIP 出力（§5）
- **インポート**: 別環境からの復元（§6）
- **全削除**: 当該タブのデータを全消去（DPAPI 鍵は維持）

設定アプリの「学習」ペイン（`settings-app-spec.md` §3.2）は、上の図の
タブのうちストア別の 4 つ（学習候補 / ユーザー辞書 / タイプミス補正 / 新語候補）、「入力の傾向」、「バックアップ」を
この順に持つ。

- ストアのタブ: 検索（`ListLearningEntries` の `query`）、100 件ずつのページ送り、
  読み・候補・最終使用（ローカル日付）・タグの表示、個別の忘却を持つ。応答の `weight` は内部の数値なので
  表示しない。忘却は確認ダイアログを経てから `ForgetLearningEntry` を `id` で送る。
  「全削除」は検索から離し、タブの末尾に置く。
- 「学習候補」タブには、露出トレースの保存件数、暗号化後の容量、保持期間を表示する（§4.1）。
  表示はストア全体の集計に限り、検索や個別の忘却の一覧にはトレース本文を載せない。
  このタブに露出記録の opt-in スイッチを置く（[ニューラルリランカー仕様](neural-reranker-spec.md) §8）。
- 「入力の傾向」タブ: `QueryPersona` の 4 比率と、算出の基になった確定の回数・算出時刻を読み取り専用で示す
  （§15）。Host が capability `persona` を告知しないときは「この変換エンジンは未対応です」と示す。
- ユーザー辞書のタブだけは、上の操作に加えて「読み」「語」の 2 欄と「追加」ボタンを持つ
  （`settings-app-spec.md` §3.7）。両欄の前後の空白（全角を含む）を除き、読みのカタカナを
  ひらがなに直してから `AddUserWord` を送る。どちらかが空なら送らない。成功したら追加した読みで
  一覧を検索し直す。失敗は応答の `error`（`busy` / `lock_failed` / `load_failed` / `save_failed` /
  `unavailable` / `invalid_request` / `not_authenticated`）ごとの文言で示す。利用者が明示的に行う編集なので、
  確定観測の secure・学習可否の判定は掛けない。設定の `dictionary.userDictionaryEnabled` が偽でも
  追加と忘却はでき、変換に使うかどうかだけがその設定に従う。品詞の欄と、ほかの IME の辞書の取り込みは
  `docs/user-dictionary-pos-spec.md` §8 が定める。
- 「バックアップ」タブ: 対象ストアの選択、暗号化の切替、エクスポート、取り込み時の衝突解決
  （`merge` / `overwrite` / `keep_both`）の選択、インポートを持つ。暗号化をオフにしたときは警告を出し、
  書き出す前に確認する。インポートは確認ダイアログを経てから送る。エクスポートの保存ダイアログは
  ファイルを作らずに保存先のパスだけを返し、既にある名前を選んでも上書きを確かめないので、
  そのファイルが空でも Host が `destination_exists` で断る（§5）。
- 「全削除」は確認ダイアログを経てから `ResetLearningStore`（§4.6、capability `learning_reset`）で
  ストア単位に送る。

## 4. IPC

設定アプリは学習データファイルを直接開かず、一覧、忘却、エクスポート、インポート、全削除、
ユーザー辞書への追加（`AddUserWord`）をすべて Host への IPC として発行する（writer 責務の正典は
§14）。
`user_dict.json` を含む本節の対象ストアはすべてこの経路に従う。

`MessageType` enum 末尾に append（M40 互換性）。新規 type 名は
`ListLearningEntries` / `ForgetLearningEntry` / `ExportLearningData` /
`ImportLearningData`。エンベロープは `ipc/src/Messages.cpp` の既存
wire format `{version, request_id, type, trace_id, payload}` に従い、
request と response は同一 `type` を共有して payload schema で区別する。

### 4.1 ListLearningEntries

Request（settings-app → host）:

```json
{
  "version": 1,
  "request_id": 100,
  "type": "ListLearningEntries",
  "trace_id": "018fd2c2-...",
  "payload": {
    "store": "learning",
    "query": "にほん",
    "limit": 100,
    "offset": 0
  }
}
```

`store` の取り得る値: `learning` / `user_dict` / `typo` / `auto_word`。

Response（host → settings-app）:

```json
{
  "version": 1,
  "request_id": 100,
  "type": "ListLearningEntries",
  "trace_id": "018fd2c2-...",
  "payload": {
    "total": 1234,
    "entries": [
      {
        "id": "0123456789abcdef",
        "channel": "kana",
        "reading": "にほんご",
        "surface": "日本語",
        "weight": 4.2,
        "last_updated_epoch_sec": 1780000000,
        "tags": ["learned"],
        "metadata": {}
      }
    ]
  }
}
```

ページネーション（`limit` / `offset`）必須。エントリ数が多くなる学習
ストアでも UI 応答を保つ。`limit` は 500 で頭打ちにし、`total` は検索に一致した全件数を返す。

`store: "learning"` の応答には、露出トレースの集計を任意の `exposure_trace` オブジェクトで返す。
`records` は保存済みレコード数、`size_bytes` は暗号化済みファイルのバイト数、
`retention_days` は保持日数とし、いずれも非負整数とする。検索条件やページにかかわらず同じ集計を返す。
保存ファイルが無い場合は件数と容量を 0 とする。オブジェクトが欠落する応答は集計を表示しない。

- **並び**: 学習チャネル、読み、表記の昇順。
- **学習チャネル**: `learning` ストアはかな（`kana`）と英語（`english`、DEV-1196）の
  2 つの `LearningStore` を列挙し、各 entry にチャネル名を持たせる。英語のチャネルには、M63 の
  負の観測の行（読みが `¬` で始まり、重みは 0。`docs/mixed-english-auto-conversion-spec.md` §11）も
  ほかの行と同じく出る。その忘却は英字の抑制を解く。
- **学習の entry**: 1 つの `(reading, surface)` を 1 entry とし、app 別の行
  （`user-learning-enhancement-spec.md` §3.2）を合算する。`weight` は合計、
  最終使用は最大、`tags` は app 名（Host が書く行では空。同 §4.4）、`metadata` は `commit_count` / `accept_count` / `reject_count`。
  忘却済みの組は出さない。
- **id**: ストア名、チャネル、読み、表記をそれぞれ長さ付きで連結した文字列の
  SHA-256 の先頭 16 桁（小文字 16 進）。キーから決まるので、Host の再起動後も変わらず、
  採番状態を保存しない。
- **typo の entry**: M55 の v2 ストアの読みの組とパターンの `channel`・読み・表記の写し方は
  `docs/typo-correction-learning-spec.md` §12.8「学習の削除」に従う。

### 4.2 ForgetLearningEntry

Request:

```json
{
  "version": 1,
  "request_id": 101,
  "type": "ForgetLearningEntry",
  "trace_id": "018fd2c2-...",
  "payload": {
    "store": "learning",
    "id": "abc"
  }
}
```

Response:

```json
{
  "version": 1,
  "request_id": 101,
  "type": "ForgetLearningEntry",
  "trace_id": "018fd2c2-...",
  "payload": {
    "removed": true
  }
}
```

忘却の扱いはストアごとに次のとおり。

| ストア | 忘却 |
|---|---|
| `learning` | 組の全 app 行の weight と回数を 0 にする。次の保存でファイルから除く。再観測時は新規として扱い、過去の回数を引き継がない |
| `typo` | ペアを削除する。v2 で消す行と v1 の退避の扱いは `docs/typo-correction-learning-spec.md` §12.8「学習の削除」 |
| `user_dict` | 単語を削除する |
| `auto_word` | 状態を `rejected` にする。削除すると同じ語を再び候補として提案するため、行は残す |

`typo` は、Host の `privacy_mode_secure` が立っている間は学習を止める（`docs/typo-correction-learning-spec.md` §12.12.2）。
止めるのは観測とパターンの event の受け付けだけで、保存と忘却は止めず、その間も通常どおり成功・失敗を返す。

`learning` の 0 化した行を保存で除くのは、忘れた語をディスクに残さないためである。
`learning_min_weight` の GC（`user-learning-enhancement-spec.md` §3.1.1）が無効でも除く。
忘却した組は、前方一致の `min_score` の値によらず予測に出さない。
変換器がメモリに持つ同じ組の確定履歴も消す。辞書由来の候補は元のスコアと属性に戻し、
確定だけで追加された候補は除く。ほかの組の履歴は保つ。

設定アプリの `ForgetLearningEntry` と TIP の Forget キー操作で学習の組を忘れるときは、
露出トレースの保存済み・保留中の両方から、同じ読みと表記に一致するレコードも削除する。
確定レコードでは `reading` と `chosen_surface`、訂正レコードでは `reading` と
`rejected_surface` または `accepted_surface` を照合する。

v2 の保存・読み戻し検証後は M7 ファイル（`learning.tsv.enc`）を削除する
（`user-learning-enhancement-spec.md` §3.1）。検証や削除に失敗して M7 ファイルが残っている場合は、
忘却を M7 ファイルにも及ぼし、同じ組の行を M7 の書式のまま除く。
M7 ファイルへの書き戻しは既存の atomic replace と file lock に従い、
失敗しても M7 ファイルを壊さない（失敗したら忘却を失敗として返す）。
通常の保存では M7 の行を書き換えず、検証済みの暗号化 M7 ファイルを削除する。

### 4.3 ExportLearningData

Request:

```json
{
  "version": 1,
  "request_id": 102,
  "type": "ExportLearningData",
  "trace_id": "018fd2c2-...",
  "payload": {
    "stores": ["learning", "user_dict", "typo", "auto_word"],
    "destination_path": "C:\\Users\\me\\Desktop\\azookey-backup.zip",
    "encrypt": true,
    "include_settings": false
  }
}
```

Response:

```json
{
  "version": 1,
  "request_id": 102,
  "type": "ExportLearningData",
  "trace_id": "018fd2c2-...",
  "payload": {
    "status": "success",
    "file_size_bytes": 12345,
    "encrypted": true,
    "items": [
      { "name": "learning", "file": "learning.tsv.enc", "count": 1234, "sha256": "..." }
    ]
  }
}
```

`encrypt = true` のとき各ファイルを DPAPI で暗号化する。`encrypt =
false` は明示的な選択時のみ許可し、UI で大きな警告を表示する。

### 4.4 ImportLearningData

Request:

```json
{
  "version": 1,
  "request_id": 103,
  "type": "ImportLearningData",
  "trace_id": "018fd2c2-...",
  "payload": {
    "source_path": "...",
    "conflict_resolution": "merge",
    "stores": ["learning", "user_dict"]
  }
}
```

`conflict_resolution` の取り得る値: `merge` / `overwrite` / `keep_both`。

Response:

```json
{
  "version": 1,
  "request_id": 103,
  "type": "ImportLearningData",
  "trace_id": "018fd2c2-...",
  "payload": {
    "status": "success",
    "imported_counts": { "learning": 1234, "user_dictionary": 42 },
    "skipped_counts": { "learning": 5 },
    "conflict_counts": { "learning": 3 }
  }
}
```

counts のキーは archive の item 名（§5.1）である。

### 4.5 共通の応答規則と配線

- `ListLearningEntries` と `ForgetLearningEntry` の応答は `ok` と、失敗時の `error` を持つ。
  `ExportLearningData` と `ImportLearningData` は `status`（`success` / `error`）と、失敗時の `error` を持つ。
  `error` は次のどれかである。
  - `invalid_request`: payload が不正、または未知のストア名、または未知の `conflict_resolution`。
  - `not_authenticated`: Handshake のトークン認証の前に送った。
  - `save_failed`: 忘却を保存できなかった。M7 ファイルからの除去の失敗も含む。
  - `unsupported`: `include_settings = true` を指定した。`settings.redacted.json` の export は未対応で、黙って無視しない。
  - `blocked`: export と import を §8 の判定が止めた。payload の検査より前に返し、ファイルとストアを変えない。
  - archive の失敗は `invalid_path`、`destination_exists`、`decrypt_failed` などの名前で返す。
    いずれも `BackupErrorCode` の名前で、`bad_item` と `store_unavailable` を含む。
  - `access_denied`: export の書き出し先に一時ファイルを作るのを Windows が拒否した（`ERROR_ACCESS_DENIED`。§5）。
    書き込み・flush・確定の失敗と暗号化の失敗は `io` のままとする。設定アプリは、保存先のフォルダーへの書き込みが
    拒否されたことを示し、別のフォルダーを選ぶよう案内する。この名前を知らない設定アプリは、ほかの未知の名前と同じく
    汎用の文言で示す。
- `ForgetLearningEntry` は、`id` か、`reading` と `surface` の組のどちらか一方を受ける。
  組の形は TIP の Ctrl+Shift+Backspace（`legacy-parity-spec.md` §7.2）が使い、`store` は `learning`（かなのチャネル）に限る。
  補正の語の確定を打った読みで指す組は、Host が露出トレースを除いて補正後の読みの組に読み替える（`docs/typo-correction-learning-spec.md` §12.9.1）。
  一致する項目が無いときは `ok = true`、`removed = false` を返す。
- export の応答は `manifest` の代わりに `encrypted` と `items`（`name`、`file`、`count`、`sha256`）を返す。
- Host は Handshake の capabilities に `learning_data_management` を載せる。ユーザー辞書の品詞とテキスト形式の辞書の
  取り込みの capability は `docs/user-dictionary-pos-spec.md` §7.4 が定める。ユーザー辞書が version 3 以上のとき、
  `user_dict` の忘却・全削除・export・import は `store_unavailable` で失敗する（同 §3.2）。
- Host は一覧・忘却・エクスポート・インポート・全削除を `InferenceEngine` 上で行う。
  忘却・全削除は確定観測などの writer と専用の mutex で直列化し、進行中の `learning.tsv` の保存（§11.1）が
  終わるのを待ってから、ストアを短いロック区間で複写する。古い複製が、消した項目を後から書き戻さないためである。
  暗号化・保存・旧形式の書き戻し・再試行は状態と変換器のロックの外で行い、返る前に結果を反映する。
  保存中の問い合わせは直前に公開されたストアを参照できる。学習の反映と変換器の履歴更新は同じ区間で行う。
  定期 flush は操作中の snapshot を上書きせず、操作終了後に再開する。
  v2 のストアの `typo` の忘却・全削除は、typo ストアのロックの中で DB を複写して変更し、ロックの外でファイルを書き、
  成功したときだけ複写を公開する。ファイルの削除（`docs/typo-correction-learning-spec.md` §12.8「学習の削除」）と
  v1 の側の書き戻しも、ロックの外の書く段で行う。失敗したときは公開している内容を変えない。書く間の補正の照会は
  公開済みの（削除前の）内容を返す。観測と import は writer の mutex で直列になるので、書く間に DB を変えない。
  writer の mutex を取らない typo の flush（flush worker とモデルロード境界。§11）は、書く間は見送る。削除前の DB を
  書いて削除を巻き戻さないためである。書く段の保存は未保存の観測を含む複写の全体を書くので、見送っても §11.1 の
  保証の経路で失う観測は無い。§11.1 の表がモデルロード境界を「保証」とするのは、見送った境界の保存を書く段の保存が
  兼ねるためで、書く段の保存が失敗したときは、境界の保存が失敗したときと同じく未保存分を次の契機へ持ち越す（同表の
  保証は保存の失敗を含まない）。書き終えた後は成否を問わず、未保存分が残っていれば flush を予約し直す
  （`learning_flush_interval_sec` が 0 なら予約せず次の契機を待つ）。
  Host の終了時の typo の保存（§11.1）も writer の mutex を取らないが、要求の処理を止めた後に走る（pipe モードは
  サーバが処理中の要求の終わりを待って停止した後、stdio モードは入力の読み取りを終えた後）ので、書く段と重ならず、見送らない。
  「v1 のまま読む」起動（同 §12.8）の忘却・全削除は、typo ストアのロックの中で v1 のストアを書き、補正の照会はその間待つ。
  ユーザー辞書は、`AddUserWord` と同じくファイルロックを取り、ディスクの内容を読み直した複写へ変更する。
  `AddUserWord` / `RemoveUserWord` と import も、ファイルロックの待ちと読み直し・保存を状態のロックの外で行い、
  保存に成功したときだけ複写を公開する。import は複写への merge だけを状態のロックの中で行う。
  Host の中でユーザー辞書のファイルロックを取る経路はどれも、確定観測などの writer の mutex とは別の、ユーザー辞書の writer の mutex を持つ。
  忘却・全削除・import は writer の mutex、ユーザー辞書の writer の mutex、ユーザー辞書のファイルロック、状態のロックの順に取る。
  `AddUserWord` / `RemoveUserWord` は writer の mutex を取らず、ユーザー辞書の writer の mutex から同じ順に取る。
  逆の順に取る経路は無い。どの経路もファイルロックを公開まで持つので、同じ Host の編集どうしで変更は失われず、
  どの経路がファイルロックを待つ間も変換の問い合わせは待たされず、`AddUserWord` / `RemoveUserWord` が待つ間は確定観測も待たされない。
- export はロックを持ったままストアの内容を複写し、暗号化と ZIP の書き出しはロックの外で行う。
  import は archive の読み込み・検証・復号をロックの外で行い、解析と merge と、typo の保存だけをロックの中で行う。
  `learning.tsv` は、進行中の保存が終わるのを待ってから merge と複製をロックの中で行い、書き出しは最後にすべてのロックを放してから行う（§11.1）。
  英語の学習と auto_word は、その後に続けて保存する。
  いずれも変換の経路を止める時間を短くするためである。
- import の後の保存に失敗したときは `error = "io"` を返す。ユーザー辞書は変更前に戻す。
  学習・typo・auto_word は merge した内容をメモリに残し、次の保存の契機（§11.1）で再試行する。
  typo の merge（SQLite）自体が失敗したときも `io` を返し、typo より後に merge するストアは変えない。
  先に merge できた typo の item はメモリに残り、次の flush で保存する。
  設定アプリは、取り込みがまだディスクに無いことを利用者に伝える。
- 学習の忘却は、v2 側に組が無くても M7 ファイルからの除去を試みる。M7 ファイルからの除去に失敗すると
  `save_failed` を返す（v2 側の忘却は保存済みでありうる）。このとき一覧からは組が消えて id では届かないので、
  TIP と同じ `{reading, surface}` の形で再試行すると、M7 ファイルの行を除いて `removed = true` を返す。
  移行前にだけ学習した組（M7 ファイルにだけある組）も、この形で除ける。一覧は v2 側の組だけを出す。
- 確定観測（`CommitObservation` / `CommitSegmentsObservation`）は任意の `app`
  （`process_name`、`window_class`）を持つ。Host は学習の行の `app_name` を空にし
  （`user-learning-enhancement-spec.md` §4.4）、`left_context` から `context_hash` を求める（同 §8.1）。

### 4.6 ResetLearningStore

§3 の「全削除」は `ResetLearningStore` で Host へ送る。Host は Handshake の capabilities に
`learning_reset` を載せ、設定アプリはそれを告知した Host にだけ送る。

```json
{ "type": "ResetLearningStore", "payload": { "store": "learning" } }
```

応答は `{ "ok": bool, "error": str（失敗時） }` である。`error` は §4.5 の名前を使い、
`invalid_request`（`store` が無い、または未知）、`not_authenticated`、`store_unavailable`
（そのストアを Host が持っていないか、ユーザー辞書が version 3 以上。`docs/user-dictionary-pos-spec.md` §3.2）、`save_failed` のいずれかである。

ストアごとの範囲は次のとおり。

| `store` | 消す範囲 |
|---|---|
| `learning` | かなと英語の学習チャネルの全行と、M7 ファイル（§4.2）の全行。各チャネルの v2 ファイルの破損時の複写（`.corrupt-*`。`docs/user-learning-enhancement-spec.md` §3.1）。各チャネルの v2 ファイルと M7 ファイルの M34 の残り（下記）。訂正を含む露出トレースの本体、付随ファイル、保留分 |
| `user_dict` | ユーザー辞書の全単語と、解釈できない平文の移行元を隔離したファイル（`user_dict.json.corrupt.<stamp>`）。`user_dict.json` の M34 の残り |
| `typo` | タイプミス補正の全ペア。v2 で消す表、v1 の退避、v2 の破損時の複写、v1 のストアの M34 の残りは `docs/typo-correction-learning-spec.md` §12.8「学習の削除」 |
| `auto_word` | 新語候補の全行。`rejected` も消えるので、断った語も再び候補になりうる。`auto_words.tsv` の M34 の残り。確定から派生して英単語辞書に入った語（追加語の journal、overlay、コンパクション済みの base、退避した journal。`docs/inline-english-candidate-spec.md` §4.8） |

M34 の残りは、平文から `.enc` への移行（`docs/sideload-packaging-spec.md` §9.4）が残したファイルで、移行が中断して
残った旧平文と、移行元を保全した `.bak` である。どのストアでも、破損時の複写や隔離したファイルを消す段で消し、
順は同じストアの `.enc` の有無で分ける。`.enc` があるときは旧平文、`.bak` の順に消す。旧平文が `.enc` と共存する間は
`.bak` との一致を保存の条件にするので（`docs/sideload-packaging-spec.md` §9.3）、`.bak` だけが先に消えると以後の保存が
止まるためである。`.enc` が無いとき（`.enc` を書く前に移行が中断したとき）は `.bak`、旧平文の順に消す。旧平文だけが
残れば、次の起動の読み込みが平文として読んで移行し直せるが、`.bak` だけが残ると、`ReadProtectedText` が読めないと返し、
保存も止まったままになるためである。以下、この 2 通りの順を「M34 の削除順」と呼ぶ。
全削除の範囲に入れるのは、`.bak` が移行前の入力の履歴を平文で持ち、全削除の後は戻すための写しが要らないためである。忘却は M34 の残りから組を除かない
（旧平文は、M7 ファイルなどを書くときに M34 の規則で消えうる。`.bak` を消すのは全削除だけである）。

リセットは途中で失敗しても、学習の内容は半端に消えない。Host はメモリ上の写しを空にして保存し、成功時だけ公開する。
保存に失敗したら公開済みの内容を保って `save_failed` を返す。破損時の複写、隔離したファイル、M34 の残りは、Host が
公開している内容の元ではないので、`save_failed` のときも一部が消えていることがある（下記）。`learning` は複数のファイルに
またがるので、次の順に処理する。

1. 読み込みに失敗して保存を止めているチャネルが 1 つでもあれば、何も変えずに `save_failed` を返す。
   保存できないファイルは空にできず、`ok` を返すと消えていないデータが次の起動で戻るためである。
2. 各チャネルの v2 ファイルの破損時の複写を消す。複写の名前は、作った時点で格納されていたファイルの名前に
   `.corrupt-` を付けたものなので、v2 ファイルの名前に付けたものと、暗号化したファイル（`.enc`）の名前に付けた
   ものの両方を消す。続けて、各チャネルの v2 ファイルと M7 ファイルの M34 の残りを、M34 の削除順で消す。
   失敗したら `save_failed` を返す。一部だけ消えていることがあるが、複写と M34 の残りは公開している内容の元ではない
   ので、Host が提示する学習の内容は変わらない。M34 の残りを手順 4 より前に消すのは、平文から移行した M7 ファイルは
   v2 の保存を確かめた後に `.enc` が消えて `.bak` だけが残り、`ReadProtectedText` が読めないと返すので、
   そのままでは手順 4 が失敗するためである。
3. 各チャネルを空にして v2 ファイルへ保存する。この保存では破損時の複写を作らない。解析できなかった行も
   全削除で消すものだからである（`docs/user-learning-enhancement-spec.md` §3.1）。
4. M7 ファイルの全行を除く。v2 ファイルが先にあるので、M7 ファイルが学習の唯一の写しになる時点は無い。
5. 露出トレースの背景書き込みと直列化し、保留キューを破棄して露出 ID を失効させる。
   付随ファイルを消してからスナップショット本体を削除する。全削除より前の保留分や再送からトレースを作り直さない。
6. 手順 3〜5 が失敗したら、全チャネルを手順 3 の前の内容へ戻して保存し直し、`save_failed` を返す。
   手順 5 の失敗後も保留キューと露出 ID は失効したままとする。トレース本体は保ち、
   削除済みの付随ファイルは、手順 2 の複写と同様に復元の対象外とする。
   保存し直しにも失敗したチャネルは、戻した内容をメモリに持ち、次の flush で再び保存する。
   解析できなかった行を読んだチャネルのうち、手順 3 の保存が失敗したものは、v2 ファイルにその行が残っている。
   このチャネルの保存し直し（と次の flush）では、保存の前に破損時の複写を作り直す
   （`docs/user-learning-enhancement-spec.md` §3.1）。手順 3 の保存が成功したチャネルの解析できなかった行は、
   ファイルにも複写にも残っていないので戻らない。

このため `save_failed` の後も Host が提示する学習の内容は変わらない。
`learning` のリセット成功時は、変換器がメモリに持つ確定履歴も全て消す。
保存に失敗したリセットでは、変換器の履歴を保つ。
露出トレースを認識しない旧 Host に戻した場合、その Host の全削除では
`reranker_trace.jsonl.enc` とその付随ファイルが残る。
`typo` の全削除は、Host の `privacy_mode_secure` で学習を止めている間（§4.2）も止めず、通常どおり成功・失敗を返す。
`auto_word` の忘却・全削除と新語の承認・却下は、新語の保存の番（§11.1）を持ってメモリ上の写しを変更・保存し、
保存成功時だけ公開する。忘却と承認・却下が公開するのはその語の状態だけで、保存の間に入った観測は成否を問わず残る。
別の承認・却下は番を待つため、失敗時に上書きされない。全削除は保存の間、表への書込みも待たせる。
`auto_word` の全削除は、読み込みに失敗して保存を止めているときは、表も M34 の残りも変えずに `save_failed` を返す
（平文の移行に失敗した起動では、表の元が M34 の残りの旧平文だけのことがあるため）。それ以外では、M34 の残りを
M34 の削除順で消してから表を空にして保存する。M34 の残りを消せなければ、表を変えずに `save_failed` を返す。
保存した後、writer の mutex と新語の保存の番を放してから英単語辞書の追加語を消す
（手順と途中失敗の扱いは `docs/inline-english-candidate-spec.md` §4.8「学習データの全削除での消去」）。
英単語辞書のロックを取れない、または消去の途中で失敗したときは `save_failed` を返す。このとき新語候補の表は
すでに空で、英単語辞書には追加語の一部が残りうる。再び全削除すると同じ語を消す。
TSV が無く `.bin` だけの英単語辞書では、追加語の記録（journal）に残らないままコンパクションで base に入った語と、
解析できない journal にあった語は消せない（同 §4.8）。
`auto_word` の忘却（`rejected` にする）は、確定で英単語辞書に入った語を取り消す（同 §4.8「却下での取り消し」）。
英単語辞書への書込みは、どの経路も writer の mutex と状態のロックの外で、辞書の更新 mutex、`english-words.lock` の順に取る。
逆の順に取る経路は無い。
`user_dict` は `AddUserWord` と同じくファイルロックを取り、ディスクの内容を読み直してから空にする。
読み直しに失敗したとき、または読み込みに失敗して保存を止めているときは、辞書を変えず、隔離したファイルも M34 の残りも
消さずに `save_failed` を返す（version 3 以上の辞書は上のとおり `store_unavailable`）。それ以外では、空にして保存する前に
隔離したファイル（辞書ファイルの名前に `.corrupt.` を付けた名前）を消し、続けて M34 の残りを M34 の削除順で消す。
消せなければ辞書を変えずに `save_failed` を返す。忘却（§4.2）は隔離したファイルに及ばない。

## 5. バックアップ形式

ZIP のエクスポート・インポートに露出トレースを含めない。`learning` を選んだ場合も、
書き出しと取り込みは集約学習チャネルを対象とし、露出トレースは独立して管理する。

```
azookey-backup-YYYYMMDD-HHMMSS.zip
├── manifest.json
├── learning.tsv.enc       (DPAPI 暗号化。かなの学習)
├── learning_english.tsv.enc  (英語の学習)
├── user_dict.json.enc
├── typo_corrections.tsv.enc  (typo の読みの組。v1 の TSV)
├── typo_patterns.tsv.enc  (typo のパターン。v2 だけが書く)
├── auto_words.tsv.enc
├── english_learning.tsv.enc
└── settings.redacted.json  (include_settings=true 時のみ)
```

- **ZIP**: 圧縮しない STORE 方式だけを使う（§7）。読み込みも STORE 以外、ZIP64、
  暗号化フラグ、data descriptor を含む archive を拒否する。
- **entry の中身**: 各ストアが保存時に書く平文（学習は v2 形式）を、ファイルごとに暗号化したもの。
- **typo の例外**: typo の v2 ストアは SQLite の DB 全体を保存するが（`docs/typo-correction-learning-spec.md` §12.8）、
  backup には DB を入れない。読みの組は item `typo_corrections` に v1 の TSV のまま書き、パターンは item
  `typo_patterns` に書き、`typo_events` は入れない。import はどちらもテキストとして解析し、archive の
  バイト列を SQLite として開かない（平文の export もありうるため）。v2 を持たない Host は `typo_patterns` を
  知らないので読み飛ばし、`typo_corrections` は従来どおり取り込む。「v1 のまま読む」起動
  （`docs/typo-correction-learning-spec.md` §12.8）の Host は `typo_corrections` だけを書き、import の
  `typo_patterns` は取り込まずに skipped に数える。
  - `typo_patterns` の 1 行目は `# azookey-typo-patterns-tsv escaped=1` で、各行は
    `observed_pattern`、`intended_pattern`、`typo_type`、`keyboard_layout`、採用の回数、拒否の回数、
    `last_used_at`、`created_at`、`updated_at` をタブで区切る。文字列の列は `typo_corrections` と同じ
    エスケープを使い、空の `keyboard_layout` と `last_used_at` は NULL を表す。1 行目が違う item は解析できない
    item として扱う。
- **読み込みの制限**: Host は archive をディスクへ展開しない。manifest が挙げた
  固定名の entry だけをメモリ上で読む。上限は archive 全体 64 MiB、entry 16 件、
  1 entry 32 MiB で、読む前に検査する。
- **パス**: `destination_path` / `source_path` は絶対パスで `..` を含まず、拡張子は `.zip` とする。
  どの要素にも `:`（NTFS の代替データストリーム）を含むパスは拒否する。
  Windows では `X:\` または `X:/` で始まるパスだけを許し、UNC（`\\host\share`）、
  デバイス名前空間（`\\?\`、`\\.\`、`//?/`）、NT 名前空間（`\??\UNC\host\share`、`\??\C:\`）は拒否する。予約デバイス名
  （`CON`、`PRN`、`AUX`、`NUL`、`COM1`〜`COM9`、`LPT1`〜`LPT9`、上付き数字の `COM¹`〜`COM³`・`LPT¹`〜`LPT³` など。拡張子が付いていても同じ）も、どの要素にあっても拒否する。
  ここまでは文字列の検査である。行き先は、開いたハンドルの最終パス（`GetFinalPathNameByHandleW` の
  `VOLUME_NAME_DOS`）で判定する。
  - `source_path` の最後の要素が別のファイルを指す reparse point（シンボリックリンク、junction、WSL のシンボリックリンク）
    なら、たどらずに拒否する。ディレクトリも拒否する。クラウドファイル（OneDrive のオンデマンドのファイル）、重複除去、
    圧縮などの他の reparse point はファイルとして読む。reparse point の種類（タグ）を調べられないときは読まず、`io` とする。
    reparse point を持たず、タグの問い合わせに対応しないファイルシステム（FAT32、exFAT）のファイルは、そのまま読む。
  - 途中の要素のリンク、junction、`subst` のドライブはたどり、行き先で判定する。Windows では、行き先がドライブ文字を
    持つローカルのボリュームでなければ拒否する。マップドライブ、UNC を指すディレクトリのシンボリックリンク、ドライブ文字の
    無いボリューム（最終パスが取れないものを含む）がこれに当たる。
  - ネットワーク先のホストか共有が見つからない、または接続が切れたために開けないとき（Win32 の `ERROR_BAD_NETPATH`、
    `ERROR_BAD_NET_NAME`、`ERROR_NETNAME_DELETED`）も、ネットワーク先として拒否する。接続の時間切れや認証の失敗など、
    ほかの理由で開けないときは `io` になる。`source_path` のファイルが無いときは `source_missing` になる。
  - 判定は最終パスの形で行い、記憶域の実体がどこにあるかは見ない。最終パスがドライブ文字の形になれば、実体がネットワーク上に
    あっても拒否しない。ドライブ文字に割り当てたユーザーモードのファイルシステム（WinFsp・Dokan 系、Google Drive for desktop
    など）、iSCSI のディスク、SMB 上に置いた VHD がこれに当たる。判定に、ハンドルのリモートのプロトコル
    （`FileRemoteProtocolInfo`）とドライブの種別（`DRIVE_REMOTE`）は使わない。リモートのプロトコルを返すのは
    リダイレクタ経由のファイルで、その最終パスは UNC の形になり、上の判定で拒否される。最終パスがドライブ文字の形になり、
    ドライブの種別でネットワーク先と見分けられる記憶域は、知られていない。
  - import は、検査したハンドルからそのまま読む。上限を超えるファイルは、読む前に `too_large` で拒否する。
  - export は、`destination_path` の親ディレクトリを開いて同じ判定をし、その最終パスの下へ一時ファイルを書いて確定する。
    親ディレクトリは確定まで、削除の共有を許さずに開いておき、親と、その上のディレクトリの名前の変更と削除を止める。
    親の最終パスに、`\\?\` を外すと別の場所を指す要素（`.` か空白で終わる、`:` を含む、予約デバイス名）があれば拒否する。
    一時ファイルは、`\\?\` の付いた親の最終パスの下に新しく作り、その最終パスが「親の最終パス＋一時ファイル名」と
    一致することを確かめてから書く。検査の後に空の親ディレクトリへ reparse point（junction など）を付けられたときは、
    ここで一致せず、一時ファイルを消して拒否する。付けられた先に一時ファイルを作れないときも、親が別の場所を指す
    reparse point（junction、シンボリックリンク）になっていれば拒否する。一時ファイルがある間は親が空でないので、reparse point は付けられない。
    書き込みと確定は一時ファイルのハンドルで行い、確定の後にもう一度最終パスを確かめる。一致しなければ、確定した
    ファイルを消して拒否する。`\\?\` の付いた形で書くので、`destination_path` の親を開ければ、junction や `subst` の先の
    最終パスが Win32 のパスの長さの上限を超えても書ける。
  - これらの拒否は、すべて `invalid_path` とする。
  - export の一時ファイルの作成が `ERROR_ACCESS_DENIED` で失敗したときは、親が別の場所を指す reparse point でなければ
    `access_denied` とする（§4.5）。ほかの理由で作れないときは `io` とする。親ディレクトリを開く段と import の
    読み込みでは、`ERROR_ACCESS_DENIED` も「ほかの理由で開けないとき」として `io` とする。
- **上書きしない確定**: export は同じディレクトリの一時ファイルへ書いてから、置換しない移動
  （Windows では一時ファイルのハンドルへの `SetFileInformationByHandle` の `FileRenameInfo` で、`ReplaceIfExists` を
  偽にする）で確定する。
  検査の後に別のプロセスが `destination_path` を作っても、上書きせずに `destination_exists` で失敗する。
  `destination_path` は既存ファイルを上書きせず、親ディレクトリが存在すること。
  `source_path` は存在する通常ファイルであること。

### 5.1 manifest.json

```json
{
  "version": 1,
  "created_at": "2026-05-27T00:00:00+09:00",
  "app_version": "0.1.0",
  "host_version": "0.1.0",
  "encrypted": true,
  "encryption_method": "dpapi-user-scope",
  "items": [
    { "name": "learning", "file": "learning.tsv.enc",
      "count": 1234, "sha256": "..." },
    { "name": "user_dictionary", "file": "user_dict.json.enc",
      "count": 42, "sha256": "..." },
    { "name": "typo_corrections", "file": "typo_corrections.tsv.enc",
      "count": 89, "sha256": "..." },
    { "name": "typo_patterns", "file": "typo_patterns.tsv.enc",
      "count": 12, "sha256": "..." },
    { "name": "auto_words", "file": "auto_words.tsv.enc",
      "count": 17, "sha256": "..." },
    { "name": "english_learning", "file": "english_learning.tsv.enc",
      "count": 5, "sha256": "..." }
  ]
}
```

各 entry に SHA-256 を含めて整合性を検証する。SHA-256 は ZIP に格納したバイト列
（暗号化後）に対して計算し、すべての entry を検証してから復号する。
平文の SHA-256 は書かない。短い学習データは平文のハッシュから推測されうるためである。
平文 export の `encryption_method` は `"none"` とする。

### 5.2 暗号化

DPAPI ユーザースコープ（`CryptProtectData`）で各ファイルを暗号化する
（M34 と同じ）。**他ユーザー / 他マシンでは復号できない**ことを設計の
前提とする。

明示エクスポート（平文）時のみ、ユーザーが自己責任で平文 ZIP を出力
できる。この場合 manifest の `encrypted = false` とし、設定アプリで
ユーザーに「秘密情報が平文で保存されます」と警告する。

## 6. インポートの衝突解決

| 衝突パターン | `merge` | `overwrite` | `keep_both` |
|---|---|---|---|
| learning で同 reading/surface/app_name | weight と各回数を加算、最終使用と最後のイベントは新しい方 | 上書き | 既存維持 |
| user_dict で同 reading/word | 既存維持 | 上書き | 既存維持 |
| typo で同 wrong/correct | count 加算（上限で飽和）、最終使用は新しい方 | 上書き | 既存維持 |
| typo のパターンで同 observed/intended/typo_type/keyboard_layout | 採用と拒否の回数を加算（上限で飽和）、最終使用と更新は新しい方、作成は古い方。confidence を求め直す | 上書き（confidence を求め直す） | 既存維持 |
| auto_word で同 surface/reading | count 加算、状態は既存維持 | 上書き | 既存維持 |
| 形式バージョン違い | migration 実行 | migration 実行 | migration 実行 |
| 暗号化データで復号失敗 | error 返却 | error 返却 | error 返却 |

`merge` を既定とする。UI で選択可能にする。

- 衝突しないキーは、どの方式でも追加する。
- 各ストアのキーは一意なので、`keep_both` は同じキーに 2 つの値を持てず、既存を維持する。
- auto_word の `merge` で状態を既存のまま残すのは、import によってユーザーが却下した語が
  候補に戻るのを防ぐためである。
- typo の「v1 のまま読む」起動（`docs/typo-correction-learning-spec.md` §12.8）はパターンを持たないので、
  `typo_patterns` の行をすべて `skipped` に数え、`typo_corrections` だけを取り込む。
- typo のパターンの表が保持上限（同 §12.8）に達した後は、`typo_patterns` の新しいキーを取り込まずに `skipped` に
  数える。既にあるキーとの衝突は方式どおりに扱う。
- archive の読み込み、checksum、復号、各ストアの解析がすべて成功してから、
  ストアを変更する。どれかが失敗した場合はどのストアも変更しない。
  解析できない行を 1 行でも含む item は、Host が書いたものではないとみなし、
  import 全体を `bad_item` で失敗させる（一部だけ取り込んで成功を返さない）。
- 選んだストアのどれかが読み込みに失敗して保存を止めている場合、export と import は
  `store_unavailable` で失敗する。空のストアを正常なバックアップとして書き出したり、
  保存されない merge を成功として返したりしないためである。
- export の manifest の `count` は item に実際に書いた行数（学習では忘却した組を除く）とする。
- learning の migration は v2 の読み込み規則（`user-learning-enhancement-spec.md` §3.1）による。
  M7 形式の entry も v2 の行として取り込む。
- 他 IME のテキスト形式の辞書の取り込み（`ImportUserDictionaryText`）も同じ 3 値を使う。不正な行の扱い、上限、
  品詞の扱いは `docs/user-dictionary-pos-spec.md` §3.4・§6 が定める。

## 7. BackupArchive 実装

実装は 3 層に分ける。

| ファイル | 責務 |
|---|---|
| `inference-host/src/StoreOnlyZip.cpp` | STORE 方式だけの ZIP の書き出しと検証付き読み込み（CRC-32 を含む） |
| `inference-host/src/BackupArchive.cpp` | manifest、entry ごとの暗号化と SHA-256、パスとサイズの検査（`WriteBackupArchive` / `ReadBackupArchive`） |
| `inference-host/src/LearningDataManager.cpp` | ストアの一覧・忘却・export・import と衝突解決（§4、§6） |

暗号は `learning::ByteCrypto` を注入して使う。本番は DPAPI、テストはモック鍵である。
ZIP ライブラリ（miniz など）は依存に加えない。DPAPI で暗号化した entry は圧縮が効かず、
STORE 方式で足りるためである。平文 export は圧縮されない。
外部の ZIP ツールで圧縮し直した archive は、STORE 以外の方式を含むので import できない。

## 8. プライバシー

- M46 secure mode 中はエクスポート / インポート操作を blocking する
  （secure または学習不許可のとき。消費側の判定責務は
  `docs/privacy-and-secure-input-spec.md` §5.1.1 に従う）。設定アプリの要求は入力欄の secure と学習可否を持たない
  ので、Host 全体の状態で判定する。Host の privacy の方針（`SettingsStore::LockPrivacyPolicy`）が secure か学習を
  許さないとき、または engine が SafeMode のとき（`docs/host-availability-spec.md` §8.5.3）、Host は認証の検査の後、
  payload の検査の前に `status = error`、`error = blocked`（§4.5）で失敗する。判定と名前は
  `docs/user-dictionary-pos-spec.md` §6.8 のテキスト形式の辞書の取り込みと同じである。判定は入口の 1 回だけで、
privacy のロックを archive の読み書きの間は持たない（確定の観測と設定の再読込を待たせないため。途中で方針が
変わっても、始まった export / import は最後まで進む）
- バックアップ ZIP には API キー / OpenAI 関連設定を含めない（`settings`
  含める場合は M44 §12.5 と同じ redaction）

## 9. テスト

- unit: `BackupArchive` の暗号化 / 復号 round-trip
- unit: manifest SHA-256 検証
- unit: 衝突解決 3 種
- unit: export → 別の鍵（別 DPAPI 鍵に相当するモック鍵）で import 失敗、ストアは不変
- unit: 同じ鍵での export → import で全ストアの内容が一致
- unit: 不正な archive（ZIP の破損、manifest の不正、checksum 不一致）で失敗し、ストアは不変
- 同じ入力から同じバイト列の archive を書くこと（manifest のキー集合の固定を兼ねる）

テストの対応は `docs/test-inventory.md` の `host_store_only_zip_tests`、
`host_backup_archive_tests`、`host_learning_data_manager_tests` を参照する。
実 DPAPI での他ユーザーでの復号失敗は Human Gate（M34）である。

## 10. M49 受け入れ条件

受け入れ条件の定義の正典は [`plans/windows-port-roadmap.md`](../plans/windows-port-roadmap.md)
の M49 節とする。本書は可視化・忘却・export / import の形式と DPAPI ユーザースコープの
制約を定義し、受け入れ条件を複製しない。クロス環境復元が必要な場合は §5.2 の明示的な
平文エクスポートを使う。

## 11. プロセス終了時の flush 保証境界

学習データは確定のたびに同期保存せず、未保存の観測が一定件数に達するか一定時間が経過した時点でまとめて書き出す（`docs/user-learning-enhancement-spec.md` §3.1.1）。
そのため、プロセスが終了する瞬間には未保存の観測が残りうる。
本節は、どの終了経路まで保存を保証するか、保証しない経路で最悪どれだけ失われるかを定める。
本節の対象は Host が書く `learning.tsv` であり、`user_dict.json` のように操作のたびに保存するストアは含まない
（§11.1 の「英語の学習と新語候補の保存」はその 2 つを、「待ち受けの前の保存」は英語の学習と新語候補と typo も、「起動時の読み込みの再試行」は起動時に読む全ストアを対象とする）。
M55 の typo v2 ストア（`docs/typo-correction-learning-spec.md` §12.8）も、未保存の観測を別に数えて `learning.tsv` と同じ契機
（burst 先頭、件数、時間、明示呼び出し、モデルロード境界、終了時）で保存するので、本節に含む。違いは次の 3 点である。
typo の保存は契機を問わず下記の一時的な競合の再試行を行う。`learning.tsv` は書き出しの間ロックを持たない（§11.1）が、typo は、
観測と flush の契機（モデルロード境界を含む）では typo ストアのロックを持って書く。import は状態ロックの中で保存する（§4.5）。
補正の照会も typo ストアのロックを取るので、保存が終わるまで待つ。保存の失敗は stderr ではなく構造化ログ（`typo_store_save_failed`）に出す。
学習を止めている間（同 §12.12.2）も保存は止めないので、止めたまま終了しても、止める前の未保存の観測と import の内容は
`learning.tsv` と同じ終了経路で保存する。忘却・全削除の書き込みの間は flush を見送る（§4.5）。
本節は終了経路ごとの flush の保証、burst 先頭の同期 flush、失われうる量、起動時の読み込みの再試行の正典であり、
`docs/user-learning-enhancement-spec.md` §3.1.1 と `docs/windows-tsf-host-architecture.md`「学習」から参照される。

### 11.1 終了経路の区分

終了経路を次の 3 区分で扱う。

- **保証**：未保存の観測を書き出してから終了する。失われる観測は 0 件。
- **best-effort**：終了処理へ到達できれば書き出すが、OS が与える猶予に依存するため成立を約束しない。失われる量は §11.3 の上限に従う。
- **対象外**：終了処理が走らない。失われる量は §11.3 の上限に従う。

| 終了経路 | 区分 |
|---|---|
| `FlushLearningStore()` の明示呼び出し、モデルロード境界 | 保証（pipe の待ち受けの前を除く。下記） |
| `SIGINT` / `SIGTERM`、`CTRL_C_EVENT` / `CTRL_BREAK_EVENT` | 保証 |
| stdio モードで stdin が EOF になったときの正常終了 | 保証 |
| stdio モードで stdout の応答書込みに失敗したとき（broken pipe を含む）の正常終了 | 保証 |
| pipe モードで停止要求を検出したあとの正常終了 | 保証 |
| コンソールウィンドウの `×`（`CTRL_CLOSE_EVENT`） | best-effort |
| ログオフとシステムシャットダウン（`CTRL_LOGOFF_EVENT` / `CTRL_SHUTDOWN_EVENT`、およびセッション終了に伴うプロセス終了） | 対象外 |
| `TerminateProcess` 相当（タスクマネージャの強制終了、外部からの kill、クラッシュ） | 対象外 |

保存には `WriteTextFileAtomically` を使い、Windows では flush 用ファイルのオープンと
原子的置換で生じた一時的な共有違反・ロック違反を、各操作につき最大 500 ms、10 ms 間隔で再試行する。
再試行するのは、`FlushLearningStore()` の明示呼び出し、Host の終了時 flush、忘却・全削除・import の保存である。
観測の確定を契機とする flush、定期 flush、モデルロード前の flush は、応答や後続の処理を待たせる時間を抑えるため再試行しない。
1 回の試行で失敗したら dirty 状態のまま次の flush へ持ち越す。
新語候補の保存は、確定を含めて契機を問わず再試行する。
置換では `ERROR_ACCESS_DENIED` も再試行対象に含める。読取ハンドルが削除共有を許可しない場合にも
このエラーが返るためであり、アクセス権を変更して回避することはしない。
期限までに成功しなければ一時ファイルの除去を試み、置換前の保存内容を維持して失敗を返す。
一時ファイル自体の削除も拒否された場合は残置しうる。
DPAPI の失敗や移行元の不整合を再試行で無視したり、平文へ fallback したりしない。

保存とロック：Host は `learning.tsv` の複製を状態のロックの中で 1 回だけ取り、書き出しは privacy、確定観測などの writer、状態の
どのロックも持たずに行う。保存が長く止まっても、待つのは、その保存を起こした要求、
同じ接続の後続の要求、次に挙げる待ち合わせをする処理だけである。Host は接続ごとに要求を 1 件ずつ順に処理するので、
確定した TIP の次の候補照会も保存の終わりを待つ。待たずに応答するのは、別の接続の要求である。

- 保存は、複製を取った時点から書き終えるまでとする。確定は、複製を取った後、書き出す前に、typo の保存も済ませるので、
  保存を待つ処理はその分も待つ。
- 保存は同時に 1 つだけ走らせる。明示 flush、終了時 flush、モデルロード前の flush、忘却・全削除、import は、進行中の保存が
  終わるのを待つ。確定と定期 flush は待たず、保存の間に来た契機は flush worker が次の保存で書く。待つ処理がある間は、
  確定と定期 flush は新しい保存を始めない。確定が続いても、待つ処理が先へ進めるようにするためである。
- 保存中に受けた観測は、その保存が成功しても未保存として残し、次の保存で書く。保存が失敗したら（例外で抜けた場合を含む）、
  複製に入っていた観測も未保存に戻して次の flush で書く。
- 例外は忘却・全削除で、writer の mutex を持ったまま書き出す（§4.5）。その間、確定は待つ。待っている確定は privacy の guard を
  持つので、guard を取る照会も待ちうる。忘却・全削除・import が writer の mutex を取った後に定期 flush が始まり、その終わりを
  待つ間も同じである。
- 対象は `learning.tsv` である。英語の学習と新語候補の保存は、次の段落に従う。typo の保存は、契機になった処理のロックの中で走る。

英語の学習と新語候補の保存：どちらも変更のたびに保存し、忘却・全削除を除いて、書き出しは `learning.tsv` と同じく privacy、writer、
状態のどのロックも持たずに行う。保存が長く止まったときに待つ範囲も同じだが、同じストアの保存を起こした別の要求は、
次に挙げる番も待つ。

- ストアごとに保存の番を 1 つ置き、保存は番を取った処理だけが行う。複製は番が来てから取るので、番より前の変更をすべて含み、
  後の保存が前の保存より古い内容を書くことは無い。番を待つ間に先の保存が自分の変更も書いていれば、書かずに成功とする。
- 確定は記録までをロックの中で行い、`learning.tsv` の書き出しを終えてから番を待つ。番を持つ忘却・全削除が
  `learning.tsv` の保存の終わりを待つことがあるので、逆の順にはしない。確定の応答は、番を待って保存した後に返す。
- 学習の忘却・全削除は英語の学習の番を、`auto_word` の忘却・全削除は新語の番を、writer の mutex より先に取り、終わるまで持つ。
  先に始まった保存が終わってから消すので、消した行は書き戻されない。番を待つ間、確定は待たされない。
- 保存中の変更と、失敗した保存（例外で抜けた場合を含む）の変更は未保存として残り、同じストアの次の保存、明示 flush、
  終了時の flush で書く。終了時は、英語の学習と新語候補のそれぞれを、50 ms の間隔を空けて最大 3 回試みる。
- 起動時の掃除（`PrunePending`）で落とした新語は未保存に数えない。次の起動でも同じ語が落ちるためであり、
  要求を受けずに終わる Host が新語のファイルを書かないためでもある。

待ち受けの前の保存：pipe モードの Host は、pipe の待ち受けに成功するまで、かなと英語の学習を v2 ファイルへ、
新語候補を `auto_words.tsv` へ保存しない。
M7 ファイルから読んだ学習は、新しい観測が無くても未保存として扱う（`docs/user-learning-enhancement-spec.md` §3.1）。
待ち受けに失敗して終わる Host がこれを保存すると、先に動いている Host がその間に v2 ファイルへ保存した学習を、
古い内容で置き換える。待ち受けに失敗した Host は要求を受けていないので、保存せずに終わっても失う観測は無い。
待ち受けの前にモデルロード境界へ達した `learning.tsv` の保存は、待ち受けに成功した後に flush worker が行う。
typo の v1 からの移行、破損からの作り直し、残った v1 のストアの取り込みも、待ち受けに成功した後に行う
（`docs/typo-correction-learning-spec.md` §12.8「起動時の読み込みと破損時の復旧」）。
英語の学習は、待ち受けに成功した後に、英単語の確定、英語の候補を退けた確定（負の観測）、学習の忘却・全削除、import、
明示 flush、終了時の flush で保存する。定期 flush では保存しない。
stdio モードの Host は pipe を取らないので、この規則の対象にしない。

遅い保存の記録：Host の `learning.tsv`（v2）の保存が合計 200 ms 以上かかったら、終わったときに RuntimeLogger の
イベント `learning_save_slow`（`level=warn`）を 1 件書く。成功と失敗のどちらでも書き、契機（確定、定期、モデルロード前、明示、
終了時、忘却・全削除、import）を問わない。項目は `result`（`ok` / `error`）、合計の `latency_ms`、段ごとの時間に限り、
入力の内容、単語、件数、パスを載せない。届かなかった段は 0 とする。段は次の順に走る。
v2 のファイルがまだ無い保存では、M7 ファイルのロック待ちと確認が `serialize` の前にも走り、同じ段に加算する。

| 項目 | 段 |
|---|---|
| `prune_ms` | 上限と閾値による行の削除。忘却・全削除の保存では計らず 0 とする |
| `copy_ms` | ストアの複製。忘却・全削除の保存では計らず 0 とする |
| `prepare_ms` | 保存先の有無の確認と、解釈できない行があったファイルの退避 |
| `serialize_ms` | TSV の組み立て |
| `lock_wait_ms` | ファイルロックを待った時間 |
| `verify_ms` | 置き換える前に既存のファイルを読んで復号する確認 |
| `encrypt_ms` | 暗号化 |
| `write_ms` / `flush_ms` / `replace_ms` | 一時ファイルの書き込み、ディスクへの flush、置き換え |
| `cleanup_ms` | 保存の後の M7 ファイルの削除（そのためのロック待ちと v2 の読み戻しを含む） |

Host 内のロックと、進行中の保存の終わりを待つ時間は含めない。記録は状態のロックを放してから書く。
英単語の学習、typo、ユーザー辞書の保存は対象にしない。

終わらない保存の記録：`learning_save_slow` は保存が終わるまで出ない。保存の区間が始まってから 1 秒以上たっても続いているときに
Host が要求を受けると、その要求の処理に入る前に `learning_save_stalled`（`level=warn`）を書く。
区間は、状態のロックの中で走る `prune` と `copy`、ロックの外で走る `prepare` 以降の 2 つで、それぞれ最大 1 件とする。
ログを書けなかったときも書き直さない。
項目は、その時点の段の名前 `stage`（上の表の項目名から `_ms` を除いたもの）と、区間が始まってからの時間 `latency_ms` に限る。
要求が届かない間は書かない。記録の処理は Host 内の状態ロックを取らないので、保存を待たずに書ける。
Host は接続ごとに要求を 1 件ずつ処理するので、保存を起こした確定と同じ接続の次の要求は保存の後に届き、記録しない。
書くのは、別の接続（繋ぎ直した接続を含む）の要求と、定期保存の間に届いた要求である。

起動時の読み込みの再試行：読み込みで再試行するのは、Host の起動時に学習（かなと英語）・ユーザー辞書・typo・新語の各ストアを読むときだけである。
ストアのファイルの状態の確認、オープン、読み取りが共有違反・ロック違反・アクセス拒否で失敗したら、
10 ms 間隔で再試行する。待ち時間の上限 500 ms は全ストアの合計であり、ストアごとには与えない。読み込みは pipe の
待ち受けより前に走るので、複数のファイルが掴まれたままのときに、起動の遅れがストアの数だけ積み上がるのを避けるためである。
枠を使い切った後の読み込みは 1 回だけ試す。
例外は、typo の移行・作り直し・取り込みのために待ち受けの後に行う読み直しで、これには上限 500 ms の別の枠を与える。
後から読む新語と英語が枠を使い切っていると、一時的に掴まれた v1 の退避を読めないまま、破損した v2 を空で作り直し、
次の起動でも退避を取り込まないためである。この起動だけは、最初の接続への応答がさらに最大 500 ms 遅れうる。
どちらの枠も、ロックを持ったまま走る読み直し（ユーザー辞書の編集の前の `ReloadIfChanged`、保存や移行の中の読み戻し）、
破損したファイルの複写、CLI、診断には渡さない。これらの読み込みは 1 回だけ試す。復号の失敗、内容の破損、移行元の不整合も再試行しない。
期限までに読めなければ、読めないファイルとして扱う。元のファイルを変えず、次に読み込みが成功するまで保存を止める
（typo は、読めないファイルごとの判定を定める `docs/typo-correction-learning-spec.md` §12.8 に従う）。
アクセスを拒否された後に消えたファイルも、「無い」ではなく「読めない」とする。typo の v1 のストアは、
拒否されなくても、見つけた後、読み込みが済む前に消えれば「読めない」とする（同 §12.8「パス」）。
保存されていたストアを空のストアで置き換えないためである。

Host の終了時 flush は初回の保存に加え、失敗時に 50 ms 間隔で 2 回再試行する。
再試行を尽くしても保存できない場合は dirty 状態を維持し、stderr に失敗を記録する。
Windows Host の stderr が pipe の場合、`std::cerr` に出す診断は上限付き queue から専用 thread が書き込む。
Host が登録する llama のログ callback も同じ経路を使う。
読取側が止まっていても `std::cerr` の配送待ちによって main と学習 worker を止めず、
終了時の取消は診断 thread の書込みに限定し、
学習ファイル I/O を取り消さない。改行までの1行を組み立ててから queue に入れ、
queue と組立中の行はそれぞれ 64 KiB を上限とする。残容量に収まらない行は行全体を破棄し、
1行の上限を超えた場合は次の改行まで破棄する。終了時の未完了行と、100 ms の排出猶予を
超えて残った診断も破棄しうるため、stderr への配送は best-effort とする。
外部ライブラリが C stdio で stderr に直接書く診断は、この queue と取消の対象外とする。
上表の保証は書込み可能な保存先を前提とし、恒久的なアクセス拒否やディスク障害による保存失敗まで
成功扱いにはしない。失敗診断は固定の `stage`、エラーの `category` と数値 `code` に限定し、
入力本文、暗号文、ファイルパス、OS のエラーメッセージを含めない。

`CTRL_CLOSE_EVENT` を保証に含めないのは、ハンドラへ与えられる猶予が有限で、しかも環境に依存するためである。
ConPTY を使う Windows Terminal では classic `conhost.exe` より短くなりうる。
Windows 11 build 22621 の実測では、classic `conhost.exe` の `×` で最終 flush が成立し、Windows Terminal の `×` では成立しなかった（DEV-791）。
`SetConsoleCtrlHandler` によるハンドラ登録は DEV-178 で入っており、登録漏れではない。
保証をこの経路の成立に賭けない。

ログオフとシャットダウンを対象外に置くのは、現行の実装がこれらのイベントで停止処理を行わないためである。
`inference-host/src/main.cpp` のコンソール制御ハンドラは `CTRL_C_EVENT` と `CTRL_BREAK_EVENT` と `CTRL_CLOSE_EVENT` だけを処理し、残りを既定ハンドラへ渡す。

製品構成の終了も対象外に入る。
`scripts/host-supervisor.ps1` は Host をウィンドウ非表示で起動し、停止要求を受けても稼働中の Host を落とさずに監督だけをやめる。
Host はログオンセッションの終了とともに終了する。
したがって製品構成で学習データを守るのは、終了時の書き出しではなく §11.3 の損失上限である。

### 11.2 失う量を減らす手段

現行の debounce では、静止した状態から 1 件だけ確定して即座に終了すると、その 1 件が丸ごと失われる。
終了経路をどれだけ網羅しても対象外の経路は救えないため、保存の契機を前へ倒す。

**burst 先頭の同期 flush** を導入する。

- 契機：未保存の観測が 0 件の状態で新しい観測を受けたとき。
- 条件：直近の保存成功から `learning_flush_interval_sec` 秒以上が経過していること。
- 動作：その観測を含めて `Save()` を同期実行し、`CommitObservation` の応答を返す前に永続化を終える。
- レート制限：直近の保存から `learning_flush_interval_sec` 秒未満なら即時保存せず、既存の件数契機と時間契機に委ねる。
- 保存中の観測：進行中の保存がある間に受けた観測は、その保存と同じ burst の続きとして扱い、即時保存しない。応答も保存を待たない。
  進行中の保存を待つ処理がある間（§11.1）に契機へ当たった観測は、flush worker が続けて保存する。

レート制限を置かないと、保存のたびに未保存件数が 0 へ戻るため次の 1 件が常に burst 先頭になり、確定ごとの同期保存に退化する。
これは DEV-11 が性能上の理由で退けた形である。
レート制限のもとでは追加の書き込みは 1 つの burst につき最大 1 回であり、時間契機が同じ burst に対して行う書き込みと同じ回数に収まる。

判定には既存の `learning_flush_interval_sec` を使い、新しい設定キーを追加しない。
経過時間の判定は直近の保存成功時刻を steady clock で保持して行う。
起動直後は保存の実績が無いため、最初の観測を即時保存の対象とする。
DEV-791 が再現させた「Host を起動し 1 件だけ確定して閉じる」操作は、この規定によって終了経路によらず保存される。

通常の観測時に `Save()` が失敗したときの扱いは変えない。
dirty と未保存件数を保ったまま stderr へ error を出し、次の観測または明示 flush で再試行する（`docs/user-learning-enhancement-spec.md` §3.1.1）。
即時保存の失敗を理由に `CommitObservation` を失敗させない。
Host の破棄時に flush が失敗した場合は 50 ms 間隔で最大 2 回再試行する。
再試行も失敗した場合は error を出したまま終了し、保存成功として扱わない。

### 11.3 失われうる最大量

`EngineConfig` の `learning_flush_every_n` と `learning_flush_interval_sec` の既定値（8 と 5）は
`docs/user-learning-enhancement-spec.md` §3.1.1 が正典である。どちらも `settings.json` には露出せず、
ビルド時の既定値として持つ。

この既定値のもとで、best-effort の経路と対象外の経路で失われうる観測は次の範囲に収まる。

- 件数：直近の保存以降に受けた観測のうち最大 7 件（8 件目で件数契機の保存が走るため）。
- 時間：未保存の観測列の先頭から最大 5 秒ぶん。
- 静止状態から再開した最初の 1 件は、応答を返した時点で §11.2 の即時保存が済んでいるので失われない（保存に成功した場合）。

この範囲は、保存がすぐに終わる場合のものである。保存が進行中のときは、その保存が書いている観測に加えて、
保存が終わるまでに受けた観測も失われうる。確定は進行中の保存を待たないので、保存が長く止まると、その数に上限は無い。

ユーザーへ見せる表現としては「保存を保証しない終了では、直前 5 秒以内に連続して行った確定のうち最大 7 件ぶんの学習が失われうる」と書ける。
保存が進行中のときは、この件数と時間は当てはまらないと添える。

### 11.4 実装の範囲

- §11.2 の burst 先頭の同期 flush は、`InferenceEngine::NoteLearningMutationLocked` が契機を判定して複製を取り、確定の処理が、応答を返す前に、ロックを放してから書く。設定キーは持たない。
- `CTRL_CLOSE_EVENT` の経路は best-effort とする。ConPTY で最終 flush が成立しないことは、本節のもとでは欠陥ではない。原因切り分けのための診断ログは任意とする。
- `host_engine_tests` は次の 2 点を検証する。静止後の 1 件が明示 flush なしで永続化されること。`learning_flush_interval_sec` 未満の間隔で続く観測が即時保存を繰り返さないこと。

### 11.5 実機検証との対応

DEV-759（人間ゲート）の検証項目は本節の区分に従う。
保証の経路は保持を必須とし、best-effort と対象外の経路は §11.3 の上限内であれば未達として記録しない。
実行手順と判定の区分は `docs/handoff/human-gate-batch-runbook.md`「Windows CLI / コンソールの別枠」に置き、記録項目は人間ゲートの課題本文が持つ。

## 12. CommitObservation の配送保証

本節は `docs/windows-tsf-host-architecture.md` の IPC メッセージ一覧から `CommitObservation` の
配送保証と冪等化の正典として参照される。

§11 は Host の中で観測が永続化されるまでの境界を定める。
本節はその手前、TIP から Host へ観測が届くまでの境界を定める。

### 12.1 配送保証の水準

`CommitObservation` の配送保証は **at-least-once** とする。
TIP は応答を待つ送信としてこれを扱い、応答を受け取れなかった観測を再送する。
Host は同じ観測を二度適用しないための冪等化を持つ。

exactly-once は採らない。
送信済みで応答を受け取れなかった観測について、TIP は Host が適用したかどうかを知る手段を持たない。
その状態で再送しない設計は確定 1 件ぶんの学習をまるごと失い、再送する設計は最悪でも重みの二重計上に留まる。
学習は頻度と時間減衰による重み付けであり、1 件の二重計上は候補順序を大きく動かさない。

### 12.2 冪等化キー

`CommitObservationRequest` は `observation_id` を持つ。
定義は `ipc/include/azookey/ipc/Payloads.h` にある。

- TIP は確定ごとに 1 つの `observation_id` を生成し、その観測を再送する間は同じ値を使う。
- 値は TIP インスタンス ID（Handshake の `client_id` と同じ値）で名前空間を切り、インスタンス内の連番を続ける。同一 Host に複数の TIP インスタンスが接続しても衝突しない。
- Envelope の `request_id` は冪等化キーに使わない。TIP は接続ごとに `request_id` を振り直すため、再接続をまたいで同じ観測を指せない。
- TIP インスタンス ID を生成できなかった場合、TIP は `observation_id` を空にする。衝突しうるキーを送るより、冪等化を諦めるほうが安全である。

`observation_id` を持たない payload は、本フィールド以前の TIP からの要求として空文字で受理する。
空の `observation_id` は冪等化の対象にせず、Host はそのまま適用する。

### 12.3 Host 側の冪等化

Host は適用済みの `observation_id` を上限つきの ring で保持し、既に適用した ID の要求を学習ストアにも converter にも渡さない。
重複と判定した要求にも `ok=true` を返す。TIP に再送をやめさせるのが目的であり、失敗として返すと再送が続く。

ring は永続化しない。
`Save()` の後、応答を返す前に Host が落ちた場合、再接続後の再送は新しい観測として適用され、その 1 件が二重計上される。
この窓を塞ぐには適用済み ID を学習データと同じ原子性で永続化する必要があり、§12.1 の判断のもとでは割に合わない。

ID は、観測をメモリ上の学習ストア（英語の学習を含む）へ記録したときに適用済みとする。その観測の保存が進行中のときに同じ ID が再送されたら、
Host は書き終える前に `ok=true` を返す。TIP はそこで再送をやめるので、保存が終わる前に Host が落ちると、その 1 件は失われうる。

### 12.4 TIP 側の再送

TIP は送信に失敗した観測と、送信したが応答を受け取れなかった観測を、確定の順序を保ったまま送信キューへ戻し、再接続後の接続で再送する。
応答を待たない `Cancel` は戻さない。切断とともに消えた `request_id` を指しているためである。

確定や Esc で候補要求を取り下げるとき、TIP は IPC worker がまだ取り出していない要求には `Cancel` を積まず、要求を捨てる。
`Cancel` を積むのは、送信中の要求に限る。
送信した後に接続が切れ、積み直されて再送を待つ要求を取り下げるときも、`Cancel` は積まない。
接続が無い間に取り下げる要求の `Cancel` が送信キューの上限を使うと、先に積んだ観測が捨てられるためである。

再送には 2 つの上限を置く。

- **キュー長の上限**：Host の停止が続いても TIP のメモリが際限なく伸びないようにする。上限を超えたぶんは古い側から捨てる。
- **1 件あたりの試行回数の上限**：Host が必ず失敗させる観測が 1 件あっても、`QueryCandidates` が飢えないようにする。送信キューは各周回で候補要求より先に処理されるため、この上限が無いと再送ループが変換そのものを止める。

キュー長の上限は、送信キューを伸ばすすべての経路で適用する。
Host が到達不能な間、worker は接続の再試行と backoff を繰り返すだけで送信キューを処理する経路へ入らない。
再送のときだけ切り詰める実装では、上限が守るべき停止区間においてキューが伸び続けるため、上限を置いた意味が無くなる。

いずれの上限も、上限に達して観測を捨てたことを runtime log の warn に残す。
試行回数の上限は `tsf-tip/src/TextService.cpp` の定数として持ち、設定キーには露出しない。

キュー長の上限は `ipc/include/azookey/ipc/Limits.h` に置き、Host と共有する。
Host 側 ring の深さは、この上限に transport が同時に受け付ける接続数の上限を掛けた値とする。
`InferenceEngine` は全接続で共有される単一インスタンスであり、Host 再起動後は複数の TIP インスタンスが同時に backlog を再送する。
ring を 1 インスタンスぶんの上限で切ると、ある TIP の適用済み ID がその TIP の再送より先に他の TIP の再送で追い出され、`observation_id` が防ぐはずの二重計上が起きる。

### 12.5 テスト

- `ipc_payloads_tests`：`observation_id` の round-trip と、フィールドを持たない payload が空文字で parse されること。
- `host_engine_tests`：同じ `observation_id` の二度目が学習ストアへ反映されないこと。空の `observation_id` が毎回適用されること。ring 深さを超えた ID が再び適用されること。他の TIP インスタンスが backlog を再送しきっても適用済み ID が追い出されないこと。
- `host_dispatcher_tests`：再送に `ok=true` を返し、かつ学習ストアを二重に更新しないこと。
- `tsf_tip_onkeydown_preedit_tests`：応答を返さずに落ちた Host の後、再接続先の Host が同じ `observation_id` を受け取ること。worker が動いていない間の enqueue でキュー長の上限が守られ、古い側から捨てられること。

## 13. ユーザー辞書・新語・lookup の CLI 契約

本節は `azookey_inference_host.exe` の `userdict` / `newwords` / `lookup` サブコマンドの契約と、
`user_dict.json` の排他・原子的な保存の正典であり、`docs/windows-tsf-host-architecture.md`「学習」と
`docs/auto-word-registration-spec.md` §7-3 から参照される。

- Debug CLI（M9 移行措置）として
  `azookey_inference_host.exe [--user-dict <path>] userdict ...` を提供する。
  `add` / `remove` は既定で起動中 Host へ IPC 送信し、未起動時や検証用の直接編集では
  `--offline` を付ける。`list` / `import <path-to-tsv>` / `export <path-to-json>` は
  永続ファイルを直接読み書きする。`list` / `export` は読み取り専用で読み込み、平文の
  `user_dict.json` の移行（`.bak` / `.enc` の作成）も、解釈できない JSON の隔離
  （`.corrupt.<stamp>`）も行わない。解釈できないファイルは `lookup` と同じく読み込み失敗
  として終了コード 1 を返す。`--dry-run` を付けた add / remove / import / export も
  読み取り専用で読み込み、辞書や export 先を変更せず、移行・隔離を行わない。
  version 3 以上の辞書では `list` 以外を dry-run も含めて終了コード 1 で断る（`docs/user-dictionary-pos-spec.md` §3.2）。
  通常の直接 writer（`--offline` の add / remove、`import`）は旧平文を `.bak` に保全して
  `.enc` へ移行する。解釈できない平文は `.corrupt.<stamp>` へ隔離し、終了コード 1 を返す。
- `userdict import` の TSV は
  `reading<TAB>surface<TAB>cid<TAB>mid<TAB>weight` の 5 列（後ろ 3 列は空可）を受け付ける。
  不正行は skip 件数として報告し、同一 `(surface, reading)` は既存 `Add` と同じく後勝ちで
  置換する。`userdict export` は `Save` と同じ JSON schema
  `{ "version": 1, "entries": [...] }`（品詞を持つ語があれば version 2）で書き出す。6 列目の品詞 ID と
  `--pos`・`--input-format`・`--conflict` は `docs/user-dictionary-pos-spec.md` §7.5 が定める。
- 新語候補（M36-A）の承認には
  `azookey_inference_host.exe [--learning <path>] newwords <list|confirm|reject> ...` を使う。
  `confirm` / `reject` は `userdict add` と同じく既定で起動中 Host へ IPC 送信し、
  直接編集は `--offline` を付けたときだけ行う。構文と出力は
  `docs/auto-word-registration-spec.md` §7-3 に従う。
- `userdict` / `newwords` の IPC 送信は、Host の pipe が無ければ約 100 ms で接続失敗とする。
  pipe はあるが空いた待ち受けが無い（Host が 1 本ずつ受け付けている途中の）ときは、
  呼び出しから合計 2 秒まで接続を待つ。待っている間に pipe が無くなれば、そこから約 100 ms で
  失敗する。複数の CLI を同時に起動しても、Host が稼働していれば順に接続できる。
- 接続後、handshake の応答は 2 秒まで待つ。ユーザー辞書の編集は、ファイルロックを待つ間も保存する間も
  Host の状態のロックを持たないので、handshake はそれを待たない。`userdict add` / `remove` と `newwords confirm` / `reject` の
  応答は、Host がその保存に使う上限（待ちの予算 5 秒と、flush・置換それぞれの一時競合の再試行予算）に
  1 秒を足した時間（7 秒）まで待つ。busy 接続と handshake の待ちを合わせると、失敗を表示するまで最悪約 11 秒かかる。
- Host の `AddUserWord` / `RemoveUserWord` は、要求の受信から数えて 5 秒を待ちの予算とする。予算は、同じ Host の
  他のユーザー辞書の編集の終わりを待つ時間と、ユーザー辞書のファイルロックを待つ時間を合わせて数える。
  予算を使い切ったとき、またはロックを取り読み直して保存を始める前の時点で予算を過ぎていたときは、保存せずに `ok=false` を返し、
  Health の `last_error` に `user dictionary busy` を残し、応答の `error` を `busy` にする。保存を始めた後は打ち切らない。
- CLI は Host の拒否を `running host rejected add: <error> (<説明>)`（`remove`）と表示する。
  `busy` の説明は、何も保存していないことと再試行を促す。`lock_failed` / `load_failed` は何も保存していないこと、`save_failed` は
  辞書を変えていないこと、`not_found` は語が辞書に無いこと、`unavailable` は Host がユーザー辞書を持たないことを示す。
  `invalid_request` と `not_authenticated` にも説明を添える。`invalid_pos` は品詞と語が合わないこと、`dictionary_too_new` は
  新しい版が書いた辞書なので変えないことを示す（`docs/user-dictionary-pos-spec.md` §7.1）。CLI の知らないコードは表示せず、
  `running host rejected add (unrecognized reason)` とする。`error` を持たない古い Host の応答では
  `running host rejected add`（`remove`）とだけ表示する。
  JSON 行の `error` はこの表示文で、`reason` に Host のコードを入れる（空白・制御文字・非 ASCII を除き 64 バイトまで。旧 Host の応答では省く）。
  `newwords confirm` / `reject` は、稼働中 Host が拒否したとき `ResolveNewWordResponse` の `error` のコードを
  JSON 行の `error` にそのまま載せる。`userdict` では同じ役割を `reason` が持つ。
- Host はファイルロックを取った後、ディスクのユーザー辞書を読み直してから編集する。暗号化ファイルの大きさ・最終書込み時刻・ファイル識別子（Windows では 128bit のファイル ID とボリュームのシリアル番号、Linux では inode）が、この Host が前回読み書きしたときから変わらず、
  その後メモリ上の辞書を変えていなければ、読み直しを省く（`load_skipped`）。他の writer は一時ファイルからの置換で書くので、識別子が変わる。
- したがって `userdict add` / `remove` で CLI が応答待ちを諦めた後に Host の編集が成功するのは、要求が Host に届くまでの時間と、
  読み直しと保存（DPAPI と flush・置換）に合わせて 2 秒より長くかかったときだけである。新語の確定・却下には待ちの予算が無い。保存の中では暗号化ファイル自体のロックも最大 5 秒待つ。待たされるのは外側のロックを取らない古いプロセスと競合したときだけだが、この待ちは CLI の 7 秒の計算に入っていない。
  CLI の時間切れの表示は、変更が後から成功しうることと、`userdict list`（`newwords list`）で確かめることを示す。
- Host は、ユーザー辞書の追加・削除と新語の確定・却下を 1 件ずつ RuntimeLogger のイベント `persistent_edit` に記録する。
  項目は `trace_id`、`request_id`、`op`（`user_dict_add` / `user_dict_remove` / `new_word_resolve`。テキスト形式の辞書の取り込みの `user_dict_import` は `docs/user-dictionary-pos-spec.md` §6.8）、`result`、
  同じ Host の編集を待った時間 `writer_wait_ms`、ファイルロックを待った時間 `lock_wait_ms`、`load_ms`、`load_skipped`、
  `save_ms` と、受信からの経過時間 `total_ms` である。受信時刻はレコードの時刻から `total_ms` を引いて求める。
  単語と読みは記録しない。新語の確定・却下はファイルロックを取らないので、待ちと保存を合わせて `save_ms` に入れる。
- M11 / M30 の設定アプリ完成後も、`userdict` サブコマンドは v1.x の診断・移行用
  CLI として併存させる。GUI が通常操作面になった後も、CI やサポート手順から再現できる
  低レベル操作面として削除しない。
- 辞書と学習履歴の診断には、Host を起動しない読み取り専用 CLI を使う。
  構文は `azookey_inference_host.exe [--learning <path>] [--user-dict <path>] lookup`
  `--mode <exact|prefix|surface> --query <text> [--format <json|tsv>]` とする。
  `exact` と `prefix` は reading を、`surface` は表層形を比較する。
  比較は UTF-8 バイト列の完全一致または前方一致とし、正規化しない。
  `--query` は空文字列を許可しない。
  CLI 引数の文字コードは `docs/windows-tsf-host-architecture.md`「Host CLI 引数」の契約に従う。
  JSON は一致ごとに `op`、`ok`、`mode`、`query`、`source`、`reading`、`surface` と
  source 固有の値を 1 オブジェクトずつ出力する。
  JSON オブジェクトのキー順は規定しない。
  `user_dict` は存在する `cid`、`mid`、`weight`、`pos`（`docs/user-dictionary-pos-spec.md` §7.5。TSV の列には足さない）を、`learning` は `weight` と
  `last_updated_epoch_sec` を source 固有の値として出力する。
  該当なしの場合は `count: 0` の JSON を 1 行出力し、TSV では何も出力しない。
  TSV の列は `source`、`reading`、`surface`、`cid`、`mid`、`weight`、
  `last_updated_epoch_sec` の順とする。
  結果は reading、surface、source の昇順で固定する。
  この CLI はディレクトリ作成、legacy file migration、quarantine、保存を行わない。
  `user_dict.json` の読み取りは `AcquireExclusiveFileLockForPath` の保持中に行い、
  ロックを取得できない場合は exit code 1 とする。
  どちらかの入力ファイルを読み込めない場合は部分結果を返さず、exit code 1 とする。
  したがって破損ファイルの調査でも入力ファイルを変更しない。
- `user_dict.json` の直接編集経路は、共有ファイル単位の排他ロック
  (`learning/include/azookey/learning/FileLock.h`) を取得してから
  read-modify-write を行う。Host の `AddUserWord` / `RemoveUserWord` も同じロック下で、
  ディスク上の辞書ファイルが存在する場合は再読込してから更新し、Host メモリ上の stale な辞書で
  CLI / Settings 側の変更を上書きしない。
- 保存時は一時ファイルへ書き込んでから replace し、書き込み中クラッシュによる
  既存ファイル破損を避ける（`learning/src/AtomicFile.h`）。一時ファイルは
  `FlushFileBuffers` / `fsync` で flush 後、`MoveFileExW(MOVEFILE_REPLACE_EXISTING |
  MOVEFILE_WRITE_THROUGH)` で原子的に置換し、置換途中のクラッシュでも既存ファイルを
  無傷に保つ。

## 14. 共有ユーザーデータの writer 責務

本節は `docs/windows-tsf-host-architecture.md`「設定（SettingsStore）」「共有ユーザーデータの writer 責務」、
`docs/settings-app-spec.md` §3.3・§3.7、`docs/bracket-pairing-spec.md`、
`docs/handoff/human-gate-batch-runbook.md`、`plans/windows-port-roadmap.md` M11 から参照される。
対象には学習データ以外の共有ファイル（`settings.json`、`host_run_state.txt`）も含む。
writer を 1 か所で列挙しないと、ロックを取らない書き手を見落とすためである。


`%LOCALAPPDATA%\azooKey\` 配下の共有ファイルは、直接書き込めるプロセスをファイルごとに固定する。
`FileLock.h` の排他は、書き手全員がロックを取ることを前提にしているため、誰が writer になり得るかを決めていないと、取り忘れた側の上書きが last-writer-wins で通ってしまう。
writer には内容を書き換える操作だけでなく、対象ファイルを rename / 削除する操作も含める。

| ファイル | 直接書き込むプロセス | 読み取り | 排他 |
|---|---|---|---|
| `user_dict.json.enc` | Host（`AddUserWord` / `RemoveUserWord`、`ImportUserDictionaryText`。`docs/user-dictionary-pos-spec.md` §6.8）、`userdict` CLI（`--offline` の add / remove、`import`） | Host、`userdict` CLI（`list` / `export`）、`lookup` CLI | `AcquireExclusiveFileLockForPath` + atomic replace |
| `settings.json` | 設定アプリ（保存、保存前の parse 失敗時の quarantine rename）、Host（parse 失敗時の quarantine rename、SafeMode 突入時の `safeMode` 記録。`docs/host-availability-spec.md` §8.5.3）、TIP（入力インジケーターのメニューによる `liveConversion` / `predictionEnabled` の 2 キーだけ。`docs/tsf-deep-integration-spec.md` §4.5） | Host（`SettingsStore::Load` / `Reload`） | `AcquireExclusiveFileLockForPath` + atomic replace（保存側）／同一ロック区間内の read → parse → rename（設定アプリと Host。下記） |
| `learning.v2.tsv.enc`（v2 移行前は `learning.tsv.enc` を読むだけ） | Host のみ | Host、`lookup` CLI、`azookey_bench --personal-eval`（`LoadReadOnly` でロックを取らずに読み、書き換えない。`docs/conversion-quality-benchmark-spec.md` §15.2） | Host 内で直列化（debounce flush、`docs/user-learning-enhancement-spec.md` §3.1.1）し、保存時に `AcquireExclusiveFileLockForPath` + atomic replace |
| `english_learning.v2.tsv.enc`（v2 移行前は `english_learning.tsv.enc` を読むだけ） | Host のみ（M60 の英単語確定。`docs/inline-english-candidate-spec.md` §5） | Host | Host 内で直列化し、確定のたびに `AcquireExclusiveFileLockForPath` + atomic replace。失敗時は次の保存、明示 flush、終了時に再試行する（§11.1） |
| `reranker_trace.jsonl.enc` | Host のみ | Host | 保存先ごとに読み込み、更新、削除を直列化し、保存は atomic replace（[ニューラルリランカー仕様](neural-reranker-spec.md) §6.1） |
| `data\host_run_state.txt` | pipe モードの Host のみ（起動時の実行中の印、正常終了時の消去。`docs/host-availability-spec.md` §8.5.3） | 同じ Host（次の起動時） | `AcquireExclusiveFileLockForPath` + atomic replace。印を書いた Host が生きている間は重複起動側が触れず、終了時は自分の印だけを消す |
| `typo_learning.v2.db.enc`（v2 移行前は `typo_corrections.tsv.enc`。移行後の `typo_corrections.v1.tsv.bak.enc` を含む） | Host のみ（`docs/typo-correction-learning-spec.md` §12.8） | Host | Host 内で直列化し、保存時に `AcquireExclusiveFileLockForPath` + atomic replace（v2 は `RewriteProtectedText`、ほかは `WriteProtectedText`。論理パスは `docs/typo-correction-learning-spec.md` §12.8「パス」） |
| `auto_words.tsv.enc` | Host（マイニング、`ResolveNewWord`、起動時の `PrunePending`）、`newwords` CLI（`--offline` の confirm / reject） | Host、`newwords` CLI（`list`） | `AcquireExclusiveFileLockForPath` + atomic replace。`--offline` は Host 停止中に限る（`docs/auto-word-registration-spec.md` §7-3） |

拡張子 `.enc` のない旧平文ファイルは移行元であり、移行時は `.bak` を保全する。

- 設定アプリは `user_dict.json.enc` を直接開かない。v1.0 の学習ペインのユーザー辞書タブ（`docs/settings-app-spec.md` §3.7）も M30 / M49 の辞書 GUI も、Host への IPC（`AddUserWord` / `RemoveUserWord` と §4 のストア操作）を経由する。
  この制約は版によらない。辞書 GUI が完成しても、設定アプリは `user_dict.json.enc` の直接 writer にはならない。
- したがって `user_dict.json.enc` に対する独立した直接 writer は Host と `userdict` CLI の二つであり、「Host と設定アプリ」という組み合わせは設計上存在しない。
  プロセス間ロックの実機確認は、稼働中 Host への IPC 経由 `userdict add` と、別プロセスの `userdict add --offline` を重ねて行う（Human Gate は DEV-758、手順は `docs/handoff/human-gate-batch-runbook.md`）。
- `userdict export` は読み出した内容を引数のパスへ書くだけで、`user_dict.json.enc` 自体は変更しない。`user_dict.json.enc` に対する writer 操作は `--offline` の add / remove と `import` である。
- `settings.json` を保存するのは設定アプリと、SafeMode 記録・ベンチマーク履歴追記を行う Host と、入力インジケーターのメニューでライブ変換・予測を切り替える TIP である。TIP も Host と同じく、同じファイルロックの下で対象の 1 キーだけを合成して atomic replace し、読めない・解釈できないファイルは書き換えず隔離もしない。ロックが取れなければ書かない。Host は同じファイルロックの下でディスク上の内容へ対象キーだけを合成して atomic replace し、読めない・解釈できないファイルは書き換えない。設定アプリの保存は `safeMode` と `model.benchmarkHistory` を保つ。履歴の形式・保持規則は `model-management-spec.md` §7.1 に従う。
  どちらも mutator である。
  設定アプリは保存前の read-modify-write で JSON の parse に失敗したとき、Host は `SettingsStore::Load` / `Reload` で parse に失敗したときに、`settings.json` を `.invalid*` へ rename する。
  ロックを取らずに読むと、Host が破損した内容を読んでから rename するまでの間に設定アプリが atomic replace で正常なファイルを置いたとき、Host はその新しいファイルを quarantine し、保存した設定が消える。
  したがって「設定アプリだけが書くので競合しない」とは扱わない。この競合は、保存と Host の read から quarantine までを同一の named mutex 下で直列化し、quarantine の条件を内容の不正だけに絞ることで解消する（DEV-806 で確定。実装は DEV-808、GitHub Issue #278 はその mirror）。契約は次の 4 点である。

  1. **単一ロック区間** — Host は `settings.json` の存在確認・読み取り・parse・quarantine rename を、`AcquireExclusiveFileLockForPath`（`FileLock.h`）で取得した一つのロック保持区間の中で行う。設定アプリの保存が取るのと同じ named mutex（`MutexNameForPath` が正規化した絶対パスから導出）である。
     読み取りと rename を別々のロック区間に分けたり、ロック外で読んでから再検証して rename する（double-check）形は採らない。ロック保持区間は数 KB の JSON の読み取りと parse で閉じるため、保存側が待たされる時間は問題にならない。
  2. **quarantine は parse 失敗時だけ** — 設定アプリと Host は、ファイルを開けなかったときや読み取りに失敗したときは rename しない。
     open の失敗は破損を意味しない（他プロセスの共有違反、ウイルス対策ソフトやバックアップによる一時的なロックでも起きる）。読み取り失敗で rename すると、破損していない `settings.json` を退避してしまう。
  3. **ロックを取れなければ rename しない** — timeout までにロックを取得できなかったときは quarantine を行わない。ロックを持たない rename は禁止する。
  4. **fallback の意味** — quarantine の有無によらず、`Load`（Host 起動時）は既定値で継続し、`Reload`（`UpdateConfig`）は error を返して現在の runtime 設定を維持する。「維持する」は `SettingsStore::settings()` の値を含む（`EngineConfig` だけではない）。
- quarantine を廃して破損した `settings.json` をそのまま残す案は採らない。rename には、次回の保存で正常なファイルが復帰し、破損した内容は `.invalid*` として残り、ユーザーが手で消さなくてよいという利点がある。
  残す案でも `azookey_diag` の D-012 は不正を検出できるが、破損したファイルが残る限り Host は既定値で動き続け、復帰には設定アプリでの保存か手動削除が要る。上の 4 点は、この利点を保ったまま、正常なファイルを消す 2 つの経路（読み取り失敗での rename と、read から rename までの競合）だけを塞ぐ。
- 設定アプリの保存経路が満たす契約は次の 3 点である。一時ファイルへ書いて flush してから原子的に置換し、途中経過を `settings.json` として残さないこと。`user_dict.json` と同じく、正規化した絶対パスから導出した named mutex で read-modify-write 全体を排他すること。
  `WriteTextFileAtomically` は `learning/include/azookey/learning/AtomicFile.h` の公開 header とし、設定アプリと Host 側コンポーネントが同じ atomic replace 実装を使う。設定アプリは公開 include path を参照し、`settings.json` の実パスに対する共有ロックを取得してから helper を呼ぶ。
  保存前の parse に失敗した場合は、同じロック区間内で破損ファイルを `.invalid*` へ退避してから新しい設定を書き、退避したことを設定 UI に警告として表示する。退避に失敗した場合は保存せず、元のファイルを残す。
- `learning.tsv` の writer は Host だけで、supervisor が per-user mutex で Host を単一化する（`docs/windows-tsf-host-architecture.md`「Host の起動と再起動」）。
  ファイル単位ロックを取らないため、同一ユーザーで Host を二重に起動した状態は writer が二つある状態であり、想定しない。
  待ち受けに失敗した pipe モードの Host は、学習を保存せずに終わる（§11.1「待ち受けの前の保存」）。
- named mutex 名は正規化した絶対パスから導出する（`FileLock.h` の `MutexNameForPath`）。
  二つの writer が排他されるのは同じ実パスを解決したときに限るため、`--user-dict` で別パスを与えた検証はロックの確認にならない。

## 15. ペルソナの算出と `QueryPersona`

本節は設定アプリの「入力の傾向」タブ（§3）と、校正の検出（`docs/proofread-view-spec.md` §2.8）が使う
ペルソナの算出と読み出しの契約を定める。実装は `learning/include/azookey/learning/Persona.h` と
`QueryPersona`（`ipc/include/azookey/ipc/Payloads.h` の `QueryPersonaResponse`）である。

### 15.1 比率と `Persona`

かなの学習ストアの全件から以下の比率を算出する。

- 敬語率: 「ます/です/いただく」を含む確定の割合
- カジュアル率: 「だよ/だね/じゃん」を含む確定の割合
- 技術率: 英数字 + アンダースコア識別子の割合
- 顔文字率: 顔文字（記号 3〜10 連）の割合

これを `Persona` 構造体で表現する。

```cpp
struct Persona {
    double polite_ratio;
    double casual_ratio;
    double technical_ratio;
    double kaomoji_ratio;
    uint64_t sample_count;  // 分母の確定回数（§15.2）
};
```

毎日 1 回（起動時 + 24h）バックグラウンドで再計算してキャッシュする（§15.3）。

### 15.2 算出の近似

`LearningStore` は確定した文を持たず、`(reading, surface)` ごとの集約行だけを持つ。このため各比率は、
集約行の surface を分類し、`commit_count` で重み付けした割合として求める。分母は総 `commit_count` で、
確定の無い行（拒否だけの行）は数えない。対象はかなの学習チャネルだけで、英語チャネル・typo・auto_word は含めない。
分類の細部（記号とみなさない文字の範囲）は `learning/include/azookey/learning/Persona.h` のコメントが正典である。

| 比率 | surface の条件 |
|---|---|
| `polite_ratio` | 「ます」「です」「いただ」のいずれかを含む |
| `casual_ratio` | 「だよ」「だね」「じゃん」のいずれかを含む |
| `technical_ratio` | ASCII の英字・数字・`_` だけから成り、2 文字以上で、英字を 1 つ以上含む |
| `kaomoji_ratio` | 記号（ASCII の英数字、かな、漢字、全角英数字、空白、文の句読点 `、。，．「」『』…‥` 以外の文字）が 3〜10 個続く箇所を含む |

surface は文節単位なので、「だ」「よ」のように別々の文節で確定した語尾は数えない。4 比率は独立に数えるので、
合計は 1 にならない。

### 15.3 再計算とキャッシュ

Host の学習 flush worker が、起動時（学習ストアのロード後）と、前回の算出から 24 時間ごとに再計算する。
学習の全削除（§4.6）、個別の忘却（§4.2）、インポート（§4.4）の直後にも再計算する。未算出のまま `QueryPersona` を受けたときは、その場で算出する。バッテリ駆動時の間隔延長（`docs/copilot-pc-backend-spec.md`）は扱わない。

### 15.4 設定アプリへの経路

設定アプリは `QueryPersona`（要求 payload は空オブジェクト）でキャッシュを読む。Host は capability `persona` を告知する。

| 応答フィールド | 型 | 意味 |
|---|---|---|
| `ok` / `error` | bool / str | 失敗時は `not_authenticated` か `store_unavailable`（学習ストアが無い） |
| `polite_ratio` ほか 3 比率 | 0〜1 の数 | §15.2 の比率 |
| `sample_count` | uint | 分母の確定回数。0 のときは 4 比率とも 0 で、設定アプリは「データ不足」と示す |
| `computed_at_epoch_sec` | uint | 算出時刻 |

応答は比率と件数だけを持ち、surface や読みを含めない。
