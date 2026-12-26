---
kind: runbook
canonical_for: ["§12 の診断ウィザードと §4.6.2 の Application Verifier runbook"]
---

# Windows 診断プレイブック

この文書は、azooKey TIP、inference-host、Named Pipe の crash、hang、IPC timeout、handle leak を開発環境で調査する手順を定める。
対象は再現可能な開発用ビルドであり、一般利用中のアプリや第三者プロセスへ verifier、page heap、debugger を設定しない。

## ツールの準備

最初にリポジトリ直下で doctor を実行する。
診断ツールは optional check なので、不足しているツールは `warning` になり、通常のビルド要件を `error` にしない。

```powershell
just doctor --json |
  ConvertFrom-Json |
  Select-Object -ExpandProperty checks |
  Where-Object id -like 'tool.*'
```

doctor は次の安定 ID を返す。

| ID | 用途 | 導入元 |
|---|---|---|
| `tool.windbg` | GUI debugger、dump 解析 | `winget install Microsoft.WinDbg` |
| `tool.cdb` | コンソール debugger、dump 解析 | Windows SDK の Debugging Tools for Windows |
| `tool.gflags` | page heap などのプロセス別 debug flag | Windows SDK の Debugging Tools for Windows |
| `tool.wpr` | ETW trace の採取 | Windows Performance Toolkit または Windows 組み込み |
| `tool.wpa` | ETW trace の解析 | Windows Performance Toolkit |
| `tool.procdump` | crash、hang、手動 dump の採取 | Sysinternals Suite |
| `tool.procmon` | file、registry、process、thread activity の採取 | Sysinternals Suite |
| `tool.appverifier` | heap、handle、lock の実行時検証 | Windows SDK の Application Verifier |
| `tool.handle` | process ごとの handle 集計 | Sysinternals Suite |
| `tool.ttd` | 実行の記録と逆向きの再生 | https://aka.ms/ttd/download |

WinDbg は `WinDbgX.exe`、`windbg.exe`、既知の Windows SDK 配置、`Microsoft.WinDbg` Appx package の順で検出する。
CDB と GFlags は PATH に加えて Windows SDK の既定 x64 配置も検出する。

