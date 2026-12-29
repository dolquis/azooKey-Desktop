#requires -Version 5.1
<#
.SYNOPSIS
  Thin wrappers around Hyper-V and PowerShell Direct, shared by
  vm-verify-session.ps1 and the VM batch runner. Nothing runs on its own.

.DESCRIPTION
  Each call is enclosed in its own function so that Pester can replace it even
  without the Hyper-V module. The wrappers live here rather than in
  vm-verify-session.ps1 because dot-sourcing that script would set its parameter
  variables in the scope of the caller.

  Keep this file ASCII-only, for Windows PowerShell 5.1.
#>

function Get-VmVerifySessionVM {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName
  )

  return Get-VM -Name $VMName -ErrorAction Stop
}

# The component ID of Guest Service Interface. The display name (Name) is localized
# to the host language (Japanese Windows shows it in Japanese), so looking it up by
# display name always fails on such hosts. Select it by the language-independent ID.
function Get-VmVerifySessionGuestServiceInterface {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName
  )

  return Get-VMIntegrationService -VMName $VMName -ErrorAction Stop |
    Where-Object { $_.Id -like "*6C09BB55-D683-4DA0-8931-C9BF705F6480" } |
    Select-Object -First 1
}

function Get-VmVerifySessionCheckpoint {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [string]$CheckpointName
  )

  return Get-VMSnapshot -VMName $VMName -Name $CheckpointName -ErrorAction SilentlyContinue
}

# Every checkpoint of the VM. Unlike the lookup by name, a failure is an error.
function Get-VmVerifySessionCheckpointList {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName
  )

  return Get-VMSnapshot -VMName $VMName -ErrorAction Stop
}

function Invoke-VmVerifySessionCheckpoint {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [string]$CheckpointName
  )

  Checkpoint-VM -Name $VMName -SnapshotName $CheckpointName -ErrorAction Stop
}

function Invoke-VmVerifySessionFileCopy {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [string]$SourcePath,
    [Parameter(Mandatory = $true)]
    [string]$DestinationPath
  )

  Copy-VMFile -Name $VMName -SourcePath $SourcePath -DestinationPath $DestinationPath `
    -FileSource Host -CreateFullPath -Force -ErrorAction Stop
}

# Takes the checkpoint object that was looked up, so that the restore cannot pick
# another checkpoint of the same name.
function Invoke-VmVerifySessionCheckpointRestore {
  param(
    [Parameter(Mandatory = $true)]
    $Checkpoint
  )

  Restore-VMSnapshot -VMSnapshot $Checkpoint -Confirm:$false -ErrorAction Stop
}

function Get-VmVerifySessionCredential {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName
  )

  return Get-Credential -Message (
    "Local administrator of '$VMName' who is signed in to its console (basic session)")
}

function Open-VmVerifySessionGuestSession {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [System.Management.Automation.PSCredential]$Credential
  )

  return New-PSSession -VMName $VMName -Credential $Credential -ErrorAction Stop
}

function Close-VmVerifySessionGuestSession {
  param(
    [Parameter(Mandatory = $true)]
    $Session
  )

  Remove-PSSession -Session $Session -ErrorAction SilentlyContinue
}

function Invoke-VmVerifySessionGuestStep {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [object[]]$ArgumentList = @()
  )

  $definition = (Get-Command -Name $Name -CommandType Function -ErrorAction Stop).ScriptBlock
  return Invoke-Command -Session $Session -ScriptBlock $definition `
    -ArgumentList $ArgumentList -ErrorAction Stop
}

function Copy-VmVerifySessionGuestArtifact {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$GuestPath,
    [Parameter(Mandatory = $true)]
    [string]$Destination
  )

  Copy-Item -FromSession $Session -Path $GuestPath -Destination $Destination `
    -Recurse -Force -ErrorAction Stop
}

# Like Invoke-VmVerifySessionGuestStep, but returns a job, so that the caller can
# stop waiting for a guest that does not answer.
function Start-VmVerifySessionGuestJob {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [object[]]$ArgumentList = @()
  )

  $definition = (Get-Command -Name $Name -CommandType Function -ErrorAction Stop).ScriptBlock
  return Invoke-Command -Session $Session -ScriptBlock $definition `
    -ArgumentList $ArgumentList -AsJob -ErrorAction Stop
}

function Copy-VmVerifySessionHostFile {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$SourcePath,
    [Parameter(Mandatory = $true)]
    [string]$GuestPath
  )

  Copy-Item -ToSession $Session -LiteralPath $SourcePath -Destination $GuestPath -Force -ErrorAction Stop
}

# Info is what Get-VmVerifyGuestInteractiveUser returned.
function Assert-VmVerifySessionInteractiveUser {
  param(
    [Parameter(Mandatory = $true)]
    $Info,
    [Parameter(Mandatory = $true)]
    [string]$VMName
  )

  if (-not $Info.IsAdministrator) {
    throw ("The PowerShell Direct account '$($Info.SessionUser)' is not a local administrator " +
      "of '$VMName'. verify-bootstrap.ps1 registers the TIP machine-wide and cannot show a UAC " +
      "prompt in a non-interactive session.")
  }
  if (-not $Info.ConsoleUser) {
    throw (@(
      "Nobody is signed in to the console of '$VMName', so compat_test.exe has no interactive desktop."
      "Sign in through VMConnect in a BASIC session (an enhanced session is RDP and does not count),"
      "or configure auto sign-in on the verification VM."
    ) -join [Environment]::NewLine)
  }
  if ($Info.ConsoleUser -ne $Info.SessionUser) {
    throw ("The console user '$($Info.ConsoleUser)' differs from the PowerShell Direct account " +
      "'$($Info.SessionUser)'. The inference host pipe and its auto-start are per user; " +
      "pass the credentials of the console user.")
  }
  if ($Info.Locked) {
    throw ("The console of '$VMName' is locked or at the sign-in screen. UI Automation and " +
      "SendInput fail on a locked desktop; unlock it and disable the lock screen on the verification VM.")
  }
}
