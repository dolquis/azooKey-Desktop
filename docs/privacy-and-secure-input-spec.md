---
kind: spec
milestones: [M33, M46]
canonical_for: ["プライバシー / セーフ入力モード"]
---

# プライバシー / セーフ入力モード 仕様

対象リポジトリ: dolquis/azooKey-Desktop
関連: `plans/windows-port-roadmap.md` M7 / M16 / M34 / M48、
      `docs/observability-spec.md` §7 (M41 ログ)、
      `docs/typo-correction-learning-spec.md`、
      `docs/app-profile-spec.md`（M48）

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§12 | M46 |
| §7 の `crashReportConsent` | M33 |

## 1. 目的

AI 変換 / 学習 / 外部 API / ログが扱う情報をユーザーが制御できるように
し、パスワード欄や機密入力時に自動で安全側に倒す。IME は機密入力を扱う
ため、本機能は M16（Magic Conversion / OpenAI API）と M34（DPAPI 暗号化）
の **設計前提条件** として「ユーザーが AI / 学習を停止できる」契約を
確立する。M46 は M16 の hard prerequisite ではない。M46 の判定が無い
構成で M16 を動かすと、secure アプリ向けのプライバシー保護に欠落が生じる。

## 2. 設計原則

- **secure は最優先**: temporary mode（将来）/ app profile（M48）/
  M55 typo / M57 ModernBERT の全てに優先する
- **fail closed** — AI 送信では判定不能な入力を抑止する。入力 scope が未提供
  （§4.3 の `NoProperty`。プロパティが無いか、`GetValue` が成功または `E_FAIL` で値が空）の
  場合は、scope 軸を通常として扱い、フォーカス欄と入力先アプリの判定を適用する。
- **ローカル完結**: クラウド送信は明示同意なしに発生しない。
  Host と同梱の ONNX Runtime（ORT）は推論テレメトリを自らネットワークへ送信しない。
  ORT の ETW イベントの収集と送信は Windows の診断データ設定に従う。イベントの扱いは §8 に従う
- **可逆**: secure 状態は通常アプリへ復帰すれば自動解除される
- **透明性**: 現在のモードはユーザーが常に確認できる

## 3. モード定義

| モード | 学習 | 予測 | LLM / 外部 API | ログ | 用途 |
|---|---|---|---|---|---|
| `normal` | ON | ON | 設定に従う（外部 AI は `privacy.externalAiConsent` の同意が要る。§5.2） | 通常 | 普段使い |
| `private` | OFF | ON | local のみ | 最小 | 学習させたくない入力 |
| `secure` | OFF | OFF | OFF | エラーのみ | パスワード / 秘密情報 |
| `offline` | ON | ON | local のみ | 通常 | ネットワーク禁止 |
| `custom` | 個別指定 | 個別指定 | 個別指定 | 個別指定 | 上級者向け |

入力の文字列を含まないメタ情報は、`private` のログの「最小」に当たる。
`AZOOKEY_LOG_STATE=1` を明示したときだけ書く `tip_state` のメタ項目（`docs/observability-spec.md` §7.2）は、`private` でも書く。
本文項目は、詳細ログが許可されないので書かない（§8、`docs/observability-spec.md` §7.6）。

`offline` のネットワーク禁止は、外部 AI に加えて公開アセットの取得にも及ぶ。
Host での適用は `docs/auto-word-registration-spec.md` §9（trending）と `docs/azdic-physical-layer-spec.md` §15.14（neologd pack）に従う。
更新の確認（`docs/sideload-packaging-spec.md` §6）は `offline` と `secure` の間は行わない（`custom` の `externalAi` とは連動しない）。送る情報はそちらの §6.2 が定める。

既定モードは `normal`。ユーザーが明示的に変更しない限り、自動 secure
判定（§4）でのみ一時的に `secure` へ落とす。

`custom`（個別指定）は固定プリセットを持たず、learning / prediction /
external-AI / AI-candidate / detailed-logging の 5 軸をユーザーが個別に
指定する上級者向けモードである。各軸を永続化する per-axis スキーマと
許可軸への解決は §5.2 / §7（`privacy.custom`）で定義する。

## 4. 自動 secure 判定

本章の自動 secure 判定は **`privacy.autoSecureInput`（§7、既定 `true`）が有効なときのみ**
動作する。`autoSecureInput=false` の場合、`secureApps` 一致・パスワード欄・URL パターンの
いずれの自動判定も行わず（§4.3 の解決不能時 fail-closed も含め auto-secure しない）、secure は
ユーザーが明示設定したときのみ有効になる。アプリによる IME 無効化への追従（§4.3）は
この自動判定に含めず、`autoSecureInput=false` でも secure とキー素通しを維持する。
AI 入力ゲート（§2、§4.3）は独立して働く。パスワード欄、scope の読取失敗や 0 件、
入力先アプリの解決不能では、auto-secure を無効にしても AI 本文送信を許可しない。

以下のいずれかに該当した場合（`autoSecureInput` 有効時）、モードを一時的に `secure` とする:

| 判定 | 実装 | 優先 |
|---|---|---|
| `secureApps` リスト一致 | `ForegroundAppDetector` でプロセス名比較 | 1 |
| パスワード入力欄 | TSF context / UI Automation で取得可能なら | 2 |
| `secureUrlPatterns` 一致 | ブラウザの URL（取得可能なら） | 3 |

検出が難しい場合でも、**§4.1 の `secureApps` ベースの自動切替は必ず
実装する**。

### 4.1 `secureApps`（バンドル既定リスト + ユーザー追加）

`secureApps` の実効リストは **2 層**で構成する。両層とも実行ファイル
basename の **大文字小文字を無視**（`lower()` 正規化して比較）する。

1. **バンドル既定リスト** `kDefaultSecureApps`（コード内定数。アプリと
   一緒にバージョン管理され、リリースでのみ更新される）:

