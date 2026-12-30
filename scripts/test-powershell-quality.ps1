#requires -Version 5.1
param(
  [switch]$SkipLint,
  [switch]$SkipTests,
  [version]$PesterVersion
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$scriptAnalyzerSettings = Join-Path $repoRoot "PSScriptAnalyzerSettings.psd1"
$pesterTests = Join-Path $PSScriptRoot "tests"

$powerShellFiles = @(
  Join-Path $PSScriptRoot "AppContainerAcl.ps1"
  Join-Path $PSScriptRoot "doctor.ps1"
  Join-Path $PSScriptRoot "clangd-database.ps1"
  Join-Path $PSScriptRoot "prepare-clangd.ps1"
  Join-Path $PSScriptRoot "host-supervisor.ps1"
  Join-Path $PSScriptRoot "host-startup-log.ps1"
  Join-Path $PSScriptRoot "start-installed-host.ps1"
  Join-Path $PSScriptRoot "wait-installed-host.ps1"
  Join-Path $PSScriptRoot "make-vm-verify-package.ps1"
  Join-Path $PSScriptRoot "check-app-local-runtime.ps1"
  Join-Path $PSScriptRoot "check-arm64-hardening.ps1"
  Join-Path $PSScriptRoot "check-binary-hardening.ps1"
  Join-Path $PSScriptRoot "check-ctest-split.ps1"
  Join-Path $PSScriptRoot "collect-release-symbols.ps1"
  Join-Path $PSScriptRoot "register-dev.ps1"
  Join-Path $PSScriptRoot "unregister-dev.ps1"
  Join-Path $PSScriptRoot "verify-bootstrap.ps1"
  Join-Path $PSScriptRoot "vm-verify-session.ps1"
  Join-Path $PSScriptRoot "vm-verify-guest.ps1"
  Join-Path $PSScriptRoot "vm-verify-msi.ps1"
  Join-Path $PSScriptRoot "vm-verify-summary.ps1"
  Join-Path $PSScriptRoot "vm-verify-linear-drafts.ps1"
  Join-Path $PSScriptRoot "vm-batch-catalog.ps1"
  Join-Path $PSScriptRoot "vm-batch-plan.ps1"
  Join-Path $PSScriptRoot "vm-batch-journal.ps1"
  Join-Path $PSScriptRoot "vm-batch-judge.ps1"
  Join-Path $PSScriptRoot "vm-batch-host.ps1"
  Join-Path $PSScriptRoot "vm-batch-exclusion.ps1"
  Join-Path $PSScriptRoot "vm-batch-guest.ps1"
  Join-Path $PSScriptRoot "vm-batch-operations.ps1"
  Join-Path $PSScriptRoot "vm-batch-case.ps1"
  Join-Path $PSScriptRoot "vm-batch-runner.ps1"
  Join-Path $PSScriptRoot "vm-batch.ps1"
  Join-Path $PSScriptRoot "vm-batch-evidence.ps1"
  Join-Path $PSScriptRoot "vm-batch-export-evidence.ps1"
  Join-Path $PSScriptRoot "tests/fixtures/vm-batch-synthetic.ps1"
  Join-Path $PSScriptRoot "tests/fixtures/vm-host-stubs.ps1"
  Join-Path $PSScriptRoot "tests/fixtures/vm-entrypoint-host.ps1"
  Join-Path $PSScriptRoot "learning-data-snapshot.ps1"
  Join-Path $PSScriptRoot "vm-verify-fixtures/ai-loopback-stub.ps1"
  Join-Path $PSScriptRoot "vm-verify-fixtures/new-non-ascii-path-fixture.ps1"
  Join-Path (Join-Path $repoRoot "compat-test") "msix_install_uninstall.ps1"
  Join-Path (Join-Path $repoRoot "pkg") "msix/build-identity-package.ps1"
  Join-Path $PSScriptRoot "verify-msix-identity-embedding.ps1"
  Join-Path $PSScriptRoot "test-powershell-quality.ps1"
) | ForEach-Object { (Resolve-Path $_).Path }

$testFiles = Get-ChildItem -Path $pesterTests -Filter "*.Tests.ps1" -File |
  ForEach-Object { $_.FullName }
$powerShellFiles += $testFiles

function Get-RequiredModule {
  param(
    [Parameter(Mandatory=$true)]
    [string]$Name,
    [version]$RequiredVersion
  )

  if ($RequiredVersion) {
    $RequiredVersion = [version]::new($RequiredVersion.Major, $RequiredVersion.Minor,
      [Math]::Max($RequiredVersion.Build, 0))
  }
  $module = Get-Module -ListAvailable -Name $Name |
    Where-Object {
      -not $RequiredVersion -or (
        [version]::new($_.Version.Major, $_.Version.Minor, [Math]::Max($_.Version.Build, 0)) -eq $RequiredVersion -and
        -not $_.PrivateData.PSData.Prerelease)
    } |
    Sort-Object Version -Descending |
    Select-Object -First 1
  if (-not $module) {
    if ($RequiredVersion) {
      throw "Required PowerShell module '$Name' version '$RequiredVersion' is not installed. Install it locally (Install-Module $Name -RequiredVersion $RequiredVersion -Scope CurrentUser) and retry."
    }
    throw "Required PowerShell module '$Name' is not installed. Install it locally (for example: Install-Module $Name -Scope CurrentUser) and retry."
  }

  return $module
}

if (-not $SkipLint) {
  $scriptAnalyzer = Get-RequiredModule -Name "PSScriptAnalyzer"
  Import-Module $scriptAnalyzer.Path -Force

  $diagnostics = foreach ($file in $powerShellFiles) {
    Invoke-ScriptAnalyzer -Path $file -Settings $scriptAnalyzerSettings
  }

  if ($diagnostics) {
    $diagnostics |
      Sort-Object ScriptName, Line, Column |
      Format-Table -AutoSize ScriptName, Line, Column, Severity, RuleName, Message |
      Out-String |
      Write-Output
    throw "PSScriptAnalyzer found $($diagnostics.Count) diagnostic(s)."
  }

  Write-Output "PSScriptAnalyzer passed for $($powerShellFiles.Count) PowerShell file(s)."
}

if (-not $SkipTests) {
  $pester = Get-RequiredModule -Name "Pester" -RequiredVersion $PesterVersion
  Import-Module $pester.Path -Force
  Write-Output "Using Pester $($pester.Version)."

  if ($pester.Version.Major -ge 5) {
    $configuration = New-PesterConfiguration
    $configuration.Run.Path = $pesterTests
    $configuration.Run.PassThru = $true
    $configuration.TestRegistry.Enabled = $false
    $result = Invoke-Pester -Configuration $configuration
  } else {
    $result = Invoke-Pester -Path $pesterTests -PassThru
  }

  if ($result.FailedCount -gt 0) {
    throw "Pester reported $($result.FailedCount) failed test(s)."
  }

  Write-Output "Pester passed: $($result.PassedCount)/$($result.TotalCount) test(s)."
}
