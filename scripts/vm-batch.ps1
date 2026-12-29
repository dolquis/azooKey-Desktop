#requires -Version 5.1
<#
.SYNOPSIS
  Runs the machine-checkable cases of a plan on a Hyper-V verification VM
  (docs/vm-batch-runner-design.md).

.DESCRIPTION
  -Start   : runs a new batch on a VM that continues from -CheckpointName, up to
             the wait for a person.
  -Resume  : continues the run of -RunId (design 7.3).
  -Restore : restores the checkpoint of the run of -RunId and closes it
             (design 4.1, stages 11 and 12). No guest credential is needed.

  Ctrl+C during a start or a resume ends the run as stopped by a person: the
  records are written, the run waits for a person, and what the run started in
  the guest is stopped (design 4.5).

  -Start and -Resume take the guest credential from -Credential (a PSCredential,
  as Get-Secret returns it) or from Get-Credential. It is never written to a file
  or a log. The conditions under which an agent may run these are in
  docs/handoff/hyper-v-tip-verification.md.

.EXAMPLE
  .\scripts\vm-batch.ps1 -Start -VMName <VM> -VMId <GUID> -CheckpointName <name> `
    -PackagePath <zip> -PackageSha256 <64 hex digits> -PlanPath <plan.json>

.EXAMPLE
  .\scripts\vm-batch.ps1 -Restore -VMName <VM> -VMId <GUID> -RunId vm-20000101-0123abcd
#>
# An argument that is not one of these stops the script: -Restore -WhatIf must
# not restore.
[CmdletBinding(PositionalBinding = $false)]
param(
  [switch]$Start,
  [switch]$Resume,
  [switch]$Restore,
  [string]$VMName = "",
  [string]$VMId = "",
  [string]$PackagePath = "",
  [string]$PackageSha256 = "",
  [string]$CheckpointName = "",
  [string]$PlanPath = "",
  [string]$RunId = "",
  [System.Management.Automation.PSCredential]$Credential = $null,
  [string]$ResultsDirectory = ""
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-runner.ps1")

# Runs one operation and returns its outcome. An outcome other than the wait for
# a person or a restore is thrown after it is returned.
function Invoke-VmBatchEntry {
  param(
    [Parameter(Mandatory = $true)]
    [ValidateSet("start", "resume", "restore")]
    [string]$Operation,
    [string]$VMName = "",
    [string]$VMId = "",
    [string]$PackagePath = "",
    [string]$PackageSha256 = "",
    [string]$CheckpointName = "",
    [string]$PlanPath = "",
    [string]$RunId = "",
    [System.Management.Automation.PSCredential]$Credential = $null,
    [string]$ResultsDirectory = ""
  )

  if (-not (Test-VmBatchVMName -VMName $VMName)) {
    throw "-VMName is required and must not contain wildcard characters."
  }
  if (-not (Test-VmBatchGuid -Value $VMId)) { throw "-VMId is required and must be a GUID." }
  if (-not $ResultsDirectory) {
    $ResultsDirectory = Join-Path (Split-Path -Parent $PSScriptRoot) "build\vm-verify-results"
  }
  $directories = @{
    RunsRoot = Get-VmBatchRunsRoot -VMId $VMId.ToLowerInvariant()
    ResultsDirectory = Get-VmBatchAbsolutePath -Path $ResultsDirectory
  }

  if ($Operation -ceq "restore") {
    if ($PackagePath -or $PackageSha256 -or $CheckpointName -or $PlanPath -or $Credential) {
      throw "-Restore takes only -VMName, -VMId, -RunId, and -ResultsDirectory."
    }
    $outcome = Invoke-VmBatchRestore -VMName $VMName -VMId $VMId.ToLowerInvariant() -RunId $RunId @directories
  } else {
    if (-not $Credential) { $Credential = Get-VmVerifySessionCredential -VMName $VMName }
    if ($PackagePath) { $PackagePath = Get-VmBatchAbsolutePath -Path $PackagePath }
    if ($PlanPath) { $PlanPath = Get-VmBatchAbsolutePath -Path $PlanPath }
    $startInput = Assert-VmBatchStartInput -VMName $VMName -VMId $VMId -PackagePath $PackagePath `
      -PackageSha256 $PackageSha256 -CheckpointName $CheckpointName -PlanPath $PlanPath -Credential $Credential `
      -RunId $RunId -Resume:($Operation -ceq "resume")
    if ($Operation -ceq "resume") {
      $outcome = Invoke-VmBatchResume -StartInput $startInput @directories
    } else {
      $outcome = Invoke-VmBatchStart -StartInput $startInput @directories
    }
  }

  Write-Output $outcome
  if (@("awaiting-human", "restored", "restored-without-record") -cnotcontains $outcome.Outcome) {
    $why = @($outcome.Message) + @($outcome.Failures | Where-Object { $_ } | ForEach-Object {
        "condition $($_.Condition): $($_.Message)"
      })
    throw "The batch ended with $($outcome.Outcome). $(@($why | Where-Object { $_ }) -join ' ')"
  }
}

if ($MyInvocation.InvocationName -ne ".") {
  $chosen = @()
  if ($Start) { $chosen += "start" }
  if ($Resume) { $chosen += "resume" }
  if ($Restore) { $chosen += "restore" }
  if ($chosen.Count -ne 1) { throw "Specify exactly one of -Start, -Resume, or -Restore." }
  Invoke-VmBatchEntry -Operation $chosen[0] -VMName $VMName -VMId $VMId -PackagePath $PackagePath `
    -PackageSha256 $PackageSha256 -CheckpointName $CheckpointName -PlanPath $PlanPath -RunId $RunId `
    -Credential $Credential -ResultsDirectory $ResultsDirectory
}
