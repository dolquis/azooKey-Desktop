# ONNX Runtime のテレメトリ方針

- 種別: 決定記録
- 日付: 2026-12-04
- 関連 Issue: DEV-2210、DEV-2154（PR-2）、DEV-2174
- 結論の正典: [`neural-reranker-spec.md`](../neural-reranker-spec.md) §7.3
- 移設元: なし（新規）

## 背景

DEV-2154 PR-2 では、tiny reranker の推論用に ONNX Runtime（ORT）を同梱する。
[2026-11-20 の取り込み方式の決定](2026-11-20-onnx-runtime-for-reranker.md)で選んだ公式 prebuilt について、ローカル完結の方針に沿うよう、テレメトリの停止方法と残るイベントを定める。
同決定ではソースビルドを採らなかったが、テレメトリの無効化が効かないと確認した場合に限り、ソースビルドに切り替える。

## 調査で確認した事実

調査対象は [NuGet の配布 API](https://api.nuget.org) から取得した `Microsoft.ML.OnnxRuntime` 1.32.0 のパッケージである。
この版は調査対象であり、同梱する版の pin は配布物の取り込み時に定める。

- 同梱の `Privacy.md` では、公式ビルドは既定でテレメトリが有効で、Windows 向け公式配布物の送信方式として 1DS と HTTPS が記載されている。Windows のコンポーネントについては、ユーザーの同意に基づいて Microsoft に送信されうると説明している。
- パッケージ内の x64 と ARM64 の `onnxruntime.dll` の両方で、TraceLogging、`EventRegister`、`EventWriteTransfer`、provider 名 `Microsoft.ML.ONNXRuntime`、Microsoft telemetry group の GUID を検出した。両 DLL の import に `winhttp`、`wininet`、`ws2_32` はなく、これらと 1DS の関連文字列も検出されなかった。この検査から、対象の DLL は Windows の ETW（Event Tracing for Windows）にイベントを出力し、ORT 自身が HTTP で送信する方式は使っていないと判断した。OS がこの provider のイベントを収集・送信するかは、Windows の診断データ設定に従う。
- 同梱の `build/native/include/onnxruntime_c_api.h` で `DisableTelemetryEvents` が `OrtEnv` を引数に取ることを確認した。同梱の `Privacy.md` には、API 呼び出し前に最小の初期化イベントが出る可能性と、ソースビルド時の `--no_telemetry` が記載されている。

Host は ORT に推論の特徴量とモデルを渡す。
二次情報として読んだ fork の `telemetry.cc` では入力文字列をテレメトリに渡す経路は確認できなかった。
同ソースでは `SessionCreation` の `modelMetaData` にモデル作者の任意の文字列が、`RuntimeError` の `errorMessage` に ORT のエラー文字列が入りうる。
公式 main の `telemetry.cc` は未確認であり、fork と一致するかは分からない。

通信の実捕捉と `DisableTelemetryEvents` 呼び出し後の ETW 採取は未実施であり、実際のイベント項目も未確認である。
GitHub release v1.32.0 の zip に入る DLL は、x64、ARM64 とも調査対象の DLL と SHA256 が一致する（DEV-2154 PR-2 で確認）。

## 比べた候補と結論

| 案 | 方法 | 採否と理由 |
|---|---|---|
| A | x64 / ARM64 の公式 prebuilt を使い、env 作成直後に `OrtApi::DisableTelemetryEvents` を呼ぶ | 採用。公式配布物の pin を保ち、ORT の API で初期化後のイベントを抑止する想定で、DEV-2154 PR-2 の実機 ETW で効果を確かめる |
| B | ソースから `--no_telemetry` を指定してビルドする | 切り替え先。初期化イベントも抑止する方式だが、x64 / ARM64 のビルドと成果物の管理が必要になる |
| C | 公式 prebuilt を使い、イベントの取り扱いを OS の診断データ設定に委ねる | 不採用。OS の設定次第で、初期化に加えてセッション作成や実行時のイベントも収集されうる |

Host は env を作った直後に、他のスレッドが ORT を使う前に `OrtApi::DisableTelemetryEvents` を 1 回呼ぶ。
fork の `telemetry.cc` では有効フラグがプロセス全体で共有する static メンバであり、ロックなしで書き換えるため、この呼び出し順とする。
DLL の読み込み時と env 作成時には、API で止められない最小の初期化イベントが残りうる。このイベントの収集・送信は Windows の診断データ設定に従う。

## 切り替えの条件

DEV-2154 PR-2 の受入条件として、実機で ETW を取得し、`DisableTelemetryEvents` の呼び出し後に `Microsoft.ML.ONNXRuntime` provider のイベントが出ないことを確かめる。
取得したイベントの項目も調べ、入力文字列が含まれるかを確かめる。
無効化が効かないと確認した場合は案 B に切り替え、新しい決定記録にその根拠を記す。

## DEV-2174 との関係

DEV-2174 の Human Gate は第三者表記を扱う。テレメトリ方針は DEV-2210 単独の決定とし、その Human Gate の対象から外す。
