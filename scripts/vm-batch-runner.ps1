#requires -Version 5.1
<#
.SYNOPSIS
  State machine of the VM batch runner (docs/vm-batch-runner-design.md 4.1).

.DESCRIPTION
  Invoke-VmBatchStart, Invoke-VmBatchResume, and Invoke-VmBatchRestore sequence
  the stages and keep the journal. Everything that touches the lock, the VM, the
  guest, or the evidence file is an operation below. The bodies of the later
  stages of design 10 throw until they are implemented, so an incomplete runner
  cannot report success, and the synthetic dry run replaces the operations.

  The record of an unfinished run accepts only a journal under
  Get-VmBatchRunsRoot, so that directory is the RunsRoot of a real run.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-operations.ps1")

# The locks that this process holds, by VM ID.
$script:VmBatchLocks = @{}

function Invoke-VmBatchUnimplemented {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Operation,
    [Parameter(Mandatory = $true)]
    [string]$Issue
  )

  throw "The VM batch runner operation '$Operation' is not implemented yet ($Issue)."
}

# An operation reports an expected failure in what it returns. An exception from
# one during the cases leaves the run at the stage running, as if the process had
# ended, from which it is restored or resumed.

# ---------------------------------------------------------------------------
# Operations of stage 2 of design 10 (DEV-2601): permission, lock, artifact,
# checkpoint, guest state, stamp, and restore. The record of the unfinished run
# (Write-VmBatchActiveRun, Write-VmBatchActiveRunStage, and
# Clear-VmBatchActiveRun) is in vm-batch-exclusion.ps1.
# ---------------------------------------------------------------------------

# Design 4.1 stage 1. Returns Ok and Message.
function Invoke-VmBatchPermissionCheck {
  param([string]$VMName, [string]$VMId)

  try {
    Get-VmBatchNamedVM -VMName $VMName -VMId $VMId | Out-Null
    return [pscustomobject]@{ Ok = $true; Message = "" }
  } catch {
    return [pscustomobject]@{ Ok = $false; Message = $_.Exception.Message }
  }
}

# Stage 2: takes the lock and applies design 6 for Operation (start, resume, or
# restore). StartInput carries the guest credential for design 6.3; a restore
# has none. A restore with a run ID other than the recorded one is refused here.
# Returns Ok, Message, and, for a resume, Stage: the stage of the active-run
# record before this operation (design 5.2 and 6).
function Enter-VmBatchExclusion {
  param([string]$VMId, [string]$Operation, [string]$RunId, $StartInput)

  $lock = Enter-VmBatchLock -VMId $VMId
  if (-not $lock.Acquired) {
    return [pscustomobject]@{ Ok = $false; Message = $lock.Message; Stage = "" }
  }
  $kept = $false
  try {
    $stamp = "unknown"
    $problem = ""
    if ($Operation -cne "restore") {
      try {
        $read = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
          param($session)
          Get-VmBatchSessionStamp -Session $session
        }
        $stamp = $read.State
        $problem = $read.Message
      } catch {
        $problem = $_.Exception.Message
      }
    }
    $gate = Resolve-VmBatchGate -VMId $VMId -Operation $Operation -RunId $RunId -GuestStamp $stamp
    if (-not $gate.Ok) {
      $message = $gate.Message
      if ($problem) { $message = "$message ($problem)" }
      return [pscustomobject]@{ Ok = $false; Message = $message; Stage = $gate.Stage }
    }
    $script:VmBatchLocks[$VMId.ToLowerInvariant()] = $lock
    $kept = $true
    return [pscustomobject]@{ Ok = $true; Message = ""; Stage = $gate.Stage }
  } catch {
    return [pscustomobject]@{ Ok = $false; Message = $_.Exception.Message; Stage = "" }
  } finally {
    if (-not $kept) { Exit-VmBatchLock -Lock $lock }
  }
}

function Exit-VmBatchExclusion {
  param([string]$VMId)

  $key = $VMId.ToLowerInvariant()
  Exit-VmBatchLock -Lock $script:VmBatchLocks[$key]
  $script:VmBatchLocks.Remove($key)
}

