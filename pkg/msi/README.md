# 未署名 MSI のビルド

`azooKey.wixproj` は、`windows-release` の TIP と Inference Host を
`%ProgramFiles%\azooKey` へ配置する x64 の per-machine MSI を生成します。
WiX Toolset は MSBuild SDK として 7.0.1 に固定しているため、グローバルインストールは不要です。
WiX 7 は Open Source Maintenance Fee（OSMF）EULA への同意がないビルドを `WIX7015` で拒否するため、
`azooKey.wixproj` の `AcceptEula` で同意を記録しています。この project をビルドすると同じ EULA の下で
WiX のバイナリを使うことになります。条件は
[`docs/licensing-policy.md`](../../docs/licensing-policy.md#ビルドツールの利用条件)を参照してください。
クリーンな Windows 11 でも起動できるよう、Release バイナリが直接依存する
MSVC runtime を app-local で同梱します。

```powershell
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$installPath = & $vswhere -latest -products * `
  -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
  -property installationPath
$redistVersion = Get-ChildItem "$installPath\VC\Redist\MSVC" -Directory |
  Where-Object { $_.Name -match '^\d+\.\d+\.\d+$' } |
  Sort-Object { [version]$_.Name } -Descending |
  Select-Object -First 1
$vcRuntimeDir = Get-ChildItem "$($redistVersion.FullName)\x64" -Directory |
  Where-Object { $_.Name -match '^Microsoft\.VC\d+\.CRT$' } |
  Select-Object -First 1
$vcOpenMPDir = Get-ChildItem "$($redistVersion.FullName)\x64" -Directory |
  Where-Object { $_.Name -match '^Microsoft\.VC\d+\.OpenMP$' } |
  Select-Object -First 1

cmake --preset windows-release `
  -DAZOOKEY_FETCH_GOOGLETEST=ON `
  -DAZOOKEY_FETCH_WIL=ON `
  -DAZOOKEY_FETCH_LLAMA_CPP=ON `
  -DAZOOKEY_PRODUCT_VERSION=1.0.0
cmake --build --preset windows-release
cmake --build --preset windows-release --target azookey_settings
python dictbuild\build_bundled.py --output build\bundled-dictionaries --cache build\dictionary-sources
python dictbuild\check_bundle.py build\bundled-dictionaries --package pkg\msi\Package.wxs
dotnet build .\pkg\msi\azooKey.wixproj `
  --configuration Release `
  -p:ProductVersion=1.0.0 `
  "-p:VCRuntimeDir=$($vcRuntimeDir.FullName)" `
  "-p:VCOpenMPDir=$($vcOpenMPDir.FullName)"
```

出力は `pkg\msi\bin\Release\azooKey-1.0.0-x64.msi` です。
別の成果物を使う場合は、`TipDllPath`、`HostExePath`、`SettingsPayloadDir`、
`SettingsExePath`、`SettingsIconPath` を MSBuild property に絶対パスで指定します。`SettingsExePath` の既定値は
`$(SettingsPayloadDir)\azookey_settings.exe` なので、通常は `SettingsPayloadDir` だけを
変更すれば足ります。
`onnxruntime.dll` と、その第三者表記 `onnxruntime-ThirdPartyNotices.txt` は、release 系の preset の
ビルドが Inference Host の隣へ置いたものを使います。MSI は `onnxruntime.dll` を Inference Host と同じ
ディレクトリへ配置します。別の場所のファイルを使う場合は `OnnxRuntimeDllPath` と `OnnxRuntimeNoticesPath` を
指定します。どちらかが欠けるとビルドは失敗します（`docs/neural-reranker-spec.md` §7.3）。
`VCRuntimeDir` には、使用した MSVC toolset の x64 `Microsoft.VC*.CRT`
ディレクトリを、`VCOpenMPDir` には同じ redist の x64 `Microsoft.VC*.OpenMP`
ディレクトリを指定します。MSI は `msvcp140.dll`、`msvcp140_1.dll`、
`vcruntime140.dll`、`vcruntime140_1.dll`、`vcomp140.dll` を TIP と Inference Host と
同じディレクトリへ配置します。`msvcp140_1.dll` は `onnxruntime.dll` が import します。
`vcomp140.dll` は llama.cpp を組み込んだ Inference Host が ggml の
OpenMP 経路で暗黙インポートするため、欠けるとクリーン環境で Host が
`0xC0000135` で即時終了します。同梱漏れは
`scripts/check-app-local-runtime.ps1` が、配布する PE の import と
`Package.wxs` の同梱一覧を突き合わせて検出します。release workflow は MSI を
ビルドする前にこれを実行します。手元で実行するときは、Inference Host のパスを
`-RequireOnnxRuntimeBeside` にも渡すと、隣に `onnxruntime.dll` が無い状態を失敗にできます。
本体の `LICENSE` と、同梱依存を記録した `THIRD_PARTY_LICENSES` も
テキストファイルとして配置します。

静的辞書層は `dictbuild\build_bundled.py` が SHA256 固定の SudachiDict、自作の技術用語seed、名詞の出現回数の表から生成します
（Python 3.10 以降、初回は語彙の 2 本と連接行列の `matrix.def.zip` で約 165 MB をダウンロードし、生成に数分かかります）。MSI は
`BundledDictionaryDir`（既定 `build\bundled-dictionaries`）の `dict\sudachi_lexicon.azdic`、
`dict\technical_terms_lexicon.azdic`、`dict\lattice_core.azdic` を
`INSTALLFOLDER\dict` へ配置します。帰属の `ThirdPartyNotices.txt` は、ONNX Runtime の第三者表記を
後ろに連結したうえで `INSTALLFOLDER` へ配置します。
3 つの `.azdic` と `ThirdPartyNotices.txt` のどれかが欠けるとビルドは失敗します。
`lattice_core.azdic` は層ではなく、ラティス変換だけが読みます（`docs/lattice-conversion-spec.md` §8.2）。
`dictbuild\check_bundle.py` は、生成物と `Package.wxs` の同梱一覧の差、lattice_core の欠落、
standalone の `neologd_lexicon` pack の混入、帰属の欠落を検出します（`docs/azdic-physical-layer-spec.md` §15.12）。
インストール後は Host の起動ログで `static_dictionary_load` が
両方の層で `result=ok` になることを確認します。設定アプリの「ライセンス」から
インストール先の `ThirdPartyNotices.txt` を開けます。同梱しない層
（`base_lexicon` など）は同じイベントが `result=error` の警告になります。

`azookey_settings` target は、Windows App SDK を app-local に含む unpackaged の
self-contained 設定アプリを `build\windows-release\settings-app\Release` へ生成します。
`SettingsExePath` は同梱する実行ファイルの取得元パスです。MSI は
`SettingsPayloadDir` 以下のランタイム一式を同梱し、実行ファイルを常に
`INSTALLFOLDER\azookey_settings.exe` として配置します。スタートメニューの
`azooKey Settings` ショートカットは `SettingsExe` の advertised shortcut としてこの
固定パスを指し、per-machine ファイルを component KeyPath とします。
このショートカットには AppUserModelID `dolquis.azooKey` を付けます。Host の更新通知
（`docs/sideload-packaging-spec.md` §6.3）は、この AUMID でトーストを出します。
設定アプリのビルド成果物が欠けている場合、MSI ビルドは失敗します。
設定アプリの FileVersion が `ProductVersion` に `.0` を付けた値と違う場合も、MSI ビルドは失敗します。
`SettingsExe` は版を持つ KeyPath なので、メジャーアップグレードで旧版より低い FileVersion を
配ると、Windows Installer がその component の導入を見送ったうえで旧版の削除時に
ファイルを消し、アップグレード後に `azookey_settings.exe` が残りません。
`AZOOKEY_PRODUCT_VERSION` には MSI の `ProductVersion` と同じ値を指定します。
Windows App SDK の多言語 DLL は MSI の `File.Language` 制限を超えて既知の
`ICE03` を生じるため、WiX の検証では ICE 群のうち `ICE03` だけを抑制します。

インストール時は、ファイル配置後に管理者権限で `msiexec /y` を実行し、
TIP DLL の `DllRegisterServer` に COM クラス、TSF プロファイル、カテゴリの登録を委譲します。
アンインストール時はファイル削除前に `msiexec /z` を実行します。
どちらの経路にも、後続処理が失敗した場合の rollback action を設定しています。
Host はインストール後の再ログオンで通常権限の supervisor から起動します。
削除・upgrade・rollback 時の常駐とデータ保持の規則は
[`docs/msix-packaging-spec.md` §1.7](../../docs/msix-packaging-spec.md#msi-のログオン常駐)を参照してください。
64-bit TIP を確実に登録するため、カスタムアクションは
`%SystemRoot%\System32\msiexec.exe`（WiX の `System64Folder`）を使用します。

通常の Windows 11 では `%ProgramFiles%` から
`ALL APPLICATION PACKAGES`（SID `S-1-15-2-1`）の読み取り・実行 ACL を継承するため、
MSI は独自の ACL を追加しません。DEV-673 の実機ゲートでは、インストール先の継承 ACL と、
Edge のように AppContainer を使うが入力欄を Win32 プロセスがホストするアプリでの日本語入力を確認します。
パッケージ化された UWP / Microsoft Store アプリでの入力は MVP の対象外です
（[`docs/sideload-packaging-spec.md` §0.1](../../docs/sideload-packaging-spec.md)）。

GGUF モデルと CUDA ランタイムは base MSI に同梱しません。
モデルは設定アプリの取得ボタンや CLI の `models fetch` による取得と手動配置で扱います
（[`docs/msix-packaging-spec.md` §1.6.1](../../docs/msix-packaging-spec.md)）。
CUDA の扱いは [`docs/copilot-pc-backend-spec.md` §4.3](../../docs/copilot-pc-backend-spec.md) を正典とします。
Vulkan 版の Inference Host も base MSI に入れず、別の MSI（`pkg\msi-vulkan\azooKey.VulkanAddon.wixproj`）で
配ります。`windows-vulkan-release` の Host を `azookey_inference_host_vulkan.exe` に改名して
`-p:VulkanHostExePath=<絶対パス>` と `-p:ProductVersion=<base と同じ版>` を渡すと、
`pkg\msi-vulkan\bin\Release\azooKey-vulkan-addon-<版>-x64.msi` ができます。導入の条件と起動する Host の決定は
[`docs/msix-packaging-spec.md` §1.6.3](../../docs/msix-packaging-spec.md) を正典とします。

この MSI はコード署名しません。
インストール時には Windows Defender SmartScreen と UAC に「不明な発行元」と表示されます。
実機でのインストール、IME入力、アンインストール確認は、管理者権限が必要な人間ゲートです。
