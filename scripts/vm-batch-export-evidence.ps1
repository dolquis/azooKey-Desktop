#requires -Version 5.1
<#
.SYNOPSIS
  Creates the evidence JSON of a recorded VM batch run
  (docs/vm-batch-runner-design.md 8.4). It reads the journal and the copy of the
  plan; no VM or guest is touched.

.EXAMPLE
  .\scripts\vm-batch-export-evidence.ps1 -VMId <GUID> -RunId vm-20000101-0123abcd

  Writes the local form only, which is unchecked and must not be shared.

.EXAMPLE
  .\scripts\vm-batch-export-evidence.ps1 -VMId <GUID> -RunId vm-20000101-0123abcd `
    -CheckerPath <agent-ops>\scripts\evidence_contract.py -VMName <VM> -GuestUserName <user>

  Also writes the shareable form of a closed run.
#>
param(
  [Parameter(Mandatory = $true)]
  [string]$VMId,
  [Parameter(Mandatory = $true)]
  [string]$RunId,
  [string]$CheckerPath = "",
  [string]$VMName = "",
  [string]$GuestUserName = "",
  [string]$PythonPath = "python",
  [string]$ResultsDirectory = ""
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-exclusion.ps1")
. (Join-Path $PSScriptRoot "vm-batch-evidence.ps1")

if (-not (Test-VmBatchGuid -Value $VMId)) { throw "-VMId must be a GUID." }
if (-not (Test-VmBatchRunId -RunId $RunId)) { throw "-RunId must look like vm-yyyyMMdd-xxxxxxxx." }
if (-not $ResultsDirectory) {
  $ResultsDirectory = Join-Path (Split-Path -Parent $PSScriptRoot) "build\vm-verify-results"
}

$result = Export-VmBatchEvidenceFile `
  -RunDirectory (Join-Path (Get-VmBatchRunsRoot -VMId $VMId.ToLowerInvariant()) $RunId) `
  -ResultsDirectory (Join-Path (Get-VmBatchAbsolutePath -Path $ResultsDirectory) $RunId) `
  -RunId $RunId -VMId $VMId -CheckerPath $CheckerPath -VMName $VMName -GuestUserName $GuestUserName -PythonPath $PythonPath
if ($result.LocalPath) { Write-Output "Local (do not share): $($result.LocalPath)" }
if ($result.SharedPath) { Write-Output "Shareable: $($result.SharedPath)" }
if (-not $result.Ok) { throw $result.Message }
