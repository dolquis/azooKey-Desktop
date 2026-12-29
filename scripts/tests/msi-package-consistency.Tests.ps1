Describe "WiX MSI package consistency" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    $projectPath = Join-Path $repoRoot "pkg\msi\azooKey.wixproj"
    $packagePath = Join-Path $repoRoot "pkg\msi\Package.wxs"
    $packageReadmePath = Join-Path $repoRoot "pkg\msi\README.md"
    $releaseWorkflowPath = Join-Path $repoRoot ".github\workflows\release.yml"
    $settingsProjectPath = Join-Path $repoRoot "settings-app\azookey_settings.vcxproj"
    $settingsCMakePath = Join-Path $repoRoot "settings-app\CMakeLists.txt"
    $thirdPartyLicensesPath = Join-Path $repoRoot "THIRD_PARTY_LICENSES"
    $rootReadmePath = Join-Path $repoRoot "README.md"

    $script:project = Get-Content -Raw $projectPath
    $script:package = Get-Content -Raw $packagePath
    $script:packageReadme = Get-Content -Raw $packageReadmePath
    $script:releaseWorkflow = Get-Content -Raw $releaseWorkflowPath
    $script:settingsProject = Get-Content -Raw $settingsProjectPath
    $script:settingsCMake = Get-Content -Raw $settingsCMakePath
    $script:thirdPartyLicenses = Get-Content -Raw $thirdPartyLicensesPath
    $script:rootReadme = Get-Content -Raw $rootReadmePath
    $script:repoRoot = $repoRoot
  }

  It "pins the WiX SDK and builds an x64 package" {
    $script:project | Should -Match 'Project Sdk="WixToolset\.Sdk/7\.0\.1"'
    $script:project | Should -Match '<AcceptEula>wix7</AcceptEula>'
    $script:project | Should -Match '<InstallerPlatform>x64</InstallerPlatform>'
    $script:project | Should -Match '<TreatWarningsAsErrors>true</TreatWarningsAsErrors>'
  }

  It "rejects pre-1903 installations while allowing existing-product maintenance" {
    $script:package | Should -Match 'Name="CurrentBuildNumber" Type="raw" Bitness="always64"'
    $script:package | Should -Match 'Condition="Installed OR \(WINDOWSBUILDNUMBER &gt;= 18362\)"'
    $script:rootReadme | Should -Match 'build 18362'
  }

  It "fails before packaging when required release payloads are absent" {
    $script:project | Should -Match "Condition=`"!Exists\('\$\(TipDllPath\)'\)`""
    $script:project | Should -Match "Condition=`"!Exists\('\$\(HostExePath\)'\)`""
    $script:project | Should -Match "Condition=`"!Exists\('\$\(SettingsPayloadDir\)'\)`""
    $script:project | Should -Match "Condition=`"!Exists\('\$\(SettingsExePath\)'\)`""
    $script:project | Should -Match "MSVC runtime not found"
    $script:project | Should -Match "Condition=`"!Exists\('\$\(LicensePath\)'\)`""
    $script:project | Should -Match "Third-party licenses file not found"
  }

  It "validates required payloads before the WiX CoreCompile packaging target" {
    # Build dependencies run before BeforeTargets="Build"; WiX creates the MSI in CoreCompile.
    [xml]$xml = $script:project
    $validation = $xml.SelectSingleNode('/Project/Target[@Name="ValidateAzooKeyPayload"]')
    $validation | Should -Not -BeNullOrEmpty
    $validation.GetAttribute("BeforeTargets") | Should -Be "CoreCompile"
  }

  It "installs the TIP and host per-machine under Program Files" {
    $script:package | Should -Match 'Scope="perMachine"'
    $script:package | Should -Match 'StandardDirectory Id="ProgramFiles64Folder"'
    $script:package | Should -Match 'Id="TipDll"[\s\S]*?Name="azookey_tsf_tip\.dll"'
    $script:package | Should -Match 'Id="HostExe"[\s\S]*?Name="azookey_inference_host\.exe"'
    $script:package | Should -Match 'Id="ThirdPartyLicensesFile"[\s\S]*?Name="THIRD_PARTY_LICENSES\.txt"'
  }

  It "ships the built static dictionary layers where the host discovers them" {
    # Host は <exe>\dict の層名つき .azdic だけを探索する（auto-word-registration-spec §15.13）。
    $script:package | Should -Match '<Directory Id="DictionaryFolder" Name="dict">'
    $script:package | Should -Match 'Source="\$\(BundledDictionaryDir\)\\dict\\sudachi_lexicon\.azdic"'
    $script:package | Should -Match 'Source="\$\(BundledDictionaryDir\)\\dict\\technical_terms_lexicon\.azdic"'
    # lattice_core は層ではなくラティス変換だけが読む（lattice-conversion-spec §8.2、DEV-2099）。
    $script:package | Should -Match 'Id="LatticeCoreFile" Source="\$\(BundledDictionaryDir\)\\dict\\lattice_core\.azdic"'
    $script:package | Should -Match '<ComponentRef Id="LatticeCoreComponent" />'
    $script:package | Should -Not -Match 'neologd'
    $script:project | Should -Match '\$\(MSBuildThisFileDirectory\)\.\.\\\.\.\\build\\bundled-dictionaries</BundledDictionaryDir>'
    $script:project | Should -Match "Condition=`"!Exists\('\$\(BundledDictionaryDir\)\\dict\\sudachi_lexicon\.azdic'\)`""
    $script:project | Should -Match "Condition=`"!Exists\('\$\(BundledDictionaryDir\)\\dict\\lattice_core\.azdic'\)`""
    $script:releaseWorkflow | Should -Match 'python dictbuild/build_bundled\.py --output build\\bundled-dictionaries'
    $script:releaseWorkflow | Should -Match 'python dictbuild/check_bundle\.py build\\bundled-dictionaries --package pkg\\msi\\Package\.wxs'
    $script:releaseWorkflow | Should -Match 'python dictbuild/check_bundle\.py[^\r\n]* --compare build\\bundled-dictionaries-repeated'
    $script:releaseWorkflow | Should -Match 'python dictbuild/build_bundled\.py --output build\\bundled-dictionaries-repeated --cache "\$\{\{ runner\.temp \}\}\\dictionary-sources" --offline'
    $script:releaseWorkflow.IndexOf('name: Build bundled dictionaries') |
      Should -BeLessThan $script:releaseWorkflow.IndexOf('name: Rebuild bundled dictionaries offline')
    $script:releaseWorkflow.IndexOf('name: Rebuild bundled dictionaries offline') |
      Should -BeLessThan $script:releaseWorkflow.IndexOf('name: Check bundled dictionaries')
    $script:releaseWorkflow.IndexOf('name: Check bundled dictionaries') |
      Should -BeLessThan $script:releaseWorkflow.IndexOf('- name: Build unsigned MSI')
    $script:releaseWorkflow | Should -Match 'AZOOKEY_BUNDLED_DICTIONARY_DIR: \$\{\{ github\.workspace \}\}\\build\\bundled-dictionaries\\dict'
    $script:releaseWorkflow | Should -Match 'ctest --preset windows-release -R ShippedBundleLoadsAndReverseConverts --no-tests=error'
    $script:releaseWorkflow | Should -Match '"-p:BundledDictionaryDir=\$\{\{ github\.workspace \}\}\\build\\bundled-dictionaries"'
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $files = $xml.SelectNodes('//w:Directory[@Id="DictionaryFolder"]/w:Component/w:File', $ns)
    # sudachi_lexicon、technical_terms_lexicon、lattice_core。
    $files.Count | Should -Be 3
    foreach ($file in $files) {
      $file.KeyPath | Should -Be "yes"
      $xml.SelectNodes("//w:Feature/w:ComponentRef[@Id='$($file.ParentNode.Id)']", $ns).Count |
        Should -Be 1
    }
  }

  It "deploys the required MSVC runtime beside the TIP and host" {
    $script:package | Should -Match 'Source="\$\(VCRuntimeDir\)\\msvcp140\.dll"'
    $script:package | Should -Match 'Source="\$\(VCRuntimeDir\)\\msvcp140_1\.dll"'
    $script:package | Should -Match 'Source="\$\(VCRuntimeDir\)\\vcruntime140\.dll"'
    $script:package | Should -Match 'Source="\$\(VCRuntimeDir\)\\vcruntime140_1\.dll"'
    $script:releaseWorkflow | Should -Match 'Resolve app-local MSVC runtime'
    $script:releaseWorkflow | Should -Match 'Microsoft\.VisualStudio\.Component\.VC\.Tools\.x86\.x64'
    $script:releaseWorkflow | Should -Match '"-p:VCRuntimeDir=\$\{\{ steps\.vc-runtime\.outputs\.dir \}\}"'
  }

  It "deploys the OpenMP runtime that the llama.cpp-linked host imports" {
    $script:package | Should -Match 'Source="\$\(VCOpenMPDir\)\\vcomp140\.dll"'
    $script:project | Should -Match "Condition=`"!Exists\('\$\(VCOpenMPDir\)\\vcomp140\.dll'\)`""
    $script:releaseWorkflow | Should -Match '\.OpenMP\$'
    $script:releaseWorkflow | Should -Match '"-p:VCOpenMPDir=\$\{\{ steps\.vc-runtime\.outputs\.openmp-dir \}\}"'
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $component = $xml.SelectSingleNode('//w:File[@Id="Vcomp140Dll"]', $ns).ParentNode
    $component.Guid | Should -Not -Be "*"
    $xml.SelectNodes("//w:Feature/w:ComponentRef[@Id='$($component.Id)']", $ns).Count |
      Should -Be 1
  }

  It "deploys the ONNX Runtime that the host loads, with its notices" {
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $dll = $xml.SelectSingleNode('//w:Directory[@Id="INSTALLFOLDER"]/w:Component/w:File[@Name="onnxruntime.dll"]', $ns)
    $dll.Source | Should -Be '$(OnnxRuntimeDllPath)'
    $xml.SelectNodes("//w:Feature/w:ComponentRef[@Id='$($dll.ParentNode.Id)']", $ns).Count |
      Should -Be 1
    # 辞書と ORT の通知は 1 つのファイルに連結して配る（neural-reranker-spec §7.3）。
    $notices = $xml.SelectSingleNode('//w:File[@Name="ThirdPartyNotices.txt"]', $ns)
    $notices.Source | Should -Be '$(CombinedNoticesPath)'

    [xml]$project = $script:project
    $conditions = @($project.SelectNodes('/Project/Target[@Name="ValidateAzooKeyPayload"]/Error') |
      ForEach-Object { $_.Condition })
    $conditions | Should -Contain "!Exists('`$(OnnxRuntimeDllPath)')"
    $conditions | Should -Contain "!Exists('`$(OnnxRuntimeNoticesPath)')"
    $combine = $project.SelectSingleNode('/Project/Target[@Name="CombineAzooKeyNotices"]')
    $combine.BeforeTargets | Should -Be "CoreCompile"
    $combine.DependsOnTargets | Should -Be "ValidateAzooKeyPayload"
    $combine.CombineAzooKeyNotices.DictionaryNotices |
      Should -Be '$(BundledDictionaryDir)\ThirdPartyNotices.txt'
    $combine.CombineAzooKeyNotices.OnnxRuntimeNotices | Should -Be '$(OnnxRuntimeNoticesPath)'
  }

  It "verifies the shipped PE imports against the MSI payload before packaging" {
    $script:releaseWorkflow | Should -Match 'Verify the MSI ships every imported MSVC runtime'
    $script:releaseWorkflow.IndexOf('name: Verify the MSI ships every imported MSVC runtime') |
      Should -BeLessThan $script:releaseWorkflow.IndexOf('- name: Build unsigned MSI')
    $script:releaseWorkflow | Should -Match 'scripts/check-app-local-runtime\.ps1'
    $script:releaseWorkflow | Should -Match '-PackagePath "\$\{\{ github\.workspace \}\}\\pkg\\msi\\Package\.wxs"'
  }

  It "requires onnxruntime.dll beside the host in both import checks" {
    $script:releaseWorkflow |
      Should -Match '-RequireOnnxRuntimeBeside "\$\{\{ github\.workspace \}\}\\build\\windows-release\\inference-host'
    $windows = Get-Content -Raw -LiteralPath (Join-Path $script:repoRoot ".github\workflows\windows.yml")
    $windows | Should -Match '-RequireOnnxRuntimeBeside \$onnxRuntimeHost'
    $windows | Should -Match 'AZOOKEY_FETCH_ONNXRUNTIME=\$env:FETCH_ONNXRUNTIME'
    $windows | Should -Match 'cmake/OnnxRuntime\.cmake'
  }

  It "keeps the SBOM and release workflow runtime lists equal to the packaged files" {
    # 同梱一覧は Package.wxs / release.yml / complete-release-sbom.py の三箇所に
    # 手書きされる。片方だけ増やすと SBOM が出荷物を過少報告する。
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $packaged = @($xml.SelectNodes('//w:File', $ns) |
      ForEach-Object { $_.GetAttribute("Source") } |
      Where-Object { $_ -match '^\$\((?:VCRuntimeDir|VCOpenMPDir)\)\\(.+)$' } |
      ForEach-Object { $Matches[1].ToLowerInvariant() } |
      Sort-Object)
    $packaged | Should -Not -BeNullOrEmpty

    $sbom = Get-Content -Raw (Join-Path $script:repoRoot "scripts\complete-release-sbom.py")
    $declared = [regex]::Match($sbom, '(?m)^RUNTIME_FILES = \{(?<body>[^}]*)\}')
    $declared.Success | Should -BeTrue
    @([regex]::Matches($declared.Groups["body"].Value, '"([^"]+)"') |
      ForEach-Object { $_.Groups[1].Value.ToLowerInvariant() } | Sort-Object) |
      Should -Be $packaged

    $sources = [regex]::Match($script:releaseWorkflow, '\$runtimeSources = \[ordered\]@\{(?<body>[^}]*)\}')
    $sources.Success | Should -BeTrue
    @([regex]::Matches($sources.Groups["body"].Value, '"([^"]+)"\s*=') |
      ForEach-Object { $_.Groups[1].Value.ToLowerInvariant() } | Sort-Object) |
      Should -Be $packaged
  }

  It "registers and unregisters the installed TIP with elevated deferred actions" {
    $script:package | Should -Match 'Id="RegisterTip"[\s\S]*?/y &quot;\[#TipDll\]&quot;[\s\S]*?Execute="deferred"[\s\S]*?Impersonate="no"'
    $script:package | Should -Match 'Id="UnregisterTip"[\s\S]*?/z &quot;\[#TipDll\]&quot;[\s\S]*?Execute="deferred"[\s\S]*?Impersonate="no"'
    $script:package | Should -Match 'Action="UnregisterTip"[\s\S]*?Before="RemoveFiles"'
    $script:package | Should -Match 'Action="RegisterTip"[\s\S]*?After="UnregisterTipOnInstallRollback"'
    ([regex]::Matches($script:package, '\[System64Folder\]msiexec\.exe')).Count | Should -Be 4
    $script:package | Should -Not -Match '\[SystemFolder\]msiexec\.exe'
  }

  It "defines rollback actions for both registration directions" {
    $script:package | Should -Match 'Id="RegisterTipOnUninstallRollback"[\s\S]*?Execute="rollback"[\s\S]*?Return="ignore"'
    $script:package | Should -Match 'Id="UnregisterTipOnInstallRollback"[\s\S]*?Execute="rollback"[\s\S]*?Return="ignore"'
    $script:package | Should -Match 'Action="RegisterTipOnUninstallRollback"[\s\S]*?Before="UnregisterTip"'
    $script:package | Should -Match 'Action="UnregisterTipOnInstallRollback"[\s\S]*?After="InstallFiles"'
  }

  It "switches the installing user off azooKey only on a real uninstall (DEV-1654)" {
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")

    $action = $xml.SelectSingleNode('//w:CustomAction[@Id="SwitchAwayFromTip"]', $ns)
    $action | Should -Not -BeNullOrEmpty
    $action.GetAttribute("Execute") | Should -Be "immediate"
    $action.GetAttribute("Return") | Should -Be "ignore"
    $action.GetAttribute("ExeCommand") | Should -Be '"[#ImeSwitchExe]"'

    $step = $xml.SelectSingleNode('//w:InstallExecuteSequence/w:Custom[@Action="SwitchAwayFromTip"]', $ns)
    $step | Should -Not -BeNullOrEmpty
    $step.GetAttribute("Before") | Should -Be "RegisterTipOnUninstallRollback"
    $condition = $step.GetAttribute("Condition")
    # Whole-expression equality: a partial match would let AND become OR.
    $condition | Should -BeExactly '$TipComponent = 2 AND REMOVE="ALL" AND NOT UPGRADINGPRODUCTCODE'

    $file = $xml.SelectSingleNode('//w:File[@Id="ImeSwitchExe"]', $ns)
    $file.GetAttribute("Name") | Should -Be "azookey_ime_switch.exe"
    $xml.SelectNodes("//w:Feature/w:ComponentRef[@Id='$($file.ParentNode.Id)']", $ns).Count |
      Should -Be 1
    $script:project | Should -Match "Condition=`"!Exists\('\`$\(ImeSwitchExePath\)'\)`""
  }

  It "always installs the self-contained settings payload and shortcut" {
    $script:package | Should -Match 'Id="SettingsShortcut"[\s\S]*?Directory="ProgramMenuFolder"[\s\S]*?Advertise="yes"'
    $script:package | Should -Match 'Id="SettingsExe"[\s\S]*?KeyPath="yes"[\s\S]*?Id="SettingsShortcut"'
    $script:package | Should -Not -Match 'Id="SettingsShortcutComponent"'
    $script:project | Should -Match '<SuppressIces>ICE03</SuppressIces>'
    $script:package | Should -Match '<Files Include="\$\(SettingsPayloadDir\)\\\*\*" Directory="INSTALLFOLDER">'
    $script:package | Should -Match '<Exclude Files="\$\(SettingsExePath\)" />'
    $script:package | Should -Match '<\?ifdef SettingsObjDirExists \?>\s*<Exclude Files="\$\(SettingsPayloadDir\)\\obj\\\*\*" />\s*<\?endif \?>'
    $script:project | Should -Match 'Condition="Exists\(''\$\(SettingsPayloadDir\)\\obj''\)"'
    $script:project | Should -Match '<DefineConstants>\$\(DefineConstants\);SettingsObjDirExists=1</DefineConstants>'
    $script:package | Should -Match '<Exclude Files="\$\(SettingsPayloadDir\)\\\*\.exp" />'
    $script:package | Should -Match '<Exclude Files="\$\(SettingsPayloadDir\)\\\*\.lib" />'
    $script:package | Should -Match '<Exclude Files="\$\(SettingsPayloadDir\)\\\*\.pdb" />'
    $script:package | Should -Match '<Exclude Files="\$\(SettingsPayloadDir\)\\\*\.ilk" />'
    $script:project | Should -Match "Settings executable not found"
    $script:releaseWorkflow | Should -Match 'cmake --build --preset windows-release --target all azookey_settings'
    $script:releaseWorkflow | Should -Match '"-p:SettingsPayloadDir='
    $script:releaseWorkflow | Should -Match '"-p:SettingsExePath='
  }

  It "gives the settings shortcut the AppUserModelID the Host's update toast uses" {
    $toastHeader = Get-Content -Raw (Join-Path $script:repoRoot "inference-host\include\azookey\host\UpdateToast.h")
    $toastHeader | Should -Match 'kAppUserModelId\[\] = L"dolquis\.azooKey";'
    $script:package | Should -Match 'Id="SettingsShortcut"[^>]*>\s*(<!--[\s\S]*?-->\s*)?<ShortcutProperty Key="System\.AppUserModel\.ID" Value="dolquis\.azooKey" />\s*</Shortcut>'
  }

  It "shares the product icon between the EXE and advertised shortcut" {
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $shortcut = $xml.SelectSingleNode('//w:Shortcut[@Id="SettingsShortcut"]', $ns)
    $shortcut.Advertise | Should -Be "yes"
    $shortcut.Icon | Should -Be "SettingsIcon.exe"
    $shortcut.IconIndex | Should -Be "0"
    $xml.SelectSingleNode('//w:Icon[@Id="SettingsIcon.exe"]', $ns).SourceFile |
      Should -Be '$(SettingsIconPath)'
    $script:settingsProject | Should -Match 'ResourceCompile Include="azookey_settings.rc"'
    $script:project | Should -Match 'settings-app\\Assets\\azookey-settings.ico'
  }

  It "passes the validated release version to the settings EXE and MSI" {
    $script:releaseWorkflow.IndexOf('name: Resolve MSI version') |
      Should -BeLessThan $script:releaseWorkflow.IndexOf('name: Configure')
    $script:releaseWorkflow | Should -Match 'PRODUCT_VERSION: \$\{\{ steps.msi-version.outputs.version \}\}'
    $script:releaseWorkflow | Should -Match '-DAZOOKEY_PRODUCT_VERSION=\$env:PRODUCT_VERSION'
    $script:settingsCMake | Should -Match '/property:AzooKeyProductVersion=\$\{AZOOKEY_PRODUCT_VERSION\}'
    $script:settingsProject | Should -Match '#define AZOOKEY_VERSION_STRING'
  }

  It "rejects a settings EXE whose FileVersion differs from the MSI version" {
    # A lower versioned KeyPath than the installed one deletes the EXE on major upgrade (DEV-1488).
    $script:project | Should -Match 'TaskName="ReadAzooKeyFileVersion"[\s\S]*?FileVersionInfo\.GetVersionInfo\(FilePath\)\.FileVersion'
    $script:project | Should -Match '<Target Name="ValidateAzooKeySettingsVersion" BeforeTargets="CoreCompile">'
    $script:project | Should -Match '<ReadAzooKeyFileVersion FilePath="\$\(SettingsExePath\)">[\s\S]*?PropertyName="AzooKeySettingsFileVersion"'
    $script:project | Should -Match '<Error Condition="''\$\(AzooKeySettingsFileVersion\)'' != ''\$\(ProductVersion\)\.0''"'
    $script:packageReadme | Should -Match '-DAZOOKEY_PRODUCT_VERSION=1\.0\.0'
    $script:packageReadme | Should -Match '-p:ProductVersion=1\.0\.0'
  }

  It "records licenses for the redistributed settings runtime" {
    $script:thirdPartyLicenses | Should -Match 'Microsoft Windows App SDK'
    $script:thirdPartyLicenses | Should -Match 'Microsoft Windows C\+\+/WinRT'
    $script:thirdPartyLicenses | Should -Match 'Microsoft WebView2 loader'
  }

  It "builds the unpackaged WinUI settings app as self-contained" {
    $script:settingsProject | Should -Match '<UseWinUI>true</UseWinUI>'
    $script:settingsProject | Should -Match '<WindowsAppSDKSelfContained>true</WindowsAppSDKSelfContained>'
    $script:settingsProject | Should -Match '<AppxPackage>false</AppxPackage>'
    $script:settingsProject | Should -Match '<WindowsPackageType>None</WindowsPackageType>'
    $script:settingsProject | Should -Match '<TargetName>\$\(RootNamespace\)</TargetName>'
    $script:settingsCMake | Should -Match 'add_custom_target\(azookey_settings'
    $script:settingsProject | Should -Match '<PackageReference Include="Microsoft\.WindowsAppSDK\.Runtime" Version="2\.5\.1" />'
    $script:settingsProject | Should -Match '<PackageReference Include="Microsoft\.WindowsAppSDK\.WinUI"'
    $script:settingsProject | Should -Not -Match 'Microsoft\.WindowsAppSDK\.(AI|ML|Search|Widgets)'
    $script:settingsCMake | Should -Match '/restore'
  }

  It "keeps models and CUDA runtime outside the base MSI" {
    $script:package | Should -Not -Match '(?i)gguf|cudart|cublas|ggml-cuda'
    $script:packageReadme | Should -Match 'GGUF'
    $script:packageReadme | Should -Match 'CUDA'
    $script:packageReadme | Should -Match 'base MSI'
  }

  It "owns a single machine Run entry and packages the shared supervisor" {
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $startup = $xml.SelectSingleNode('//w:Component[@Id="HostStartupComponent"]', $ns)
    $startup.Bitness | Should -Be "always64"
    $run = $startup.SelectSingleNode('w:RegistryValue[@Name="azooKeyHost"]', $ns)
    $run.Root | Should -Be "HKLM"
    $run.Key | Should -Be 'SOFTWARE\Microsoft\Windows\CurrentVersion\Run'
    $run.Value | Should -Match '-WindowStyle Hidden'
    $run.Value | Should -Match '\[#InstalledHostLauncher\]'
    $command = $run.Value.Replace('[System64Folder]', 'C:\Windows\System32\').Replace(
      '[#InstalledHostLauncher]', 'C:\Program Files\azooKey\start-installed-host.ps1')
    $command.Length | Should -BeLessOrEqual 260
    $xml.SelectNodes('//w:RegistryValue[contains(@Key,"CurrentVersion\Run")]', $ns).Count | Should -Be 1
    $startup.SelectSingleNode('w:RegistryValue[@Name="InstallDirectory"]', $ns).Value |
      Should -Be '[INSTALLFOLDER]'
    foreach ($fileId in @("HostSupervisor", "InstalledHostLauncher", "InstalledHostWaiter", "HostStartupLog")) {
      $file = $xml.SelectSingleNode("//w:File[@Id='$fileId']", $ns)
      $file.Source | Should -Match '\$\(HostScriptsDir\)'
      $componentId = $file.ParentNode.Id
      $xml.SelectNodes("//w:Feature/w:ComponentRef[@Id='$componentId']", $ns).Count | Should -Be 1
    }
    $script:project | Should -Match 'host-supervisor.ps1'
    $script:project | Should -Match 'start-installed-host.ps1'
    $script:project | Should -Match 'wait-installed-host.ps1'
  }

  It "waits for graceful host shutdown before removing installed files" {
    [xml]$xml = $script:package
    $ns = [Xml.XmlNamespaceManager]::new($xml.NameTable)
    $ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $action = $xml.SelectSingleNode('//w:CustomAction[@Id="WaitForInstalledHost"]', $ns)
    $action.Execute | Should -Be "deferred"
    $action.Impersonate | Should -Be "no"
    $action.Return | Should -Be "check"
    $step = $xml.SelectSingleNode('//w:Custom[@Action="WaitForInstalledHost"]', $ns)
    $step.Before | Should -Be "RemoveFiles"
    $step.Condition | Should -Be '$HostStartupComponent = 2'
    $xml.SelectSingleNode('//w:Property[@Id="MSIRESTARTMANAGERCONTROL"]', $ns).Value | Should -Be 'DisableShutdown'
    $xml.SelectSingleNode('//w:Property[@Id="MSIDISABLERMRESTART"]', $ns).Value | Should -Be '1'
  }

  It "builds and uploads an unsigned MSI in the guarded release workflow" {
    $script:releaseWorkflow | Should -Match "vars\.RELEASE_ENABLED == 'true'"
    $script:releaseWorkflow | Should -Match 'dotnet build pkg\\msi\\azooKey\.wixproj'
    $script:releaseWorkflow | Should -Match 'dotnet build pkg\\msi\\azooKey\.wixproj --configuration Release --output "\$\{\{ github\.workspace \}\}\\pkg\\msi\\bin\\Release"'
    $script:releaseWorkflow | Should -Match 'Get-AuthenticodeSignature'
    $script:releaseWorkflow | Should -Match 'pkg\\msi\\bin\\Release\\\*\.msi'
    $script:releaseWorkflow | Should -Not -Match '(?m)^\s+(?:run:\s*)?.*signtool'
    $script:releaseWorkflow | Should -Not -Match '(?m)^\s+- name: .*MSIX'
    $script:releaseWorkflow | Should -Match 'REF_NAME: \$\{\{ github\.ref_name \}\}'
    $script:releaseWorkflow | Should -Match 'REF_TYPE: \$\{\{ github\.ref_type \}\}'
    $script:releaseWorkflow | Should -Match '\$env:REF_NAME\.Substring\(1\)'
    $script:releaseWorkflow | Should -Match '\$parts\[0\] -gt 255'
    $script:releaseWorkflow | Should -Match '\$parts\[1\] -gt 255'
    $script:releaseWorkflow | Should -Match '\$parts\[2\] -gt 65535'
  }

  It "builds the guarded Vulkan add-on independently and attaches only after base success" {
    $addon = [regex]::Match($script:releaseWorkflow, '(?ms)^  vulkan-addon:\r?\n(?<body>.*?)^  attach-vulkan-addon:').Groups['body'].Value
    $attach = [regex]::Match($script:releaseWorkflow, '(?ms)^  attach-vulkan-addon:\r?\n(?<body>.*)').Groups['body'].Value
    $base = [regex]::Match($script:releaseWorkflow, '(?ms)^  release:\r?\n(?<body>.*?)^  vulkan-addon:').Groups['body'].Value
    $base | Should -Not -Match '(?m)^    needs:'
    $addon | Should -Not -BeNullOrEmpty
    $attach | Should -Not -BeNullOrEmpty
    $addon | Should -Match "vars\.RELEASE_ENABLED == 'true'"
    $addon | Should -Not -Match '(?m)^    needs:'
    $cacheSetup = [regex]::Match($addon, '(?ms)      - name: Set up sccache\r?\n.*?(?=      - name: Resolve MSI version)').Value
    $baseCacheSetup = [regex]::Match($base, '(?ms)      - name: Set up sccache\r?\n.*?(?=      - name: Resolve MSI version)').Value
    $cacheSetup | Should -Not -BeNullOrEmpty
    $cacheSetup | Should -Be $baseCacheSetup
    # Shipped binaries are built without restoring any cache.
    $cacheSetup | Should -Match "(?m)^        if: github\.ref_type != 'tag'\r?$"
    $addon | Should -Match "name: Cache Vulkan SDK installer\r?\n        if: github\.ref_type != 'tag'"
    $addon | Should -Match ([regex]::Escape("-DAZOOKEY_USE_COMPILER_CACHE=`${{ steps.sccache.outputs.launcher || 'OFF' }} --preset windows-vulkan-release"))
    $base | Should -Match ([regex]::Escape("-DAZOOKEY_USE_COMPILER_CACHE=`${{ steps.sccache.outputs.launcher || 'OFF' }} --preset windows-release"))
    $addon | Should -Match "name: Report sccache stats\r?\n        if: always\(\) && steps\.sccache\.outputs\.available == 'true'"
    $addon | Should -Match 'dotnet build pkg\\msi-vulkan\\azooKey\.VulkanAddon\.wixproj'
    $addon | Should -Match 'dotnet build pkg\\msi-vulkan\\azooKey\.VulkanAddon\.wixproj --configuration Release --output "\$\{\{ github\.workspace \}\}\\pkg\\msi-vulkan\\bin\\Release"'
    $addon | Should -Match '--package vulkan-addon --vulkan-sdk'
    $addon | Should -Match 'name: Install Vulkan SDK'
    $addon | Should -Match 'name: Verify the Vulkan host links the loader implicitly'
    $addon.IndexOf('name: Install Vulkan SDK') | Should -BeLessThan $addon.IndexOf('name: Configure Vulkan build')
    $addon.IndexOf('name: Verify the Vulkan host links the loader implicitly') | Should -BeLessThan $addon.IndexOf('- name: Build unsigned Vulkan add-on MSI')
    $addon | Should -Not -Match '--runtime-info|--runtime-dir|build/vk/_deps|action-gh-release'
    $addon | Should -Match 'Copy-Item build\\vk\\inference-host\\azookey_inference_host\.exe build\\vk\\inference-host\\azookey_inference_host_vulkan\.exe'
    $addon | Should -Match '-PackagePath "\$\{\{ github\.workspace \}\}\\pkg\\msi\\Package\.wxs"'
    $attestations = [regex]::Matches($addon, "(?m)^      - name: Attest [^\r\n]+\r?\n        if: github\.event_name == 'push' && github\.ref_type == 'tag'")
    $attestations.Count | Should -Be 2
    $attach | Should -Match 'needs: \[release, vulkan-addon\]'
    $attach | Should -Match "always\(\).*needs\.release\.result == 'success'"
    $attach | Should -Match "if: needs\.vulkan-addon\.result != 'success'"
    $attach | Should -Match 'Vulkan add-on was not attached: vulkan-addon job result='
    $attach | Should -Match "if: github\.event_name == 'workflow_dispatch'"
    $attach | Should -Match "if: needs\.vulkan-addon\.result == 'success' && github\.event_name == 'push' && github\.ref_type == 'tag'"
    $attach | Should -Match 'gh release upload'
    $attach | Should -Not -Match 'gh release create|action-gh-release'
  }

  It "documents the unsigned-publisher warning for users" {
    $script:rootReadme | Should -Match '未署名 MSI'
    $script:rootReadme | Should -Match 'SmartScreen'
    $script:rootReadme | Should -Match '不明な発行元'
  }
}