# Stage 3: zip SHA-256, the manifest inside the zip, and fixtures. Returns Ok,
# Message, and Commit. The zip stays open without write sharing between the two
# reads, so the manifest is the one of the verified bytes.
function Test-VmBatchArtifact {
  param($StartInput, $Plan)

  try {
    Add-Type -AssemblyName System.IO.Compression
    $path = Get-VmBatchAbsolutePath -Path $StartInput.PackagePath
    $names = @($Plan.Cases | Where-Object { $_.Fixture } |
        ForEach-Object { [System.IO.Path]::GetFileName($_.Fixture.Path) })
    if (-not (Test-VmBatchPackageName -Name ([System.IO.Path]::GetFileName($path))) -or
        @($names | Where-Object { -not (Test-VmBatchGuestFileName -Name $_) }).Count -ne 0) {
      throw ("The file names of the package and of the fixtures may hold only letters, digits, '.', '_', and '-', " +
        "and the package may not be named batch.zip or runs.zip.")
    }
    $stream = New-Object System.IO.FileStream(
      $path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
    try {
      $algorithm = [System.Security.Cryptography.SHA256]::Create()
      try {
        $actual = -join ($algorithm.ComputeHash($stream) | ForEach-Object { $_.ToString("x2") })
      } finally {
        $algorithm.Dispose()
      }
      if ($actual -ne $StartInput.PackageSha256) { throw "Its SHA-256 is not the expected one." }
      $stream.Position = 0
      $zip = New-Object System.IO.Compression.ZipArchive(
        $stream, [System.IO.Compression.ZipArchiveMode]::Read, $true)
      try {
        $entries = @($zip.Entries | Where-Object { $_.FullName -ceq "manifest.json" })
        if ($entries.Count -ne 1 -or $entries[0].Length -gt 4MB) {
          throw "It does not hold one manifest.json of at most 4 MB."
        }
        $reader = New-Object System.IO.StreamReader($entries[0].Open())
        try {
          $manifest = $reader.ReadToEnd() | ConvertFrom-Json
        } finally {
          $reader.Dispose()
        }
      } finally {
        $zip.Dispose()
      }
    } finally {
      $stream.Dispose()
    }
    if (-not (Test-VmBatchPattern -Value $manifest.commit -Pattern "[0-9a-f]{40}")) {
      throw "Its manifest.json does not carry a full commit hash."
    }
    foreach ($case in $Plan.Cases) {
      if (-not $case.Fixture) { continue }
      $fixture = Get-VmBatchAbsolutePath -Path $case.Fixture.Path
      if ((Get-FileHash -LiteralPath $fixture -Algorithm SHA256 -ErrorAction Stop).Hash -ne $case.Fixture.Sha256) {
        throw "The fixture of case '$($case.Id)' does not match its SHA-256."
      }
    }
    return [pscustomobject]@{ Ok = $true; Message = ""; Commit = $manifest.commit }
  } catch {
    return [pscustomobject]@{
      Ok = $false; Message = "The package or a fixture cannot be used: $($_.Exception.Message)"; Commit = ""
    }
  }
}

# Stage 4. Returns Ok, Message, CheckpointId, and CheckpointIdsAtStart.
function Get-VmBatchCheckpointState {
  param($StartInput)

  try {
    $vm = Get-VmBatchNamedVM -VMName $StartInput.VMName -VMId $StartInput.VMId
    if ([string]$vm.State -ne "Running") {
      throw "The VM is $($vm.State), not Running. Restore the checkpoint and start the VM."
    }
    $all = @(Get-VmVerifySessionCheckpointList -VMName $StartInput.VMName)
    $named = @($all | Where-Object { $_.Name -eq $StartInput.CheckpointName })
    if ($named.Count -ne 1) {
      throw "$($named.Count) checkpoints are named '$($StartInput.CheckpointName)'; exactly one is needed."
    }
    if ([string]$vm.ParentSnapshotId -ne [string]$named[0].Id) {
      throw "The VM does not continue from the checkpoint '$($StartInput.CheckpointName)'. Restore it first."
    }
    return [pscustomobject]@{
      Ok = $true; Message = ""; CheckpointId = [string]$named[0].Id
      CheckpointIdsAtStart = [string[]]@($all | ForEach-Object { [string]$_.Id })
    }
  } catch {
    return [pscustomobject]@{
      Ok = $false; Message = $_.Exception.Message; CheckpointId = ""; CheckpointIdsAtStart = @()
    }
  }
}

# Stage 5, read only. Returns Ok and Message.
function Test-VmBatchGuestState {
  param($StartInput)

  try {
    $problem = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      $restore = "Restore the checkpoint before a new run."
      $stamp = Get-VmBatchSessionStamp -Session $session
      if ($stamp.State -cne "absent") {
        return "The guest has, or may have, the stamp of a batch run. $restore $($stamp.Message)".Trim()
      }
      $tip = Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmVerifyGuestTipRegistration"
      if ($tip.Completed -ne $true) { return "It could not be checked whether the TIP is registered in the guest." }
      if (@($tip.Found | Where-Object { $_ }).Count -ne 0) {
        return "The TIP is registered in the guest. $restore"
      }
      $left = Get-VmBatchResidualRunProblem -Session $session
      if ($left) { return "$left$([Environment]::NewLine)$restore" }
      $user = Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmVerifyGuestInteractiveUser"
      Assert-VmVerifySessionInteractiveUser -Info $user -VMName $StartInput.VMName
      return ""
    }
  } catch {
    $problem = "The guest could not be checked: $($_.Exception.Message)"
  }
  return [pscustomobject]@{ Ok = (-not $problem); Message = [string]$problem }
}

