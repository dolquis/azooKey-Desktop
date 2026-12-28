#requires -Version 5.1
<#
.SYNOPSIS
  Judgements of the VM batch runner: case states, resume, and close
  (docs/vm-batch-runner-design.md 6.2, 7.3, 8.1, 8.2).

.DESCRIPTION
  These functions take what was observed and decide; they observe nothing
  themselves. Whatever cannot be judged is never turned into a pass.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-journal.ps1")

function ConvertFrom-VmBatchOutputText {
  param(
    [AllowNull()]
    [AllowEmptyString()]
    $Text
  )

  try {
    $trimmed = ([string]$Text).TrimStart([char]0xFEFF).Trim()
    if ($trimmed.StartsWith("{")) { return $trimmed | ConvertFrom-Json }
  } catch {
    return $null
  }
  return $null
}

# Reads a compat_test report.json for one planned case. Returns $null when it is
# not the report of that case or does not agree with the exit code.
function Get-VmBatchCompatReport {
  param(
    [AllowNull()]
    [AllowEmptyString()]
    $Text,
    [Parameter(Mandatory = $true)]
    [string]$CaseId,
    [Parameter(Mandatory = $true)]
    [string]$Target,
    [Parameter(Mandatory = $true)]
    [int]$ExitCode
  )

  $report = ConvertFrom-VmBatchOutputText -Text $Text
  if ($report -isnot [System.Management.Automation.PSCustomObject] -or
      -not (Test-VmBatchInteger -Value $report.schema_version -Minimum 1 -Maximum 1) -or
      -not (Test-VmBatchListed -Value $report.target.id -List @($Target)) -or
      $report.results -isnot [array] -or
      $report.case_selection.prerequisites_added -isnot [array]) {
    return $null
  }

  $added = @($report.case_selection.prerequisites_added)
  $main = @()
  $prerequisite = @()
  foreach ($result in $report.results) {
    if (-not (Test-VmBatchPattern -Value $result.status -Pattern "pass|fail|failing-skip")) { return $null }
    if (Test-VmBatchListed -Value $result.id -List @($CaseId)) {
      $main += $result
    } elseif (Test-VmBatchListed -Value $result.id -List @("C-001")) {
      $prerequisite += $result
    } else {
      return $null
    }
  }
  if ($main.Count -ne 1 -or $prerequisite.Count -gt 1 -or
      @($added | Where-Object { -not (Test-VmBatchListed -Value $_ -List @("C-001")) }).Count -ne 0 -or
      $prerequisite.Count -ne $added.Count) {
    return $null
  }

  $statuses = @($report.results | ForEach-Object { $_.status })
  $expectedExit = if ($statuses -ccontains "fail") { 1 } elseif ($statuses -ccontains "failing-skip") { 2 } else { 0 }
  if ($ExitCode -ne $expectedExit) { return $null }

  return [pscustomobject]@{
    Result = $main[0]
    Prerequisite = if ($prerequisite.Count -eq 1) { $prerequisite[0] } else { $null }
    PrerequisiteAdded = $added -ccontains "C-001"
  }
}

function Get-VmBatchDiagCheck {
  param(
    [AllowNull()]
    [AllowEmptyString()]
    $Text
  )

  $report = ConvertFrom-VmBatchOutputText -Text $Text
  if ($report.checks -isnot [array] -or @($report.checks).Count -eq 0) { return }
  $checks = @()
  $listed = @(Get-VmBatchDiagCheckId)
  foreach ($check in $report.checks) {
    # An unlisted check would stop the adapter (design 8.3), so it is found here.
    if (-not (Test-VmBatchListed -Value $check.id -List $listed) -or
        -not (Test-VmBatchPattern -Value $check.status -Pattern "[a-z_]{1,32}")) {
      return
    }
    $checks += @{ id = [string]$check.id; status = [string]$check.status }
  }
  return $checks
}