```json
[
  "keepass.exe",
  "keepassxc.exe",
  "1password.exe",
  "bitwarden.exe",
  "lastpass.exe",
  "credentialuibroker.exe",
  "lsass.exe"
]
```

2. **ユーザー追加リスト** `privacy.secureApps`（設定。既定 `[]`）。
   ユーザーが独自に追加するアプリのみを保持し、**バンドル既定を再掲しない**
   （§7 schema の既定が `[]` なのはこのため）。

実効判定は `effectiveSecureApps = kDefaultSecureApps ∪ lower(privacy.secureApps)`。
`ForegroundApp.process_name`（§4.2、照合時に大文字小文字を無視）が実効集合に含まれる
場合、`autoSecureInput` 有効時（§4 前段）に自動 secure とする。`lsass.exe` は
Windows の UAC 認証ダイアログで前面に来ることがあるため保険として含める。

> **バンドル既定の無効化（将来）**: 特定のバンドル既定をユーザーが個別に
> 無効化する用途（`privacy.secureAppsDisabled` 等の減算）は M46 範囲外とし
> §12 の将来拡張で扱う。M46 では実効リストを「バンドル既定 ∪ ユーザー追加」
> とし、減算はサポートしない（プライバシーを緩める方向の操作は後送り）。

#### 4.1.1 バンドル既定リストの保守手順・更新元

- **更新元はリポジトリのみ**: `kDefaultSecureApps` はコード内の静的定数
  （`core/include/azookey/core/SecureApps.h`。TIP の照合と Host の設定パースが同じ
  ヘッダを共有するため、`tsf-tip/` ではなく `core/` に置く。実効リストの照合主体は
  TIP であり、Host は §5.1.1 のとおり前面アプリを解決しない）で定義し、
  **ネットワーク取得・テレメトリ駆動の自動更新は行わない**（§12 および
  `docs/app-profile-spec.md` §12「クラウド辞書はプライバシー上非対応」と整合）。
- **更新はアプリリリース経由**: エントリの追加・削除は通常の PR としてレビュー
  し、リリースに同梱して配布する。本 spec §4.1 のリストとコード定数は同一 PR で
  同期し、片方だけ更新しない。
- **掲載基準**: 広く認知された資格情報 / 秘密情報マネージャ、または OS の認証
  ブローカ（`CredentialUIBroker.exe` / `lsass.exe` 等）に限る。一般アプリは誤検出で
  ユーザーの学習機会を不必要に奪うため入れない。追加 PR には掲載基準を満たす
  根拠を記載する。
- **照合規約**: basename の完全一致（パス・引数を含めない）で `lower()` 比較する。
  ワイルドカード・正規表現は使わない（M46 範囲外）。

### 4.2 ForegroundAppDetector（共有・正準定義）

M46 が導入し M48（`docs/app-profile-spec.md`）と**共用する正準コンポーネント**。
入力先アプリにロードされた TIP の `tsf-tip/src/ForegroundAppDetector.cpp` に**単一
インスタンス**として実装し、自動 secure 判定（§4）と M48 の per-request
`app` フィールド（app-profile §3.1）の双方を、この 1 つの検出器から供給する
（二重実装を作らない。`docs/windows-tsf-host-architecture.md` のコンポーネント
一覧と整合）。app-profile §3 は本定義を参照し、再定義しない。

```cpp
struct ForegroundApp {                // core/include/azookey/core/AppProfileResolver.h
  std::string process_name;           // UTF-8 の実行ファイル basename
  std::string window_class;           // UTF-8 の同一プロセスのウィンドウクラス
  bool resolved{false};               // プロセス名の解決可否
};

class ForegroundAppDetector {
public:
  core::ForegroundApp Get();          // owner thread から同期取得
  std::string ProcessName();          // 実行ファイル名だけ。解決できなければ空
  void Invalidate();                  // キャッシュをクリア
};
```

型の正典は `core/include/azookey/core/AppProfileResolver.h`、検出器の宣言は
`tsf-tip/include/azookey/tsf/ForegroundAppDetector.h` に置く。プロセス名は照合側で
大文字小文字を無視して比較する。タイトル・タイトル hash は取得も保持もしない。

### 4.3 キャッシュ戦略・スレッド・解決機構・フェイルクローズ

`Get()` / `ProcessName()` / `Invalidate()` は TIP の owner thread から呼ぶ。検出器は
`GetModuleFileNameW(nullptr, ...)` で入力を受け取る同一プロセスの実行ファイルを取得し、
UTF-8 の basename を `Invalidate()` までキャッシュする。各 `Get()` で
`GetFocus()` と `GetAncestor(..., GA_ROOT)` を使い、同一プロセスのウィンドウだけを
対象に `GetClassNameW` でクラス名を取得する。クラスを取得できなければ空文字列とする。
`ProcessName()` はウィンドウを問い合わせず、キャッシュした basename だけを返す。IPC の `app` にはこれを使う。
500ms TTL や前面ウィンドウの WinEventHook は設けない。

モジュールパス取得失敗・バッファ不足・basename の UTF-8 変換失敗では
`resolved = false` とする。ウィンドウクラスの取得失敗だけでは unresolved にしない。
他プロセスを `OpenProcess` する設計ではなく、UIPI による他プロセス照会失敗を
この検出器の失敗条件として扱わない。

- **プライバシー軸**: `autoSecureInput = true` のとき、プロセス名の解決不能は secure 扱い。
- **プロファイル軸（M48）**: 解決不能時は `default` / グローバル設定を適用する。

**入力 scope 軸の扱い**: §4 表の優先 2（パスワード入力欄）は TSF の
`GUID_PROP_INPUTSCOPE` から判定する。scope が password / PIN と**積極的に判定
できたときだけ** secure とし、取得できない場合（property 未提供・同期読取セッション
の拒否・scope 0 件）は secure 側へ倒さない。前面アプリ軸の fail-closed が backstop
として働くうえ、`GUID_PROP_INPUTSCOPE` を提供しないアプリは珍しくなく、ここで倒すと
学習が無言で広範に停止するためである。

