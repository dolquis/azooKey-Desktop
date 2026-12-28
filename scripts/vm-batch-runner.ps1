#requires -Version 5.1
<#
.SYNOPSIS
  State machine of the VM batch runner (docs/vm-batch-runner-design.md 4.1).

.DESCRIPTION
  Invoke-VmBatchStart, Invoke-VmBatchResume, and Invoke-VmBatchRestore sequence
  the stages and keep the journal. Everything that touches the lock, the VM, the
  guest, or the evidence file is an operation below. Those bodies throw until the
  later stages of design 10 implement them, so an incomplete runner cannot report
  success, and the synthetic dry run replaces them.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-judge.ps1")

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
# Operations of stage 2 of design 10 (DEV-2601): permission, lock, active-run
# record, artifact, checkpoint, guest state, and restore.
# ---------------------------------------------------------------------------

# Design 4.1 stage 1. Returns Ok and Message.
function Invoke-VmBatchPermissionCheck {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMName, [string]$VMId)
  Invoke-VmBatchUnimplemented -Operation "Invoke-VmBatchPermissionCheck" -Issue "DEV-2601"
}

# Stage 2: takes the lock and applies design 6 for Operation (start, resume, or
# restore). StartInput carries the guest credential for design 6.3; a restore
# has none. A restore with a run ID other than the recorded one is refused here.
# Returns Ok, Message, and, for a resume, Stage: the stage of the active-run
# record before this operation (design 5.2 and 6).
function Enter-VmBatchExclusion {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMId, [string]$Operation, [string]$RunId, $StartInput)
  Invoke-VmBatchUnimplemented -Operation "Enter-VmBatchExclusion" -Issue "DEV-2601"
}

function Exit-VmBatchExclusion {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMId)
  Invoke-VmBatchUnimplemented -Operation "Exit-VmBatchExclusion" -Issue "DEV-2601"
}

# Stage 3: zip SHA-256, the manifest inside the zip, and fixtures. Returns Ok,
# Message, and Commit.
function Test-VmBatchArtifact {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchArtifact" -Issue "DEV-2601"
}

# Stage 4. Returns Ok, Message, CheckpointId, and CheckpointIdsAtStart.
function Get-VmBatchCheckpointState {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput)
  Invoke-VmBatchUnimplemented -Operation "Get-VmBatchCheckpointState" -Issue "DEV-2601"
}

# Stage 5, read only. Returns Ok and Message.
function Test-VmBatchGuestState {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchGuestState" -Issue "DEV-2601"
}

function Write-VmBatchActiveRun {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param(
    [string]$VMId, [string]$RunId, [string]$Stage, [string]$CheckpointId,
    [string[]]$CheckpointIdsAtStart, [string]$RunDirectory)
  Invoke-VmBatchUnimplemented -Operation "Write-VmBatchActiveRun" -Issue "DEV-2601"
}

# Neither this nor Clear-VmBatchActiveRun changes a record that cannot be read
# (design 6.2 and 7.2).
function Write-VmBatchActiveRunStage {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMId, [string]$RunId, [string]$Stage)
  Invoke-VmBatchUnimplemented -Operation "Write-VmBatchActiveRunStage" -Issue "DEV-2601"
}

function Clear-VmBatchActiveRun {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMId, [string]$RunId)
  Invoke-VmBatchUnimplemented -Operation "Clear-VmBatchActiveRun" -Issue "DEV-2601"
}

# Stage 11. Returns Ok, Closable (false when the restore target can keep the
# registration, design 6.2), Cleanup (done or unknown), and Message.
function Restore-VmBatchCheckpoint {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$VMName, [string]$VMId, [string]$RunId)
  Invoke-VmBatchUnimplemented -Operation "Restore-VmBatchCheckpoint" -Issue "DEV-2601"
}

# ---------------------------------------------------------------------------
# Operations of stage 3 of design 10 (DEV-2603): guest preparation, case
# execution, stamp, and the read-only guest checks.
# ---------------------------------------------------------------------------

function Write-VmBatchGuestStamp {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId, [string]$Nonce, [long]$Serial)
  Invoke-VmBatchUnimplemented -Operation "Write-VmBatchGuestStamp" -Issue "DEV-2603"
}