# Returns RunId, Nonce, and Serial, or $null when there is no readable stamp.
function Get-VmBatchGuestStamp {
  param($StartInput)

  try {
    $read = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      Get-VmBatchSessionStamp -Session $session
    }
    return $read.Stamp
  } catch {
    Write-Warning "The stamp could not be read: $(ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500)"
    return $null
  }
}

# Stage 11. Returns Ok, Closable (false when the restore target can keep the
# registration, design 6.2), Cleanup (done or unknown), and Message. The target
# is the checkpoint of the run, found by the ID in its record.
function Restore-VmBatchCheckpoint {
  param([string]$VMName, [string]$VMId, [string]$RunId)

  try {
    Get-VmBatchNamedVM -VMName $VMName -VMId $VMId | Out-Null
    $record = Get-VmBatchOwnActiveRun -VMId $VMId -RunId $RunId
    if (-not $record) { throw "There is no readable record of run $RunId." }
    $target = @(Get-VmVerifySessionCheckpointList -VMName $VMName |
        Where-Object { [string]$_.Id -eq $record.checkpoint_id })
    if ($target.Count -ne 1) {
      throw "The checkpoint of run $RunId ($($record.checkpoint_id)) is not on this VM."
    }
    Invoke-VmVerifySessionCheckpointRestore -Checkpoint $target[0] | Out-Null
    return [pscustomobject]@{ Ok = $true; Closable = $true; Cleanup = "done"; Message = "" }
  } catch {
    return [pscustomobject]@{
      Ok = $false; Closable = $false; Cleanup = "unknown"; Message = "The restore failed: $($_.Exception.Message)"
    }
  }
}

# ---------------------------------------------------------------------------
# Operations of stage 3 of design 10 (DEV-2603) that run the cases. Those of the
# guest preparation and of the guest checks are in vm-batch-operations.ps1.
# ---------------------------------------------------------------------------

# True only when the target application of a scenario has no process.
function Test-VmBatchTargetAbsent {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchTargetAbsent" -Issue "DEV-2603"
}

# Steps 3 to 5 of design 4.4. Returns the Observation that
# Resolve-VmBatchCaseResult reads; artifact paths are relative to OutputDirectory.
function Invoke-VmBatchCase {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan, [string]$RunId, $Case, [int]$Attempt, [string]$OutputDirectory)
  Invoke-VmBatchUnimplemented -Operation "Invoke-VmBatchCase" -Issue "DEV-2603"
}

# Step 6 of design 4.4. Returns InputMethodIsAzooKey, PreconditionsMet,
# ForeignOperationDetected, and HostRestarted.
function Test-VmBatchAfterCase {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Context, $Case)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchAfterCase" -Issue "DEV-2603"
}

# Design 4.5. True only when every check after a timeout or an error passes.
function Test-VmBatchRecovery {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchRecovery" -Issue "DEV-2603"
}

# Condition 7 of design 7.3: waits for, then stops, the processes and tasks of
# this run. TimeLimitSeconds is the limit of the last case that was started, or 0.
# Returns Settled and ForeignOperationDetected (seen while waiting).
function Wait-VmBatchOwnRunProcess {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId, [int]$TimeLimitSeconds)
  Invoke-VmBatchUnimplemented -Operation "Wait-VmBatchOwnRunProcess" -Issue "DEV-2603"
}

# ---------------------------------------------------------------------------
# Operation of stage 4 of design 10 (DEV-2602): the evidence JSON.
# ---------------------------------------------------------------------------

# Returns Ok and Message.
function Export-VmBatchEvidence {
  param([string]$RunDirectory, [string]$ResultsDirectory)

  # Loaded here, so that the runner does not depend on the adapter until it
  # writes. Without a checker the file is local only (design 8.4).
  . (Join-Path $PSScriptRoot "vm-batch-evidence.ps1")
  $export = Export-VmBatchEvidenceFile -RunDirectory $RunDirectory -ResultsDirectory $ResultsDirectory
  return [pscustomobject]@{ Ok = $export.Ok; Message = $export.Message }
}

