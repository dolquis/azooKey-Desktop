#requires -Version 5.1

# The parameters of the runner below are read by the functions that it defines.
[Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
param()

# A stop by a person ends a pipeline without running catch, so each test runs the
# runner in a PowerShell instance of its own and stops that. The operations are
# plain functions there, because a mock does not reach another runspace.
Describe "VM batch runner stopped by a person (vm-batch-runner-design.md 4.5)" {
  BeforeAll {
    $script:repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    $script:fixtures = Join-Path $PSScriptRoot "fixtures"
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    . (Join-Path $fixtures "vm-batch-synthetic.ps1")

    # StopAt names the operation that waits until the run is stopped, and FailAt
    # the one that fails; a number after the name is the how-many-th call. The
    # names must differ from the variables of the runner, which the functions
    # below would otherwise see.
    $script:runner = {
      param($Root, $RepoRoot, $Fixtures, $Test)

      $StopAt = $Test.StopAt
      $FailAt = $Test.FailAt

      . (Join-Path $RepoRoot "scripts\vm-batch-runner.ps1")
      . (Join-Path $Fixtures "vm-host-stubs.ps1")
      . (Join-Path $Fixtures "vm-batch-synthetic.ps1")

      function Get-VmBatchStateRoot { Join-Path $Root "host-state" }
      function Invoke-TestPoint {
        param($Point)
        if ($FailAt -ceq $Point) { throw "the operation failed at $Point" }
        if ($StopAt -ceq $Point -and -not (Test-Path -LiteralPath (Join-Path $Root "blocked"))) {
          Set-Content -LiteralPath (Join-Path $Root "blocked") -Value $Point
          Start-Sleep -Seconds 120
        }
      }
      $calls = @{}
      function Get-TestPointName {
        param($Name)
        $calls[$Name] = 1 + $calls[$Name]
        return "$Name-$($calls[$Name])"
      }
      function Read-TestStage {
        $path = Join-Path $Root "stage"
        if (Test-Path -LiteralPath $path) { return [string](Get-Content -LiteralPath $path) }
      }
      function Invoke-VmBatchPermissionCheck { [pscustomobject]@{ Ok = $true; Message = "" } }
      function Enter-VmBatchExclusion {
        Invoke-TestPoint "lock"
        [pscustomobject]@{ Ok = -not $Test.Refused; Message = "busy"; Stage = Read-TestStage }
      }
      function Exit-VmBatchExclusion { Set-Content -LiteralPath (Join-Path $Root "released") -Value "" }
      function Test-VmBatchArtifact {
        [pscustomobject]@{ Ok = $true; Message = ""; Commit = $VmBatchSyntheticCommit }
      }
      function Get-VmBatchCheckpointState {
        [pscustomobject]@{
          Ok = $true; Message = ""; CheckpointId = $VmBatchSyntheticCheckpointId
          CheckpointIdsAtStart = @($VmBatchSyntheticCheckpointId)
        }
      }
      function Test-VmBatchGuestState { [pscustomobject]@{ Ok = $true; Message = "" } }
      function Write-VmBatchActiveRun {
        param([string]$Stage)
        Set-Content -LiteralPath (Join-Path $Root "stage") -Value $Stage
      }
      function Write-VmBatchActiveRunStage {
        param([string]$Stage)
        Invoke-TestPoint "before-stage-$Stage"
        Set-Content -LiteralPath (Join-Path $Root "stage") -Value $Stage
        Invoke-TestPoint "stage-$Stage"
      }
      function Get-VmBatchOwnActiveRun { [pscustomobject]@{ stage = Read-TestStage } }
      function Write-VmBatchGuestStamp {
        param([string]$RunId, [string]$Nonce, [long]$Serial)
        Invoke-TestPoint (Get-TestPointName "stamp")
        Set-Content -LiteralPath (Join-Path $Root "stamp") -Value "$RunId $Nonce $Serial"
      }
      function Get-VmBatchGuestStamp {
        $parts = ([string](Get-Content -LiteralPath (Join-Path $Root "stamp"))) -split " "
        [pscustomobject]@{ RunId = $parts[0]; Nonce = $parts[1]; Serial = [long]$parts[2] }
      }
      function Invoke-VmBatchPreparationStep {
        param([int]$Step)
        Invoke-TestPoint "step-$Step"
        [pscustomobject]@{ Ok = $true; Skipped = $false; Message = ""; Record = $null }
      }
      function Test-VmBatchPrecondition {
        [pscustomobject]@{ Ok = $true; InputMethodIsAzooKey = $true; Message = "" }
      }
      function Enable-VmBatchInputMethod {}
      function Test-VmBatchBeforeCase {
        Invoke-TestPoint (Get-TestPointName "before")
        [pscustomobject]@{ ForeignOperationDetected = $false }
      }
      function Get-VmBatchTargetProcessCount { return 0 }
      function Invoke-VmBatchCase {
        param($Case, $OutputDirectory)
        Add-Content -LiteralPath (Join-Path $Root "ran") -Value $Case.Id
        Invoke-TestPoint "case-$($Case.Id)"
        if ($Test.Pass -cne $Case.Id) {
          return [pscustomobject]@{
            Completion = "exited"; ExitCode = 70; ReportText = ""; DiagText = ""; Artifacts = @()
          }
        }
        $report = Get-VmBatchSyntheticReport -CaseId $Case.Id -Prerequisite "pass"
        $file = Join-Path $OutputDirectory "report.json"
        [System.IO.File]::WriteAllText($file, $report)
        [pscustomobject]@{
          Completion = "exited"; ExitCode = 0; ReportText = $report; DiagText = ""
          Artifacts = @(@{
              path = "report.json"; format = "compat_report"
              sha256 = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
            })
        }
      }
      function Test-VmBatchAfterCase {
        [pscustomobject]@{
          InputMethodIsAzooKey = $true; PreconditionsMet = -not $Test.Unmet
          ForeignOperationDetected = $false; HostRestarted = $false
        }
      }
      function Test-VmBatchRecovery { return $true }
      function Wait-VmBatchOwnRunProcess {
        Invoke-TestPoint "wait"
        [pscustomobject]@{ Settled = $true; ForeignOperationDetected = [bool]$Test.Foreign }
      }
      function Find-VmBatchForeignOperation { return $false }
      function Export-VmBatchEvidence {
        Invoke-TestPoint "export"
        [pscustomobject]@{ Ok = $true; Message = "" }
      }
      # What the host had recorded when the guest was touched again.
      function Stop-VmBatchOwnRunProcess {
        [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "",
          Justification = "A stub that changes only the test directory.")]
        param()

        $run = @(Get-ChildItem -LiteralPath (Join-Path $Root "runs") -Directory)[0].FullName
        $last = (Read-VmBatchJournal -RunDirectory $run).Events | Where-Object { $_.event -ceq "run-stopped-by-person" }
        Set-Content -LiteralPath (Join-Path $Root "stopped") -Value "$(@($last).Count) $(Read-TestStage)"
        return $Test.StopOwn
      }

      function Restore-VmBatchCheckpoint {
        Invoke-TestPoint "restore"
        [pscustomobject]@{ Ok = $true; Closable = $true; Cleanup = "done"; Message = "" }
      }
      # The refusal of a resume is the first outcome that is asked for.
      if ($StopAt -ceq "refused") {
        function Get-VmBatchOutcome { Invoke-TestPoint "refused" }
      }

      if ($FailAt -ceq "stop-handling") {
        function Complete-VmBatchPersonStop { throw "the handling of the stop failed" }
      }

      $credential = New-Object System.Management.Automation.PSCredential(
        "tester", (New-Object System.Security.SecureString))
      $startInput = Assert-VmBatchStartInput -VMName "verify-vm" -VMId $VmBatchSyntheticVMId `
        -PackagePath (Join-Path $Root "verify.zip") -PackageSha256 $VmBatchSyntheticSha `
        -CheckpointName "pre-run" -PlanPath (Join-Path $Root "plan.json") -Credential $credential
      $arguments = @{ RunsRoot = Join-Path $Root "runs"; ResultsDirectory = Join-Path $Root "results" }
      if ($Test.Restore) {
        Invoke-VmBatchRestore -VMName "verify-vm" -VMId $VmBatchSyntheticVMId -RunId $Test.RunId @arguments
      } elseif ($Test.RunId) {
        $startInput.RunId = $Test.RunId
        Invoke-VmBatchResume -StartInput $startInput @arguments
      } else {
        Invoke-VmBatchStart -StartInput $startInput @arguments
      }
    }

    function Get-StopRoot {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      Write-VmBatchSyntheticPlan -Path (Join-Path $root "plan.json") -Case @("C-002", "C-003", "human.feel") | Out-Null
      return $root
    }

    # Runs the runner until it ends, or stops it where Block says. Returns the
    # warnings.
    function Invoke-StopRunner {
      param(
        [string]$Root, [string]$Block = "", [string]$Throw = "", [string]$RunId = "", [bool]$StopOwn = $true,
        [string]$Pass = "", [switch]$Restore, [switch]$Foreign, [switch]$Unmet, [switch]$Refused
      )

      Remove-Item -LiteralPath (Join-Path $Root "blocked"), (Join-Path $Root "stopped"), (Join-Path $Root "released"),
        (Join-Path $Root "ran") -ErrorAction SilentlyContinue
      $test = @{
        StopAt = $Block; FailAt = $Throw; RunId = $RunId; StopOwn = $StopOwn; Pass = $Pass
        Restore = [bool]$Restore; Foreign = [bool]$Foreign; Unmet = [bool]$Unmet; Refused = [bool]$Refused
      }
      $shell = [powershell]::Create()
      try {
        $null = $shell.AddScript($script:runner.ToString())
        foreach ($value in @($Root, $script:repoRoot, $script:fixtures, $test)) {
          $null = $shell.AddArgument($value)
        }
        $running = $shell.BeginInvoke()
        $marker = Join-Path $Root "blocked"
        $deadline = [DateTime]::UtcNow.AddSeconds(90)
        while (-not $running.IsCompleted -and -not (Test-Path -LiteralPath $marker) -and
            [DateTime]::UtcNow -lt $deadline) {
          Start-Sleep -Milliseconds 100
        }
        if ($Block) {
          if (-not (Test-Path -LiteralPath $marker)) { throw "The run did not reach $Block. $($shell.Streams.Error)" }
          $shell.Stop()
        } else {
          try { $null = $shell.EndInvoke($running) } catch { if (-not $Throw) { throw } }
        }
        return @($shell.Streams.Warning | ForEach-Object { $_.Message })
      } finally {
        $shell.Dispose()
      }
    }

    function Get-StopRunDirectory {
      param([string]$Root)
      return @(Get-ChildItem -LiteralPath (Join-Path $Root "runs") -Directory)[0].FullName
    }

    function Get-StopJournal {
      param([string]$Root)
      return Read-VmBatchJournal -RunDirectory (Get-StopRunDirectory -Root $Root)
    }

    function Get-StopSummary {
      param([string]$Root)
      $plan = Read-VmBatchPlan -Path (Join-Path $Root "plan.json")
      $states = Get-VmBatchCaseState -Events (Get-StopJournal -Root $Root).Events -Plan $plan
      return (@($states.Values) | ForEach-Object {
          "$($_.CaseId) $($_.Status) $($_.Reason) $($_.Attempts)" -replace "\s+", " "
        }) -join "; "
    }

    function Get-StopFile {
      param([string]$Root, [string]$Name)
      $path = Join-Path $Root $Name
      if (Test-Path -LiteralPath $path) { return [string](Get-Content -LiteralPath $path) }
      return ""
    }
  }

  It "records the case that ran as interrupted, then waits for a person, then stops what it started" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Block "case-C-003" | Out-Null

    $journal = Get-StopJournal -Root $root
    $journal.Decidable | Should -BeTrue
    Get-StopSummary -Root $root | Should -Be (
      "C-002 error runner-exit-error 1; C-003 interrupted stopped-by-person 1; human.feel not_run human-check-required 0")
    @($journal.Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 1
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
    # The records and the stage were written before the guest was touched.
    Get-StopFile -Root $root -Name "stopped" | Should -Be "1 awaiting_human"
  }

  It "records the cases that did not start as not run, also during the preparation" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Block "step-3" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 not_run run-interrupted 0; C-003 not_run run-interrupted 0; human.feel not_run human-check-required 0")
    @((Get-StopJournal -Root $root).Events | Where-Object { $_.event -ceq "case-ended" }).Count | Should -Be 0
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
    Get-StopFile -Root $root -Name "stopped" | Should -Be "1 awaiting_human"
  }

  It "says that the guest may go on typing when it cannot stop what it started" {
    $root = Get-StopRoot

    $warnings = Invoke-StopRunner -Root $root -Block "case-C-002" -StopOwn $false

    @($warnings | Where-Object { $_ -like "*go on typing until the time limit*" }).Count | Should -Be 1
  }

  It "changes nothing when a resume is stopped while it is judged" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Throw "case-C-003" | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)
    $before = @(Get-ChildItem -LiteralPath (Get-StopRunDirectory -Root $root) |
        ForEach-Object { "$($_.Name)=$($_.Length)" }) -join ","

    Invoke-StopRunner -Root $root -RunId $runId -Block "wait" | Out-Null

    @(Get-ChildItem -LiteralPath (Get-StopRunDirectory -Root $root) |
        ForEach-Object { "$($_.Name)=$($_.Length)" }) -join "," | Should -Be $before
    Get-StopFile -Root $root -Name "stage" | Should -Be "running"
    Get-StopFile -Root $root -Name "stopped" | Should -Be ""
  }

  It "does not take the open case of an earlier process as stopped by this person" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Throw "case-C-002" | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Block "stage-running" | Out-Null

    $journal = Get-StopJournal -Root $root
    $journal.Decidable | Should -BeTrue
    @($journal.Events | Where-Object { $_.event -ceq "case-ended" }).Count | Should -Be 0
    Get-StopSummary -Root $root | Should -Be (
      "C-002 error case-end-not-recorded 1; C-003 not_run run-interrupted 0; human.feel not_run human-check-required 0")
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  It "releases the lock also when the handling of the stop fails" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Block "case-C-002" -Throw "stop-handling" | Out-Null

    Test-Path -LiteralPath (Join-Path $root "released") | Should -BeTrue
  }

  It "records no stop for a run that was already handed over" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Block "before-stage-awaiting_human" | Out-Null

    $journal = Get-StopJournal -Root $root
    @($journal.Events | Where-Object { $_.event -ceq "awaiting-human" }).Count | Should -Be 1
    @($journal.Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 0
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  It "does not close the session of a guest when a person stops" {
    $root = Get-StopRoot
    $shell = [powershell]::Create()
    try {
      $null = $shell.AddScript({
          param($Root, $RepoRoot)
          . (Join-Path $RepoRoot "scripts\vm-batch-operations.ps1")
          function Open-VmVerifySessionGuestSession { [pscustomobject]@{ State = "Opened" } }
          function Close-VmVerifySessionGuestSession { Set-Content -LiteralPath (Join-Path $Root "closed") -Value "" }
          $startInput = [pscustomobject]@{ VMName = "verify-vm"; Credential = $null }
          Invoke-VmBatchWithSession -StartInput $startInput -Action {
            Set-Content -LiteralPath (Join-Path $Root "blocked") -Value "action"
            Start-Sleep -Seconds 120
          }
        }.ToString()).AddArgument($root).AddArgument($script:repoRoot)
      $running = $shell.BeginInvoke()
      $deadline = [DateTime]::UtcNow.AddSeconds(90)
      while (-not $running.IsCompleted -and -not (Test-Path -LiteralPath (Join-Path $root "blocked")) -and
          [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 100
      }
      Test-Path -LiteralPath (Join-Path $root "blocked") | Should -BeTrue
      $shell.Stop()
    } finally {
      $shell.Dispose()
    }

    Test-Path -LiteralPath (Join-Path $root "closed") | Should -BeFalse
  }

  It "records no interrupted case when the stop comes between two cases" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Block "before-2" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 error runner-exit-error 1; C-003 not_run run-interrupted 0; human.feel not_run human-check-required 0")
    $events = (Get-StopJournal -Root $root).Events
    @($events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 1
    @($events | Where-Object { $_.event -ceq "case-ended" }).Count | Should -Be 1
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  It "records the case as interrupted when the stop comes before its stamp" {
    $root = Get-StopRoot

    # The first stamp is that of the preparation, the third that of C-003.
    Invoke-StopRunner -Root $root -Block "stamp-3" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 error runner-exit-error 1; C-003 interrupted stopped-by-person 1; human.feel not_run human-check-required 0")
    Get-StopFile -Root $root -Name "ran" | Should -Be "C-002"
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  It "leaves a run restoring when a person stops the restore" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Restore -Block "restore" | Out-Null

    $journal = Get-StopJournal -Root $root
    $journal.Closed | Should -BeFalse
    @($journal.Events | Where-Object { $_.event -ceq "restore-started" }).Count | Should -Be 1
    @($journal.Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 0
    Get-StopFile -Root $root -Name "stage" | Should -Be "restoring"
    Get-StopFile -Root $root -Name "stopped" | Should -Be ""
    Test-Path -LiteralPath (Join-Path $root "released") | Should -BeTrue
  }

  It "skips the finished cases and runs the rest when a stopped run is resumed" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Block "case-C-003" -Pass "C-002" | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId | Out-Null

    Get-StopFile -Root $root -Name "ran" | Should -Be "C-003"
    Get-StopSummary -Root $root | Should -Be (
      "C-002 pass expected-commit-observed 1; C-003 error runner-exit-error 2; " +
      "human.feel not_run human-check-required 0")
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  It "keeps the record of an operation from outside that a resume saw before it was stopped" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Throw "case-C-003" | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Foreign -Block "refused" | Out-Null

    $events = (Get-StopJournal -Root $root).Events
    @($events | Where-Object { $_.event -ceq "foreign-operation" }).Count | Should -Be 1
    @($events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 0
    Get-StopFile -Root $root -Name "stage" | Should -Be "running"
    Get-StopFile -Root $root -Name "stopped" | Should -Be ""
  }

  It "ends the open case of an earlier process as an error when another case is stopped" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Throw "case-C-003" | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Block "case-C-002" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 interrupted stopped-by-person 2; C-003 error case-end-not-recorded 1; " +
      "human.feel not_run human-check-required 0")
    Get-StopFile -Root $root -Name "stage" | Should -Be "awaiting_human"
  }

  # C-003 was blocked by the process that left the run, and this one was to run it.
  It "records a case that was blocked before as not run when a resume is stopped" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root -Unmet | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)
    Get-StopSummary -Root $root | Should -BeLike "*C-003 blocked precondition-not-met 0*"

    Invoke-StopRunner -Root $root -RunId $runId -Block "case-C-002" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 interrupted stopped-by-person 2; C-003 not_run run-interrupted 0; " +
      "human.feel not_run human-check-required 0")
  }

  It "keeps the reason of a case that this process blocked before the stop" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Unmet -Block "export" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 error runner-exit-error 1; C-003 blocked precondition-not-met 0; " +
      "human.feel not_run human-check-required 0")
  }

  # The resume runs C-002 again and is stopped before it reaches C-003, whose
  # result stays that of its own try.
  It "keeps the result of a tried case that a stopped resume did not reach" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Block "case-C-002" | Out-Null

    Get-StopSummary -Root $root | Should -Be (
      "C-002 interrupted stopped-by-person 2; C-003 error runner-exit-error 1; " +
      "human.feel not_run human-check-required 0")
  }

  # The journal already has an awaiting-human line, which belongs to the earlier
  # process and must not count for this stop.
  It "records the stop of a resume of a run that has waited for a person" {
    $root = Get-StopRoot
    Invoke-StopRunner -Root $root | Out-Null
    $runId = Split-Path -Leaf (Get-StopRunDirectory -Root $root)

    Invoke-StopRunner -Root $root -RunId $runId -Block "case-C-003" | Out-Null

    $events = (Get-StopJournal -Root $root).Events
    @($events | Where-Object { $_.event -ceq "awaiting-human" }).Count | Should -Be 1
    @($events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count | Should -Be 1
    Get-StopSummary -Root $root | Should -BeLike "*C-003 interrupted stopped-by-person 2*"
    Get-StopFile -Root $root -Name "stopped" | Should -Be "1 awaiting_human"
  }

  It "releases the lock when the stop comes while it is being taken" {
    foreach ($operation in @("start", "resume", "restore")) {
      $root = Get-StopRoot
      $arguments = @{ Root = $root; Block = "lock" }
      if ($operation -ne "start") { $arguments.RunId = "vm-20260101-0000abcd" }

      Invoke-StopRunner @arguments -Restore:($operation -eq "restore") | Out-Null

      "$operation $(Test-Path -LiteralPath (Join-Path $root 'released'))" | Should -Be "$operation True"
    }
  }

  It "releases no lock that it was refused" {
    foreach ($operation in @("start", "resume", "restore")) {
      $root = Get-StopRoot
      $arguments = @{ Root = $root; Refused = $true }
      if ($operation -ne "start") { $arguments.RunId = "vm-20260101-0000abcd" }

      Invoke-StopRunner @arguments -Restore:($operation -eq "restore") | Out-Null

      "$operation $(Test-Path -LiteralPath (Join-Path $root 'released'))" | Should -Be "$operation False"
    }
  }

  It "leaves the run running when it ends by an error" {
    $root = Get-StopRoot

    Invoke-StopRunner -Root $root -Throw "case-C-002" | Out-Null

    Get-StopFile -Root $root -Name "stage" | Should -Be "running"
    Get-StopFile -Root $root -Name "stopped" | Should -Be ""
    @((Get-StopJournal -Root $root).Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count |
      Should -Be 0
  }
}