AI 送信には、フォーカス欄と入力 scope の両方が通常であることを求める。
次の場合は未提供（`NoProperty`）とし、AI 送信の scope 軸だけを通常として扱う。

- `GUID_PROP_INPUTSCOPE` が無い。
- `GetValue` が成功し、値が空（`VT_EMPTY`）である。
- `GetValue` が `E_FAIL` を返し、値が空（`VT_EMPTY`）である。WinUI 3 の `TextBox` は、
  欄の種類の指定が無いときにこの形で返し、指定があれば（パスワードと PIN を含む）その値を返す。
  WinUI 3 の `PasswordBox` は指定が無くても `IS_PASSWORD` を返す。メモ帳の本文は `E_FAIL` と空を返す。
  `E_FAIL` は一般的な失敗の値なので、本当の読取失敗をこの形で返すアプリとは区別できない。

フォーカス欄が `ES_PASSWORD` なら AI を抑止し、前面アプリ軸も `autoSecureInput` と
`secureApps` に従って secure を適用するため、これらで検出できるパスワード欄やアプリの
抑止は維持される。同期読取セッションの拒否（`SessionFailed`）、上の場合を除く scope の
読取失敗（`ReadFailed`）、scope 0 件（`Empty`）では AI 送信を抑止する。`GetInputScopes` が
成功しても、件数があるのに配列が NULL なら読取失敗とする。
`CombineInputGate` / `EvaluateInputGate`（`tsf-tip/src/AiInputGuard.cpp`）は
この規則で `ai_allowed` と `secure` を決める。
TIP の `ResolvePrivacy` は `autoSecureInput` で後者の自動 secure の適用を切り替え、
前者の AI 入力ゲートは維持する。`false` ではパスワード欄検出だけを理由とする学習・予測の
抑止も解除するが、`IS_PRIVATE` の学習抑止と明示的な secure 設定は維持する。
password/PIN と `IS_PRIVATE` が同時に返る場合も private の学習抑止を維持する。
`autoSecureInput=false` では `ES_PASSWORD` 形式のフォーカス欄でも入力 scope を調べ、
private の学習禁止を自動 secure とは独立に適用する。

開発用の詳細ログで本文を許可するには、通常の入力 scope の読取成功を要する。
未提供の場合も本文を抑止する（`docs/observability-spec.md` §7.6）。

**キーボード無効化された context**: context の `GUID_COMPARTMENT_KEYBOARD_DISABLED`
または `GUID_COMPARTMENT_EMPTYCONTEXT` が非 0 のとき（`IsContextKeyboardDisabled`）、
TIP はその context のキーを処理せずアプリへ素通しし、入力 scope の判定より前に
secure とする。Chromium 系ブラウザはパスワード欄の context にこの 2 つを設定し、
TSF は設定後も key event sink を呼ぶため、変換を止める責務は TIP にある。
キーの素通しはアプリによる IME 無効化への追従であり、`autoSecureInput` に依存しない。
compartment を読めない context は無効化されていないものとして扱う。

**`IS_PRIVATE`**: Chromium はパスワード欄の scope を `IS_PASSWORD` ではなく
`IS_PRIVATE` とし、InPrivate / incognito の通常欄にも同じ値を返す。scope だけでは
パスワード欄と区別できないため、`IS_PRIVATE` は secure にしない。学習と AI 送信
（ローカルの AI 整文を含む）を止め、予測は維持する。§3 の `private` は local の AI を
許すが、`IS_PRIVATE` では AI 送信軸の fail closed（scope が通常でない）が優先する。
password / PIN の scope が同時にあれば secure を優先する。

URL・メール・数値・検索欄の scope による入力挙動の切替は `docs/app-profile-spec.md` §13 が定め、本節の secure・学習・AI 送信の判定を変えない。

判定に使った compartment、scope 値（`InputScope` の数値）、分類、結果は、値が
変わったときだけ TIP の info ログ `input_gate` に記録する。入力本文は含めない。
同ログの `scope_status` は未提供を `no_property`、読取失敗を `read_failed` とする。
`get_value_hr` は `GetValue` の戻り値（符号付き HRESULT）で、`GetValue` を呼ばなかったときは書かない。
M16 の Human Gate では、メモ帳（WinUI 版）、Word、WinUI 3 の TextBox で
`scope_status` と `get_value_hr` を確認し、未提供と読取失敗のどちらの経路に入るかを記録する。

## 5. secure 中の挙動契約

TIP が `ResolvePrivacy` で secure と判定し、`secure_input_` が有効な間、以下を**強制抑止**する:

| 抑止対象 | 実装ポイント |
|---|---|
| 学習観測 IPC を送信しない | `tsf-tip/src/TextService.cpp::CommitSelected` が `ResolvePrivacy` で判定して `pending_commit_observation_` を捨て、`PostIpcSend` が `CommitObservation` / `CommitSegmentsObservation` / `ObserveTypo` / `CommitCorrection` を経路共通の choke point として落とす |
| `LearningStore::Observe` を呼ばない | `inference-host/src/Dispatcher.cpp` |
| `QueryPredictions` IPC を送信しない | `tsf-tip/src/TextService.cpp::QueryPendingPrediction` が同期送信の直前に `secure_input_` を確認して落とす。非同期送信は `PostIpcSend` の共通ゲートを通す |
| 予測の照会を変換器へ渡さない | `inference-host/src/Dispatcher.cpp::HandleQueryPredictions` が、要求の `secure` か Host 設定の secure（§5.1.1 の定義。SafeMode は含まない）のとき、照会を変換器へ渡さず予測 0 件の成功応答を返す |
| Magic Conversion を無効化 | `tsf-tip/src/TextService.cpp::BeginMagicConversion` が `ResolvePrivacy` で判定し、secure なら選択を読まずに案内だけの窓を出す（`docs/legacy-parity-spec.md` §4.1・§4.3）。`TransformSelectedText` の secure 由来の送信抑止は TIP が担い、Host も `inference-host/src/Dispatcher.cpp::HandleTransformSelectedText` で拒否する（§5.1.1） |
| OpenAI 等の外部 AI を `aiBackend=none` 強制 | `inference-host/src/AiBackend.cpp` |
| AI 整文と校正の本文を AI backend へ渡さない | `inference-host/src/Dispatcher.cpp::HandleQueryBatchConversion` が `ai-cleanup` を、`inference-host/src/Dispatcher.cpp::HandleDetectAnomalies` が校正を、要求の `secure` か Host 設定の secure のとき `AiBackend` を呼ばずに止める（§5.1.1） |
| ログに `reading` / `surface` を含めない | M41 logger の redaction（`docs/observability-spec.md` §7.6 優先順位 1。Debug / `AZOOKEY_LOG_BODY=1` でも secure 中は出力しない） |
| 候補生成は内蔵変換 + 既存辞書のみ | `inference-host/src/Dispatcher.cpp` |
| M55 補正候補の学習・適用を停止 | 学習: TIP の `tsf-tip/include/azookey/tsf/TypoCorrectionTracker.h` による検出を学習許可で止め、`PostIpcSend` が `ObserveTypo` を落とす。Host は `inference-host/src/Dispatcher.cpp::HandleObserveTypo` の学習ゲートで `learning/src/TypoLearningStore.cpp` への蓄積を拒否する（`typoCorrection.learnPersonalPatterns` が false の間も拒否する。`docs/typo-correction-learning-spec.md` §12.14）。確定の観測からの採用と拒否の記録は、`docs/typo-correction-learning-spec.md` §12.9.1 の記録の条件で止める。適用の停止は `docs/typo-correction-learning-spec.md` §12.12.2 の設計契約に従う |

### 5.1 判定の責務と許可軸

TIP は `TextService::ResolvePrivacy` で設定と入力先の検出結果を解決し、
`secure_input_` を使って送信・学習スナップショットを抑止する。Host は
`Dispatcher` の各要求処理で、その要求のフラグと設定を検査する。
共有するのは許可条件であり、状態を共有するゲートオブジェクトやモード遷移通知 API は設けない。

学習、予測、外部 AI、AI 候補生成、詳細ログは別の許可軸である。§3 / §5.2 は
各モードの意味を定義する。外部 AI の許可は AI 候補生成の許可を前提とし、
secure は全軸に優先する。これらの軸名は C++ の呼出 API を表さない。
private / custom の学習方針は secure 判定と独立した許可軸として解決する。

詳細ログの設定解決は `core::ParsePrivacyPolicy(settings)` が担い、
TIP は `TipAiSettings.privacy_policy` を保持し、入力先の条件と交差させてログへ渡す。
Host の `RuntimeSettings.privacy_policy` は学習ゲートの secure と学習許可の判定に用いる。
`core::PrivacyPolicy` の構造体既定は `secure = true`、
`detailed_logging_allowed = false`、`learning_allowed = false` であり、
判定コンテキスト省略時の安全側を表す。
設定ファイルがない場合や、有効な設定 object で `privacy` が欠ける場合の
実効モードは `normal`、詳細ログは不許可である。`privacy.mode` だけの欠落も
モードは `normal` に解決し、詳細ログは別途 `redactLogs` の条件で判定する。
設定の読取失敗・JSON 不正、
object でない設定または `privacy`、未知・型不正の `privacy.mode` は secure 相当とし、
学習、`QueryPredictions`、AI 送信を停止する。これを通常起動の既定と混同しない。
本文の出力条件は `docs/observability-spec.md` §7.6 に従う。

#### 5.1.1 判定主体と二段ゲート

本節は `docs/typo-correction-learning-spec.md` §12.12.2 / §12.13、
`docs/ai-backend-spec.md` §8、`docs/app-profile-spec.md` §5 から参照される。

| レイヤ | 判定入力 | 役割 |
|---|---|---|
| TIP | 設定、入力 scope、context の compartment、入力先アプリ | イベント時に secure と学習許可を判定し、学習不可なら送信・保留観測を抑止する |
| Host | 当該要求の privacy フラグ、接続の受理済み capability、グローバル設定 | 学習要求を独立に検査する。入力先を自ら検出しない |

`ObserveTypo`、`CommitObservation`、`CommitSegmentsObservation` は
イベントごとの `secure` と `learning_allowed` を運ぶ。Host が学習を許可するのは、
受理済み接続が `secure_flag` に対応し、Host 設定が非 secure かつ学習を許可し、当該要求の `secure == false` かつ
`learning_allowed == true` の場合に限る。欠落・型不正はそれぞれ
`true` / `false` の安全側で扱い、直近の `QueryCandidates` から推定しない。
TIP の学習フラグは `!secure`、グローバルモードの学習許可、app profile の
`privacyMode = private` による禁止、入力 scope `IS_PRIVATE` による禁止（§4.3）、
batch の学習対象条件をすべて満たす場合に
`learning_allowed = true` とする。グローバルの private / custom による禁止は
app profile の `privacyMode = normal` でも解除できない。
`QueryCandidates` にも両フラグを載せる。Host の候補要求処理は `secure` が true の要求を補正せず、
`learning_allowed` は補正適用の判定に用いない（`docs/typo-correction-learning-spec.md` §12.12.2）。wire 契約は
`docs/typo-correction-learning-spec.md` §12.13 と payload 定義を参照する。