# ---------------------------------------------------------------------------
# State machine
# ---------------------------------------------------------------------------

function Write-VmBatchCaseNotStarted {
  param(
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    $Case,
    [Parameter(Mandatory = $true)]
    [string]$Reason
  )

  $status = "blocked"
  $word = $Reason
  if ($Case.Kind -ceq "human") {
    $status = "not_run"
    $word = "human-check-required"
  } elseif ($Reason -ceq "run-interrupted") {
    $status = "not_run"
  }
  Write-VmBatchJournalEvent -Writer $Writer -Name "case-not-started" `
    -Data @{ case_id = $Case.Id; status = $status; reason = $word } | Out-Null
}

# Records the checkpoints that appeared during the run (design 5.4). They do not
# stop it.
function Write-VmBatchNewCheckpoint {
  param(
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    $Context,
    [AllowNull()]
    $Observation
  )

  $new = [string[]]@($Observation.NewCheckpointIds | Where-Object { $_ })
  if ($new.Count -eq 0) { return }
  Write-VmBatchJournalEvent -Writer $Writer -Name "checkpoints-added" -Data @{ checkpoint_ids = $new } | Out-Null
  foreach ($id in $new) { $Context.CheckpointIds.Add($id) }
}

# The context of a resumed run, as its journal gives it (design 5.3 and 5.4).
function Get-VmBatchResumeContext {
  param(
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    [string]$RunId
  )

  $ids = [string[]]@($Journal.Header.checkpoint_ids_at_start)
  $serial = 0
  $baseline = $null
  foreach ($entry in $Journal.Events) {
    if (@("stamp-placed", "case-started") -ccontains $entry.event) {
      $serial = $entry.seq
    } elseif ($entry.event -ceq "step-ended" -and $entry.data.step -eq 7 -and $entry.data.outcome -ceq "ok") {
      $baseline = $entry.data.record
    } elseif ($entry.event -ceq "checkpoints-added") {
      $ids += [string[]]@($entry.data.checkpoint_ids)
    }
  }
  return Get-VmBatchRunContext -RunId $RunId -Nonce $Journal.Header.stamp_nonce -CheckpointIds $ids `
    -Serial $serial -Baseline $baseline
}