Describe "Vulkan add-on MSI consistency" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    $script:basePackage = Get-Content -Raw (Join-Path $repoRoot "pkg\msi\Package.wxs")
    $script:addonProject = Get-Content -Raw (Join-Path $repoRoot "pkg\msi-vulkan\azooKey.VulkanAddon.wixproj")
    [xml]$script:addonXml = Get-Content -Raw (Join-Path $repoRoot "pkg\msi-vulkan\VulkanAddon.wxs")
    [xml]$script:baseXml = $script:basePackage
    $script:ns = [Xml.XmlNamespaceManager]::new($script:addonXml.NameTable)
    $script:ns.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $script:baseNs = [Xml.XmlNamespaceManager]::new($script:baseXml.NameTable)
    $script:baseNs.AddNamespace("w", "http://wixtoolset.org/schemas/v4/wxs")
    $script:supervisor = Get-Content -Raw (Join-Path $repoRoot "scripts\host-supervisor.ps1")
    $script:waiter = Get-Content -Raw (Join-Path $repoRoot "scripts\wait-installed-host.ps1")
  }

  It "keeps the Vulkan host out of the base MSI" {
    $script:basePackage | Should -Not -Match '(?i)vulkan'
  }

  It "is a separate per-machine x64 package with its own upgrade code" {
    $script:addonProject | Should -Match 'Project Sdk="WixToolset\.Sdk/7\.0\.1"'
    $script:addonProject | Should -Match '<InstallerPlatform>x64</InstallerPlatform>'
    $script:addonProject | Should -Match '<TreatWarningsAsErrors>true</TreatWarningsAsErrors>'
    $addon = $script:addonXml.SelectSingleNode('/w:Wix/w:Package', $script:ns)
    $base = $script:baseXml.SelectSingleNode('/w:Wix/w:Package', $script:baseNs)
    $addon.Scope | Should -Be 'perMachine'
    $addon.Version | Should -Be '$(ProductVersion)'
    $addon.UpgradeCode | Should -Match '^[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}$'
    $addon.UpgradeCode | Should -Not -Be $base.UpgradeCode
  }

  It "installs only the renamed host and attribution beside the base host" {
    $files = @($script:addonXml.SelectNodes('//w:File', $script:ns))
    ($files | ForEach-Object Name | Sort-Object) -join ',' |
      Should -Be 'azookey_inference_host_vulkan.exe,THIRD_PARTY_LICENSES-vulkan-addon.txt'
    $script:addonXml.SelectSingleNode('//w:Directory[@Id="INSTALLFOLDER"]', $script:ns).Name | Should -Be 'azooKey'
    $script:baseXml.SelectSingleNode('//w:Directory[@Id="INSTALLFOLDER"]', $script:baseNs).Name | Should -Be 'azooKey'
    $set = $script:addonXml.SelectSingleNode('//w:SetDirectory[@Id="INSTALLFOLDER"]', $script:ns)
    $set.Value | Should -Be '[BASEINSTALLDIR]'
    $script:addonProject | Should -Match "!= 'azookey_inference_host_vulkan\.exe'"
    # The supervisor and the MSI shutdown waiter look for the same file name.
    $script:supervisor | Should -Match '"azookey_inference_host_vulkan\.exe"'
    $script:waiter | Should -Match 'azookey_inference_host_vulkan\.exe'
    $script:addonXml.OuterXml | Should -Not -Match '(?i)vulkan-1\.dll|vcruntime|msvcp|vcomp'
  }

  It "requires the base install and its exact version" {
    $searches = @{}
    foreach ($property in $script:addonXml.SelectNodes('//w:Property[w:RegistrySearch]', $script:ns)) {
      $search = $property.SelectSingleNode('w:RegistrySearch', $script:ns)
      $search.Root | Should -Be 'HKLM'
      $search.Key | Should -Be 'SOFTWARE\azooKey\HostStartup'
      $search.Bitness | Should -Be 'always64'
      $searches[$property.Id] = $search.Name
    }
    $searches['BASEINSTALLDIR'] | Should -Be 'InstallDirectory'
    $searches['BASEPRODUCTVERSION'] | Should -Be 'ProductVersion'
    $conditions = @($script:addonXml.SelectNodes('//w:Launch', $script:ns) | ForEach-Object Condition)
    $conditions | Should -Contain 'Installed OR BASEINSTALLDIR'
    $conditions | Should -Contain 'Installed OR BASEPRODUCTVERSION = "$(ProductVersion)"'
  }

  It "records both product versions where the supervisor compares them" {
    $baseVersion = $script:baseXml.SelectSingleNode(
      '//w:Component[@Id="HostStartupComponent"]/w:RegistryValue[@Name="ProductVersion"]', $script:baseNs)
    $baseVersion.Key | Should -Be 'SOFTWARE\azooKey\HostStartup'
    $baseVersion.Value | Should -Be '[ProductVersion]'
    $addonVersion = $script:addonXml.SelectSingleNode('//w:RegistryValue[@Name="ProductVersion"]', $script:ns)
    $addonVersion.Root | Should -Be 'HKLM'
    $addonVersion.Key | Should -Be 'SOFTWARE\azooKey\VulkanAddon'
    $addonVersion.Value | Should -Be '[ProductVersion]'
    $addonVersion.ParentNode.Bitness | Should -Be 'always64'
    $script:supervisor | Should -Match 'foreach \(\$key in "HostStartup", "VulkanAddon"\)'
  }

  It "references every component from the single feature" {
    $components = @($script:addonXml.SelectNodes('//w:Component', $script:ns) | ForEach-Object Id)
    $refs = @($script:addonXml.SelectNodes('//w:Feature/w:ComponentRef', $script:ns) | ForEach-Object Id)
    ($refs | Sort-Object) -join ',' | Should -Be (($components | Sort-Object) -join ',')
  }
}