# The status, reason, and observations of one attempt (design 8.1 and 8.2).
#
# Observation: Completion (exited, guest-timeout, host-timeout, connection-lost,
# stopped-by-person), ExitCode, ReportText, DiagText, Artifacts.
# AfterCase: InputMethodIsAzooKey, ForeignOperationDetected, HostRestarted; $null
# when the guest could not be checked.
#
# Returns the data of the case-ended line without case_id and attempt.
function Resolve-VmBatchCaseResult {
  param(
    [Parameter(Mandatory = $true)]
    $Case,
    [Parameter(Mandatory = $true)]
    [string]$Target,
    [Parameter(Mandatory = $true)]
    $Observation,
    [AllowNull()]
    $AfterCase = $null
  )

  $data = @{ status = "error"; reason = "runner-output-missing"; artifacts = @() }
  $lostArtifact = $false
  foreach ($artifact in @($Observation.Artifacts | Where-Object { $null -ne $_ })) {
    if ((Test-VmBatchRelativePath -Path $artifact.path) -and
        (Test-VmBatchPattern -Value $artifact.format -Pattern "[a-z][a-z0-9_.-]{0,47}") -and
        (Test-VmBatchPattern -Value $artifact.sha256 -Pattern "[0-9a-f]{64}")) {
      $data.artifacts += @{
        path = [string]$artifact.path; format = [string]$artifact.format; sha256 = [string]$artifact.sha256
      }
    } else {
      $lostArtifact = $true
    }
  }
  if ($AfterCase.HostRestarted) { $data.observations = @{ host_restarted = $true } }

  if ($Observation.Completion -ceq "stopped-by-person") {
    $data.status = "interrupted"
    $data.reason = "stopped-by-person"
    return $data
  }
  # The result of a case during which something else operated the VM is not taken.
  if ($AfterCase.ForeignOperationDetected) {
    $data.reason = "foreign-operation-detected"
    return $data
  }
  switch -CaseSensitive ([string]$Observation.Completion) {
    "guest-timeout" { $data.status = "timeout"; $data.reason = "case-time-limit"; return $data }
    "host-timeout" { $data.status = "timeout"; $data.reason = "guest-not-responding"; return $data }
    "connection-lost" { $data.reason = "guest-connection-lost"; return $data }
    "exited" {}
    default { throw "Unknown completion of a case: $($Observation.Completion)" }
  }

  $exitCode = $Observation.ExitCode
  if ($Case.Kind -ceq "diag") {
    $checks = @(Get-VmBatchDiagCheck -Text $Observation.DiagText)
    if ($checks.Count -eq 0) {
      if (([string]$Observation.DiagText).Trim()) { $data.reason = "runner-report-mismatch" }
    } elseif ($data.artifacts.Count -ne 0 -and -not $lostArtifact) {
      $data.status = "completed"
      $data.reason = $null
      $data.diag_checks = $checks
      if ($AfterCase.ForeignOperationDetected -ne $false) {
        $data.status = "unobservable"
        $data.reason = "precondition-not-met"
      }
    }
    return $data
  }

  if ($null -eq $exitCode) {
    $data.reason = "runner-crashed"
    return $data
  }
  if ($exitCode -eq 64 -or $exitCode -eq 70) {
    $data.reason = "runner-exit-error"
    return $data
  }
  if (@(0, 1, 2) -notcontains $exitCode) {
    $data.reason = "runner-crashed"
    return $data
  }
  if (-not ([string]$Observation.ReportText).Trim()) { return $data }

  $reportId = if ($Case.Kind -ceq "scenario") { "scenario" } else { $Case.Id }
  $report = Get-VmBatchCompatReport -Text $Observation.ReportText -CaseId $reportId `
    -Target $Target -ExitCode $exitCode
  if ($null -eq $report) {
    $data.reason = "runner-report-mismatch"
    return $data
  }
  if ($data.artifacts.Count -eq 0 -or $lostArtifact) { return $data }

  $result = $report.Result
  $data.report_schema_version = 1
  $data.runner_status = [string]$result.status
  $data.reason = ConvertTo-VmBatchReasonWord -Reason $result.reason_code
  if (-not $data.observations) { $data.observations = @{} }
  if (Test-VmBatchInteger -Value $result.duration_ms) { $data.observations.duration_ms = [long]$result.duration_ms }
  if ($Case.Kind -ceq "scenario") {
    foreach ($name in @("actual_code_points", "expected_code_points")) {
      $data.observations[$name] = if (Test-VmBatchInteger -Value $result.$name) { [long]$result.$name } else { $null }
    }
  }
  if ($report.Prerequisite) {
    $data.prerequisite = @{
      status = [string]$report.Prerequisite.status
      reason = ConvertTo-VmBatchReasonWord -Reason $report.Prerequisite.reason_code
    }
  }

  if ($result.status -ceq "failing-skip") {
    $data.status = if ($data.reason -ceq "baseline-case-excluded") { "blocked" } else { "unobservable" }
    return $data
  }
  $data.status = [string]$result.status

  # Design 8.1, in the order of its table.
  $requiresBaseline = $false
  if ($Case.Kind -ceq "compat" -and $Case.Id -cne "C-001") {
    $requiresBaseline = (Get-VmBatchCompatCase)[$Case.Id].RequiresBaseline -or $report.PrerequisiteAdded
  }
  $downgrade = $null
  # Only a read back that answered says that the input method changed; one that
  # could not be made is a check that did not pass (design 8.2).
  $inputMethod = $AfterCase.InputMethodIsAzooKey
  if ($inputMethod -is [bool] -and -not $inputMethod) {
    $downgrade = "input-method-changed"
  } elseif ($inputMethod -ne $true -or $AfterCase.ForeignOperationDetected -ne $false) {
    $downgrade = "precondition-not-met"
  } elseif ($requiresBaseline -and $report.Prerequisite.status -cne "pass") {
    $downgrade = "prerequisite-not-passed"
  } elseif ($Case.Kind -ceq "scenario" -and $data.status -ceq "pass") {
    $events = @($result.tip_events)
    $missing = @($Case.TipEvents | Where-Object { $events -cnotcontains $_ })
    if ($events.Count -eq 0 -or $missing.Count -ne 0) { $downgrade = "tsf-path-not-observed" }
  }
  if ($downgrade) {
    $data.status = "unobservable"
    $data.reason = $downgrade
  }
  return $data
}

# The state of every planned case as the journal shows it. A case keeps the state
# of its last attempt; a start without an end is an error, never a result.
function Get-VmBatchCaseState {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [object[]]$Events,
    [Parameter(Mandatory = $true)]
    $Plan
  )

  $states = [ordered]@{}
  foreach ($case in $Plan.Cases) {
    $states[$case.Id] = [pscustomobject]@{
      CaseId = $case.Id; Kind = $case.Kind; Started = 0; Attempts = 0
      Status = $null; Reason = $null; Open = $false
    }
  }
  foreach ($entry in $Events) {
    if (@("case-started", "case-ended", "case-not-started") -cnotcontains $entry.event) { continue }
    $state = $states[[string]$entry.data.case_id]
    if (-not $state) { throw "The journal names a case that is not in the plan." }
    # A result that the batch never writes for this kind would count as finished.
    $unfit = switch -CaseSensitive ($state.Kind) {
      "human" { $entry.event -cne "case-not-started" }
      "diag" { @("pass", "fail") -ccontains $entry.data.status }
      default { $entry.data.status -ceq "completed" }
    }
    if ($unfit) { throw "The journal has a line that does not fit the kind of the case." }
    switch -CaseSensitive ($entry.event) {
      "case-started" {
        $state.Started++
        $state.Open = $true
      }
      "case-ended" {
        $state.Open = $false
        # baseline-case-excluded: compat_test did not run the case, so it is no attempt.
        if ($entry.data.status -cne "blocked") {
          $state.Attempts++
          $state.Status = $entry.data.status
          $state.Reason = $entry.data.reason
        } elseif ($state.Attempts -eq 0) {
          $state.Status = "blocked"
          $state.Reason = $entry.data.reason
        }
      }
      "case-not-started" {
        if ($state.Attempts -eq 0) {
          $state.Status = $entry.data.status
          $state.Reason = $entry.data.reason
        }
      }
    }
  }
  foreach ($state in $states.Values) {
    if ($state.Open) {
      $state.Attempts++
      $state.Status = "error"
      $state.Reason = "case-end-not-recorded"
    }
  }
  return $states
}

# The table of design 7.3: whether a resume runs the case again.
function Test-VmBatchCaseRunsOnResume {
  param(
    [Parameter(Mandatory = $true)]
    $State
  )

  if ($State.Kind -ceq "human") { return $false }
  return @("pass", "fail", "completed") -cnotcontains $State.Status
}

# Returns why a journal that can be judged does not belong to this run and VM, as
# a resume failure, or nothing.
function Test-VmBatchJournalOwner {
  param(
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  if (-not $Journal.Decidable) { return }
  if (-not [string]::Equals([string]$Journal.Header.run_id, $RunId, [System.StringComparison]::Ordinal)) {
    return [pscustomobject]@{ Condition = 1; Message = "the journal belongs to another run" }
  }
  if (-not [string]::Equals([string]$Journal.Header.vm_id, $VMId, [System.StringComparison]::OrdinalIgnoreCase)) {
    return [pscustomobject]@{ Condition = 2; Message = "the journal belongs to another VM" }
  }
}

# Conditions of design 7.3 that are decided from what is already at hand: 1 to 4,
# 6, and the recorded part of 5. Anything that is missing refuses the resume.
# Stage is the stage of the active-run record before the resume (design 5.2).
function Test-VmBatchResumeRecord {
  param(
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    $Plan,
    [AllowNull()][string]$VMId,
    [AllowNull()][string]$CheckpointId,
    [AllowNull()][string]$PackageSha256,
    [AllowNull()][string]$Commit,
    [AllowNull()]$Stamp,
    [AllowNull()]$Stage,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory
  )

  $failures = @()
  function Get-ResumeFailure {
    param([int]$Condition, [string]$Message)
    return [pscustomobject]@{ Condition = $Condition; Message = $Message }
  }

  if (-not $Journal.Decidable) {
    return @(Get-ResumeFailure 1 "the journal cannot be judged: $($Journal.Problem)")
  }
  if ($Journal.Closed) {
    return @(Get-ResumeFailure 1 "the run is already closed")
  }

  $header = $Journal.Header
  $pairs = @(
    @("VM ID", $VMId, $header.vm_id),
    @("checkpoint ID", $CheckpointId, $header.checkpoint_id),
    @("zip SHA-256", $PackageSha256, $header.zip_sha256),
    @("commit", $Commit, $header.commit),
    @("plan SHA-256", $Plan.Sha256, $header.plan_sha256))
  foreach ($pair in $pairs) {
    if (-not $pair[1] -or
        -not [string]::Equals([string]$pair[1], [string]$pair[2], [System.StringComparison]::OrdinalIgnoreCase)) {
      $failures += Get-ResumeFailure 2 "the $($pair[0]) differs from the one the run started with"
    }
  }
  # The remaining conditions read the journal through the plan.
  if ($failures.Count -ne 0) { return $failures }

  $lastStart = @($Journal.Events | Where-Object { $_.event -ceq "case-started" }) | Select-Object -Last 1
  if (-not $lastStart) {
    $lastStart = @($Journal.Events | Where-Object { $_.event -ceq "stamp-placed" }) | Select-Object -Last 1
  }
  if (-not $lastStart -or -not $Stamp -or
      -not (Test-VmBatchListed -Value $Stamp.RunId -List @($header.run_id)) -or
      -not (Test-VmBatchListed -Value $Stamp.Nonce -List @($header.stamp_nonce)) -or
      $Stamp.Serial -ne $lastStart.seq) {
    $failures += Get-ResumeFailure 3 "the stamp in the guest is missing or does not match the journal"
  }

  foreach ($step in 1..7) {
    $outcomes = @($Journal.Events |
        Where-Object { $_.event -ceq "step-ended" -and $_.data.step -eq $step } |
        ForEach-Object { $_.data.outcome })
    # Step 4 sets up the TIP log and is skipped only for a plan without a scenario.
    $done = $outcomes -ccontains "ok" -or
      ($step -eq 4 -and -not $Plan.HasScenario -and $outcomes -ccontains "skipped")
    if (-not $done) {
      $failures += Get-ResumeFailure 4 "the guest preparation was not recorded to its end"
      break
    }
  }

  if (@($Journal.Events | Where-Object { $_.event -ceq "foreign-operation" }).Count -ne 0) {
    $failures += Get-ResumeFailure 5 "an operation from outside the batch is recorded"
  }

  try {
    $states = Get-VmBatchCaseState -Events $Journal.Events -Plan $Plan
  } catch {
    return @($failures) + @(Get-ResumeFailure 1 $_.Exception.Message)
  }
  # A finished case is one that will not run again, so its artifacts must be there.
  $missing = $false
  foreach ($state in $states.Values) {
    if (@("pass", "fail", "completed") -cnotcontains $state.Status) { continue }
    $count = 0
    foreach ($entry in $Journal.Events) {
      if ($entry.event -cne "case-ended" -or $entry.data.case_id -cne $state.CaseId) { continue }
      $directory = Join-Path (Join-Path $ResultsDirectory $state.CaseId) "attempt-$($entry.data.attempt)"
      # @($null).Count is 1, so a line without artifacts is filtered out.
      foreach ($artifact in @($entry.data.artifacts | Where-Object { $null -ne $_ })) {
        $count++
        $file = Join-Path $directory $artifact.path
        if (-not (Test-Path -LiteralPath $file -PathType Leaf) -or
            (Get-VmBatchSha256 -Bytes ([System.IO.File]::ReadAllBytes($file))) -cne $artifact.sha256) {
          $missing = $true
        }
      }
    }
    if ($count -eq 0) { $missing = $true }
  }
  if ($missing) {
    $failures += Get-ResumeFailure 6 "an artifact of a finished case is missing or has a different SHA-256"
  }

  # Design 6 and 7.3: only a running or a waiting run is resumed. A started
  # restore can only be finished, and a stage that cannot be confirmed refuses.
  if (-not (Test-VmBatchListed -Value $Stage -List @("running", "awaiting_human"))) {
    $failures += Get-ResumeFailure 0 "the stage of the run does not allow a resume"
  }

  # Design 6: a run that waits for a person is resumed only when a case is left.
  # A resume would otherwise change the guest under the person's hands. The stage
  # of the record says whether it waits, because the process can stop between the
  # journal line and the rewrite of the stage.
  $waiting = Test-VmBatchListed -Value $Stage -List @("awaiting_human")
  if ($waiting -and @($states.Values | Where-Object { Test-VmBatchCaseRunsOnResume -State $_ }).Count -eq 0) {
    $failures += Get-ResumeFailure 0 "the run waits for a person and no case is left to run"
  }
  return $failures
}

# Conditions 5 (detection) and 7 of design 7.3, from the results of the guest
# checks. $null means that the guest could not be checked.
function Test-VmBatchResumeGuest {
  param(
    [AllowNull()]$OwnRunSettled,
    [AllowNull()]$ForeignOperationDetected
  )

  if ($ForeignOperationDetected -isnot [bool] -or $ForeignOperationDetected) {
    [pscustomobject]@{ Condition = 5; Message = "an operation from outside the batch was found, or could not be ruled out" }
  }
  if ($OwnRunSettled -isnot [bool] -or -not $OwnRunSettled) {
    [pscustomobject]@{ Condition = 7; Message = "a process or task of this run may still be running in the guest" }
  }
}

# The lines that close the cases of a run that is restored (design 6.2).
function Get-VmBatchCloseEvent {
  param(
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    $Plan
  )

  $stopped = @($Journal.Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count -ne 0
  foreach ($state in (Get-VmBatchCaseState -Events $Journal.Events -Plan $Plan).Values) {
    if ($state.Open) {
      [pscustomobject]@{
        Name = "case-ended"
        Data = @{ case_id = $state.CaseId; attempt = $state.Started; status = "error"; reason = "case-end-not-recorded" }
      }
    } elseif ($null -eq $state.Status) {
      $reason = if ($state.Kind -ceq "human") {
        "human-check-required"
      } elseif ($stopped) {
        "run-interrupted"
      } else {
        "run-closed-before-case"
      }
      [pscustomobject]@{
        Name = "case-not-started"
        Data = @{ case_id = $state.CaseId; status = "not_run"; reason = $reason }
      }
    }
  }
}