# Returns RunId, Nonce, and Serial, or $null when there is no readable stamp.
function Get-VmBatchGuestStamp {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput)
  Invoke-VmBatchUnimplemented -Operation "Get-VmBatchGuestStamp" -Issue "DEV-2603"
}

# Step 1 to 7 of design 4.2. Returns Ok, Skipped, Message, and optionally
# Record, a value that is kept in the step-ended line (the baseline of step 7).
function Invoke-VmBatchPreparationStep {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan, [string]$RunId, [int]$Step)
  Invoke-VmBatchUnimplemented -Operation "Invoke-VmBatchPreparationStep" -Issue "DEV-2603"
}

# Design 4.3. Returns Ok, InputMethodIsAzooKey, and Message.
function Test-VmBatchPrecondition {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchPrecondition" -Issue "DEV-2603"
}

# Step 1 of design 4.4. Returns ForeignOperationDetected.
function Test-VmBatchBeforeCase {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId)
  Invoke-VmBatchUnimplemented -Operation "Test-VmBatchBeforeCase" -Issue "DEV-2603"
}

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
  param($StartInput, [string]$RunId, $Case)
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

# Design 5.4. Returns $true or $false, or $null when the guest cannot be checked.
function Find-VmBatchForeignOperation {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId)
  Invoke-VmBatchUnimplemented -Operation "Find-VmBatchForeignOperation" -Issue "DEV-2603"
}

# Step 6 of design 4.2, the only preparation step a resume may repeat.
function Enable-VmBatchInputMethod {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput)
  Invoke-VmBatchUnimplemented -Operation "Enable-VmBatchInputMethod" -Issue "DEV-2603"
}

# ---------------------------------------------------------------------------
# Operation of stage 4 of design 10 (DEV-2602): the evidence JSON.
# ---------------------------------------------------------------------------

# Returns Ok and Message.
function Export-VmBatchEvidence {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param([string]$RunDirectory, [string]$ResultsDirectory)
  Invoke-VmBatchUnimplemented -Operation "Export-VmBatchEvidence" -Issue "DEV-2602"
}

# ---------------------------------------------------------------------------
# State machine
# ---------------------------------------------------------------------------

function Get-VmBatchOutcome {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Outcome,
    [int]$Stage = 0,
    [string]$Message = "",
    [string]$RunId = "",
    [string]$RunDirectory = "",
    [object[]]$Failures = @(),
    [string]$Cleanup = ""
  )

  return [pscustomobject][ordered]@{
    Outcome = $Outcome
    Stage = $Stage
    Message = $Message
    RunId = $RunId
    RunDirectory = $RunDirectory
    Failures = $Failures
    Cleanup = $Cleanup
  }
}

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

