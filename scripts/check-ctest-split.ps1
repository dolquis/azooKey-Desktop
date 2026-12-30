#requires -Version 7.0
<#
.SYNOPSIS
  Checks that the two parts of the windows-build CI job run every CTest test exactly once.

.DESCRIPTION
  The tsf-tip part runs the tests of the tsf-tip directory. The others part configures
  with AZOOKEY_BUILD_TSF_TIP=OFF and runs all the tests that are left. A test outside
  tsf-tip/ whose registration depends on the TIP would run in neither part.

  Compares the tests of the full configuration with those of the two parts. It only lists
  the tests, so test executables that are not built do not matter.

  Reconfigures the build tree with AZOOKEY_BUILD_TSF_TIP=OFF. Run it after the tests.

.PARAMETER BuildDirectory
  A build tree configured with AZOOKEY_BUILD_TSF_TIP=ON.

.EXAMPLE
  pwsh -File ./scripts/check-ctest-split.ps1 -BuildDirectory build/windows-debug
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)]
  [string]$BuildDirectory
)

$ErrorActionPreference = "Stop"

function Get-CTestName {
  param([Parameter(Mandatory = $true)][string]$Directory)

  $json = ctest --test-dir $Directory --show-only=json-v1
  if ($LASTEXITCODE -ne 0) {
    throw "ctest could not list the tests of $Directory (exit $LASTEXITCODE)."
  }
  $names = @((($json -join "`n") | ConvertFrom-Json).tests | ForEach-Object { $_.name })
  if ($names.Count -eq 0) {
    throw "$Directory has no tests."
  }
  return $names
}

$full = @(Get-CTestName -Directory $BuildDirectory)
$tsfTip = @(Get-CTestName -Directory (Join-Path $BuildDirectory "tsf-tip"))

cmake -DAZOOKEY_BUILD_TSF_TIP=OFF $BuildDirectory | Out-Host
if ($LASTEXITCODE -ne 0) {
  throw "Configuring with AZOOKEY_BUILD_TSF_TIP=OFF failed (exit $LASTEXITCODE)."
}
$others = @(Get-CTestName -Directory $BuildDirectory)

Write-Host "Tests: full $($full.Count), tsf-tip $($tsfTip.Count), others $($others.Count)"

$difference = @(Compare-Object -CaseSensitive -ReferenceObject ($full | Sort-Object -CaseSensitive) `
    -DifferenceObject (($tsfTip + $others) | Sort-Object -CaseSensitive))
if ($difference.Count -gt 0) {
  $lines = $difference | ForEach-Object {
    $problem = if ($_.SideIndicator -eq "<=") { "runs in neither part" } else { "runs more often than in the full configuration" }
    "  $($_.InputObject): $problem"
  }
  throw "The windows-build parts do not cover the tests exactly once:`n$($lines -join "`n")"
}