入力先の実行ファイル名（`app`）は、`QueryCandidates`・確定・訂正の要求にだけ載せる。TIP は secure のとき、学習を許可しない
とき、プロセス名を解決できないときには載せず、フルパス、ウィンドウクラス、タイトルは常に載せない。Host は `secure` が true か
`learning_allowed` が false の `QueryCandidates` の `app` を使わず、記録を許可しない確定・訂正からは何も残さない。Host が
名前をディスクに残すのは、`typoCorrection.recordAppName` が true の間の打ち間違いの記録だけとし
（`docs/typo-correction-learning-spec.md` §12.12）、ログには出さない。

Host は `SettingsStore::LockPrivacyPolicy()` の `PrivacyGuard` を学習判定から
メモリ上の学習ストアへの記録まで保持する。同じ専用 mutex を使う `PublishPrivacyPolicy()` と直列化し、
判定直後の設定変更で学習許可がすり抜けることを防ぐ。`learning.tsv`、英語の学習、新語候補の書き出しは guard を放してから行う。
そのため、書き出しの間や書き出しを待つ間に学習をオフにしても、その前に許可されて記録した観測は後でディスクに書かれうる
（`docs/learning-data-management-spec.md` §11.1）。typo の観測の保存は、確定の経路では
guard を保持したまま行う。guard の mutex はモデル再ロードの
`update_config_mutex` と分離し、学習要求をモデル再ロード完了待ちにしない。

これは protocol v1 の加算的拡張である。古い TIP と新しい Host の組合せでは
学習を拒否し、新しい TIP と古い Host の組合せでは TIP の送信抑止を維持する。
`QueryPredictions` / `TransformSelectedText` の secure 由来の送信抑止は TIP が担い、
どちらも次のとおり Host も二重に検査する。
これらに学習観測用フラグの欠落判定を流用しない。
`QueryPredictions` の要求は `learning_allowed` を運ばず、
イベントごとの `secure` だけを運ぶ（予測は学習と別の許可軸のため）。
`secure` の欠落・型不正は `true` として扱い、wire には `false` だけを載せる。
Host は、要求の `secure == true` か Host 設定が secure のとき、照会を変換器へ渡さず、
`ok = true` で予測 0 件を返す。TIP はこの応答を予測なしとして扱い、再送しない。
ここでの Host 設定の secure は、`privacy.mode = secure` と、§5.1 で secure 相当とする
設定の読取失敗・不正・未知のモードを指す。SafeMode（`docs/host-availability-spec.md` §8.5.3）は
学習を止めるが、予測は止めない。
古い TIP と新しい Host の組合せでは予測が出ず、新しい TIP と古い Host の組合せでは
TIP の送信抑止を維持する。

`TransformSelectedText` の要求は、イベントごとの `secure` と、TIP が解いた AI 候補生成許可・
外部 AI 許可を運ぶ。欠落は secure で AI 不可として扱う。Host はまず、SafeMode の間は engine の状態で
判定して AI backend を呼ばずに `safe_mode` を返す（予測と違い、SafeMode でも止める）。SafeMode で
なければ、要求の `secure == true` か上と同じ意味で Host 設定が secure のとき、AI backend を呼ばずに
`BlockedBySecure` を返す。許可は Host の設定と AND する。判定の順は `docs/ai-backend-spec.md` §4.1 に
従う。TIP は対応を告知した Host にだけこの型を送る。

`QueryBatchConversion` の `ai-cleanup` と `DetectAnomalies` も、Host が `AiBackend` の手前で検査する。
`ai-cleanup` は、Host が SafeMode（engine の状態で判定する）か、要求の `secure == true` か、上と同じ意味で
Host 設定が secure のとき、AI backend を呼ばずに `neural` へ落とし、候補を学習に使わない
（`docs/romaji-batch-conversion-spec.md` §5・§6.2）。`DetectAnomalies` は、要求の `secure == true` か
`learning_allowed == false`、Host の privacy 設定が学習を止めているとき、または Host が SafeMode のとき、
AI backend を呼ばずに `blocked` を返す（`docs/proofread-view-spec.md` §2.9）。どちらの応答も SafeMode を
secure と分けない。SafeMode による停止は Host が担う（`docs/host-availability-spec.md` §8.5.3）。
`TransformSelectedText` を含む AI の入口は、上の判定に使う Host の privacy 設定（`ai-cleanup` と
`TransformSelectedText` は secure、`DetectAnomalies` は secure と学習の許可）を、AI の設定（同意・backend・鍵）と
同じ再読込の区切りでも読み直す。読めない設定ファイルへの再読込は直前の正常値の AI 設定を残すので、判定の後に
その再読込が入っても、残った AI 設定で送らない。

### 5.2 `custom` モードの per-axis 解決

`privacy.mode = custom` のとき、各許可軸は `privacy.custom`（§7）の対応フラグを
返す。`custom` は §3 の他モードのような固定プリセットを持たず、軸ごとにユーザーが許可・抑止
を指定する上級者向けモードである。

**クエリと per-axis フラグの対応**:

| 許可軸 | backing フラグ | 既定 |
|---|---|---|
| 学習許可 | `privacy.custom.learning` | `false` |
| 予測許可 | `privacy.custom.prediction` | `true` |
| AI 候補生成許可 | `privacy.custom.aiCandidate` | `true` |
| 外部 AI 許可 | `privacy.externalAiConsent ∧ privacy.custom.externalAi ∧ privacy.custom.aiCandidate` | `false` |
| 詳細ログ許可 | `privacy.custom.detailedLogging ∧ ¬privacy.redactLogs` | `false`（`redactLogs` 既定 `true` のため） |

**解決順（precedence）**:

1. **secure が最優先**（§2）。自動 secure 判定（§4）または明示 secure の間は `custom` の
   per-axis フラグを無視し、§5 の secure 契約（全軸抑止・backend `none`・ログ redaction）を
   適用する。`custom` は secure を緩めない。
