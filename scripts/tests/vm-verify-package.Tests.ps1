Describe "VM verification package automation" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\make-vm-verify-package.ps1")
    . (Join-Path $repoRoot "scripts\verify-bootstrap.ps1")

    function Initialize-TestRepository {
      param(
        [Parameter(Mandatory = $true)]
        [string]$Root,
        [string]$BuildType = "Release",
        [switch]$SkipHost
      )

      New-Item -ItemType Directory -Path (Join-Path $Root "build\windows-release\tsf-tip") -Force | Out-Null
      New-Item -ItemType Directory -Path (Join-Path $Root "build\windows-release\inference-host") -Force | Out-Null
      New-Item -ItemType Directory -Path (Join-Path $Root "build\windows-release\diagnostics") -Force | Out-Null
      New-Item -ItemType Directory -Path (Join-Path $Root "build\windows-release\bench") -Force | Out-Null
      foreach ($directory in @("dictbuild", "dictbuild\sources", "dictbuild\notices")) {
        New-Item -ItemType Directory -Path (Join-Path $Root $directory) -Force | Out-Null
      }
      foreach ($module in @("build_bundled.py", "dictbuild.py", "extract_sudachi.py",
          "bundle_provenance.py", "check_bundle.py")) {
        Copy-Item -LiteralPath (Join-Path $repoRoot "dictbuild\$module") `
          -Destination (Join-Path $Root "dictbuild\$module")
      }
      foreach ($source in @("sudachi_lexicon.metadata.json", "technical_terms_lexicon.metadata.json",
          "technical_terms_lexicon.lex.tsv", "ndl_magazine_frequency.tsv")) {
        Copy-Item -LiteralPath (Join-Path $repoRoot "dictbuild\sources\$source") `
          -Destination (Join-Path $Root "dictbuild\sources\$source")
      }
      Get-ChildItem -LiteralPath (Join-Path $repoRoot "dictbuild\notices") -Filter "*.txt" -File |
        Copy-Item -Destination (Join-Path $Root "dictbuild\notices")
      $fixtureArguments = @((Join-Path $repoRoot "dictbuild\tests\make_vm_bundle_fixture.py"),
        "--repository", $Root, "--output", (Join-Path $Root "build\bundled-dictionaries"))
      $previousErrorAction = $ErrorActionPreference
      try {
        $ErrorActionPreference = "Continue"
        $fixtureOutput = & python @fixtureArguments 2>&1
        $fixtureExitCode = $LASTEXITCODE
      } finally {
        $ErrorActionPreference = $previousErrorAction
      }
      if ($fixtureExitCode -ne 0) {
        throw "Dictionary fixture generation failed: $fixtureOutput"
      }
      New-Item -ItemType Directory -Path (Join-Path $Root "scripts") -Force | Out-Null
      New-Item -ItemType Directory -Path (Join-Path $Root "docs\handoff") -Force | Out-Null

      @{
        version = 3
        configurePresets = @(
          @{
            name = "windows-release"
            binaryDir = '${sourceDir}/build/windows-release'
            cacheVariables = @{ CMAKE_BUILD_TYPE = "Release" }
          }
          @{
            name = "lower-priority-parent"
            binaryDir = '${sourceDir}/build/lower-priority'
            cacheVariables = @{
              CMAKE_BUILD_TYPE = "Debug"
              SHARED_VALUE = "lower"
            }
          }
          @{
            name = "higher-priority-parent"
            binaryDir = '${sourceDir}/build/higher-priority'
            cacheVariables = @{
              CMAKE_BUILD_TYPE = "RelWithDebInfo"
              SHARED_VALUE = "higher"
            }
          }
          @{
            name = "multi-parent"
            inherits = @("higher-priority-parent", "lower-priority-parent")
          }
        )
      } | ConvertTo-Json -Depth 5 |
        Set-Content -LiteralPath (Join-Path $Root "CMakePresets.json") -Encoding UTF8

      @(
        "AZOOKEY_FETCH_LLAMA_CPP:BOOL=ON"
        "AZOOKEY_LLAMA_CPP_SOURCE_DIR:PATH="
        "CMAKE_BUILD_TYPE:STRING=$BuildType"
        "CMAKE_HOME_DIRECTORY:INTERNAL=$($Root.Replace('\', '/'))"
      ) | Set-Content `
        -LiteralPath (Join-Path $Root "build\windows-release\CMakeCache.txt") `
        -Encoding UTF8

      "tip" | Set-Content -LiteralPath (Join-Path $Root "build\windows-release\tsf-tip\azookey_tsf_tip.dll")
      if (-not $SkipHost) {
        "host" | Set-Content -LiteralPath (Join-Path $Root "build\windows-release\inference-host\azookey_inference_host.exe")
      }
      "diag" | Set-Content -LiteralPath (
        Join-Path $Root "build\windows-release\diagnostics\azookey_diag.exe")
      "switch" | Set-Content -LiteralPath (
        Join-Path $Root "build\windows-release\tsf-tip\azookey_ime_switch.exe")
      "bench" | Set-Content -LiteralPath (
        Join-Path $Root "build\windows-release\bench\azookey_zenzai_bench.exe")
      foreach ($scriptName in @(
          "register-dev.ps1",
          "unregister-dev.ps1",
          "host-supervisor.ps1",
          "host-startup-log.ps1",
          "AppContainerAcl.ps1",
          "verify-bootstrap.ps1",
          "learning-data-snapshot.ps1")) {
        "# $scriptName" | Set-Content -LiteralPath (Join-Path $Root "scripts\$scriptName")
      }
      # 本物と同じ dot-source を持たせ、推移的依存の検査を実際に通す。
      @(
        "# host-supervisor.ps1",
        '. (Join-Path $PSScriptRoot "host-startup-log.ps1")'
      ) | Set-Content -LiteralPath (Join-Path $Root "scripts\host-supervisor.ps1")
      @(
        "# register-dev.ps1",
        '. (Join-Path $PSScriptRoot "AppContainerAcl.ps1")'
      ) | Set-Content -LiteralPath (Join-Path $Root "scripts\register-dev.ps1")
      "# checklist" | Set-Content -LiteralPath (Join-Path $Root "docs\handoff\tip-manual-verification-checklist.md")
      New-Item -ItemType Directory -Path (Join-Path $Root "data") -Force | Out-Null
      foreach ($dataFile in @("english-words.tsv", "symbol.tsv", "emoji.tsv", "homophone-notes.tsv")) {
        "# $dataFile" | Set-Content -LiteralPath (Join-Path $Root "data\$dataFile")
      }
    }

    function Initialize-TestPackageRoot {
      param(
        [Parameter(Mandatory = $true)]
        [string]$Root
      )

      New-Item -ItemType Directory -Path $Root -Force | Out-Null
      foreach ($fileName in @(
          "azookey_tsf_tip.dll",
          "azookey_inference_host.exe",
          "register-dev.ps1",
          "host-supervisor.ps1",
          "host-startup-log.ps1",
          "AppContainerAcl.ps1")) {
        $fileName | Set-Content -LiteralPath (Join-Path $Root $fileName)
      }
      [ordered]@{
        schemaVersion = 1
        commit = ("a" * 40)
        preset = "windows-release"
        buildType = "Release"
        generatedAtUtc = "2026-07-29T00:00:00.0000000+00:00"
        files = @(
          [ordered]@{
            path = "azookey_inference_host.exe"
            role = "inference-host"
            size = (Get-Item -LiteralPath (
                Join-Path $Root "azookey_inference_host.exe")).Length
            sha256 = (Get-FileHash `
                -LiteralPath (Join-Path $Root "azookey_inference_host.exe") `
                -Algorithm SHA256).Hash.ToLowerInvariant()
          }
        )
      } | ConvertTo-Json -Depth 5 |
        Set-Content -LiteralPath (Join-Path $Root "manifest.json") -Encoding UTF8
    }

    function Convert-TestGuidInitializer {
      param(
        [Parameter(Mandatory = $true)]
        [string]$Text,
        [Parameter(Mandatory = $true)]
        [string]$Name
      )

      $initializer = [regex]::Match(
        $Text,
        "(?s)$([regex]::Escape($Name))\s*=\s*\{(?<body>.*?)\};")
      if (-not $initializer.Success) {
        throw "GUID initializer not found: $Name"
      }
      $parts = @([regex]::Matches($initializer.Groups["body"].Value, "0x([0-9a-fA-F]+)") |
        ForEach-Object { [Convert]::ToUInt32($_.Groups[1].Value, 16) })
      if ($parts.Count -ne 11) {
        throw "Unexpected GUID initializer shape for $Name"
      }
      # Windows PowerShell 5.1 misreads "{{{0:X2}}}" as "{X2}", so the outer
      # braces are added outside the -f format string.
      $body = "{0:X8}-{1:X4}-{2:X4}-{3:X2}{4:X2}-{5:X2}{6:X2}{7:X2}{8:X2}{9:X2}{10:X2}" -f $parts
      return "{$body}"
    }
  }

  Context "make-vm-verify-package.ps1" {
    BeforeEach {
      $caseRoot = Join-Path $TestDrive ([guid]::NewGuid().ToString("N"))
      $script:testRepository = Join-Path $caseRoot "repository"
      $script:testOutput = Join-Path $caseRoot "output"
      Initialize-TestRepository -Root $script:testRepository
    }

    It "creates a zip and a schema v1 manifest with required payload hashes" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}

      $result = Export-VmVerifyPackage `
        -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" `
        -DestinationDirectory $script:testOutput -AllowNoModel

      Test-Path -LiteralPath $result.ZipPath -PathType Leaf | Should -BeTrue
      Test-Path -LiteralPath $result.ManifestPath -PathType Leaf | Should -BeTrue

      $manifest = Get-Content -Raw -LiteralPath $result.ManifestPath | ConvertFrom-Json
      $manifest.schemaVersion | Should -Be 1
      $manifest.commit | Should -Be "0123456789abcdef0123456789abcdef01234567"
      $manifest.preset | Should -Be "windows-release"
      $manifest.buildType | Should -Be "Release"
      $manifest.buildPrerequisites.AZOOKEY_FETCH_LLAMA_CPP | Should -BeExactly "ON"
      $manifest.buildPrerequisites.AZOOKEY_LLAMA_CPP_SOURCE_DIR | Should -BeExactly ""
      @($manifest.files).Count | Should -Be 21
      $manifest.bundledDictionaries.selection | Should -BeExactly "default"
      $manifest.bundledDictionaries.sudachiRevision | Should -BeExactly "20260723"
      $manifest.bundledDictionaries.inputFingerprint | Should -Match '^[0-9a-f]{64}$'
      @($manifest.bundledDictionaries.PSObject.Properties.Name) | Should -Be @(
        "selection", "sudachiRevision", "inputFingerprint", "provenanceSha256")
      $provenance = @($manifest.files | Where-Object { $_.role -eq "dictionary-provenance" })
      $provenance.path | Should -BeExactly "bundle-provenance.json"
      $provenance.sha256 | Should -BeExactly $manifest.bundledDictionaries.provenanceSha256
      @($manifest.files | Where-Object { $_.role -eq "bundled-dictionary" }).path |
        Should -Be @("dict/lattice_core.azdic", "dict/sudachi_lexicon.azdic",
          "dict/technical_terms_lexicon.azdic")
      @($manifest.files | Where-Object { $_.role -eq "dictionary-notices" }).path |
        Should -Be @("ThirdPartyNotices.txt")
      @($manifest.files | Where-Object { $_.role -eq "registration-dependency" }).Count |
        Should -Be 1
      @($manifest.files | Where-Object { $_.role -eq "rewriter-data" }).path |
        Should -Be @("data/emoji.tsv", "data/english-words.tsv", "data/homophone-notes.tsv",
          "data/symbol.tsv")
      foreach ($file in $manifest.files) {
        $file.sha256 | Should -Match "^[0-9a-f]{64}$"
        $file.size | Should -BeGreaterThan 0
      }

      $expanded = Join-Path $TestDrive "expanded"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      Test-Path -LiteralPath (Join-Path $expanded "manifest.json") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "AppContainerAcl.ps1") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "host-startup-log.ps1") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "verify-bootstrap.ps1") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "learning-data-snapshot.ps1") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "azookey_diag.exe") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "azookey_ime_switch.exe") | Should -BeTrue
      Test-Path -LiteralPath (Join-Path $expanded "compat_test.exe") | Should -BeFalse
      Test-Path -LiteralPath (Join-Path $expanded "targets") | Should -BeFalse
      foreach ($file in $manifest.files) {
        $payloadPath = Join-Path $expanded $file.path
        (Get-FileHash -LiteralPath $payloadPath -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
        (Get-Item -LiteralPath $payloadPath).Length | Should -Be $file.size
      }
      $manifestBytes = [System.IO.File]::ReadAllBytes($result.ManifestPath)
      [BitConverter]::ToString($manifestBytes[0..2]) | Should -Not -Be "EF-BB-BF"
      Should -Invoke Assert-VmVerifyWorktreeClean -Times 1 -Exactly
      Should -Invoke Assert-VmVerifyBuildReady -Times 1 -Exactly `
        -ParameterFilter { -not $IncludeCompat -and -not $IncludeBench }
    }

    It "uses an explicit dictionary bundle and excludes unapproved extra layers" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      $bundle = Join-Path $TestDrive "custom-bundle"
      Move-Item -LiteralPath (Join-Path $script:testRepository "build\bundled-dictionaries") `
        -Destination $bundle
      "unapproved" | Set-Content -LiteralPath (Join-Path $bundle "dict\neologd_lexicon.azdic")
      "user data" | Set-Content -LiteralPath (Join-Path $bundle "dict\user_dictionary.azdic")

      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput `
        -AllowNoModel -BundledDictionaryDirectory $bundle

      $expanded = Join-Path $TestDrive "custom-expanded"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      $result.Manifest.bundledDictionaries.selection | Should -BeExactly "explicit"
      @($result.Manifest.bundledDictionaries.Keys) | Should -Be @(
        "selection", "sudachiRevision", "inputFingerprint", "provenanceSha256")
      ($result.Manifest.bundledDictionaries | ConvertTo-Json) | Should -Not -Match ([regex]::Escape($bundle))
      @(Get-ChildItem -LiteralPath (Join-Path $expanded "dict") -File).Name |
        Should -Be @("lattice_core.azdic", "sudachi_lexicon.azdic", "technical_terms_lexicon.azdic")
      foreach ($file in @($result.Manifest.files | Where-Object {
            $_.role -in @("bundled-dictionary", "dictionary-notices", "dictionary-provenance")
          })) {
        (Get-FileHash -LiteralPath (Join-Path $bundle $file.path) -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
        (Get-FileHash -LiteralPath (Join-Path $expanded $file.path) -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
      }
    }

    It "resolves a relative dictionary bundle from the PowerShell current location" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      Push-Location -LiteralPath $script:testRepository
      try {
        $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput `
          -AllowNoModel -BundledDictionaryDirectory ".\build\bundled-dictionaries"
      } finally {
        Pop-Location
      }

      $result.Manifest.bundledDictionaries.selection | Should -BeExactly "explicit"
      $expanded = Join-Path $TestDrive "relative-expanded"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      foreach ($file in @($result.Manifest.files | Where-Object {
            $_.role -in @("bundled-dictionary", "dictionary-notices", "dictionary-provenance")
          })) {
        (Get-FileHash -LiteralPath (Join-Path $expanded $file.path) -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
      }
      $provenance = @($result.Manifest.files | Where-Object { $_.role -eq "dictionary-provenance" })[0]
      $provenance.sha256 | Should -BeExactly $result.Manifest.bundledDictionaries.provenanceSha256
    }

    It "requires explicit omission when the default dictionary bundle is absent" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      # All paths in this test are rooted in Pester's TestDrive fixture.
      $bundle = Join-Path $script:testRepository "build\bundled-dictionaries"
      Remove-Item -LiteralPath $bundle -Recurse -Force

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*AllowNoDictionary*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse

      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput `
        -AllowNoModel -AllowNoDictionary -WarningVariable omissionWarnings -WarningAction SilentlyContinue

      $omissionWarnings | Should -Match "Bundled dictionaries omitted"
      $result.Manifest.bundledDictionaries.selection | Should -BeExactly "omitted"
      @($result.Manifest.bundledDictionaries.Keys) | Should -Be @("selection")
      @($result.Manifest.files | Where-Object {
          $_.role -in @("bundled-dictionary", "dictionary-notices", "dictionary-provenance")
        }).Count | Should -Be 0
      $expanded = Join-Path $TestDrive "without-dictionaries"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      Test-Path -LiteralPath (Join-Path $expanded "dict") | Should -BeFalse
      Test-Path -LiteralPath (Join-Path $expanded "ThirdPartyNotices.txt") | Should -BeFalse
      Test-Path -LiteralPath (Join-Path $expanded "bundle-provenance.json") | Should -BeFalse
    }

    It "rejects an explicitly selected absent bundle even when omission is allowed" {
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput `
          -AllowNoModel -AllowNoDictionary `
          -BundledDictionaryDirectory (Join-Path $TestDrive "absent-bundle")
      } | Should -Throw "*Bundled dictionary directory is missing*absent-bundle*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "rejects missing or empty dictionary payloads despite the omission switch: <Relative> / <State>" -ForEach @(
      @{ Relative = "dict\sudachi_lexicon.azdic"; State = "missing" }
      @{ Relative = "dict\technical_terms_lexicon.azdic"; State = "missing" }
      @{ Relative = "dict\lattice_core.azdic"; State = "missing" }
      @{ Relative = "ThirdPartyNotices.txt"; State = "missing" }
      @{ Relative = "bundle-provenance.json"; State = "missing" }
      @{ Relative = "dict\sudachi_lexicon.azdic"; State = "empty" }
      @{ Relative = "dict\technical_terms_lexicon.azdic"; State = "empty" }
      @{ Relative = "dict\lattice_core.azdic"; State = "empty" }
      @{ Relative = "ThirdPartyNotices.txt"; State = "empty" }
      @{ Relative = "bundle-provenance.json"; State = "empty" }
      @{ Relative = "ThirdPartyNotices.txt"; State = "whitespace" }
    ) {
      $source = Join-Path (Join-Path $script:testRepository "build\bundled-dictionaries") $Relative
      switch ($State) {
        "missing" { Remove-Item -LiteralPath $source }
        "empty" { [System.IO.File]::WriteAllBytes($source, [byte[]]@()) }
        "whitespace" { " `t " | Set-Content -LiteralPath $source }
      }

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput `
          -AllowNoModel -AllowNoDictionary
      } | Should -Throw "*$(Split-Path -Leaf $Relative)*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "rejects invalid dictionary bytes before creating output: <Mutation>" -ForEach @(
      @{ Mutation = "magic" }
      @{ Mutation = "truncation" }
      @{ Mutation = "layer" }
      @{ Mutation = "META" }
    ) {
      $artifact = Join-Path $script:testRepository "build\bundled-dictionaries\dict\sudachi_lexicon.azdic"
      $bytes = [System.IO.File]::ReadAllBytes($artifact)
      switch ($Mutation) {
        "magic" { $bytes[0] = 0 }
        "truncation" { $bytes = [byte[]]$bytes[0..63] }
        "layer" { $bytes[16] = 2 }
        "META" {
          $offset = [System.Text.Encoding]::ASCII.GetString($bytes).IndexOf("META")
          $offset | Should -BeGreaterThan 63
          $bytes[$offset] = 0
        }
      }
      [System.IO.File]::WriteAllBytes($artifact, $bytes)

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Bundled dictionary validation failed*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "rejects stale generation provenance before creating output: <Mutation>" -ForEach @(
      @{ Mutation = "source revision" }
      @{ Mutation = "seed input" }
      @{ Mutation = "generator input" }
      @{ Mutation = "artifact" }
    ) {
      $bundle = Join-Path $script:testRepository "build\bundled-dictionaries"
      switch ($Mutation) {
        "source revision" {
          $receiptPath = Join-Path $bundle "bundle-provenance.json"
          $receipt = Get-Content -LiteralPath $receiptPath -Raw | ConvertFrom-Json
          $receipt.sudachi.revision = "20200101"
          [System.IO.File]::WriteAllText($receiptPath, ($receipt | ConvertTo-Json -Depth 6),
            [System.Text.UTF8Encoding]::new($false))
        }
        "seed input" {
          Add-Content -LiteralPath (Join-Path $script:testRepository `
            "dictbuild\sources\technical_terms_lexicon.lex.tsv") -Value "# changed seed"
        }
        "generator input" {
          Add-Content -LiteralPath (Join-Path $script:testRepository "dictbuild\dictbuild.py") -Value "# changed generator"
        }
        "artifact" { Add-Content -LiteralPath (Join-Path $bundle "ThirdPartyNotices.txt") -Value "changed notices" }
      }

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Bundled dictionary validation failed*does not match current inputs or artifacts*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "fails closed when the dictionary checker is missing" {
      Remove-Item -LiteralPath (Join-Path $script:testRepository "dictbuild\check_bundle.py")
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Bundled dictionary checker is missing*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "fails closed when Python is unavailable" {
      Mock Get-Command { $null } -ParameterFilter { $Name -eq "python" }
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Python 3.10 or newer is required*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "reports native checker errors without mixing stderr into JSON" {
      'import sys; print("checker diagnostic", file=sys.stderr); sys.exit(23)' |
        Set-Content -LiteralPath (Join-Path $script:testRepository "dictbuild\check_bundle.py") -Encoding ASCII
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*exit code 23*checker diagnostic*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "rejects successful checker output with invalid JSON or metadata: <Output>" -ForEach @(
      @{ Output = "not JSON" }
      @{ Output = '{}' }
      @{ Output = '[]' }
      @{ Output = '{"schemaVersion":1,"sudachiRevision":"20260723","inputFingerprint":"bad","provenanceSha256":"bad"}' }
    ) {
      "print('$Output')" |
        Set-Content -LiteralPath (Join-Path $script:testRepository "dictbuild\check_bundle.py") -Encoding ASCII
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Bundled dictionary checker returned invalid*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "accepts a valid checker result even when Python writes diagnostics to stderr" {
      $checker = Join-Path $script:testRepository "dictbuild\check_bundle.py"
      $content = [System.IO.File]::ReadAllText($checker).Replace(
        "from __future__ import annotations", "from __future__ import annotations`nimport sys`nprint('checker diagnostic', file=sys.stderr)")
      [System.IO.File]::WriteAllText($checker, $content, [System.Text.UTF8Encoding]::new($false))

      $payloads = @(Get-VmVerifyDictionaryPayload -RepositoryRoot $script:testRepository)
      $payloads.Count | Should -Be 5
      @($payloads.Role) | Should -Contain "dictionary-provenance"
    }

    It "rejects a dictionary changed after validation while copying payloads" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      $script:copyPayloadFile = ${function:Add-VmVerifyPayloadFile}
      Mock Add-VmVerifyPayloadFile {
        param($SourcePath, $ArchivePath, $Role, $StagingDirectory)
        if ($ArchivePath -eq "dict/sudachi_lexicon.azdic") {
          [System.IO.File]::AppendAllText($SourcePath, "changed after validation")
        }
        & $script:copyPayloadFile -SourcePath $SourcePath -ArchivePath $ArchivePath `
          -Role $Role -StagingDirectory $StagingDirectory
      }

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Bundled dictionary payload changed after validation*"
      @(Get-ChildItem -LiteralPath $script:testOutput -Filter "*.zip").Count | Should -Be 0
      @(Get-ChildItem -LiteralPath $script:testOutput -Filter "*.manifest.json").Count | Should -Be 0
    }

    It "rejects a payload whose dot-source dependency is not packaged" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      @(
        "# host-supervisor.ps1",
        '. (Join-Path $PSScriptRoot "host-startup-log.ps1")',
        '. (Join-Path $PSScriptRoot "not-packaged.ps1")'
      ) | Set-Content -LiteralPath (
        Join-Path $script:testRepository "scripts\host-supervisor.ps1")

      {
        Export-VmVerifyPackage `
          -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" `
          -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*dot-sources 'not-packaged.ps1'*"
    }

    It "resolves a dot-source nested inside a block, not only at the line start" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      @(
        "# host-supervisor.ps1",
        'if ($true) { . (Join-Path $PSScriptRoot "not-packaged.ps1") }'
      ) | Set-Content -LiteralPath (
        Join-Path $script:testRepository "scripts\host-supervisor.ps1")

      {
        Export-VmVerifyPackage `
          -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" `
          -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*dot-sources 'not-packaged.ps1'*"
    }

    It "rejects a dot-source form the dependency check cannot resolve" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      @(
        "# host-supervisor.ps1",
        '. "$PSScriptRoot\host-startup-log.ps1"'
      ) | Set-Content -LiteralPath (
        Join-Path $script:testRepository "scripts\host-supervisor.ps1")

      {
        Export-VmVerifyPackage `
          -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" `
          -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Unsupported dot-source form*"
    }

    It "rejects a missing release artifact" {
      Remove-Item -LiteralPath (
        Join-Path $script:testRepository "build\windows-release\inference-host\azookey_inference_host.exe")

      {
        Export-VmVerifyPackage `
          -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" `
          -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Required build artifact is missing*"
    }

    It "rejects a preset and CMake cache build type mismatch" {
      $cachePath = Join-Path $script:testRepository "build\windows-release\CMakeCache.txt"
      (Get-Content -Raw -LiteralPath $cachePath).Replace(
        "CMAKE_BUILD_TYPE:STRING=Release",
        "CMAKE_BUILD_TYPE:STRING=Debug") |
        Set-Content -LiteralPath $cachePath -Encoding UTF8

      {
        Export-VmVerifyPackage `
          -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" `
          -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*Preset/build mismatch*"
    }

    It "uses the first parent as the highest-precedence inherited preset" {
      $configuration = Get-VmVerifyPresetConfiguration `
        -PresetsPath (Join-Path $script:testRepository "CMakePresets.json") `
        -PresetName "multi-parent" `
        -RepositoryRoot $script:testRepository

      $configuration.BinaryDir | Should -Be (
        Join-Path $script:testRepository "build\higher-priority")
      $configuration.CacheVariables["CMAKE_BUILD_TYPE"] | Should -Be "RelWithDebInfo"
      $configuration.CacheVariables["SHARED_VALUE"] | Should -Be "higher"
    }

    It "rejects dry-run output that still contains build work" {
      {
        Assert-VmVerifyBuildReady `
          -BuildDirectory "C:\build" `
          -CommandResult ([pscustomobject]@{
              ExitCode = 0
              Output = "[1/2] Building CXX object"
            })
      } | Should -Throw "*Build artifacts are stale*"
    }

    It "rejects a dirty worktree result" {
      {
        Assert-VmVerifyWorktreeClean `
          -RepositoryRoot $script:testRepository `
          -CommandResult ([pscustomobject]@{
              ExitCode = 0
              Output = "?? package-output\old.zip"
            })
      } | Should -Throw "*worktree is not clean*"
    }

    It "normalizes a validated 40-character commit to lowercase" {
      Get-VmVerifyGitCommit `
        -RepositoryRoot $script:testRepository `
        -CommandResult ([pscustomobject]@{
            ExitCode = 0
            Output = "ABCDEF0123456789ABCDEF0123456789ABCDEF01"
          }) |
        Should -Be "abcdef0123456789abcdef0123456789abcdef01"
    }

    It "requires explicit consent to omit a GGUF model" {
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput
      } | Should -Throw "*AllowNoModel*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "rejects a stale compat runner" {
      {
        Assert-VmVerifyBuildReady -BuildDirectory "C:\build" -IncludeCompat `
          -CommandResult ([pscustomobject]@{
            ExitCode = 0
            Output = "[1/1] Linking CXX executable compat-test/compat_test.exe"
          })
      } | Should -Throw "*Build artifacts are stale*"
    }

    It "rejects a missing cache even when model omission is explicit" {
      Remove-Item -LiteralPath (Join-Path $script:testRepository "build/windows-release/CMakeCache.txt")
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
      } | Should -Throw "*CMake cache is missing*"
    }

    It "rejects GGUF with false or unknown llama prerequisites: <Fetch> / <Source>" -ForEach @(
      @{ Fetch = "OFF"; Source = "" }
      @{ Fetch = "FALSE"; Source = "NO" }
      @{ Fetch = "0"; Source = "IGNORE" }
      @{ Fetch = "N"; Source = "NOTFOUND" }
      @{ Fetch = "OFF"; Source = "llama-NOTFOUND" }
      @{ Fetch = ""; Source = "" }
    ) {
      $cachePath = Join-Path $script:testRepository "build/windows-release/CMakeCache.txt"
      $cache = Get-Content -LiteralPath $cachePath | Where-Object { $_ -notmatch '^AZOOKEY_' }
      if ($Fetch) { $cache += "AZOOKEY_FETCH_LLAMA_CPP:BOOL=$Fetch" }
      if ($Source) { $cache += "AZOOKEY_LLAMA_CPP_SOURCE_DIR:PATH=$Source" }
      $cache | Set-Content -LiteralPath $cachePath
      $model = Join-Path $TestDrive "model.gguf"
      "model" | Set-Content -LiteralPath $model
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -Model $model
      } | Should -Throw "*llama*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    It "accepts a local llama source with fetch disabled and preserves raw cache values" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      $cachePath = Join-Path $script:testRepository "build/windows-release/CMakeCache.txt"
      (Get-Content -Raw -LiteralPath $cachePath).Replace(
        "AZOOKEY_FETCH_LLAMA_CPP:BOOL=ON", "AZOOKEY_FETCH_LLAMA_CPP:BOOL=OFF").Replace(
        "AZOOKEY_LLAMA_CPP_SOURCE_DIR:PATH=", "AZOOKEY_LLAMA_CPP_SOURCE_DIR:PATH=C:/local/llama.cpp") |
        Set-Content -LiteralPath $cachePath
      $model = Join-Path $TestDrive "model.gguf"
      "model" | Set-Content -LiteralPath $model
      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput -Model $model
      $result.Manifest.buildPrerequisites.AZOOKEY_FETCH_LLAMA_CPP | Should -BeExactly "OFF"
      $result.Manifest.buildPrerequisites.AZOOKEY_LLAMA_CPP_SOURCE_DIR |
        Should -BeExactly "C:/local/llama.cpp"
    }

    It "includes the compat runner and every nested target with verified archive hashes" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      New-Item -ItemType Directory -Path (Join-Path $script:testRepository "build/windows-release/compat-test"),
        (Join-Path $script:testRepository "compat-test/targets/nested") -Force | Out-Null
      "runner" | Set-Content (Join-Path $script:testRepository "build/windows-release/compat-test/compat_test.exe")
      "watchdog" | Set-Content (Join-Path $script:testRepository "build/windows-release/compat-test/compat_host_hang_watchdog.exe")
      "{}" | Set-Content (Join-Path $script:testRepository "compat-test/targets/notepad.json")
      "support" | Set-Content (Join-Path $script:testRepository "compat-test/targets/nested/support.txt")
      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeCompat
      @($result.Manifest.files | Where-Object role -eq "compat-runner").Count | Should -Be 1
      @($result.Manifest.files | Where-Object role -eq "compat-host-hang-watchdog").Count | Should -Be 1
      @($result.Manifest.files | Where-Object role -eq "compat-targets").Count | Should -Be 2
      $expanded = Join-Path $TestDrive "compat-expanded"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      Test-Path (Join-Path $expanded "compat_test.exe") | Should -BeTrue
      Test-Path (Join-Path $expanded "compat_host_hang_watchdog.exe") | Should -BeTrue
      Test-Path (Join-Path $expanded "targets/nested/support.txt") | Should -BeTrue
      foreach ($file in $result.Manifest.files) {
        $payloadPath = Join-Path $expanded $file.path
        (Get-FileHash -LiteralPath $payloadPath -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
        (Get-Item -LiteralPath $payloadPath).Length | Should -Be $file.size
      }
      Should -Invoke Assert-VmVerifyBuildReady -Times 1 -Exactly -ParameterFilter { $IncludeCompat }
    }

    It "rejects missing compat <Missing>" -ForEach @(
      @{ Missing = "runner" }
      @{ Missing = "watchdog" }
      @{ Missing = "targets" }
    ) {
      New-Item -ItemType Directory -Path (Join-Path $script:testRepository "build/windows-release/compat-test") -Force |
        Out-Null
      if ($Missing -eq "targets") {
        "runner" | Set-Content (Join-Path $script:testRepository "build/windows-release/compat-test/compat_test.exe")
        "watchdog" | Set-Content (Join-Path $script:testRepository "build/windows-release/compat-test/compat_host_hang_watchdog.exe")
        $expectedError = "*compat targets*"
      } elseif ($Missing -eq "watchdog") {
        "runner" | Set-Content (Join-Path $script:testRepository "build/windows-release/compat-test/compat_test.exe")
        New-Item -ItemType Directory -Path (Join-Path $script:testRepository "compat-test/targets") -Force |
          Out-Null
        "{}" | Set-Content (Join-Path $script:testRepository "compat-test/targets/notepad.json")
        $expectedError = "*artifact*compat_host_hang_watchdog.exe*"
      } else {
        New-Item -ItemType Directory -Path (Join-Path $script:testRepository "compat-test/targets") -Force |
          Out-Null
        "{}" | Set-Content (Join-Path $script:testRepository "compat-test/targets/notepad.json")
        $expectedError = "*artifact*compat_test.exe*"
      }
      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeCompat
      } | Should -Throw $expectedError
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    Context "diagnostics payload" {
      BeforeEach {
        Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
        Mock Assert-VmVerifyWorktreeClean {}
        Mock Assert-VmVerifyBuildReady {}
        Mock Assert-VmVerifyDiagnosticsFresh {}
        foreach ($seedRelative in @(
            "diagnostics\azookey-diagnostics.wprp", "diagnostics\etw\AzooKey.man",
            "build\windows-release\diagnostics\etw\azookey_etw_manifest.dll")) {
          $path = Join-Path $script:testRepository $seedRelative
          New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
          $seedRelative | Set-Content -LiteralPath $path
        }
      }

      It "bundles the WPR profile, ETW manifest and resource DLL with archive hashes" {
        $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput `
          -AllowNoModel -IncludeDiagnostics

        $expected = @{
          "wpr-profile" = "diagnostics/azookey-diagnostics.wprp"
          "etw-manifest" = "diagnostics/etw/AzooKey.man"
          "etw-resource-dll" = "diagnostics/etw/azookey_etw_manifest.dll"
        }
        $expanded = Join-Path $TestDrive "diagnostics-expanded"
        Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
        foreach ($role in $expected.Keys) {
          $entry = @($result.Manifest.files | Where-Object role -eq $role)
          $entry.Count | Should -Be 1
          $entry[0].path | Should -BeExactly $expected[$role]
          $copied = Join-Path $expanded $entry[0].path
          (Get-FileHash -LiteralPath $copied -Algorithm SHA256).Hash.ToLowerInvariant() |
            Should -BeExactly $entry[0].sha256
          (Get-Item -LiteralPath $copied).Length | Should -Be $entry[0].size
        }
        [System.IO.File]::ReadAllText((Join-Path $expanded "manifest.json")) |
          Should -BeExactly ([System.IO.File]::ReadAllText($result.ManifestPath))
        Should -Invoke Assert-VmVerifyDiagnosticsFresh -Times 1 -Exactly -ParameterFilter {
          $RepositoryRoot -eq $script:testRepository -and $Preset -eq "windows-release" -and
          $BuildDirectory -eq (Join-Path $script:testRepository "build\windows-release")
        }
      }

      It "skips diagnostics and its freshness check when the switch is absent" {
        $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel
        @($result.Manifest.files | Where-Object { $_.path -like "diagnostics/*" }).Count | Should -Be 0
        Should -Invoke Assert-VmVerifyDiagnosticsFresh -Times 0 -Exactly
      }

      It "rejects a missing diagnostics payload: <Relative>" -ForEach @(
        @{ Relative = "diagnostics\azookey-diagnostics.wprp" }
        @{ Relative = "diagnostics\etw\AzooKey.man" }
        @{ Relative = "build\windows-release\diagnostics\etw\azookey_etw_manifest.dll" }
      ) {
        Remove-Item -LiteralPath (Join-Path $script:testRepository $Relative)
        {
          Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
            -PresetName "windows-release" -DestinationDirectory $script:testOutput `
            -AllowNoModel -IncludeDiagnostics
        } | Should -Throw "*Required VM verification payload is missing*"
        @(Get-ChildItem -LiteralPath $script:testOutput -Filter "*.zip").Count | Should -Be 0
        @(Get-ChildItem -LiteralPath $script:testOutput -Filter "*.manifest.json").Count | Should -Be 0
      }

      It "stops before creating the output when diagnostics are stale" {
        Mock Assert-VmVerifyDiagnosticsFresh { throw "Diagnostics artifacts are stale" }
        {
          Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
            -PresetName "windows-release" -DestinationDirectory $script:testOutput `
            -AllowNoModel -IncludeDiagnostics
        } | Should -Throw "*Diagnostics artifacts are stale*"
        Test-Path -LiteralPath $script:testOutput | Should -BeFalse
      }
    }

    It "bundles the settings app with its self-contained runtime at the archive root and the MSI exclusions" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      Mock Assert-VmVerifySettingsFresh {}
      $settings = Join-Path $script:testRepository "build\windows-release\settings-app\Release"
      foreach ($relative in @(
          "azookey_settings.exe", "resources.pri", "Microsoft.WindowsAppRuntime.Bootstrap.dll",
          "MainWindow.xbf", "Assets\logo.png", "Assets\nested.pdb",
          "azookey_settings.pdb", "azookey_settings.lib", "azookey_settings.exp",
          "azookey_settings.ilk", "obj\stale.obj")) {
        $path = Join-Path $settings $relative
        New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
        $relative | Set-Content -LiteralPath $path
      }

      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeSettings

      @($result.Manifest.files | Where-Object role -eq "settings-app" | ForEach-Object path) |
        Should -Be @("azookey_settings.exe")
      @($result.Manifest.files | Where-Object role -eq "settings-runtime" | ForEach-Object path | Sort-Object) |
        Should -Be @(
          "Assets/logo.png",
          "Assets/nested.pdb",
          "MainWindow.xbf",
          "Microsoft.WindowsAppRuntime.Bootstrap.dll",
          "resources.pri")
      $expanded = Join-Path $TestDrive "settings-expanded"
      Expand-Archive -LiteralPath $result.ZipPath -DestinationPath $expanded
      foreach ($file in $result.Manifest.files) {
        (Get-FileHash -LiteralPath (Join-Path $expanded $file.path) -Algorithm SHA256).Hash.ToLowerInvariant() |
          Should -BeExactly $file.sha256
      }
      Test-Path (Join-Path $expanded "obj") | Should -BeFalse
      Test-Path (Join-Path $expanded "settings") | Should -BeFalse
      # The TIP resolves azookey_settings.exe next to itself (DEV-1733).
      Test-Path (Join-Path $expanded "azookey_settings.exe") | Should -BeTrue
      Test-Path (Join-Path $expanded "azookey_tsf_tip.dll") | Should -BeTrue
      Should -Invoke Assert-VmVerifySettingsFresh -Times 1 -Exactly -ParameterFilter {
        $ExecutablePath -eq (Join-Path $settings "azookey_settings.exe") -and $Preset -eq "windows-release" -and
        $IntermediateDirectory -eq (Join-Path $script:testRepository "build\windows-release\settings-app\obj\Release")
      }
    }

    It "rejects a settings runtime file that collides with another payload at the archive root" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      Mock Assert-VmVerifySettingsFresh {}
      $settings = Join-Path $script:testRepository "build\windows-release\settings-app\Release"
      foreach ($relative in @("azookey_settings.exe", "AZOOKEY_TSF_TIP.DLL")) {
        $path = Join-Path $settings $relative
        New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
        $relative | Set-Content -LiteralPath $path
      }

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeSettings
      } | Should -Throw "*same archive path*"
      @(Get-ChildItem -LiteralPath $script:testOutput -Filter "*.zip" -ErrorAction SilentlyContinue).Count |
        Should -Be 0
    }

    It "rejects a settings runtime file that collides with manifest.json or with a payload file as a directory" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      Mock Assert-VmVerifySettingsFresh {}
      $settings = Join-Path $script:testRepository "build\windows-release\settings-app\Release"
      foreach ($collision in @("manifest.json", "azookey_inference_host.exe\inner.txt")) {
        Remove-Item -LiteralPath $settings -Recurse -Force -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Path $settings -Force | Out-Null
        "x" | Set-Content -LiteralPath (Join-Path $settings "azookey_settings.exe")
        $collisionPath = Join-Path $settings $collision
        New-Item -ItemType Directory -Path (Split-Path -Parent $collisionPath) -Force | Out-Null
        "x" | Set-Content -LiteralPath $collisionPath
        {
          Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
            -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeSettings
        } | Should -Throw "*same archive path*"
      }
    }

    It "leaves the settings app out and skips its freshness check without -IncludeSettings" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      Mock Assert-VmVerifySettingsFresh {}

      $result = Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel

      @($result.Manifest.files | Where-Object { $_.role -like "settings-*" }).Count | Should -Be 0
      Should -Invoke Assert-VmVerifySettingsFresh -Times 0 -Exactly
    }

    It "rejects -IncludeSettings when azookey_settings has not been built" {
      Mock Assert-VmVerifyBuildReady {}

      {
        Export-VmVerifyPackage -RepositoryRoot $script:testRepository `
          -PresetName "windows-release" -DestinationDirectory $script:testOutput -AllowNoModel -IncludeSettings
      } | Should -Throw "*azookey_settings.exe*--target azookey_settings*"
      Test-Path -LiteralPath $script:testOutput | Should -BeFalse
    }

    Context "settings app freshness" {
      BeforeEach {
        $script:exe = Join-Path $TestDrive ("fresh-" + [guid]::NewGuid().ToString("N") + "\azookey_settings.exe")
        $script:intDir = Join-Path $script:testRepository "build\windows-release\settings-app\obj\Release"
        New-Item -ItemType Directory -Path (Split-Path -Parent $script:exe),
          (Join-Path $script:intDir "azookey_settings.tlog") -Force | Out-Null
        "exe" | Set-Content -LiteralPath $script:exe
        foreach ($seed in @("ipc\src\Json.cpp", "core\include\azookey\core\Used.h",
            "core\tests\Unrelated.cpp", "settings-app\MainWindow.xaml", "settings-app\tests\Test.cpp",
            "settings-app\Assets\README.md")) {
          $path = Join-Path $script:testRepository $seed
          New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
          $seed | Set-Content -LiteralPath $path
          (Get-Item -LiteralPath $path).LastWriteTimeUtc = [DateTime]::UtcNow.AddHours(-2)
        }
        # MSBuild の tlog と同じく、大文字化した絶対パスを UTF-16 で並べる。
        $root = $script:testRepository.ToUpperInvariant()
        [System.IO.File]::WriteAllLines((Join-Path $script:intDir "azookey_settings.tlog\CL.read.1.tlog"), @(
            "^$root\IPC\SRC\JSON.CPP|$root\SETTINGS-APP\PCH.CPP"
            "$root\CORE\INCLUDE\AZOOKEY\CORE\USED.H"
            "C:\WINDOWS\SYSTEM32\TZRES.DLL"
          ), [System.Text.Encoding]::Unicode)
        [System.IO.File]::WriteAllLines((Join-Path $script:intDir "azookey_settings.tlog\Xaml.read.1u.tlog"), @(
            "^$root\SETTINGS-APP\MAINWINDOW.XAML"
          ), [System.Text.Encoding]::Unicode)
        $script:tracked = [pscustomobject]@{
          ExitCode = 0
          Output = @("ipc/src/Json.cpp", "core/include/azookey/core/Used.h", "core/tests/Unrelated.cpp",
            "settings-app/MainWindow.xaml", "settings-app/tests/Test.cpp", "settings-app/Assets/README.md")
        }

        function Invoke-TestFreshness {
          Assert-VmVerifySettingsFresh -RepositoryRoot $script:testRepository -ExecutablePath $script:exe `
            -IntermediateDirectory $script:intDir -TrackedResult $script:tracked
        }
      }

      It "takes only the tracked inputs MSBuild recorded in its read tlogs" {
        Get-VmVerifySettingsInput -RepositoryRoot $script:testRepository -IntermediateDirectory $script:intDir `
          -TrackedResult $script:tracked |
          Should -Be @("CORE/INCLUDE/AZOOKEY/CORE/USED.H", "IPC/SRC/JSON.CPP", "SETTINGS-APP/MAINWINDOW.XAML")
      }

      It "rejects a settings app older than a source MSBuild compiled into it: <Relative>" -ForEach @(
        @{ Relative = "ipc\src\Json.cpp"; Name = "Json.cpp" }
        @{ Relative = "core\include\azookey\core\Used.h"; Name = "USED.H" }
        @{ Relative = "settings-app\MainWindow.xaml"; Name = "MAINWINDOW.XAML" }
      ) {
        (Get-Item -LiteralPath (Join-Path $script:testRepository $Relative)).LastWriteTimeUtc = [DateTime]::UtcNow

        { Invoke-TestFreshness } | Should -Throw "*$Name changed after*--target azookey_settings*"
      }

      It "ignores sources MSBuild does not read, so rebuilding the target always clears the refusal" {
        foreach ($unread in @("core\tests\Unrelated.cpp", "settings-app\tests\Test.cpp",
            "settings-app\Assets\README.md")) {
          (Get-Item -LiteralPath (Join-Path $script:testRepository $unread)).LastWriteTimeUtc = [DateTime]::UtcNow
        }

        { Invoke-TestFreshness } | Should -Not -Throw
      }

      It "refuses to guess when MSBuild left no tracking logs" {
        Remove-Item -LiteralPath (Join-Path $script:intDir "azookey_settings.tlog") -Recurse

        { Invoke-TestFreshness } | Should -Throw "*tracking logs*Build the azookey_settings target*"
      }
    }

    It "rejects a dependency log that points at headers of another checkout" {
      $build = Join-Path $script:testRepository "build\windows-release"
      $deps = [pscustomobject]@{
        ExitCode = 0
        Output = @(
          "core/CMakeFiles/core.dir/src/A.cpp.obj: #deps 4, deps mtime 1 (VALID)"
          "    ../../core/include/azookey/core/A.h"
          "    C:\Program Files\Microsoft Visual Studio\VC\include\string"
          "    C:/Users/me/.codex/worktrees/c1e8/azooKey-Desktop/compat-test/runner/CaseSupport.h"
          "    ../../../other-checkout/core/include/azookey/core/A.h"
          ""
        )
      }
      $tracked = [pscustomobject]@{
        ExitCode = 0
        Output = @("core/include/azookey/core/A.h", "compat-test/runner/CaseSupport.h")
      }

      $foreign = @(Get-VmVerifyForeignDependency -BuildDirectory $build -RepositoryRoot $script:testRepository `
          -DepsResult $deps -TrackedResult $tracked)

      $sibling = [System.IO.Path]::GetFullPath((Join-Path $build "..\..\..\other-checkout")).Replace("\", "/")
      $foreign | Should -Be (@(
          "$sibling/core/include/azookey/core/A.h",
          "C:/Users/me/.codex/worktrees/c1e8/azooKey-Desktop/compat-test/runner/CaseSupport.h") | Sort-Object)
      {
        Assert-VmVerifyLocalDependency -BuildDirectory $build -RepositoryRoot $script:testRepository `
          -DepsResult $deps -TrackedResult $tracked
      } | Should -Throw "*2 header(s) outside this checkout*SCCACHE_RECACHE*--clean-first*"
    }

    It "flags a worktree nested inside the repository when the main checkout build picked it up" {
      $build = Join-Path $script:testRepository "build\windows-release"
      $deps = [pscustomobject]@{
        ExitCode = 0
        Output = @(
          "core/CMakeFiles/core.dir/src/A.cpp.obj: #deps 2, deps mtime 1 (VALID)"
          "    ../../core/include/azookey/core/A.h"
          "    ../../.claude/worktrees/feature/core/include/azookey/core/A.h"
        )
      }
      $tracked = [pscustomobject]@{ ExitCode = 0; Output = @("core/include/azookey/core/A.h") }

      $foreign = @(Get-VmVerifyForeignDependency -BuildDirectory $build -RepositoryRoot $script:testRepository `
          -DepsResult $deps -TrackedResult $tracked)

      $foreign | Should -Be @(
        "$($script:testRepository.Replace('\', '/'))/.claude/worktrees/feature/core/include/azookey/core/A.h")
    }

    It "ignores stale dependency records that Ninja rebuilds anyway" {
      $build = Join-Path $script:testRepository "build\windows-release"
      $deps = [pscustomobject]@{
        ExitCode = 0
        Output = @(
          "core/CMakeFiles/core.dir/src/A.cpp.obj: #deps 1, deps mtime 1 (STALE)"
          "    C:/other/azooKey-Desktop/core/include/azookey/core/A.h"
          ""
          "core/CMakeFiles/core.dir/src/B.cpp.obj: #deps 1, deps mtime 2 (VALID)"
          "    ../../core/include/azookey/core/A.h"
        )
      }
      $tracked = [pscustomobject]@{ ExitCode = 0; Output = @("core/include/azookey/core/A.h") }

      @(Get-VmVerifyForeignDependency -BuildDirectory $build -RepositoryRoot $script:testRepository `
          -DepsResult $deps -TrackedResult $tracked).Count | Should -Be 0
    }

    It "accepts a dependency log whose repository headers all live in this checkout" {
      $build = Join-Path $script:testRepository "build\windows-release"
      $deps = [pscustomobject]@{
        ExitCode = 0
        Output = @(
          "core/CMakeFiles/core.dir/src/A.cpp.obj: #deps 2, deps mtime 1 (VALID)"
          "    ../../core/include/azookey/core/A.h"
          "    C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\um\windows.h"
        )
      }
      $tracked = [pscustomobject]@{ ExitCode = 0; Output = @("core/include/azookey/core/A.h") }

      {
        Assert-VmVerifyLocalDependency -BuildDirectory $build -RepositoryRoot $script:testRepository `
          -DepsResult $deps -TrackedResult $tracked
      } | Should -Not -Throw
    }

    It "packages the llama preflight bench beside a GGUF model" {
      Mock Get-VmVerifyGitCommit { "0123456789abcdef0123456789abcdef01234567" }
      Mock Assert-VmVerifyWorktreeClean {}
      Mock Assert-VmVerifyBuildReady {}
      $model = Join-Path $TestDrive "model.gguf"
      "model" | Set-Content -LiteralPath $model

      $result = Export-VmVerifyPackage `
        -RepositoryRoot $script:testRepository `
        -PresetName "windows-release" `
        -DestinationDirectory $script:testOutput `
        -Model $model

      @($result.Manifest.files | Where-Object { $_.role -eq "gguf-model" }).Count |
        Should -Be 1
      @($result.Manifest.files | Where-Object { $_.role -eq "llama-preflight" }).Count |
        Should -Be 1
      Should -Invoke Assert-VmVerifyBuildReady `
        -Times 1 `
        -Exactly `
        -ParameterFilter { $IncludeBench }
    }
  }

  Context "serving host pipe ownership" {
    It "resolves the process that owns the named pipe" {
      Mock Get-VmVerifyNamedPipeServerProcessId { 4242 }
      Mock Get-Process {
        [pscustomobject]@{
          Id = 4242
          Path = "C:\package\azookey_inference_host.exe"
        }
      } -ParameterFilter { $Id -eq 4242 }

      $process = Get-VmVerifyServingHostProcess -PipeName "azookey-test"

      $process.Id | Should -Be 4242
      $process.Path | Should -BeExactly "C:\package\azookey_inference_host.exe"
      Should -Invoke Get-VmVerifyNamedPipeServerProcessId `
        -Times 1 `
        -Exactly `
        -ParameterFilter { $PipeName -eq "azookey-test" }
    }
  }

  Context "verify-bootstrap.ps1" {
    BeforeEach {
      $script:testPackageRoot = Join-Path $TestDrive "package"
      Initialize-TestPackageRoot -Root $script:testPackageRoot
      $script:bootstrapState = @{
        Runtime = $true
        Registered = $false
        Pipe = $false
      }

      Mock Test-VmVerifyAdministrator { $true }
      Mock Test-VmVerifyVCRuntime { $script:bootstrapState.Runtime }
      Mock Test-VmVerifyRegistration { $script:bootstrapState.Registered }
      Mock Test-VmVerifyPipe { $script:bootstrapState.Pipe }
      Mock Test-VmVerifyMicrosoftIme { $true }
      Mock Invoke-VmVerifyRegistration {
        $script:bootstrapState.Registered = $true
        $script:bootstrapState.Pipe = $true
      }
      Mock Invoke-VmVerifyHostSupervisor {
        $script:bootstrapState.Pipe = $true
      }
      Mock Wait-VmVerifyPipe { $script:bootstrapState.Pipe }
      Mock Get-VmVerifyServingHostProcess {
        [pscustomobject]@{
          Id = 4242
          Path = (Join-Path $script:testPackageRoot "azookey_inference_host.exe")
        }
      }
      Mock Invoke-VmVerifyHostSupervisorShutdown {}
      Mock Wait-VmVerifyHostSupervisorStopped { $true }
      Mock Invoke-VmVerifyHostProcessTermination { $script:bootstrapState.Pipe = $false }
      Mock Install-VmVerifyVCRuntime {
        $script:bootstrapState.Runtime = $true
      }
    }

    It "stops before touching a serving host when a dot-source dependency is absent: <Missing>" -ForEach @(
      @{ Missing = "host-startup-log.ps1" }
      @{ Missing = "AppContainerAcl.ps1" }
    ) {
      # host-supervisor.ps1 は host-startup-log.ps1 を、register-dev.ps1 は
      # AppContainerAcl.ps1 を dot-source する。どちらも既存 Host を止めたあとに
      # 走るので、欠けたまま進むと入力できない VM が残る（DEV-1140）。
      $script:bootstrapState.Registered = $true
      $script:bootstrapState.Pipe = $true
      Remove-Item -LiteralPath (Join-Path $script:testPackageRoot $Missing)

      {
        Invoke-VmVerifyBootstrap -PackageRoot $script:testPackageRoot -HasCheckpoint
      } | Should -Throw "*$Missing*"
      Should -Invoke Invoke-VmVerifyHostSupervisorShutdown -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifyHostProcessTermination -Times 0 -Exactly
    }

    It "keeps registration and host startup idempotent across two runs" {
      $first = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint
      $second = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint

      $first.overallStatus | Should -Be "pass"
      $second.overallStatus | Should -Be "pass"
      Should -Invoke Invoke-VmVerifyRegistration -Times 1 -Exactly
      Should -Invoke Invoke-VmVerifyHostSupervisor -Times 0 -Exactly
    }

    It "starts one supervisor when registration exists but the host pipe is absent" {
      $script:bootstrapState.Registered = $true

      Invoke-VmVerifyBootstrap -PackageRoot $script:testPackageRoot -HasCheckpoint | Out-Null
      Invoke-VmVerifyBootstrap -PackageRoot $script:testPackageRoot -HasCheckpoint | Out-Null

      Should -Invoke Invoke-VmVerifyRegistration -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifyHostSupervisor `
        -Times 1 `
        -Exactly `
        -ParameterFilter { $PipeName -match "^azookey-" }
    }

    It "returns the stable JSON schema and fixed check identifiers" {
      $script:bootstrapState.Registered = $true
      $script:bootstrapState.Pipe = $true

      $result = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint
      $json = $result | ConvertTo-Json -Depth 6 | ConvertFrom-Json

      $json.schemaVersion | Should -Be 1
      $json.generatedAtUtc | Should -Not -BeNullOrEmpty
      $json.package.commit | Should -Be ("a" * 40)
      $json.overallStatus | Should -Be "pass"
      @($json.actions.PSObject.Properties.Name) | Should -Be @(
        "vcRuntimeInstalled",
        "tipRegistered",
        "hostSupervisorStarted")
      $json.hostBinary.status | Should -Be "reused"
      @($json.checks.id) | Should -Be @(
        "vcRuntime",
        "tipRegistration",
        "inferenceHost",
        "microsoftIme",
        "vmCheckpoint",
        "debugView")
      @($json.checks | Where-Object { $_.id -eq "inferenceHost" }).Count |
        Should -Be 1
      @($json.checks.status | Where-Object {
          $_ -notin @("pass", "fail", "manual_required", "not_applicable")
        }).Count | Should -Be 0
    }

    It "keeps per-user registration in the interactive non-admin process" {
      Mock Test-VmVerifyAdministrator { $false }

      $result = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint

      $result.overallStatus | Should -Be "pass"
      Should -Invoke Invoke-VmVerifyRegistration -Times 1 -Exactly
    }

    It "auto-discovers model, bench, and mock dictionary payloads from the manifest" {
      $modelDirectory = Join-Path $script:testPackageRoot "models"
      $dataDirectory = Join-Path $script:testPackageRoot "data"
      New-Item -ItemType Directory -Path $modelDirectory, $dataDirectory -Force | Out-Null
      "model" | Set-Content -LiteralPath (Join-Path $modelDirectory "model.gguf")
      "bench" | Set-Content -LiteralPath (
        Join-Path $script:testPackageRoot "azookey_zenzai_bench.exe")
      "kana`tword" | Set-Content -LiteralPath (Join-Path $dataDirectory "mock.tsv")
      $manifestPath = Join-Path $script:testPackageRoot "manifest.json"
      $manifest = Get-Content -Raw -LiteralPath $manifestPath | ConvertFrom-Json
      $hostEntry = @($manifest.files | Where-Object { $_.role -eq "inference-host" })[0]
      $manifest.files = @(
        $hostEntry
        [pscustomobject]@{ path = "models/model.gguf"; role = "gguf-model" }
        [pscustomobject]@{ path = "azookey_zenzai_bench.exe"; role = "llama-preflight" }
        [pscustomobject]@{ path = "data/mock.tsv"; role = "mock-dictionary" }
      )
      $manifest | ConvertTo-Json -Depth 5 |
        Set-Content -LiteralPath $manifestPath -Encoding UTF8

      Invoke-VmVerifyBootstrap -PackageRoot $script:testPackageRoot -HasCheckpoint | Out-Null

      Should -Invoke Invoke-VmVerifyRegistration `
        -Times 1 `
        -Exactly `
        -ParameterFilter {
          $Model -like "*model.gguf" -and
          $Bench -like "*azookey_zenzai_bench.exe" -and
          $MockDictionary -like "*mock.tsv"
        }
    }

    It "keeps the registration CLSID aligned with the C++ source of truth" {
      $header = Get-Content -Raw -LiteralPath (
        Join-Path $repoRoot "tsf-tip\include\azookey\tsf\TextServiceFactory.h")
      $expected = Convert-TestGuidInitializer `
        -Text $header `
        -Name "kTextServiceClsid"

      $script:VmVerifyTextServiceClsid | Should -BeExactly $expected
    }

    It "compares the serving host path and hash with the bundled manifest" {
      $script:bootstrapState.Pipe = $true
      $script:servingHostPath = Join-Path $script:testPackageRoot "azookey_inference_host.exe"
      Mock Get-VmVerifyServingHostProcess {
        [pscustomobject]@{ Id = 4242; Path = $script:servingHostPath }
      }
      $manifest = Get-Content -Raw -LiteralPath (
        Join-Path $script:testPackageRoot "manifest.json") | ConvertFrom-Json

      $matched = Get-VmVerifyServingHostBinary `
        -PipeName "azookey-test" `
        -HostExe (Join-Path $script:testPackageRoot "azookey_inference_host.exe") `
        -Manifest $manifest
      $matched.status | Should -Be "matched"

      $script:servingHostPath = Join-Path $TestDrive "stale-host.exe"
      "stale" | Set-Content -LiteralPath $script:servingHostPath
      Mock Get-VmVerifyServingHostProcess {
        [pscustomobject]@{ Id = 4242; Path = $script:servingHostPath }
      }
      $mismatched = Get-VmVerifyServingHostBinary `
        -PipeName "azookey-test" `
        -HostExe (Join-Path $script:testPackageRoot "azookey_inference_host.exe") `
        -Manifest $manifest
      $mismatched.status | Should -Be "mismatched"

      $script:servingHostPath = Join-Path $TestDrive "copied-host.exe"
      Copy-Item `
        -LiteralPath (Join-Path $script:testPackageRoot "azookey_inference_host.exe") `
        -Destination $script:servingHostPath
      $differentPath = Get-VmVerifyServingHostBinary `
        -PipeName "azookey-test" `
        -HostExe (Join-Path $script:testPackageRoot "azookey_inference_host.exe") `
        -Manifest $manifest
      $differentPath.runningSha256 | Should -Be $differentPath.expectedSha256
      $differentPath.status | Should -Be "mismatched"
    }

    It "restarts a serving host when its hash differs from the bundled host" {
      $script:bootstrapState.Registered = $true
      $script:bootstrapState.Pipe = $true
      $script:hostInspectionCount = 0
      Mock Get-VmVerifyServingHostBinary {
        $script:hostInspectionCount++
        [pscustomobject][ordered]@{
          status = $(if ($script:hostInspectionCount -eq 1) { "mismatched" } else { "matched" })
          reason = "test inspection"
          processId = 4242
          runningPath = "C:\package\host.exe"
          runningSha256 = $(if ($script:hostInspectionCount -eq 1) { "a" * 64 } else { "b" * 64 })
          expectedPath = "C:\package\azookey_inference_host.exe"
          expectedSha256 = ("b" * 64)
        }
      }
      Mock Wait-VmVerifyPipe {
        param($PipeName, $TimeoutSeconds = 15, $ExpectedPresent = $true)
        $null = $PipeName
        $null = $TimeoutSeconds
        return $script:bootstrapState.Pipe -eq $ExpectedPresent
      }

      $result = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint

      $result.overallStatus | Should -Be "pass"
      $result.hostBinary.status | Should -Be "restarted"
      $script:hostInspectionCount | Should -Be 2
      @($result.checks | Where-Object { $_.id -eq "inferenceHost" }).Count |
        Should -Be 1
      Should -Invoke Invoke-VmVerifyHostSupervisorShutdown -Times 1 -Exactly
      Should -Invoke Invoke-VmVerifyHostProcessTermination `
        -Times 1 `
        -Exactly `
        -ParameterFilter { $ProcessId -eq 4242 }
      Should -Invoke Invoke-VmVerifyHostSupervisor -Times 1 -Exactly
    }

    It "records an unverified serving host as a warning instead of silently reusing it" {
      $script:bootstrapState.Registered = $true
      $script:bootstrapState.Pipe = $true
      Mock Get-VmVerifyServingHostBinary {
        [pscustomobject][ordered]@{
          status = "unverified"
          reason = "process path unavailable"
          processId = 0
          runningPath = ""
          runningSha256 = ""
          expectedPath = "C:\package\azookey_inference_host.exe"
          expectedSha256 = ("b" * 64)
        }
      }

      $result = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint `
        -WarningAction SilentlyContinue

      $result.overallStatus | Should -Be "warning"
      $result.hostBinary.status | Should -Be "unverified"
      @($result.checks | Where-Object { $_.id -eq "inferenceHost" }).status |
        Should -Be "manual_required"
      Should -Invoke Invoke-VmVerifyHostProcessTermination -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifyHostSupervisor -Times 0 -Exactly
    }

    It "fails with one public inference host check when the pipe stops before final verification" {
      $script:bootstrapState.Registered = $true
      $script:bootstrapState.Pipe = $true
      $script:pipeProbeCount = 0
      Mock Test-VmVerifyPipe {
        $script:pipeProbeCount++
        return $script:pipeProbeCount -eq 1
      }
      Mock Get-VmVerifyServingHostBinary {
        [pscustomobject][ordered]@{
          status = "matched"
          reason = "internal preflight status"
          processId = 4242
          runningPath = "C:\package\azookey_inference_host.exe"
          runningSha256 = ("b" * 64)
          expectedPath = "C:\package\azookey_inference_host.exe"
          expectedSha256 = ("b" * 64)
        }
      }

      $result = Invoke-VmVerifyBootstrap `
        -PackageRoot $script:testPackageRoot `
        -HasCheckpoint

      $result.overallStatus | Should -Be "fail"
      $result.hostBinary.status | Should -Be "unverified"
      $result.hostBinary.status | Should -BeIn @(
        "reused", "restarted", "started", "unverified", "not_applicable")
      $inferenceHostChecks = @($result.checks | Where-Object {
          $_.id -eq "inferenceHost"
        })
      $inferenceHostChecks.Count | Should -Be 1
      $inferenceHostChecks[0].status | Should -Be "fail"
    }
  }

  Context "Windows PowerShell 5.1 portability" {
    It "keeps the package builder and every payload script ASCII-only so that 5.1 does not drop lines" {
      # Windows PowerShell 5.1 reads a file without BOM in the ANSI code page. With LF
      # line endings, some multi-byte comments swallow the next line (DEV-1430). The
      # payload scripts run under 5.1 in the guest, so take them from the payload list
      # instead of a hand-written copy.
      $builder = Join-Path $repoRoot "scripts\make-vm-verify-package.ps1"
      $payloadScripts = @([regex]::Matches(
          [System.IO.File]::ReadAllText($builder),
          'Join-Path \$repository "scripts\\([^"\\]+\.ps1)"') | ForEach-Object { $_.Groups[1].Value })
      $payloadScripts | Should -Contain "verify-bootstrap.ps1"

      $nonAscii = @(@("make-vm-verify-package.ps1") + $payloadScripts | Where-Object {
          $bytes = [System.IO.File]::ReadAllBytes((Join-Path $repoRoot "scripts\$_"))
          @($bytes | Where-Object { $_ -gt 0x7F }).Count -gt 0
        })
      $nonAscii | Should -BeNullOrEmpty
    }
  }

  Context "bootstrap command wrappers" {
    It "captures registration script streams so JSON output stays clean" {
      $registerScript = Join-Path $TestDrive "noisy-register.ps1"
      @'
param(
  [string]$TipDllPath,
  [string]$HostExePath,
  [switch]$AllowMockHost
)
Write-Host "host output"
Write-Warning "warning output"
Write-Output "pipeline output"
'@ | Set-Content -LiteralPath $registerScript -Encoding UTF8

      $output = Invoke-VmVerifyRegistration `
        -RegisterScriptPath $registerScript `
        -TipDll "C:\package\azookey_tsf_tip.dll" `
        -HostExe "C:\package\azookey_inference_host.exe"

      $output | Should -Match "host output"
      $output | Should -Match "warning output"
      $output | Should -Match "pipeline output"
    }

    It "reports registration exit codes with captured diagnostics" {
      $registerScript = Join-Path $TestDrive "failing-register.ps1"
      @'
param(
  [string]$TipDllPath,
  [string]$HostExePath,
  [switch]$AllowMockHost
)
Write-Output "diagnostic detail"
exit 23
'@ | Set-Content -LiteralPath $registerScript -Encoding UTF8

      {
        Invoke-VmVerifyRegistration `
          -RegisterScriptPath $registerScript `
          -TipDll "C:\package\azookey_tsf_tip.dll" `
          -HostExe "C:\package\azookey_inference_host.exe"
      } | Should -Throw "*exit code 23*diagnostic detail*"
    }

    It "elevates only a bundled VC runtime installer when needed" {
      Mock Test-VmVerifyAdministrator { $false }
      Mock Start-Process { [pscustomobject]@{ ExitCode = 0 } }

      Install-VmVerifyVCRuntime -InstallerPath "C:\package\vc_redist.x64.exe"

      Should -Invoke Start-Process `
        -Times 1 `
        -Exactly `
        -ParameterFilter { $Verb -eq "RunAs" }
    }
  }
}