# Stage 8: runs the cases in the order of the plan. BlockReason, once set, keeps
# every remaining case from starting.
function Invoke-VmBatchCaseSequence {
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
    [string]$RunResultsDirectory,
    # States from the journal of a resumed run; $null for a new run.
    [AllowNull()]
    $States = $null,
    [string]$BlockReason = ""
  )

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

    $before = Test-VmBatchBeforeCase -StartInput $StartInput -RunId $RunId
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
    Write-VmBatchGuestStamp -StartInput $StartInput -RunId $RunId -Nonce $Writer.StampNonce -Serial $sequence

    $observation = Invoke-VmBatchCase -StartInput $StartInput -Plan $Plan -RunId $RunId `
      -Case $case -Attempt $attempt -OutputDirectory $output
    # A guest that does not answer cannot be checked either, and after a stop by a
    # person the record comes first (design 4.5).
    $after = $null
    if (@("host-timeout", "connection-lost", "stopped-by-person") -cnotcontains $observation.Completion) {
      $after = Test-VmBatchAfterCase -StartInput $StartInput -RunId $RunId -Case $case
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
        (Test-VmBatchRecovery -StartInput $StartInput -RunId $RunId) -ne $true) {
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
    $writer | Add-Member -NotePropertyName StampNonce -NotePropertyValue $nonce
    Write-VmBatchActiveRun -VMId $StartInput.VMId -RunId $runId -Stage "running" `
      -CheckpointId $checkpointId -CheckpointIdsAtStart $checkpointIds `
      -RunDirectory $runDirectory
    # A failure in stages 6 and 7 still ends in the wait for a person, with every
    # case blocked (design 4.1).
    $block = ""
    try {
      Write-VmBatchGuestStamp -StartInput $StartInput -RunId $runId -Nonce $nonce -Serial $writer.NextSequence
    } catch {
      Write-Warning "The stamp could not be placed: $($_.Exception.Message)"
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
          if ($outcome -ceq "failed") { Write-Warning "Preparation step $step failed: $($result.Message)" }
        } catch {
          Write-Warning "Preparation step $step failed: $($_.Exception.Message)"
        }
        $ended = @{ step = $step; outcome = $outcome }
        if ($null -ne $record) { $ended.record = $record }
        Write-VmBatchJournalEvent -Writer $writer -Name "step-ended" -Data $ended | Out-Null
        if ($outcome -ceq "failed") {
          $block = "preparation-failed"
          break
        }
      }
    }
    if (-not $block) {
      try {
        if ((Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan).Ok -ne $true) {
          $block = "precondition-not-met"
        }
      } catch {
        Write-Warning "The check before the cases failed: $($_.Exception.Message)"
        $block = "precondition-not-met"
      }
    }

    Invoke-VmBatchCaseSequence -StartInput $StartInput -Plan $plan -RunId $runId -Writer $writer `
      -RunResultsDirectory $runResults -BlockReason $block
    return Invoke-VmBatchHandover -StartInput $StartInput -RunId $runId -Writer $writer `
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
    $foreign = $null
    if ($settle.ForeignOperationDetected -eq $true) {
      $foreign = $true
    } else {
      $found = Find-VmBatchForeignOperation -StartInput $StartInput -RunId $runId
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
    $writer | Add-Member -NotePropertyName StampNonce -NotePropertyValue $journal.Header.stamp_nonce
    Write-VmBatchJournalEvent -Writer $writer -Name "run-resumed" | Out-Null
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

    $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan
    if ($precondition.InputMethodIsAzooKey -ne $true) {
      Enable-VmBatchInputMethod -StartInput $StartInput
      Write-VmBatchJournalEvent -Writer $writer -Name "input-method-reactivated" | Out-Null
      $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $plan
    }
    $block = ""
    if ($precondition.Ok -ne $true) {
      $block = "precondition-not-met"
    } elseif ((Test-VmBatchRecovery -StartInput $StartInput -RunId $runId) -ne $true) {
      $block = "recovery-check-failed"
    }

    Invoke-VmBatchCaseSequence -StartInput $StartInput -Plan $plan -RunId $runId -Writer $writer `
      -RunResultsDirectory $runResults -States $states -BlockReason $block
    return Invoke-VmBatchHandover -StartInput $StartInput -RunId $runId -Writer $writer `
      -RunDirectory $runDirectory -RunResultsDirectory $runResults
  } finally {
    Exit-VmBatchExclusion -VMId $StartInput.VMId
  }
}

function Join-VmBatchNote {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [System.Collections.Generic.List[string]]$Note
  )

  return ($Note.ToArray() -join [Environment]::NewLine)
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
    # What could not be done is told to the person who restores.
    $notes = New-Object System.Collections.Generic.List[string]
    # A journal that could not be read may still be read later and allow a resume.
    $unread = $false
    try {
      $journal = Read-VmBatchJournal -RunDirectory $runDirectory
    } catch {
      $unread = $true
      $notes.Add("The journal could not be read: $($_.Exception.Message)")
      $journal = [pscustomobject]@{ Decidable = $false; Closed = $false; Header = $null }
    }
    $owner = Test-VmBatchJournalOwner -Journal $journal -RunId $RunId -VMId $VMId
    if ($owner) {
      return Get-VmBatchOutcome -Outcome "stopped" -Stage 2 -Message "Nothing was restored: $($owner.Message)." `
        -RunId $RunId -RunDirectory $runDirectory
    }
    Write-VmBatchActiveRunStage -VMId $VMId -RunId $RunId -Stage "restoring"
    # A journal that cannot be written does not keep the VM from being restored.
    $writer = $null
    if ($journal.Decidable -and -not $journal.Closed) {
      try {
        $writer = Add-VmBatchJournalFile -RunDirectory $runDirectory -Journal $journal
        Write-VmBatchJournalEvent -Writer $writer -Name "restore-started" | Out-Null
      } catch {
        $writer = $null
        $notes.Add("The journal could not be written: $($_.Exception.Message)")
      }
    }

    $restore = Restore-VmBatchCheckpoint -VMName $VMName -VMId $VMId -RunId $RunId
    if ($restore.Message) { $notes.Insert(0, [string]$restore.Message) }
    if ($restore.Ok -ne $true) {
      if ($writer) {
        try {
          Write-VmBatchJournalEvent -Writer $writer -Name "restore-failed" | Out-Null
        } catch {
          $notes.Add("The journal could not be written: $($_.Exception.Message)")
        }
      }
      return Get-VmBatchOutcome -Outcome "restore-failed" -Stage 11 -Message (Join-VmBatchNote -Note $notes) `
        -RunId $RunId -RunDirectory $runDirectory -Cleanup "failed"
    }
    if ($restore.Closable -ne $true) {
      # An open journal that can be judged, or one that was not read, must hold
      # what forbids a resume. When it cannot, the run stays at the stage
      # restoring, which forbids it too.
      $unrecorded = $unread -or ($journal.Decidable -and -not $journal.Closed)
      if ($writer) {
        try {
          Write-VmBatchJournalEvent -Writer $writer -Name "foreign-operation" | Out-Null
          $unrecorded = $false
        } catch {
          $notes.Add("The journal could not be written: $($_.Exception.Message)")
        }
      }
      if (-not $unrecorded) { Write-VmBatchActiveRunStage -VMId $VMId -RunId $RunId -Stage "awaiting_human" }
      return Get-VmBatchOutcome -Outcome "restore-not-closable" -Stage 11 -Message (Join-VmBatchNote -Note $notes) `
        -RunId $RunId -RunDirectory $runDirectory -Cleanup "not_done"
    }

    $cleanup = if ($restore.Cleanup -ceq "done") { "done" } else { "unknown" }
    $closed = $journal.Closed
    if ($writer) {
      # The copy of the plan is used only when it is the plan the run started with.
      # The VM is already restored, so a copy that cannot be used must not keep
      # the run open: it is closed without the lines of its cases.
      $lines = @()
      try {
        $copy = Join-Path $runDirectory "plan.json"
        if ((Get-VmBatchSha256 -Bytes ([System.IO.File]::ReadAllBytes($copy))) -cne $journal.Header.plan_sha256) {
          throw "The copy of the plan does not match the journal."
        }
        $lines = @(Get-VmBatchCloseEvent -Journal $journal -Plan (Read-VmBatchPlan -Path $copy))
      } catch {
        $notes.Add("The cases are not closed one by one: $($_.Exception.Message)")
        Write-Warning $notes[$notes.Count - 1]
      }
      try {
        foreach ($line in $lines) {
          Write-VmBatchJournalEvent -Writer $writer -Name $line.Name -Data $line.Data | Out-Null
        }
        Write-VmBatchJournalEvent -Writer $writer -Name "run-closed" `
          -Data @{ ending = "restored"; cleanup = $cleanup } | Out-Null
        $closed = $true
      } catch {
        $notes.Add("The journal could not be written: $($_.Exception.Message)")
      }
    }
    Clear-VmBatchActiveRun -VMId $VMId -RunId $RunId

    if (-not $journal.Decidable) {
      $notes.Add("The evidence JSON cannot be created for run $RunId, because its journal cannot be judged.")
    } elseif (-not $closed) {
      $notes.Add("The evidence JSON was not created for run $RunId, because its journal was not closed.")
    } elseif ($writer) {
      # Nothing may follow run-closed, so a failure here is only reported.
      $runResults = Join-Path (Get-VmBatchAbsolutePath -Path $ResultsDirectory) $RunId
      $problem = Invoke-VmBatchEvidenceStep -RunDirectory $runDirectory -ResultsDirectory $runResults
      if ($problem) { $notes.Add($problem) }
    }
    $outcome = if ($closed) { "restored" } else { "restored-without-record" }
    return Get-VmBatchOutcome -Outcome $outcome -Stage 12 -Message (Join-VmBatchNote -Note $notes) `
      -RunId $RunId -RunDirectory $runDirectory -Cleanup $cleanup
  } finally {
    Exit-VmBatchExclusion -VMId $VMId
  }
}