2. secure でないとき `mode = custom` なら、各クエリは上表の backing フラグをそのまま返す。
   未指定の軸は §7 schema の既定（= private 相当の安全側）で補完するため、欠落キーがあっても
   挙動は一意に定まる。
   `custom.prediction` の欠落は `true`、型不正は予測不許可として扱う。
   グローバルの予測不許可は app profile の `privacyMode = normal` でも解除できず、
   profile の `privacyMode = secure` は予測を停止する。
   `predictionEnabled` は予測候補ウィンドウの独立した表示スイッチであり、
   `custom.prediction` の許可値を変更しない。
3. **不変条件の強制**: §5.1 の 外部 AI 許可 ⇒ AI 候補生成許可 を保つため、
   `aiCandidate = false` のときは `externalAi` の保存値によらず 外部 AI 不許可 に
   強制する（AI 候補生成を止めるなら外部送信も止まる、の安全側固定）。このとき backend は
   `none`（ローカル zenzai も外部 LLM も動かさない。§5.1 と整合）。
4. **`redactLogs` は詳細ログの floor**: 詳細ログ許可は per-axis フラグ単独では
   true にならず、`privacy.redactLogs = false`（既定 `true`）を併せて満たす場合のみ true になる。
   `privacy.custom.detailedLogging = true` でも `redactLogs = true` の間は本文系フィールドを
   redact し続ける（`docs/observability-spec.md` §7.6 の設定解決に従う）。
   これにより Debug + `AZOOKEY_LOG_BODY=1` であっても、`redactLogs` が有効な限り入力本文は出力されない。
5. **`privacy.externalAiConsent` は外部 AI 許可の floor**（全モード共通。下記）: 外部 AI 許可は `custom.externalAi` 単独では
   true にならず、外部 AI への明示同意 `privacy.externalAiConsent = true`（既定 `false`）を併せて満たす場合のみ
   true になる（`docs/ai-backend-spec.md` §14.2）。

**同意と各モード**: `privacy.externalAiConsent` は `custom` に限らず全モードに掛かる。`normal` の外部 AI 許可は
同意の値そのものであり、`private` / `offline` / `secure` は同意によらず外部 AI 不許可である。キーが無い設定
（旧版の settings.json を含む）は同意なしとして解決する。真偽値でない値は外部 AI に加えて AI 候補生成も不許可にする。
同意はグローバル設定だけが持ち、app profile は上書きできない（app profile は許可を狭めるだけである。§5.1.1）。

**既定の意味**: per-axis 既定（learning OFF / prediction ON / aiCandidate ON / externalAi OFF /
detailedLogging OFF）は §2「fail closed」に沿った private 相当の安全側であり、軸を 1 つも
指定しない `custom` は private と同じ実効挙動になる。この挙動は `custom` を `private` へ
fallback する扱いと後方互換である。

**他設定との関係**: `disableLearningInPrivateMode` / `disableExternalAIInPrivateMode`（§7）は
`private` モード専用のトグルであり、`custom` には適用しない（`custom` では `privacy.custom.*`
が唯一の権威。ただし外部 AI 許可には全モード共通の `privacy.externalAiConsent` も要る）。`docs/app-profile-spec.md` §4.2 の backend 解決は、`custom` でも
AI 候補生成許可 / 外部 AI 許可 の 2 クエリ経由で一貫して評価される。

### 5.3 TSF 左文脈の取得と利用範囲

TIP は非 secure 入力で、composition または選択範囲の開始位置が確定できる場合に限り、
同じ行のその位置の直前から左文脈を最大 30 Unicode コードポイント取得する。取得した文字列は
既存の `maxContextLength`（既定 30、範囲 0〜30）でも短縮し、0 のときは空にする。
読取失敗、選択状態が不明、secure 入力のいずれかでは空文字列を使う。

左文脈はローカルの TIP → Host IPC の候補要求に限って渡す。候補要求には、候補照会・
ライブ変換に加え、予測の照会（`QueryPredictions`。`docs/legacy-parity-spec.md` §3.5）を含む。
private の入力でも送る。生の左文脈は外部 AI への送信、ログ本文への記録、別用途への再利用に使わない。
再変換の選択範囲と候補キャッシュにも同じ secure 判定を適用する（`docs/tsf-deep-integration-spec.md` §1.2）。

別用途への再利用に対する例外は、露出トレースのための派生ハッシュの算出に限る。
露出トレースの opt-in と学習許可を満たす候補要求では、Host が
[ユーザー学習強化仕様](user-learning-enhancement-spec.md) §8.1 の方式で派生ハッシュを算出し、
候補応答の ID に結び付ける。露出レコードに使う文脈情報はこの派生ハッシュに限る。
記録対象は [ニューラルリランカー仕様](neural-reranker-spec.md) §6.1 に従う。

## 6. UI 表示

候補ウィンドウ下部 or 設定アプリで現在のプライバシー状態を確認できる。

```
🔒 セーフ入力中: 学習・AI・予測は停止しています
```

毎回ラベルを出すと邪魔になるため、初回のみ toast / 小さなインジケータ
表示とする:

- secure 突入直後 1 回 toast 表示（5 秒で自動消滅）
- 候補ウィンドウ右端に小さな 🔒 アイコンを常時表示
- 通常モード復帰時は toast なし

表示状態は TIP が `ResolvePrivacy`（§5.1.1）の secure 判定から決め、学習・AI・予測の
抑止と同じ判定を使う。Host の状態や IPC は使わない。

- **突入と復帰**: TIP インスタンスごとに直前の判定を持ち、非 secure から secure へ
  変わったときを突入、その逆を復帰とする。TIP インスタンスは非 secure から始めるため、
  起動後最初の判定が secure なら突入として扱う。入力先アプリの解決不能（§4.3）による
  secure も突入に数える。解決不能は同一プロセスのモジュールパス取得の失敗であり、
  プロセスの間は変わらないため、表示が明滅しない。