# Stage 8: runs the cases in the order of the plan. BlockReason, once set, keeps
# every remaining case from starting.
function Invoke-VmBatchCaseSequence {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    $Plan,
    [Parameter(Mandatory = $true)]
    $Context,
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    [string]$RunResultsDirectory,
    # States from the journal of a resumed run; $null for a new run.
    [AllowNull()]
    $States = $null,
    [string]$BlockReason = ""
  )

  $runId = $Context.RunId
  foreach ($case in $Plan.Cases) {
    $state = if ($States) { $States[$case.Id] } else { $null }
    if ($state -and -not (Test-VmBatchCaseRunsOnResume -State $state)) {
      if ($case.Kind -ceq "human" -and $null -eq $state.Status) {
        Write-VmBatchCaseNotStarted -Writer $Writer -Case $case -Reason "human-check-required"
      }
      continue
    }
    if ($case.Kind -ceq "human" -or $BlockReason) {
      $reason = if ($BlockReason) { $BlockReason } else { "human-check-required" }
      Write-VmBatchCaseNotStarted -Writer $Writer -Case $case -Reason $reason
      continue
    }

    $before = Test-VmBatchBeforeCase -StartInput $StartInput -Context $Context
    Write-VmBatchNewCheckpoint -Writer $Writer -Context $Context -Observation $before
    if ($before.ForeignOperationDetected -ne $false) {
      # Only a detection is recorded: it forbids any resume (design 7.3).
      if ($before.ForeignOperationDetected -eq $true) {
        Write-VmBatchJournalEvent -Writer $Writer -Name "foreign-operation" | Out-Null
        $BlockReason = "foreign-operation-detected"
      } else {
        $BlockReason = "precondition-not-met"
      }
      Write-VmBatchCaseNotStarted -Writer $Writer -Case $case -Reason $BlockReason
      continue
    }
    # Only this case is blocked; an existing process is never ended.
    if ($case.Kind -ceq "scenario" -and
        (Test-VmBatchTargetAbsent -StartInput $StartInput -Plan $Plan) -ne $true) {
      Write-VmBatchCaseNotStarted -Writer $Writer -Case $case -Reason "target-already-running"
      continue
    }

    $attempt = if ($state) { $state.Started + 1 } else { 1 }
    $output = Join-Path (Join-Path $RunResultsDirectory $case.Id) "attempt-$attempt"
    New-Item -ItemType Directory -Path $output -Force | Out-Null
    $sequence = Write-VmBatchJournalEvent -Writer $Writer -Name "case-started" `
      -Data @{ case_id = $case.Id; attempt = $attempt }
    Write-VmBatchGuestStamp -StartInput $StartInput -RunId $runId -Nonce $Context.Nonce -Serial $sequence
    $Context.Serial = $sequence

    $observation = Invoke-VmBatchCase -StartInput $StartInput -Plan $Plan -RunId $runId `
      -Case $case -Attempt $attempt -OutputDirectory $output
    # A guest that does not answer cannot be checked either, and after a stop by a
    # person the record comes first (design 4.5).
    $after = $null
    if (@("host-timeout", "connection-lost", "stopped-by-person") -cnotcontains $observation.Completion) {
      $after = Test-VmBatchAfterCase -StartInput $StartInput -Context $Context -Case $case
      Write-VmBatchNewCheckpoint -Writer $Writer -Context $Context -Observation $after
    }
    $data = Resolve-VmBatchCaseResult -Case $case -Target $Plan.Target `
      -Observation $observation -AfterCase $after
    $data.case_id = $case.Id
    $data.attempt = $attempt
    # Recorded before the result, so that a stop between the two lines still
    # forbids a resume (design 7.3).
    if ($after.ForeignOperationDetected -eq $true) {
      Write-VmBatchJournalEvent -Writer $Writer -Name "foreign-operation" | Out-Null
    }
    Write-VmBatchJournalEvent -Writer $Writer -Name "case-ended" -Data $data | Out-Null

    if ($observation.Completion -ceq "stopped-by-person") {
      Write-VmBatchJournalEvent -Writer $Writer -Name "run-stopped-by-person" | Out-Null
      $BlockReason = "run-interrupted"
    } elseif ($after.ForeignOperationDetected -eq $true) {
      $BlockReason = "foreign-operation-detected"
    } elseif ($observation.Completion -ceq "host-timeout") {
      $BlockReason = "guest-not-responding"
    } elseif ($observation.Completion -ceq "connection-lost") {
      $BlockReason = "guest-connection-lost"
    } elseif ($after.InputMethodIsAzooKey -is [bool] -and -not $after.InputMethodIsAzooKey) {
      $BlockReason = "input-method-changed"
    } elseif ($after.InputMethodIsAzooKey -ne $true -or $after.PreconditionsMet -ne $true -or
        $after.ForeignOperationDetected -ne $false) {
      $BlockReason = "precondition-not-met"
    } elseif (($data.status -ceq "timeout" -or $data.status -ceq "error") -and
        (Test-VmBatchRecovery -StartInput $StartInput -RunId $runId) -ne $true) {
      $BlockReason = "recovery-check-failed"
    }
  }
}

# Stage 9 and 10: the evidence file, then the wait for a person. A failure of the
# evidence file is recorded and does not keep the run from waiting.
function Invoke-VmBatchHandover {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    $Plan,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [string]$RunResultsDirectory
  )

  $problem = Invoke-VmBatchEvidenceStep -RunDirectory $RunDirectory -ResultsDirectory $RunResultsDirectory
  if ($problem) {
    Write-VmBatchJournalEvent -Writer $Writer -Name "evidence-failed" -Data @{ detail = $problem } | Out-Null
  }
  Write-VmBatchJournalEvent -Writer $Writer -Name "awaiting-human" | Out-Null
  Write-VmBatchActiveRunStage -VMId $StartInput.VMId -RunId $RunId -Stage "awaiting_human"
  if ($Plan.HasScenario) {
    Write-Warning ("The guest keeps the TIP log settings (AZOOKEY_LOG). What is typed there during the check " +
      "is logged until the checkpoint is restored.")
  }
  return Get-VmBatchOutcome -Outcome "awaiting-human" -Stage 10 -RunId $RunId -RunDirectory $RunDirectory
}

function Invoke-VmBatchEvidenceStep {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory
  )

  # Returns why the file was not created, or an empty string.
  try {
    $export = Export-VmBatchEvidence -RunDirectory $RunDirectory -ResultsDirectory $ResultsDirectory
    if ($export.Ok -eq $true) { return "" }
    $problem = "The evidence JSON was not created: $($export.Message)"
  } catch {
    $problem = "The evidence JSON was not created: $($_.Exception.Message)"
  }
  Write-Warning $problem
  return $problem
}

# Stages 1 to 10 of design 4.1. StartInput comes from Assert-VmBatchStartInput.
function Invoke-VmBatchStart {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [string]$RunsRoot,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory
  )

  $permission = Invoke-VmBatchPermissionCheck -VMName $StartInput.VMName -VMId $StartInput.VMId
  if ($permission.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 1 -Message $permission.Message
  }
  $exclusion = Enter-VmBatchExclusion -VMId $StartInput.VMId -Operation "start" -StartInput $StartInput
  if ($exclusion.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 2 -Message $exclusion.Message
  }
  try {
    # Until stage 6 nothing is written, so the same inputs can simply start again.
    try {
      $plan = Read-VmBatchPlan -Path $StartInput.PlanPath
    } catch {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 3 -Message $_.Exception.Message
    }
    $artifact = Test-VmBatchArtifact -StartInput $StartInput -Plan $plan
    if ($artifact.Ok -ne $true) {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 3 -Message $artifact.Message
    }
    $checkpoint = Get-VmBatchCheckpointState -StartInput $StartInput
    if ($checkpoint.Ok -ne $true) {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 4 -Message $checkpoint.Message
    }
    $guest = Test-VmBatchGuestState -StartInput $StartInput
    if ($guest.Ok -ne $true) {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 5 -Message $guest.Message
    }

    $runId = Get-VmBatchNextRunId
    $nonce = Get-VmBatchRandomHex -ByteCount 16
    $runs = Get-VmBatchAbsolutePath -Path $RunsRoot
    New-Item -ItemType Directory -Path $runs -Force | Out-Null
    $runDirectory = Join-Path $runs $runId
    $runResults = Join-Path (Get-VmBatchAbsolutePath -Path $ResultsDirectory) $runId
    $checkpointId = ([string]$checkpoint.CheckpointId).ToLowerInvariant()
    $checkpointIds = [string[]]@($checkpoint.CheckpointIdsAtStart | ForEach-Object { ([string]$_).ToLowerInvariant() })
    $writer = Initialize-VmBatchJournal -RunDirectory $runDirectory -PlanBytes $plan.Bytes -Header @{
      run_id = $runId
      vm_id = $StartInput.VMId
      checkpoint_id = $checkpointId
      checkpoint_ids_at_start = $checkpointIds
      zip_sha256 = $StartInput.PackageSha256
      commit = [string]$artifact.Commit
      plan_sha256 = $plan.Sha256
      stamp_nonce = $nonce
    }
    $context = Get-VmBatchRunContext -RunId $runId -Nonce $nonce -CheckpointIds $checkpointIds
    Write-VmBatchActiveRun -VMId $StartInput.VMId -RunId $runId -Stage "running" `
      -CheckpointId $checkpointId -CheckpointIdsAtStart $checkpointIds `
      -RunDirectory $runDirectory
    # A failure in stages 6 and 7 still ends in the wait for a person, with every
    # case blocked (design 4.1).
    $block = ""
    try {
      Write-VmBatchGuestStamp -StartInput $StartInput -RunId $runId -Nonce $nonce -Serial $writer.NextSequence
      $context.Serial = $writer.NextSequence
    } catch {
      $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
      Write-Warning "The stamp could not be placed: $why"
      $block = "preparation-failed"
    }
    if (-not $block) {
      # The line is written after the stamp, so that it proves the stamp was placed.
      Write-VmBatchJournalEvent -Writer $writer -Name "stamp-placed" | Out-Null
      foreach ($step in 1..7) {
        Write-VmBatchJournalEvent -Writer $writer -Name "step-started" -Data @{ step = $step } | Out-Null
        $outcome = "failed"
        $record = $null
        try {
          $result = Invoke-VmBatchPreparationStep -StartInput $StartInput -Plan $plan -RunId $runId -Step $step
          if ($result.Skipped -eq $true) {
            if ($step -eq 4 -and -not $plan.HasScenario) { $outcome = "skipped" }
          } elseif ($result.Ok -eq $true) {
            $outcome = "ok"
          }
          $record = $result.Record
          if ($outcome -ceq "failed") {
            $why = ConvertTo-VmBatchShownText -Text $result.Message -Limit 500
            Write-Warning "Preparation step $step failed: $why"
          }
        } catch {
          $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
          Write-Warning "Preparation step $step failed: $why"
        }
        $ended = @{ step = $step; outcome = $outcome }
        if ($null -ne $record) { $ended.record = $record }
        if ($step -eq 7) { $context.Baseline = $record }
        Write-VmBatchJournalEvent -Writer $writer -Name "step-ended" -Data $ended | Out-Null
        if ($outcome -ceq "failed") {
          $block = "preparation-failed"
          break
        }
      }
    }
    if (-not $block) {
      try {
        $met = Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan -RunId $runId
        if ($met.Ok -ne $true) {
          $why = ConvertTo-VmBatchShownText -Text $met.Message -Limit 500
          Write-Warning "The guest is not ready for the cases: $why"
          $block = "precondition-not-met"
        }
      } catch {
        $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
        Write-Warning "The check before the cases failed: $why"
        $block = "precondition-not-met"
      }
    }

    Invoke-VmBatchCaseSequence -StartInput $StartInput -Plan $plan -Context $context -Writer $writer `
      -RunResultsDirectory $runResults -BlockReason $block
    return Invoke-VmBatchHandover -StartInput $StartInput -Plan $plan -RunId $runId -Writer $writer `
      -RunDirectory $runDirectory -RunResultsDirectory $runResults
  } finally {
    Exit-VmBatchExclusion -VMId $StartInput.VMId
  }
}

# Design 7.3: continues a run. A refused resume changes nothing, except that an
# operation from outside found in the guest is recorded.
function Invoke-VmBatchResume {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [string]$RunsRoot,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory
  )

  $runId = $StartInput.RunId
  if (-not (Test-VmBatchRunId -RunId $runId)) { throw "A resume needs the run ID." }
  $permission = Invoke-VmBatchPermissionCheck -VMName $StartInput.VMName -VMId $StartInput.VMId
  if ($permission.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 1 -Message $permission.Message -RunId $runId
  }
  $exclusion = Enter-VmBatchExclusion -VMId $StartInput.VMId -Operation "resume" -RunId $runId `
    -StartInput $StartInput
  if ($exclusion.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 2 -Message $exclusion.Message -RunId $runId
  }
  try {
    try {
      $plan = Read-VmBatchPlan -Path $StartInput.PlanPath
    } catch {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 3 -Message $_.Exception.Message -RunId $runId
    }
    $runDirectory = Join-Path (Get-VmBatchAbsolutePath -Path $RunsRoot) $runId
    $runResults = Join-Path (Get-VmBatchAbsolutePath -Path $ResultsDirectory) $runId
    $journal = Read-VmBatchJournal -RunDirectory $runDirectory
    # What the host alone can refuse is refused before the guest is contacted.
    $owner = Test-VmBatchJournalOwner -Journal $journal -RunId $runId -VMId $StartInput.VMId
    if ($owner) {
      return Get-VmBatchOutcome -Outcome "resume-refused" -RunId $runId -RunDirectory $runDirectory `
        -Failures @($owner)
    }
    if (-not $journal.Decidable -or $journal.Closed) {
      return Get-VmBatchOutcome -Outcome "resume-refused" -RunId $runId -RunDirectory $runDirectory `
        -Failures @(Test-VmBatchResumeRecord -Journal $journal -Plan $plan -ResultsDirectory $runResults)
    }
    $artifact = Test-VmBatchArtifact -StartInput $StartInput -Plan $plan
    $checkpoint = Get-VmBatchCheckpointState -StartInput $StartInput
    $failures = @(Test-VmBatchResumeRecord -Journal $journal -Plan $plan -VMId $StartInput.VMId `
        -CheckpointId $(if ($checkpoint.Ok -eq $true) { $checkpoint.CheckpointId }) `
        -PackageSha256 $(if ($artifact.Ok -eq $true) { $StartInput.PackageSha256 }) `
        -Commit $(if ($artifact.Ok -eq $true) { $artifact.Commit }) `
        -Stamp (Get-VmBatchGuestStamp -StartInput $StartInput) `
        -Stage $exclusion.Stage -ResultsDirectory $runResults)
    if ($failures.Count -ne 0) {
      return Get-VmBatchOutcome -Outcome "resume-refused" -RunId $runId -RunDirectory $runDirectory `
        -Failures $failures
    }

    # Its own processes are settled first, so that what remains is from outside.
    $limit = 0
    foreach ($entry in $journal.Events) {
      if ($entry.event -cne "case-started") { continue }
      $limit = @($plan.Cases | Where-Object { $_.Id -ceq $entry.data.case_id })[0].TimeLimitSeconds
    }
    $settle = Wait-VmBatchOwnRunProcess -StartInput $StartInput -RunId $runId -TimeLimitSeconds $limit
    # What the wait saw is recorded at once: it may leave no trace to find again.
    $context = Get-VmBatchResumeContext -Journal $journal -RunId $runId
    $foreign = $null
    if ($settle.ForeignOperationDetected -eq $true) {
      $foreign = $true
    } else {
      $found = Find-VmBatchForeignOperation -StartInput $StartInput -Context $context
      if ($found -eq $true) {
        $foreign = $true
      } elseif ($settle.ForeignOperationDetected -is [bool] -and $found -is [bool]) {
        $foreign = $false
      }
    }
    $failures = @(Test-VmBatchResumeGuest -OwnRunSettled $settle.Settled -ForeignOperationDetected $foreign)
    if ($failures.Count -ne 0) {
      if ($foreign -eq $true) {
        $record = Add-VmBatchJournalFile -RunDirectory $runDirectory -Journal $journal
        Write-VmBatchJournalEvent -Writer $record -Name "foreign-operation" | Out-Null
      }
      return Get-VmBatchOutcome -Outcome "resume-refused" -RunId $runId -RunDirectory $runDirectory `
        -Failures $failures
    }

    $writer = Add-VmBatchJournalFile -RunDirectory $runDirectory -Journal $journal
    Write-VmBatchJournalEvent -Writer $writer -Name "run-resumed" | Out-Null
    # Recorded here too: a resume in which no case starts looks at nothing else.
    Write-VmBatchNewCheckpoint -Writer $writer -Context $context -Observation $context
    Write-VmBatchActiveRunStage -VMId $StartInput.VMId -RunId $runId -Stage "running"
    $states = Get-VmBatchCaseState -Events $journal.Events -Plan $plan
    foreach ($state in $states.Values) {
      if ($state.Open) {
        Write-VmBatchJournalEvent -Writer $writer -Name "case-ended" -Data @{
          case_id = $state.CaseId; attempt = $state.Started
          status = "error"; reason = "case-end-not-recorded"
        } | Out-Null
      }
    }

    $precondition = $null
    try {
      $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan -RunId $runId
      # Nothing more is tried in a guest that stopped answering.
      if ($precondition.GuestLost -ne $true -and $precondition.InputMethodIsAzooKey -ne $true) {
        # Written first: step 6 can change the default input method and then fail.
        Write-VmBatchJournalEvent -Writer $writer -Name "input-method-reactivated" | Out-Null
        Enable-VmBatchInputMethod -StartInput $StartInput -RunId $runId
        $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan -RunId $runId
      }
    } catch {
      $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
      Write-Warning "The check before the cases failed: $why"
      $precondition = $null
    }
    $block = ""
    if ($precondition.Ok -ne $true) {
      $block = "precondition-not-met"
    } elseif ((Test-VmBatchRecovery -StartInput $StartInput -RunId $runId) -ne $true) {
      $block = "recovery-check-failed"
    }

    Invoke-VmBatchCaseSequence -StartInput $StartInput -Plan $plan -Context $context -Writer $writer `
      -RunResultsDirectory $runResults -States $states -BlockReason $block
    return Invoke-VmBatchHandover -StartInput $StartInput -Plan $plan -RunId $runId -Writer $writer `
      -RunDirectory $runDirectory -RunResultsDirectory $runResults
  } finally {
    Exit-VmBatchExclusion -VMId $StartInput.VMId
  }
}

# Stages 11 and 12: restores the checkpoint of the run and closes it. No guest
# credential is needed. A journal that cannot be judged is left as it is.
function Invoke-VmBatchRestore {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$RunsRoot,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory
  )

  if (-not (Test-VmBatchRunId -RunId $RunId)) { throw "A restore of a batch run needs the run ID." }
  if (-not (Test-VmBatchVMName -VMName $VMName) -or -not (Test-VmBatchGuid -Value $VMId)) {
    throw "A restore needs the VM name without wildcard characters and the VM ID as a GUID."
  }
  $permission = Invoke-VmBatchPermissionCheck -VMName $VMName -VMId $VMId
  if ($permission.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 1 -Message $permission.Message -RunId $RunId
  }
  $exclusion = Enter-VmBatchExclusion -VMId $VMId -Operation "restore" -RunId $RunId
  if ($exclusion.Ok -ne $true) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 2 -Message $exclusion.Message -RunId $RunId
  }
  try {
    $runDirectory = Join-Path (Get-VmBatchAbsolutePath -Path $RunsRoot) $RunId
    $runResults = Join-Path (Get-VmBatchAbsolutePath -Path $ResultsDirectory) $RunId
    return Invoke-VmBatchRestoreSequence -VMId $VMId -RunId $RunId -RunDirectory $runDirectory `
      -Restore { Restore-VmBatchCheckpoint -VMName $VMName -VMId $VMId -RunId $RunId } `
      -Evidence { Invoke-VmBatchEvidenceStep -RunDirectory $runDirectory -ResultsDirectory $runResults }
  } finally {
    Exit-VmBatchExclusion -VMId $VMId
  }
}