公式の導入手順は [WinDbg](https://learn.microsoft.com/windows-hardware/drivers/debugger/) と [Debugging Tools for Windows](https://learn.microsoft.com/windows-hardware/drivers/debugger/debugger-download-tools) を参照する。
WPR profile の構文と起動形式は [WPR command-line options](https://learn.microsoft.com/windows-hardware/test/wpt/wpr-command-line-options) を参照する。

Sysinternals の executable 名は配布形式によって 64-bit suffix の有無が異なる。
以降の手順では、doctor が検出する候補と同じ順序で executable を解決する。

```powershell
$procDumpExe = (Get-Command procdump64.exe, procdump.exe -ErrorAction Stop |
  Select-Object -First 1).Source
$procmonExe = (Get-Command procmon64.exe, procmon.exe -ErrorAction Stop |
  Select-Object -First 1).Source
$handleExe = (Get-Command handle64.exe, handle.exe -ErrorAction Stop |
  Select-Object -First 1).Source
```

## 成果物の保存先

dump、ETL、PML、TTD trace、debugger log には、変換中の本文、候補、ローカルパス、環境変数、API key が含まれる可能性がある。
採取先はリポジトリ外の一時ディレクトリに固定し、issue や PR へ添付する前に内容を確認する。

```powershell
$captureRoot = Join-Path $env:TEMP (
  'azookey-diagnostics-{0:yyyyMMdd-HHmmss}' -f (Get-Date)
)
New-Item -ItemType Directory -Path $captureRoot | Out-Null
```

リポジトリは `*.dmp`、`*.mdmp`、`*.etl`、`*.pml`、`*.run` と `diagnostics/captures/` を ignore する。
解析結果にローカルの絶対パスやユーザー入力本文が残っている場合も commit しない。

## 対象プロセスの確認

TIP の DLL は入力先アプリのプロセスへ読み込まれる。
そのため、TIP の問題は再現に使う入力先アプリを debugger または verifier の対象にし、`azookey_tsf_tip.dll` 自体を対象名にしない。

```powershell
Get-Process |
  Where-Object {
    $_.ProcessName -in @('azookey_inference_host', 'notepad')
  } |
  Select-Object Id, ProcessName, Path
```

Host の問題は `azookey_inference_host.exe` を対象にする。
Named Pipe の調査では TIP を読み込んだ入力先アプリと Host の両方を記録する。

## Crash の再現と採取

ProcDump を待機させてから、開発用ビルドで crash を再現する。
`-mp` は private memory を含むため、生成した dump は機密情報を含むものとして扱う。

```powershell
$procDump = Start-Process -FilePath $procDumpExe -PassThru -ArgumentList @(
  '-accepteula',
  '-mp',
  '-e',
  '-w',
  'azookey_inference_host.exe',
  $captureRoot
)
```

再現後は ProcDump を終了し、dump を CDB で解析する。

```powershell
if (-not $procDump.HasExited) {
  Stop-Process -Id $procDump.Id
}

$dump = Get-ChildItem -LiteralPath $captureRoot -Filter '*.dmp' |
  Sort-Object LastWriteTime -Descending |
  Select-Object -First 1
cdb.exe -z $dump.FullName -c '!analyze -v; ~* kb; lm; q' |
  Out-File (Join-Path $captureRoot 'crash-analysis.txt')
```

配布版の dump は、同じ版の Release に添付された `azooKey-symbols.zip` を展開し、`cdb.exe` に
`-y <展開先>` を加えて解析する。別のビルドの PDB は署名が合わず、シンボルとして読み込まれない。
`azookey_inference_host_vulkan.exe` の dump には `azooKey-vulkan-addon-symbols.zip` を使う。中の PDB は
base の Host と同じ名前なので、2 つの zip は別の場所に展開する。

解析では exception code、faulting thread、最初の azooKey frame、読み込まれた module の build を確認する。
原因を確定できない場合は、推測で faulting module を決めず、再現条件と採取時点を記録する。

## Hang の再現と採取

ウィンドウを持つ入力先アプリの hang は ProcDump の `-h` trigger を使える。
Hidden 起動の Host や window message hang ではない deadlock は、再現中の PID を指定して手動 dump を採取する。

```powershell
$hostProcess = Get-Process azookey_inference_host -ErrorAction Stop |
  Select-Object -First 1
& $procDumpExe -accepteula -mp $hostProcess.Id $captureRoot
```

入力先アプリが UI message に応答しない場合は、次のように待機する。

```powershell
& $procDumpExe -accepteula -mp -h -w notepad.exe $captureRoot
```

CDB では全 thread の stack、待機 object、lock 所有者を確認する。

```powershell
$dump = Get-ChildItem -LiteralPath $captureRoot -Filter '*.dmp' |
  Sort-Object LastWriteTime -Descending |
  Select-Object -First 1
cdb.exe -z $dump.FullName -c '~* kb; !locks; !handle 0 3; q' |
  Out-File (Join-Path $captureRoot 'hang-analysis.txt')
```

採取後は待機中の ProcDump を終了し、検証用アプリと Host を通常の手順で再起動する。

## IPC timeout の再現と採取

WPR profile と Process Monitor を再現直前に開始し、再現直後に停止する。
無制限の file-mode trace と PML はディスクを使い続けるため、採取時間を短く保つ。
Kernel provider を使う WPR profile の開始は、管理者 PowerShell で実行する。
検証 zip は `make-vm-verify-package.ps1 -IncludeDiagnostics` で生成し、展開先のルートを
作業ディレクトリにする。以下は一括 runbook の DEV-1092 / DEV-677 からも参照される手順である。
採取前に3点の role・配置・SHA-256 を manifest と照合する。

```powershell
$packageRoot = $PWD.Path
$packageManifest = Get-Content -Raw (Join-Path $packageRoot 'manifest.json') | ConvertFrom-Json
$diagnostics = @{
  'wpr-profile' = 'diagnostics/azookey-diagnostics.wprp'
  'etw-manifest' = 'diagnostics/etw/AzooKey.man'
  'etw-resource-dll' = 'diagnostics/etw/azookey_etw_manifest.dll'
}
foreach ($role in $diagnostics.Keys) {
  $entry = @($packageManifest.files | Where-Object role -eq $role)
  if ($entry.Count -ne 1 -or $entry[0].path -cne $diagnostics[$role]) {
    throw "Expected one diagnostics payload: $role"
  }
  $path = Join-Path $packageRoot $diagnostics[$role]
  if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() -cne $entry[0].sha256) {
    throw "Diagnostics payload hash mismatch: $role"
  }
}
$etwManifest = (Resolve-Path 'diagnostics\etw\AzooKey.man').Path
$etwResources = (Resolve-Path 'diagnostics\etw\azookey_etw_manifest.dll').Path
# Both file attributes in AzooKey.man name azookey_etw_manifest.dll.
wevtutil.exe im $etwManifest /rf:$etwResources /mf:$etwResources
if ($LASTEXITCODE -ne 0) { throw 'ETW manifest registration failed' }
$wprStarted = $false
$wprProfile = Join-Path $PWD 'diagnostics\azookey-diagnostics.wprp'
try {
  wpr.exe -start "${wprProfile}!AzooKeyDiagnostics.Verbose" -filemode
  if ($LASTEXITCODE -ne 0) { throw 'WPR start failed' }
  $wprStarted = $true
  $procmon = Start-Process -FilePath $procmonExe -PassThru -ErrorAction Stop -ArgumentList @(
    '-accepteula',
    '-backingfile',
    (Join-Path $captureRoot 'ipc-timeout.pml'),
    '-quiet',
    '-minimized'
  )
} catch {
  try {
    if ($wprStarted) { wpr.exe -cancel; $wprStarted = $false }
  } finally {
    wevtutil.exe um $etwManifest
    if ($LASTEXITCODE -ne 0) { Write-Warning 'ETW manifest unregistration failed; retry manually' }
  }
  throw
}
```

timeout を一度再現したら、先に WPR を保存し、Process Monitor を終了する。

```powershell
try {
  wpr.exe -stop (Join-Path $captureRoot 'ipc-timeout.etl') 'azooKey IPC timeout'
  if ($LASTEXITCODE -ne 0) {
    if ($wprStarted) { wpr.exe -cancel }
    throw 'WPR stop failed; trace was not saved'
  }
} finally {
  $wprStarted = $false
  & $procmonExe -terminate -quiet
  if (-not $procmon.HasExited) { $procmon.WaitForExit(10000) }
}
```

WPA では Process と Thread activity、File I/O、Registry、Networking の順で時系列を確認する。
Process Monitor は採取後に `azookey_inference_host.exe` と入力先アプリで filter し、Named Pipe の connect、read、write、disconnect 周辺を確認する。

profile は OS provider と azooKey 固有 provider を同じトレースへ収集する。
WPA の Generic Events で provider `azooKey-Desktop` を絞り、同じ `client_id` / `request_id`
の phase を対応づける。イベントの定義と順序は
[`sideload-packaging-spec.md` §7.4](../sideload-packaging-spec.md#74-観測) を参照する。

manifest の登録と resource DLL は、WPA や `Get-WinEvent -Path` での解析が終わるまで保持する。
相関イベントとフィールドの確認を終えてから、次の解除コマンドを独立した手順として実行する。
停止直後や WPA を開いただけの時点では解除しない。

```powershell
wevtutil.exe um $etwManifest
if ($LASTEXITCODE -ne 0) { throw 'ETW manifest unregistration failed' }
```

上の停止手順は保存失敗時にセッションを cancel する。
採取・解析を中断してトレースを破棄する場合は、この手順で開始したセッションを cancel し、登録を解除する。
保存した ETL を後で解析する場合は登録を保持し、解析を終えてから上の解除手順を実行する。

```powershell
try {
  if ($wprStarted) { wpr.exe -cancel; $wprStarted = $false }
  & $procmonExe -terminate -quiet
} finally {
  wevtutil.exe um $etwManifest
  if ($LASTEXITCODE -ne 0) { throw 'ETW manifest unregistration failed' }
}
```

## COM と handle leak の再現と採取

Handle の集計を再現前後で取得し、増え続ける handle type と process を特定する。
`handle -c` はアプリや OS を不安定にするため、この手順では使わない。

```powershell
& $handleExe -s -p azookey_inference_host |
  Out-File (Join-Path $captureRoot 'handles-before.txt')

# 再現操作を一定回数だけ実行する。

& $handleExe -s -p azookey_inference_host |
  Out-File (Join-Path $captureRoot 'handles-after.txt')
```

Application Verifier は設定を registry に保持する。
有効化した test は `finally` で必ず解除し、再現対象を開発用 executable に限定する。

```powershell
$target = 'azookey_inference_host.exe'
try {
  appverif.exe -enable Heaps Handles Locks -for $target
  # debugger を接続して対象の再現テストを実行する。
} finally {
  appverif.exe -disable '*' -for $target
}
```

TIP の COM または handle leak は、専用の検証 executable に TIP を読み込ませて同じ手順を使う。
日常利用中のブラウザ、エディタ、Explorer に Application Verifier を設定しない。

Page heap が必要な場合は GFlags を対象 executable だけへ設定し、debugger を接続して再現する。

```powershell
$target = 'azookey_inference_host.exe'
try {
  gflags.exe /p /enable $target /full
  # 対象を再起動し、debugger 接続下で再現する。
} finally {
  gflags.exe /p /disable $target
}
```

Application Verifier の基本操作と解除方法は [Application Verifier testing applications](https://learn.microsoft.com/windows-hardware/drivers/devtest/application-verifier-testing-applications) を参照する。
Handle の `-c` による強制 close の警告は [Handle usage](https://learn.microsoft.com/sysinternals/downloads/handle#usage) を参照する。

## 実行の記録と逆再生（TTD）

値がいつ、どのコードで壊れたかを追うときは、Time Travel Debugging（TTD）で実行を記録し、
WinDbg で逆向きに再生する。dump は停止した瞬間しか持たないため、破損した後で止まる不具合に向く。

TTD は次の制約を持つ。

- 記録中のメモリの内容が trace に残る。入力した本文、候補、API key も含まれるため、
  検証 VM でダミーの入力だけを使って記録し、trace を issue や PR に添付しない。
- 記録には管理者権限が要る。
- 対象は 5〜20 倍以上遅くなる。IPC timeout や起動待ちの超過は TTD でも起きるため、時間に依存する
  問題の調査には WPR を使う。
- 一度 attach した process からは外せない。記録後に対象を必ず終了する。

Host を記録するときは、管理者 PowerShell で実行中の process に attach する。
`-maxFile` の単位は MB で、`-ring` は最後の範囲だけを残す。

```powershell
$ttdExe = (Get-Command ttd.exe -ErrorAction Stop).Source
$hostProcess = Get-Process azookey_inference_host -ErrorAction Stop |
  Select-Object -First 1
& $ttdExe -attach $hostProcess.Id -ring -maxFile 4096 -out (Join-Path $captureRoot 'host.run')
```

TIP は入力先アプリの process で動くため、入力先アプリに attach する。`-module` で TIP の DLL と、
そこから呼ばれるコードだけに絞ると、記録の負荷と trace のサイズが減る。

```powershell
$app = Get-Process notepad -ErrorAction Stop | Select-Object -First 1
& $ttdExe -module azookey_tsf_tip.dll -attach $app.Id -out (Join-Path $captureRoot 'tip.run')
```

不具合を再現したら、別の管理者 PowerShell で `ttd.exe -stop <PID>` を実行し、対象の process を終了する。

trace は WinDbg で開く。配布版なら「Crash の再現と採取」と同じ PDB を使う。
壊れた値のアドレスに書き込みの break を置き、`g-` で逆向きに進めると、最後に書いた命令で止まる。

```text
!tt 100
ba w8 <アドレス>
g-
kb
```

`!tt <位置>` は記録された位置へ移動する。見つけた位置（`Time Travel Position`）を調査メモに残すと、
同じ trace で同じ瞬間へ戻れる。

記録の選択肢は [TTD.exe command line utility](https://learn.microsoft.com/windows-hardware/drivers/debuggercmds/time-travel-debugging-ttd-exe-command-line-util)、
再生の操作は [Replay a trace](https://learn.microsoft.com/windows-hardware/drivers/debuggercmds/time-travel-debugging-replay) を参照する。

## 後始末

診断を終える前に、WPR、ProcDump、Process Monitor、TTD の採取 process が残っていないことを確認する。
Application Verifier と GFlags の対象設定も解除する。

```powershell
wpr.exe -status
Get-Process procdump*, procmon*, ttd* -ErrorAction SilentlyContinue
appverif.exe -query '*' -for azookey_inference_host.exe
gflags.exe /p
```

必要な解析結果だけを Linear へ記録し、dump、ETL、PML、TTD trace、ユーザー入力本文、ローカル絶対パスは添付しない。
成果物を共有する必要がある場合は、共有先、保持期間、redaction の確認結果を Linear のコメントへ残す。