- **toast**: 候補ウィンドウ下部の 1 行として表示する。突入時に候補ウィンドウが
  出ていなければ保留し、TIP が次に候補ウィンドウを描いたときに表示する。表示した時点で
  保留を消化し、5 秒経つか候補ウィンドウを閉じた時点で消す。文節移動などで候補一覧を
  出し直すことは閉じることに当たらず、toast は 5 秒の残りの間表示を続ける。復帰したとき、または
  `showSecureIndicator` が `false` になったときは、保留を捨て、表示中の toast も直ちに
  消す。secure の間に再び toast を出すことはない。
- **🔒**: secure の間、候補ウィンドウの 1 行目の右端に表示する。候補の文字列は 🔒 の列に
  重ねず、🔒 のクリックは候補の選択として扱わない。復帰したら直ちに消す。
- **`showSecureIndicator`**: `false` のときは toast も 🔒 も出さず、保留中の toast も捨てる。
  抑止（§5）は変わらない。secure の間に `true` へ変えた場合は 🔒 だけを表示し、突入では
  ないため toast は出さない。値が無い・bool でない・設定ファイルを読めない場合は `true` と
  して扱う。表示だけを切り替えるキーであり、抑止の fail closed とは独立である。
- **UI-less**: アプリが候補を描く間（`ITfUIElement` の pbShow が false）は TIP が候補
  ウィンドウを描かないため、toast も 🔒 も出さない。toast は保留したまま、TIP が候補
  ウィンドウを描いたときに表示する。
- **劣化インジケータとの同時表示**: 候補ウィンドウ下部は M47 の劣化インジケータ
  （[`host-availability-spec.md`](host-availability-spec.md) §8.5.4）と共有する。
  両方を表示するときは、候補（と案内行）の直下に secure の toast を置き、その下に劣化
  インジケータを置く。どちらも他方を消さず、5 秒の自動消滅はそれぞれ独立に数える。
  劣化インジケータの [詳細] / [再試行] は toast の有無に関わらず劣化インジケータの行に置く。

## 7. 設定スキーマ

`settings/mvp-settings.schema.json` の既定 `additionalProperties: false`
制約下で、新規 top-level key `privacy` を追加する。schema 追加と Host
側の読み書き実装は同一 PR でまとめ、schema 不在のまま `privacy.*` を
書き込む不整合状態を作らない。

設定例（実際に書き込まれる JSON 値）:

```json
{
  "privacy": {
    "mode": "normal",
    "custom": {
      "learning": false,
      "prediction": true,
      "externalAi": false,
      "aiCandidate": true,
      "detailedLogging": false
    },
    "autoSecureInput": true,
    "disableLearningInPrivateMode": true,
    "disableExternalAIInPrivateMode": true,
    "redactLogs": true,
    "crashReportConsent": "off",
    "externalAiConsent": false,
    "secureApps": [],
    "secureUrlPatterns": [],
    "privateApps": [],
    "showSecureIndicator": true
  }
}
```

`secureApps` には §4.1 のバンドル既定を再掲せず、ユーザー追加分のみを保存する
（既定 `[]`）。実効リストは §4.1 のとおりバンドル既定との和集合で評価する。

`settings/mvp-settings.schema.json` の `privacy` が持つキーは `mode`・`crashReportConsent`・`externalAiConsent`・
`custom.learning`・`custom.prediction`・`custom.aiCandidate`・`custom.externalAi`・
`custom.detailedLogging`・`redactLogs`・
`autoSecureInput`・`secureApps`・`showSecureIndicator` であり、
設定アプリの保存許可キーは `settings-app/SettingsDocument.cpp` が管理し、
予測許可、`autoSecureInput` と `showSecureIndicator` は `tsf-tip/src/TipLocalSettings.cpp` が設定から解決する。
`autoSecureInput` は boolean で既定 `true`、明示的な `false` のみが自動 secure を無効にする。
欠落・型不正・読取失敗・JSON 不正では `true` に戻す。Host も同じ値を保持するが、
入力先の判定と適用は TIP の責務である。設定アプリは有効な値を他設定の保存時にも保持し、
TIP は既存の設定 watcher で再読込する。schemaVersion と IPC payload は変更しない。
schema が持たない軸（`secureUrlPatterns`・`privateApps`・
`disableLearningInPrivateMode`・`disableExternalAIInPrivateMode`）は書き込めない。`additionalProperties: false` が
schema 検証で弾き、`settings-app/SettingsDocument.cpp` の許可キー判定は未知の `privacy`
フィールドを含む object を `{"mode": "secure"}` へ潰す。未公開の軸は実行時にも既定値を
適用する。`autoSecureInput` の型不正も設定アプリでは同じ secure への制限対象になる。

`privacy.custom` は `mode = custom` のときのみ参照する（他モードでは無視する）。
各軸の既定は §5.2 の private 相当の安全側に揃え、欠落キーは schema 既定で補完される。
`custom` の解決順・不変条件（`aiCandidate = false` で `externalAi` を強制 OFF）は §5.2 を正典とする。

`crashReportConsent`（M33）は azooKey 管理クラッシュダンプの収集同意を表す。本キーは
schema をここで正典として定義し、値の意味（`off` / `local` の挙動・ダンプ最小化・
保持運用）は `docs/sideload-packaging-spec.md` §8.3 を正典とする。既定は `off` で、
明示的な `local` 選択時のみ、本文・スタック・レジスタなどのメモリを含まない
メタデータをローカル保存する。自動送信は行わない。
**M33 の enum は `off` / `local` のみ**とし、送信（upload）は schema 化しない。送信経路は
将来 M で実装する際に、**バージョン / タイムスタンプ付きの明示同意レコード**として別途導入する
（bare な `"upload"` 値を先行して永続化しない。理由は §8.3）。ローダは欠落・未知値・型不正を
`off` に正規化し、設定ファイルの読み取り・解析失敗時も収集を停止する。
**導入 M の区別**: 共有AI基盤では`mode`と`custom.aiCandidate` / `custom.externalAi`を
先行導入する。TIP は入力 scope が password / PIN の場合に AI 送信を抑止する。
scope の未提供や読取失敗は §4.3 の入力 scope 軸の規則に従う。
hostはリクエストの許可と設定の許可の積を取り、TIPから許可を引き上げられない。
他の学習・予測・ログの各軸とM46のUIはこのAI用判定とは別範囲とする。
`crashReportConsent`はM33（ETW/WER）で、M33では`privacy` objectに
`crashReportConsent` を既定値付きで加算的に追加する（`docs/settings-app-spec.md` §3.6
「予定済み top-level 拡張」と整合）。

schema fragment（`properties.privacy` への追加）:

```json
{
  "privacy": {
    "type": "object",
    "additionalProperties": false,
    "properties": {
      "mode": {
        "type": "string",
        "enum": ["normal", "private", "secure", "offline", "custom"],
        "default": "normal"
      },
      "custom": {
        "type": "object",
        "additionalProperties": false,
        "properties": {
          "learning": { "type": "boolean", "default": false },
          "prediction": { "type": "boolean", "default": true },
          "externalAi": { "type": "boolean", "default": false },
          "aiCandidate": { "type": "boolean", "default": true },
          "detailedLogging": { "type": "boolean", "default": false }
        },
        "default": {
          "learning": false,
          "prediction": true,
          "externalAi": false,
          "aiCandidate": true,
          "detailedLogging": false
        }
      },
      "autoSecureInput": { "type": "boolean", "default": true },
      "disableLearningInPrivateMode": { "type": "boolean", "default": true },
      "disableExternalAIInPrivateMode": { "type": "boolean", "default": true },
      "redactLogs": { "type": "boolean", "default": true },
      "crashReportConsent": {
        "type": "string",
        "enum": ["off", "local"],
        "default": "off"
      },
      "secureApps": {
        "type": "array",
        "items": { "type": "string" },
        "default": []
      },
      "secureUrlPatterns": {
        "type": "array",
        "items": { "type": "string" },
        "default": []
      },
      "privateApps": {
        "type": "array",
        "items": { "type": "string" },
        "default": []
      },
      "showSecureIndicator": { "type": "boolean", "default": true }
    }
  }
}
```

## 8. ログ redaction

`docs/observability-spec.md` §7.6 の redaction ポリシー正典に従う。secure は
同表の **優先順位 1**（最優先）であり、Release・Debug いずれでも、また
`AZOOKEY_LOG_BODY=1` が設定されていても本文系フィールドを出力しない。
具体的には secure 中は以下を Release・Debug 双方で抑止する:

- `reading`, `surface`, `candidate.text` を `***redacted***` に置換
- `window_title` を redact（タイトル hash も生成しない）
- M16 Magic Conversion の prompt と応答を一切ログしない
- M55 typo の `raw_keys` / `observed_reading` を hash 化
- TIP の `tip_state`（`AZOOKEY_LOG_STATE=1`）は、フォーカスした文書ごとに `secure=true` と連番（`seq`）だけの 1 件にし、件数・長さ・候補ウィンドウの矩形も書かない（`docs/observability-spec.md` §7.2）

これらは M44 診断 ZIP（`docs/diagnostics-compat-spec.md` §12.5）の
redaction ポリシーと共通の関数で処理する。

Host は ORT に推論の特徴量とモデルを渡す。
調査した fork の `telemetry.cc` では入力文字列をテレメトリに渡す経路は確認できなかった。
このソースと公式 main の一致は確認しておらず、イベントにはモデル作者の任意の文字列（`modelMetaData`）や ORT のエラー文字列（`errorMessage`）が含まれうる。
DEV-2154 PR-2 では、実機で取得した ORT の ETW のイベント項目を調べ、入力文字列が含まれるかを確かめる。
ORT の無効化手順は [`neural-reranker-spec.md`](neural-reranker-spec.md) §7.3 に従う。
DLL の読み込み時と env 作成時の最小の初期化イベントは ETW に出る場合がある。
このイベントの収集・送信は Windows の診断データ設定に従う。

## 9. 設定反映とイベント単位の判定

明示モードは設定 `privacy.mode` から読み取る。TIP は入力イベント時に
`ResolvePrivacy` で入力先と設定を評価し、Host は各要求のフラグを評価する。
アプリ解決結果をモード遷移 IPC や理由通知へ変換して共有状態を更新する契約は設けない。
学習イベントの wire 契約は §5.1.1 に従う。

## 10. テスト

- unit: TIP の secure 判定、Host の要求ごとの学習可否、詳細ログの設定解決
- unit: 候補 UI の secure 表示の遷移（§6 の突入 toast の保留と消化、復帰、
  `showSecureIndicator=false`、劣化インジケータとの並び）
- unit: `ForegroundAppDetector` のキャッシュ動作
- integration: `secureApps` 指定で `Observe` / `QueryPredictions` /
  Magic Conversion が抑止される
- integration: secure 中の log redaction（reading / surface が
  `***redacted***` に置換）
- e2e（M50 connect）: KeePass 起動 → secure 表示 → 通常アプリ復帰 →
  normal 復帰

## 11. M46 受け入れ条件

受け入れ条件の定義の正典は [`plans/windows-port-roadmap.md`](../plans/windows-port-roadmap.md)
の M46 節とする。本書は secure 判定・プライバシー判定の責務境界・ログ redaction・設定キーを
定義し、受け入れ条件を複製しない。

## 12. 将来拡張

- ブラウザの URL パターン判定（Edge / Chrome の UI Automation）
- RDP / VM 内での自動 secure
- アプリ別の `mode` 切替（`custom` モードの GUI 編集）
- パスワード欄判定の UI Automation 経路（§4 表の優先 2 は TSF の
  `GUID_PROP_INPUTSCOPE` と `ES_PASSWORD` まで。UIA へは広げない）

M46 の範囲は `secureApps` ベースの自動切替と §4.3「入力 scope 軸の扱い」の
パスワード欄判定までとし、上記は将来 M に分離する。
