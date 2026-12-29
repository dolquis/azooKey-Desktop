Describe "VM batch runner dry run (vm-batch-runner-design.md 4.1 and 9.2)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-host-stubs.ps1")
    Mock Get-VmBatchStateRoot { Join-Path $TestDrive "host-state" }
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    # The operations that change the VM, the guest, or the records of the host.
    function Get-MutatingOperation {
      return @(
        "Write-VmBatchActiveRun", "Write-VmBatchActiveRunStage", "Clear-VmBatchActiveRun",
        "Write-VmBatchGuestStamp", "Invoke-VmBatchPreparationStep", "Invoke-VmBatchCase",
        "Enable-VmBatchInputMethod", "Restore-VmBatchCheckpoint")
    }

    # A synthetic VM: what each operation answers, and which of them were called.
    function Get-SyntheticWorld {
      return @{
        Log = New-Object System.Collections.Generic.List[string]
        BaselineSeen = @()
        Refuse = ""
        Step = @{}
        Precondition = $true
        InputMethod = $true
        Before = @{}
        TargetCount = 0
        Crash = ""
        # Case ID to a list of observation changes, one per attempt.
        Observation = @{}
        After = @{}
        Recovery = $true
        Settled = $true
        ForeignWhileSettling = $false
        ForeignFound = $false
        Restore = @{ Ok = $true; Closable = $true; Cleanup = "done" }
        Evidence = $true
        Record = @{}
        TimeLimit = $null
        Stamp = $null
        Stage = $null
      }
    }

    function Add-Call {
      param([string]$Name)
      $script:world.Log.Add($Name)
    }

    function Get-CallCount {
      param([string]$Name)
      return @($script:world.Log | Where-Object { $_ -ceq $Name -or $_ -like "$Name *" }).Count
    }

    function Register-SyntheticOperation {
      Mock Invoke-VmBatchPermissionCheck {
        Add-Call "Invoke-VmBatchPermissionCheck"
        [pscustomobject]@{ Ok = $script:world.Refuse -ne "permission"; Message = "refused" }
      }
      Mock Enter-VmBatchExclusion {
        Add-Call "Enter-VmBatchExclusion"
        [pscustomobject]@{
          Ok = $script:world.Refuse -ne "exclusion"; Message = "refused"; Stage = $script:world.Stage
        }
      }
      Mock Exit-VmBatchExclusion { Add-Call "Exit-VmBatchExclusion" }
      Mock Test-VmBatchArtifact {
        Add-Call "Test-VmBatchArtifact"
        [pscustomobject]@{
          Ok = $script:world.Refuse -ne "artifact"; Message = "refused"; Commit = $VmBatchSyntheticCommit
        }
      }
      Mock Get-VmBatchCheckpointState {
        Add-Call "Get-VmBatchCheckpointState"
        [pscustomobject]@{
          Ok = $script:world.Refuse -ne "checkpoint"; Message = "refused"
          CheckpointId = $VmBatchSyntheticCheckpointId.ToUpperInvariant()
          CheckpointIdsAtStart = @($VmBatchSyntheticCheckpointId.ToUpperInvariant())
        }
      }
      Mock Test-VmBatchGuestState {
        Add-Call "Test-VmBatchGuestState"
        [pscustomobject]@{ Ok = $script:world.Refuse -ne "guest"; Message = "refused" }
      }
      Mock Write-VmBatchActiveRun {
        Add-Call "Write-VmBatchActiveRun"
        $script:world.Stage = $Stage
      }
      Mock Write-VmBatchActiveRunStage {
        Add-Call "Write-VmBatchActiveRunStage $Stage"
        $script:world.Stage = $Stage
      }
      Mock Clear-VmBatchActiveRun {
        Add-Call "Clear-VmBatchActiveRun"
        $script:world.Stage = $null
      }
      Mock Restore-VmBatchCheckpoint {
        Add-Call "Restore-VmBatchCheckpoint"
        [pscustomobject]@{
          Ok = $script:world.Restore.Ok; Closable = $script:world.Restore.Closable
          Cleanup = $script:world.Restore.Cleanup; Message = "restore message"
        }
      }
      Mock Write-VmBatchGuestStamp {
        Add-Call "Write-VmBatchGuestStamp"
        if ($script:world.Crash -eq "stamp $Serial") { throw "the host process ended" }
        $script:world.Stamp = [pscustomobject]@{ RunId = $RunId; Nonce = $Nonce; Serial = $Serial }
      }
      Mock Get-VmBatchGuestStamp { $script:world.Stamp }
      Mock Invoke-VmBatchPreparationStep {
        Add-Call "Invoke-VmBatchPreparationStep $Step"
        $answer = [string]$script:world.Step[$Step]
        if ($answer -eq "crash") { throw "preparation broke" }
        [pscustomobject]@{
          Ok = $answer -ne "fail"; Skipped = $answer -eq "skip"; Message = "step failed"
          Record = $script:world.Record[$Step]
        }
      }
      Mock Test-VmBatchPrecondition {
        Add-Call "Test-VmBatchPrecondition"
        if ($script:world.Precondition -is [string]) { throw "the guest went away" }
        [pscustomobject]@{
          Ok = $script:world.Precondition -and $script:world.InputMethod
          InputMethodIsAzooKey = $script:world.InputMethod; Message = ""
        }
      }
      Mock Enable-VmBatchInputMethod {
        Add-Call "Enable-VmBatchInputMethod"
        $script:world.InputMethod = $true
      }
      Mock Test-VmBatchBeforeCase {
        $foreign = $script:world.Before.Count -ne 0 -and $script:world.Before.ContainsKey("next")
        if ($foreign) { $foreign = $script:world.Before["next"] }
        if ($script:world.Crash -eq "before $(Get-CallCount 'Invoke-VmBatchCase')") { throw "the host process ended" }
        [pscustomobject]@{ ForeignOperationDetected = $foreign }
      }
      Mock Get-VmBatchTargetProcessCount { $script:world.TargetCount }
      Mock Get-VmBatchOwnActiveRun { [pscustomobject]@{ stage = $script:world.Stage } }
      Mock Stop-VmBatchOwnRunProcess { $true }
      Mock Invoke-VmBatchCase {
        Add-Call "Invoke-VmBatchCase $($Case.Id) $Attempt"
        $script:lastCase = $Case.Id
        if ($script:world.Crash -eq "case $($Case.Id)") { throw "the host process ended" }
        $changes = @($script:world.Observation[$Case.Id])
        $change = if ($Attempt -le $changes.Count) { $changes[$Attempt - 1] } else { $null }
        $observation = @{ Completion = "exited"; ExitCode = 0; ReportText = ""; DiagText = ""; Artifacts = @() }
        if ($Case.Kind -ceq "diag") {
          $observation.DiagText = Get-VmBatchSyntheticDiag
          $name = "diag.json"
          $text = $observation.DiagText
        } else {
          $report = @{ CaseId = if ($Case.Kind -ceq "scenario") { "scenario" } else { $Case.Id } }
          if ($Case.Kind -ceq "compat" -and @("C-001", "C-011") -notcontains $Case.Id) {
            $report.Prerequisite = "pass"
          }
          if ($change -and $change.Status) {
            $report.Status = $change.Status
            $observation.ExitCode = if ($change.Status -eq "fail") { 1 } else { 2 }
          }
          $observation.ReportText = Get-VmBatchSyntheticReport @report
          $name = "report.json"
          $text = $observation.ReportText
        }
        $file = Join-Path $OutputDirectory $name
        [System.IO.File]::WriteAllText($file, $text)
        $observation.Artifacts = @(@{
            path = $name; format = "compat_report"
            sha256 = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
          })
        if ($change -and $change.Completion) { $observation.Completion = $change.Completion }
        if ($change -and $change.ConnectionLost) { $observation.ConnectionLost = $true }
        [pscustomobject]$observation
      }
      Mock Test-VmBatchAfterCase {
        Add-Call "Test-VmBatchAfterCase $script:lastCase"
        $script:world.BaselineSeen += @($Context.Baseline.host_process_id)
        $after = @{
          InputMethodIsAzooKey = $true; PreconditionsMet = $true
          ForeignOperationDetected = $false; HostRestarted = $false
        }
        if ($script:world.After.ContainsKey($script:lastCase)) {
          foreach ($entry in $script:world.After[$script:lastCase].GetEnumerator()) { $after[$entry.Key] = $entry.Value }
        }
        [pscustomobject]$after
      }
      Mock Test-VmBatchRecovery {
        Add-Call "Test-VmBatchRecovery"
        $script:world.TargetBefore = $Context.TargetProcessCount
        $script:world.Recovery
      }
      Mock Wait-VmBatchOwnRunProcess {
        Add-Call "Wait-VmBatchOwnRunProcess"
        $script:world.TimeLimit = $TimeLimitSeconds
        [pscustomobject]@{
          Settled = $script:world.Settled; ForeignOperationDetected = $script:world.ForeignWhileSettling
        }
      }
      Mock Find-VmBatchForeignOperation {
        Add-Call "Find-VmBatchForeignOperation"
        if ($script:world.ForeignFound -is [string]) { throw "the guest went away" }
        $script:world.ForeignFound
      }
      Mock Export-VmBatchEvidence {
        Add-Call "Export-VmBatchEvidence"
        [pscustomobject]@{ Ok = $script:world.Evidence; Message = "no space" }
      }
    }

    # Inputs and directories of one test.
    function Get-SyntheticRun {
      param([object[]]$Case = @("diag", "scenario.nihongo", "C-001", "C-002", "human.feel"))
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      $planPath = Write-VmBatchSyntheticPlan -Path (Join-Path $root "plan.json") -Case $Case
      $credential = New-Object System.Management.Automation.PSCredential(
        "tester", (New-Object System.Security.SecureString))
      $startInput = Assert-VmBatchStartInput -VMName "verify-vm" -VMId $VmBatchSyntheticVMId `
        -PackagePath (Join-Path $root "verify.zip") -PackageSha256 $VmBatchSyntheticSha `
        -CheckpointName "pre-run" -PlanPath $planPath -Credential $credential
      return [pscustomobject]@{
        Input = $startInput
        Runs = Join-Path $root "runs"
        Results = Join-Path $root "results"
      }
    }

    function Invoke-SyntheticStart {
      param($Run)
      return Invoke-VmBatchStart -StartInput $Run.Input -RunsRoot $Run.Runs -ResultsDirectory $Run.Results `
        -WarningAction SilentlyContinue
    }

    # A run that waits for a person with C-002 left to run again.
    function Get-WaitingRun {
      $script:world.Observation["C-002"] = @(@{ Status = "failing-skip" })
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      return $run
    }

    function Get-RunId {
      param($Run)
      return @(Get-ChildItem -LiteralPath $Run.Runs -Directory)[0].Name
    }

    function Resume-SyntheticRun {
      param($Run)
      $startInput = $Run.Input.PSObject.Copy()
      $startInput.RunId = Get-RunId -Run $Run
      return Invoke-VmBatchResume -StartInput $startInput -RunsRoot $Run.Runs -ResultsDirectory $Run.Results `
        -WarningAction SilentlyContinue
    }

    function Restore-SyntheticRun {
      param($Run)
      return Invoke-VmBatchRestore -VMName "verify-vm" -VMId $VmBatchSyntheticVMId -RunId (Get-RunId -Run $Run) `
        -RunsRoot $Run.Runs -ResultsDirectory $Run.Results -WarningAction SilentlyContinue
    }

    function Get-RunDirectory {
      param($Run)
      return Join-Path $Run.Runs (Get-RunId -Run $Run)
    }

    # "name=length" of every file of the run.
    function Get-FileList {
      param($Run)
      return @(Get-ChildItem -LiteralPath (Get-RunDirectory -Run $Run) |
          ForEach-Object { "$($_.Name)=$($_.Length)" }) -join ","
    }

    # Cuts the first journal file after the first line that Test accepts, as if the
    # process had ended right after writing it.
    function Limit-Journal {
      param($Run, [scriptblock]$Test)
      $path = Join-Path (Get-RunDirectory -Run $Run) "journal-0001.jsonl"
      $kept = New-Object System.Collections.Generic.List[string]
      foreach ($line in [System.IO.File]::ReadAllLines($path)) {
        $kept.Add($line)
        if (& $Test ($line | ConvertFrom-Json)) { break }
      }
      [System.IO.File]::WriteAllText($path, (($kept -join "`n") + "`n"))
    }

    function Get-Journal {
      param($Run)
      return Read-VmBatchJournal -RunDirectory (Join-Path $Run.Runs (Get-RunId -Run $Run))
    }

    # "id status reason attempts" of every case, in plan order.
    function Get-Summary {
      param($Run)
      $plan = Read-VmBatchPlan -Path $Run.Input.PlanPath
      $states = Get-VmBatchCaseState -Events (Get-Journal -Run $Run).Events -Plan $plan
      return (@($states.Values) | ForEach-Object {
          "$($_.CaseId) $($_.Status) $($_.Reason) $($_.Attempts)" -replace "\s+", " "
        }) -join "; "
    }

    function Get-EventCount {
      param($Run, [string]$Name)
      return @((Get-Journal -Run $Run).Events | Where-Object { $_.event -ceq $Name }).Count
    }
  }

  Context "the stages" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "runs every case, waits for a person, and closes on restore" {
      $run = Get-SyntheticRun
      Mock Write-Host {}

      $outcome = Invoke-SyntheticStart -Run $run

      "$($outcome.Outcome) $($outcome.Stage)" | Should -Be "awaiting-human 10"
      # A stop by a person shows no outcome, and a resume needs the run ID.
      Should -Invoke Write-Host -Exactly -Times 1 -ParameterFilter { $Object -ceq "Run $($outcome.RunId)" }
      $script:world.Stage | Should -Be "awaiting_human"
      Get-Summary -Run $run | Should -Be (
        "diag completed 1; scenario.nihongo pass expected-commit-observed 1; " +
        "C-001 pass expected-commit-observed 1; C-002 pass expected-commit-observed 1; " +
        "human.feel not_run human-check-required 0")
      (@(1..7) | ForEach-Object { Get-CallCount "Invoke-VmBatchPreparationStep $_" }) -join "" |
        Should -Be "1111111"
      Get-CallCount "Restore-VmBatchCheckpoint" | Should -Be 0
      Get-CallCount "Test-VmBatchRecovery" | Should -Be 0
      $journal = Get-Journal -Run $run
      $lastStart = @($journal.Events | Where-Object { $_.event -ceq "case-started" })[-1]
      $script:world.Stamp.Serial | Should -Be $lastStart.seq
      $script:world.Stamp.Nonce | Should -Be $journal.Header.stamp_nonce
      $journal.Header.checkpoint_id | Should -Be $VmBatchSyntheticCheckpointId

      $restored = Restore-SyntheticRun -Run $run

      "$($restored.Outcome) $($restored.Stage) $($restored.Cleanup)" | Should -Be "restored 12 done"
      $script:world.Stage | Should -Be $null
      $journal = Get-Journal -Run $run
      $journal.Closed | Should -Be $true
      $journal.Events[-1].data.ending | Should -Be "restored"
      Get-CallCount "Export-VmBatchEvidence" | Should -Be 2
      (Get-CallCount "Enter-VmBatchExclusion") | Should -Be (Get-CallCount "Exit-VmBatchExclusion")
    }

    It "stops at stages 1 to 5 without changing anything or leaving a record" {
      $stages = @{ permission = 1; exclusion = 2; artifact = 3; checkpoint = 4; guest = 5 }
      foreach ($refuse in $stages.Keys) {
        $script:world = Get-SyntheticWorld
        $script:world.Refuse = $refuse
        $run = Get-SyntheticRun

        $outcome = Invoke-SyntheticStart -Run $run

        "$refuse $($outcome.Outcome) $($outcome.Stage)" | Should -Be "$refuse stopped $($stages[$refuse])"
        foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
        Test-Path -LiteralPath $run.Runs | Should -Be $false
        Test-Path -LiteralPath $run.Results | Should -Be $false
        $locks = if ($stages[$refuse] -ge 3) { 1 } else { 0 }
        Get-CallCount "Exit-VmBatchExclusion" | Should -Be $locks
      }
    }

    It "refuses a bad plan at stage 3 before the artifact is read" {
      $run = Get-SyntheticRun -Case @("C-010")

      $outcome = Invoke-SyntheticStart -Run $run

      "$($outcome.Outcome) $($outcome.Stage)" | Should -Be "stopped 3"
      $outcome.Message | Should -BeLike "*stops the Inference Host*"
      Get-CallCount "Test-VmBatchArtifact" | Should -Be 0
      Test-Path -LiteralPath $run.Runs | Should -Be $false
    }

    It "waits for a person with every case blocked when preparation step fails or breaks" {
      foreach ($step in 1..7) {
        foreach ($answer in @("fail", "crash")) {
          $script:world = Get-SyntheticWorld
          $script:world.Step[$step] = $answer
          $run = Get-SyntheticRun -Case @("scenario.nihongo", "C-002", "human.feel")

          (Invoke-SyntheticStart -Run $run).Outcome | Should -Be "awaiting-human"

          Get-Summary -Run $run | Should -Be (
            "scenario.nihongo blocked preparation-failed 0; C-002 blocked preparation-failed 0; " +
            "human.feel not_run human-check-required 0")
          Get-CallCount "Invoke-VmBatchPreparationStep" | Should -Be $step
          Get-CallCount "Invoke-VmBatchCase" | Should -Be 0
          (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 4
        }
      }
    }

    It "accepts a skipped step only for step 4 of a plan without a scenario" {
      $rows = @(
        @(4, "C-002", "C-002 pass expected-commit-observed 1"),
        @(4, "scenario.nihongo", "scenario.nihongo blocked preparation-failed 0"),
        @(5, "C-002", "C-002 blocked preparation-failed 0"))
      foreach ($row in $rows) {
        $script:world = Get-SyntheticWorld
        $script:world.Step[$row[0]] = "skip"
        $run = Get-SyntheticRun -Case @($row[1])
        Invoke-SyntheticStart -Run $run | Out-Null
        Get-Summary -Run $run | Should -Be $row[2]
      }
    }

    It "keeps the record that a preparation step returns (design 4.2 step 7)" {
      $script:world.Record[7] = @{ os_build = "26100" }
      $run = Get-SyntheticRun -Case @("C-002")

      Invoke-SyntheticStart -Run $run | Out-Null

      $ended = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "step-ended" })
      $ended[6].data.record.os_build | Should -Be "26100"
      $ended[0].data.PSObject.Properties.Name | Should -Not -Contain "record"
    }

    It "blocks every case when the check before the cases fails (stage 7)" {
      $script:world.Precondition = $false
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      (Invoke-SyntheticStart -Run $run).Outcome | Should -Be "awaiting-human"

      Get-Summary -Run $run | Should -Be "C-002 blocked precondition-not-met 0; C-003 blocked precondition-not-met 0"
    }

    It "waits for a person when the stamp cannot be placed, without recording it (stage 6)" {
      $script:world.Crash = "stamp 2"
      $run = Get-SyntheticRun -Case @("C-002")

      (Invoke-SyntheticStart -Run $run).Outcome | Should -Be "awaiting-human"

      Get-Summary -Run $run | Should -Be "C-002 blocked preparation-failed 0"
      Get-EventCount -Run $run -Name "stamp-placed" | Should -Be 0
      Get-CallCount "Invoke-VmBatchPreparationStep" | Should -Be 0
    }

    It "waits for a person when the check before the cases breaks (stage 7)" {
      $script:world.Precondition = "throw"
      $run = Get-SyntheticRun -Case @("C-002")

      (Invoke-SyntheticStart -Run $run).Outcome | Should -Be "awaiting-human"

      Get-Summary -Run $run | Should -Be "C-002 blocked precondition-not-met 0"
    }

    It "records a failed evidence file and still waits for a person (stage 9)" {
      $script:world.Evidence = $false
      $run = Get-SyntheticRun -Case @("C-002")

      (Invoke-SyntheticStart -Run $run).Outcome | Should -Be "awaiting-human"

      $failed = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "evidence-failed" })
      $failed.Count | Should -Be 1
      $failed[0].data.detail | Should -BeLike "*no space*"
      $script:world.Stage | Should -Be "awaiting_human"
    }
  }

  Context "during the cases (design 4.4, 4.5, 5.4)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "blocks only the scenario whose target is running, or was not counted" {
      foreach ($row in @(@(2, "target-already-running"), @($null, "precondition-not-met"))) {
        $script:world = Get-SyntheticWorld
        $script:world.TargetCount = $row[0]
        $run = Get-SyntheticRun -Case @("scenario.nihongo", "C-002")

        Invoke-SyntheticStart -Run $run | Out-Null

        Get-Summary -Run $run |
          Should -Be "scenario.nihongo blocked $($row[1]) 0; C-002 pass expected-commit-observed 1"
      }
    }

    It "records the processes of the target before a case, for the check after a failure" {
      foreach ($row in @(@(3, "3 3"), @($null, " -1"))) {
        $script:world = Get-SyntheticWorld
        $script:world.TargetCount = $row[0]
        $script:world.Observation["C-002"] = @(@{ Completion = "guest-timeout" })
        $run = Get-SyntheticRun -Case @("C-002")

        Invoke-SyntheticStart -Run $run | Out-Null

        $started = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "case-started" })[0]
        "$($started.data.target_processes) $($script:world.TargetBefore)" | Should -Be $row[1]
        $context = Get-VmBatchResumeContext -Journal (Get-Journal -Run $run) -RunId (Get-RunId -Run $run)
        $context.TargetProcessCount | Should -Be ([int]($row[1] -split " ")[1])
      }
    }

    It "takes a restarted Host as the new baseline, also in a resume" {
      $script:world.Record[7] = [pscustomobject]@{
        runs = @(); host_process_id = 100; host_started_ticks = 1000
      }
      $script:world.After["C-002"] = @{
        HostRestarted = $true
        HostProcess = [pscustomobject]@{ host_process_id = 200; host_started_ticks = 2000 }
      }
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      $events = (Get-Journal -Run $run).Events
      $first = @($events | Where-Object { $_.event -ceq "case-ended" })[0]
      $first.data.observations.host_restarted | Should -BeTrue
      $changed = @($events | Where-Object { $_.event -ceq "host-baseline-changed" })[0]
      $changed.data.host_process_id | Should -Be 200
      # A stop between the two lines must not leave the restart without its Host.
      $changed.seq | Should -BeLessThan $first.seq
      # The case after the restart is compared with the Host that serves now.
      $script:world.BaselineSeen -join " " | Should -Be "100 200"
      $context = Get-VmBatchResumeContext -Journal (Get-Journal -Run $run) -RunId (Get-RunId -Run $run)
      "$($context.Baseline.host_process_id) $($context.Baseline.host_started_ticks)" | Should -Be "200 2000"
    }

    It "goes on after a timeout or an error only when the recovery checks pass" {
      foreach ($completion in @("guest-timeout", "exited")) {
        foreach ($recovery in @($true, $false)) {
          $script:world = Get-SyntheticWorld
          $change = @{ Completion = $completion }
          if ($completion -eq "exited") { $change = @{ Status = "fail" } }
          $script:world.Observation["C-002"] = @($change)
          $script:world.Recovery = $recovery
          $run = Get-SyntheticRun -Case @("C-002", "C-003")

          Invoke-SyntheticStart -Run $run | Out-Null

          if ($completion -eq "exited") {
            # A fail is a result, not a broken state: no recovery check.
            Get-CallCount "Test-VmBatchRecovery" | Should -Be 0
            Get-Summary -Run $run | Should -BeLike "C-002 fail *; C-003 pass *"
          } elseif ($recovery) {
            Get-Summary -Run $run | Should -BeLike "C-002 timeout case-time-limit 1; C-003 pass *"
          } else {
            Get-Summary -Run $run |
              Should -Be "C-002 timeout case-time-limit 1; C-003 blocked recovery-check-failed 0"
          }
        }
      }
    }

    It "does not check a guest that does not answer, and blocks the rest" {
      $rows = @(
        @(@{ Completion = "host-timeout" },
          "C-002 timeout guest-not-responding 1; C-003 blocked guest-not-responding 0"),
        @(@{ Completion = "connection-lost" },
          "C-002 error guest-connection-lost 1; C-003 blocked guest-connection-lost 0"),
        @(@{ Completion = "guest-timeout"; ConnectionLost = $true },
          "C-002 timeout case-time-limit 1; C-003 blocked guest-connection-lost 0"))
      foreach ($row in $rows) {
        $script:world = Get-SyntheticWorld
        $script:world.Observation["C-002"] = @($row[0])
        $run = Get-SyntheticRun -Case @("C-002", "C-003")

        Invoke-SyntheticStart -Run $run | Out-Null

        Get-Summary -Run $run | Should -Be $row[1]
        Get-CallCount "Test-VmBatchAfterCase" | Should -Be 0
        Get-CallCount "Test-VmBatchRecovery" | Should -Be 0
      }
    }

    It "blocks the rest when the state after a pass no longer holds" {
      $rows = @(
        @(@{ InputMethodIsAzooKey = $false }, "C-002 unobservable input-method-changed 1", "input-method-changed"),
        @(@{ InputMethodIsAzooKey = $null }, "C-002 unobservable precondition-not-met 1", "precondition-not-met"),
        @(@{ PreconditionsMet = $false }, "C-002 pass expected-commit-observed 1", "precondition-not-met"),
        @(@{ ForeignOperationDetected = $null }, "C-002 unobservable precondition-not-met 1",
          "precondition-not-met"))
      foreach ($row in $rows) {
        $script:world = Get-SyntheticWorld
        $script:world.After["C-002"] = $row[0]
        $run = Get-SyntheticRun -Case @("C-002", "C-003")

        Invoke-SyntheticStart -Run $run | Out-Null

        Get-Summary -Run $run | Should -Be "$($row[1]); C-003 blocked $($row[2]) 0"
      }
    }

    It "does not take the result of a case during which the VM was operated from outside" {
      $script:world.After["C-002"] = @{ ForeignOperationDetected = $true }
      $run = Get-SyntheticRun -Case @("C-001", "C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      Get-Summary -Run $run | Should -Be (
        "C-001 pass expected-commit-observed 1; C-002 error foreign-operation-detected 1; " +
        "C-003 blocked foreign-operation-detected 0")
      Get-EventCount -Run $run -Name "foreign-operation" | Should -Be 1
      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5
    }

    It "starts no case after an operation from outside was found, and records it" {
      $script:world.Before["next"] = $true
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      Get-CallCount "Invoke-VmBatchCase" | Should -Be 0
      Get-Summary -Run $run |
        Should -Be "C-002 blocked foreign-operation-detected 0; C-003 blocked foreign-operation-detected 0"
      Get-EventCount -Run $run -Name "foreign-operation" | Should -Be 1
    }

    It "starts no case when the guest cannot be checked, and leaves the run resumable" {
      $script:world.Before["next"] = $null
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      Get-CallCount "Invoke-VmBatchCase" | Should -Be 0
      Get-Summary -Run $run |
        Should -Be "C-002 blocked precondition-not-met 0; C-003 blocked precondition-not-met 0"
      Get-EventCount -Run $run -Name "foreign-operation" | Should -Be 0
      $script:world.Before.Clear()
      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"
      Get-Summary -Run $run | Should -BeLike "C-002 pass * 1; C-003 pass * 1"
    }
  }

  Context "stopped and resumed runs (design 6.2, 7.3)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "resumes after the host process ended in a case, without repeating the preparation" {
      $script:world.Crash = "case C-002"
      $run = Get-SyntheticRun -Case @("C-001", "C-002", "C-003", "human.feel")
      { Invoke-SyntheticStart -Run $run } | Should -Throw -ExpectedMessage "*host process ended*"
      $script:world.Stage | Should -Be "running"
      $script:world.Crash = ""
      $script:world.InputMethod = $false
      $script:world.Log.Clear()

      $outcome = Resume-SyntheticRun -Run $run

      $outcome.Outcome | Should -Be "awaiting-human"
      Get-CallCount "Invoke-VmBatchPreparationStep" | Should -Be 0
      Get-CallCount "Enable-VmBatchInputMethod" | Should -Be 1
      Get-CallCount "Invoke-VmBatchCase C-001" | Should -Be 0
      Get-CallCount "Invoke-VmBatchCase C-002 2" | Should -Be 1
      Get-CallCount "Write-VmBatchActiveRunStage running" | Should -Be 1
      $script:world.Log.IndexOf("Write-VmBatchActiveRunStage running") |
        Should -BeLessThan $script:world.Log.IndexOf("Invoke-VmBatchCase C-002 2")
      Get-EventCount -Run $run -Name "input-method-reactivated" | Should -Be 1
      Get-EventCount -Run $run -Name "run-resumed" | Should -Be 1
      $closing = @((Get-Journal -Run $run).Events | Where-Object {
          $_.event -ceq "case-ended" -and $_.data.case_id -ceq "C-002" -and $_.data.attempt -eq 1
        })
      "$($closing.data.status) $($closing.data.reason)" | Should -Be "error case-end-not-recorded"
      Get-Summary -Run $run | Should -BeLike (
        "C-001 pass * 1; C-002 pass * 2; C-003 pass * 1; human.feel not_run human-check-required 0")
    }

    It "resumes after the host process ended between two cases" {
      $script:world.Crash = "before 1"
      $run = Get-SyntheticRun -Case @("C-001", "C-002")
      { Invoke-SyntheticStart -Run $run } | Should -Throw
      $script:world.Crash = ""

      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      Get-CallCount "Invoke-VmBatchCase C-001" | Should -Be 1
      Get-CallCount "Invoke-VmBatchCase C-002" | Should -Be 1
    }

    It "blocks the resumed cases when the checks after the input method fail" {
      $rows = @(
        @("Precondition", "precondition-not-met"), @("Recovery", "recovery-check-failed"))
      foreach ($row in $rows) {
        $script:world = Get-SyntheticWorld
        $script:world.Crash = "case C-002"
        $run = Get-SyntheticRun -Case @("C-002", "C-003")
        { Invoke-SyntheticStart -Run $run } | Should -Throw
        $script:world.Crash = ""
        $script:world[$row[0]] = $false

        (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

        Get-Summary -Run $run | Should -Be "C-002 error case-end-not-recorded 1; C-003 blocked $($row[1]) 0"
      }
    }

    It "changes nothing when a resume is refused" {
      $rows = @(
        @("Settled", $false, "7"),
        @("Settled", $null, "7"),
        @("ForeignFound", $null, "5"),
        @("Refuse", "artifact", "2"),
        @("Refuse", "checkpoint", "2"),
        @("Stamp", $null, "3"))
      foreach ($row in $rows) {
        $script:world = Get-SyntheticWorld
        $run = Get-WaitingRun
        $script:world[$row[0]] = $row[1]
        $script:world.Log.Clear()
        $before = @(Get-ChildItem -LiteralPath (Join-Path $run.Runs (Get-RunId -Run $run))).Count

        $outcome = Resume-SyntheticRun -Run $run

        $conditions = @($outcome.Failures.Condition | Sort-Object -Unique) -join ","
        "$($row[0]) $($outcome.Outcome) $conditions" | Should -Be "$($row[0]) resume-refused $($row[2])"
        @(Get-ChildItem -LiteralPath (Join-Path $run.Runs (Get-RunId -Run $run))).Count | Should -Be $before
        foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
      }
    }

    It "refuses a resume when the host stopped between the case-started line and the stamp" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $serial = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "case-started" })[0].seq
      $script:world = Get-SyntheticWorld
      $script:world.Crash = "stamp $serial"
      $run = Get-SyntheticRun -Case @("C-002")
      { Invoke-SyntheticStart -Run $run } | Should -Throw
      $script:world.Crash = ""

      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 3
    }

    It "records an operation from outside that a resume finds, and refuses from then on" {
      foreach ($source in @("ForeignFound", "ForeignWhileSettling")) {
        $script:world = Get-SyntheticWorld
        $run = Get-WaitingRun
        $script:world[$source] = $true

        (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5

        Get-EventCount -Run $run -Name "foreign-operation" | Should -Be 1
        $script:world[$source] = $false
        (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5
      }
    }

    It "waits for its own processes before it looks for operations from outside" {
      $run = Get-WaitingRun
      $script:world.Log.Clear()

      Resume-SyntheticRun -Run $run | Out-Null

      $script:world.Log.IndexOf("Wait-VmBatchOwnRunProcess") |
        Should -BeLessThan $script:world.Log.IndexOf("Find-VmBatchForeignOperation")
      # The time limit of the last case that was started (design 7.3 condition 7).
      $script:world.TimeLimit | Should -Be 300
    }

    It "changes nothing when a waiting run has no case left to run" {
      $run = Get-SyntheticRun -Case @("C-002", "human.feel")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Log.Clear()

      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 0

      foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
    }

    It "restores a run that was cut off and closes its cases" {
      $script:world.Crash = "case C-002"
      $run = Get-SyntheticRun -Case @("C-002", "C-003", "human.feel")
      { Invoke-SyntheticStart -Run $run } | Should -Throw

      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restored"

      (Get-Journal -Run $run).Closed | Should -Be $true
      Get-Summary -Run $run | Should -Be (
        "C-002 error case-end-not-recorded 1; C-003 not_run run-closed-before-case 0; " +
        "human.feel not_run human-check-required 0")
    }

    It "keeps a run open when the restore fails, and accepts another restore" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Restore.Ok = $false

      $failed = Restore-SyntheticRun -Run $run

      "$($failed.Outcome) $($failed.Cleanup)" | Should -Be "restore-failed failed"
      $script:world.Stage | Should -Be "restoring"
      (Get-Journal -Run $run).Closed | Should -Be $false
      Get-EventCount -Run $run -Name "restore-failed" | Should -Be 1
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 0

      $script:world.Restore.Ok = $true
      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restored"
      (Get-Journal -Run $run).Closed | Should -Be $true
    }

    It "does not close a run restored to a checkpoint taken after it started" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Restore.Closable = $false

      $outcome = Restore-SyntheticRun -Run $run

      "$($outcome.Outcome) $($outcome.Cleanup)" | Should -Be "restore-not-closable not_done"
      $script:world.Stage | Should -Be "awaiting_human"
      (Get-Journal -Run $run).Closed | Should -Be $false
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 0
      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5
    }

    It "closes with cleanup unknown unless the restore says it is done" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Restore.Cleanup = "unknown"

      (Restore-SyntheticRun -Run $run).Cleanup | Should -Be "unknown"

      (Get-Journal -Run $run).Events[-1].data.cleanup | Should -Be "unknown"
    }

    It "restores without touching a journal that cannot be judged" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $directory = Join-Path $run.Runs (Get-RunId -Run $run)
      Set-Content -LiteralPath (Join-Path $directory "journal-0002.jsonl") -Value "x" -Encoding ASCII
      $before = @(Get-ChildItem -LiteralPath $directory | ForEach-Object { "$($_.Name)=$($_.Length)" }) -join ","

      $script:world.Log.Clear()
      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 1
      Get-CallCount "Test-VmBatchArtifact" | Should -Be 0
      Get-CallCount "Get-VmBatchCheckpointState" | Should -Be 0
      $script:world.Log.Clear()
      $outcome = Restore-SyntheticRun -Run $run

      $outcome.Outcome | Should -Be "restored-without-record"
      Get-CallCount "Restore-VmBatchCheckpoint" | Should -Be 1
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 1
      @(Get-ChildItem -LiteralPath $directory | ForEach-Object { "$($_.Name)=$($_.Length)" }) -join "," |
        Should -Be $before
    }

    It "does not use a copy of the plan that differs from the header" {
      $run = Get-SyntheticRun -Case @("C-002", "C-003")
      $script:world.Crash = "case C-002"
      { Invoke-SyntheticStart -Run $run } | Should -Throw
      Add-Content -LiteralPath (Join-Path $run.Runs "$(Get-RunId -Run $run)\plan.json") -Value " "

      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restored"

      (Get-Journal -Run $run).Closed | Should -Be $true
      Get-EventCount -Run $run -Name "case-not-started" | Should -Be 0
    }
  }

  Context "restore inputs and records (design 6.2)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "refuses a wildcard VM name or a VM ID that is not a GUID before anything" {
      foreach ($pair in @(@("verify-*", $VmBatchSyntheticVMId), @("verify-vm", "..\x"), @(" ", "x"))) {
        { Invoke-VmBatchRestore -VMName $pair[0] -VMId $pair[1] -RunId "vm-20260101-0000abcd" `
            -RunsRoot $TestDrive -ResultsDirectory $TestDrive } | Should -Throw -ExpectedMessage "*A restore needs*"
      }
      $script:world.Log.Count | Should -Be 0
    }

    It "closes a restored run even when the copy of the plan is no longer accepted" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      Mock Read-VmBatchPlan { throw "The plan was refused." }

      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restored"

      (Get-Journal -Run $run).Closed | Should -Be $true
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 1
    }
  }

  Context "a stop between two writes, and records that cannot be written (design 6, 7.2)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "returns to the wait when the host stopped before the stage was rewritten" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Stage = "running"
      $script:world.Log.Clear()

      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      $script:world.Stage | Should -Be "awaiting_human"
      Get-CallCount "Invoke-VmBatchCase" | Should -Be 0
    }

    It "refuses a resume by the stage of the record, whatever the journal ends with" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      Limit-Journal -Run $run -Test { $args[0].event -ceq "case-ended" }
      $script:world.Log.Clear()

      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 0

      foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
    }

    It "records what the wait found even when the next check breaks" {
      $run = Get-WaitingRun
      $script:world.ForeignWhileSettling = $true
      $script:world.ForeignFound = "throw"

      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5

      Get-EventCount -Run $run -Name "foreign-operation" | Should -Be 1
    }

    It "refuses a resume when the host stopped while recording an operation found after a case" {
      $script:world.After["C-002"] = @{ ForeignOperationDetected = $true }
      $run = Get-SyntheticRun -Case @("C-002", "C-003")
      Invoke-SyntheticStart -Run $run | Out-Null
      Limit-Journal -Run $run -Test { @("case-ended", "foreign-operation") -ccontains $args[0].event }
      $script:world.Stage = "running"

      (Resume-SyntheticRun -Run $run).Failures.Condition | Should -Contain 5
    }

    It "restores the VM when the journal cannot be written, and says so" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      Mock Write-VmBatchDurableFile { [System.IO.File]::WriteAllBytes($Path, [byte[]]@()); throw "disk full" }

      $outcome = Restore-SyntheticRun -Run $run

      $outcome.Outcome | Should -Be "restored-without-record"
      $outcome.Message | Should -BeLike "*journal could not be written*disk full*"
      Get-CallCount "Restore-VmBatchCheckpoint" | Should -Be 1
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 1
      (Get-Journal -Run $run).Decidable | Should -Be $true
    }

    It "keeps the run restoring when an unwritten journal cannot hold what forbids a resume" {
      $run = Get-SyntheticRun -Case @("C-002")
      # The case stays unobservable, so it is left to run.
      $script:world.After["C-002"] = @{ InputMethodIsAzooKey = $false }
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Restore.Closable = $false
      $script:world.DiskFull = $true
      $script:world.Write = (Get-Command Write-VmBatchDurableFile -CommandType Function).ScriptBlock
      Mock Write-VmBatchDurableFile {
        if ($script:world.DiskFull) { throw "disk full" }
        & $script:world.Write -Path $Path -Bytes $Bytes -Mode $Mode
      }

      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restore-not-closable"

      $script:world.Stage | Should -Be "restoring"
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 0
      # The journal can be written again and a case is left to run, so the stage
      # alone forbids the resume.
      $script:world.DiskFull = $false
      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "resume-refused"
    }

    It "keeps the run restoring when the journal could not be read at the restore" {
      $run = Get-SyntheticRun -Case @("C-002")
      $script:world.After["C-002"] = @{ InputMethodIsAzooKey = $false }
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Restore.Closable = $false
      $script:world.Unreadable = $true
      $script:world.Read = (Get-Command Read-VmBatchJournal -CommandType Function).ScriptBlock
      Mock Read-VmBatchJournal {
        if ($script:world.Unreadable) { throw "sharing violation" }
        & $script:world.Read -RunDirectory $RunDirectory
      }

      $outcome = Restore-SyntheticRun -Run $run

      $outcome.Outcome | Should -Be "restore-not-closable"
      $outcome.Message | Should -BeLike "*journal could not be read*sharing violation*"
      $script:world.Stage | Should -Be "restoring"
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 0
      # The journal reads again and holds nothing that forbids a resume.
      $script:world.Unreadable = $false
      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "resume-refused"
    }

    It "reports a journal that stops accepting lines after the VM was restored" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Write = (Get-Command Write-VmBatchDurableFile -CommandType Function).ScriptBlock
      Mock Write-VmBatchDurableFile {
        if ($script:world.Log -ccontains "Restore-VmBatchCheckpoint") { throw "disk full" }
        & $script:world.Write -Path $Path -Bytes $Bytes -Mode $Mode
      }
      $script:world.Log.Clear()

      $outcome = Restore-SyntheticRun -Run $run

      $outcome.Outcome | Should -Be "restored-without-record"
      $outcome.Message | Should -BeLike "*journal could not be written*"
      Get-CallCount "Clear-VmBatchActiveRun" | Should -Be 1
    }

    It "tells in the message what a restore could not do" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Evidence = $false
      Add-Content -LiteralPath (Join-Path (Get-RunDirectory -Run $run) "plan.json") -Value " "

      $message = (Restore-SyntheticRun -Run $run).Message

      $message | Should -BeLike "*restore message*"
      $message | Should -BeLike "*cases are not closed one by one*"
      $message | Should -BeLike "*evidence JSON was not created*no space*"

      $script:world = Get-SyntheticWorld
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      Set-Content -LiteralPath (Join-Path (Get-RunDirectory -Run $run) "journal-0002.jsonl") -Value "x" -Encoding ASCII
      (Restore-SyntheticRun -Run $run).Message | Should -BeLike "*evidence JSON cannot be created*"
    }

    It "refuses a journal of another run or VM before anything is done" {
      $run = Get-SyntheticRun -Case @("C-002")
      $script:world.Crash = "case C-002"
      { Invoke-SyntheticStart -Run $run } | Should -Throw
      $script:world.Crash = ""
      $script:world.Log.Clear()

      $other = Invoke-VmBatchRestore -VMName "verify-vm" -VMId "99999999-2222-3333-4444-555555555555" `
        -RunId (Get-RunId -Run $run) -RunsRoot $run.Runs -ResultsDirectory $run.Results
      $other.Outcome | Should -Be "stopped"
      $other.Message | Should -BeLike "*another VM*"

      Rename-Item -LiteralPath (Get-RunDirectory -Run $run) -NewName "vm-20260101-0000abcd"
      $restored = Restore-SyntheticRun -Run $run
      $restored.Outcome | Should -Be "stopped"
      $restored.Message | Should -BeLike "*another run*"
      (Resume-SyntheticRun -Run $run).Failures.Message | Should -BeLike "*another run*"

      foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
      Get-CallCount "Test-VmBatchArtifact" | Should -Be 0
    }
  }

  Context "refusals and order of resume and restore (design 6, 7)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "does nothing when a resume or a restore is refused at the permission or the lock" {
      $run = Get-WaitingRun
      $stages = @{ permission = 1; exclusion = 2 }
      foreach ($refuse in $stages.Keys) {
        $script:world.Refuse = $refuse
        $script:world.Log.Clear()

        $resumed = Resume-SyntheticRun -Run $run
        $restored = Restore-SyntheticRun -Run $run

        "$($resumed.Outcome) $($resumed.Stage)" | Should -Be "stopped $($stages[$refuse])"
        "$($restored.Outcome) $($restored.Stage)" | Should -Be "stopped $($stages[$refuse])"
        foreach ($name in (Get-MutatingOperation)) { "$name $(Get-CallCount $name)" | Should -Be "$name 0" }
      }
    }

    It "refuses a run ID that is not of the documented shape before any operation" {
      $run = Get-SyntheticRun -Case @("C-002")
      $startInput = $run.Input.PSObject.Copy()
      $startInput.RunId = "..\x"

      { Invoke-VmBatchResume -StartInput $startInput -RunsRoot $run.Runs -ResultsDirectory $run.Results } |
        Should -Throw -ExpectedMessage "*needs the run ID*"
      { Invoke-VmBatchRestore -VMName "verify-vm" -VMId $VmBatchSyntheticVMId -RunId "..\x" `
          -RunsRoot $run.Runs -ResultsDirectory $run.Results } | Should -Throw -ExpectedMessage "*needs the run ID*"

      $script:world.Log.Count | Should -Be 0
    }

    It "closes the journal before the active run record is removed" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $script:world.Directory = Get-RunDirectory -Run $run
      Mock Clear-VmBatchActiveRun {
        $script:world.ClosedAtClear = (Read-VmBatchJournal -RunDirectory $script:world.Directory).Closed
      }

      Restore-SyntheticRun -Run $run | Out-Null

      $script:world.ClosedAtClear | Should -Be $true
    }

    It "keeps the record of a journal that cannot be judged when the restore does not close it" {
      foreach ($key in @("Ok", "Closable")) {
        $script:world = Get-SyntheticWorld
        $run = Get-SyntheticRun -Case @("C-002")
        Invoke-SyntheticStart -Run $run | Out-Null
        Set-Content -LiteralPath (Join-Path (Get-RunDirectory -Run $run) "journal-0002.jsonl") -Value "x" -Encoding ASCII
        $script:world.Restore[$key] = $false

        Restore-SyntheticRun -Run $run | Out-Null

        "$key $(Get-CallCount 'Clear-VmBatchActiveRun')" | Should -Be "$key 0"
      }
    }

    It "adds no line when a closed run is restored again" {
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      Restore-SyntheticRun -Run $run | Out-Null
      $before = Get-FileList -Run $run

      (Restore-SyntheticRun -Run $run).Outcome | Should -Be "restored"

      Get-FileList -Run $run | Should -Be $before
    }

    It "resumes a second time, with the stamp of the first resume" {
      $script:world.Observation["C-002"] = @(@{ Status = "failing-skip" }, @{ Status = "failing-skip" })
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      Get-Summary -Run $run | Should -BeLike "C-002 pass * 3"
    }

    It "releases the lock when a start or a resume ends with an exception" {
      $script:world.Crash = "case C-002"
      $run = Get-SyntheticRun -Case @("C-002")
      { Invoke-SyntheticStart -Run $run } | Should -Throw
      Get-CallCount "Exit-VmBatchExclusion" | Should -Be 1

      { Resume-SyntheticRun -Run $run } | Should -Throw
      Get-CallCount "Exit-VmBatchExclusion" | Should -Be 2
    }
  }

  Context "what the guest checks are given (design 5.3 and 5.4)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
      $script:added = "bbbbbbbb-bbbb-cccc-dddd-eeeeeeeeeeee"
      $script:seen = New-Object System.Collections.Generic.List[string]
      Mock Invoke-VmBatchPreparationStep {
        [pscustomobject]@{
          Ok = $true; Skipped = $false; Message = ""
          Record = if ($Step -eq 7) { [pscustomobject]@{ runs = @("old") } }
        }
      }
      Mock Test-VmBatchBeforeCase {
        $script:seen.Add("$($Context.Serial) $($Context.Baseline.runs) $($Context.CheckpointIds.Count)")
        [pscustomobject]@{
          ForeignOperationDetected = $false
          NewCheckpointIds = @($script:added | Where-Object { -not $Context.CheckpointIds.Contains($_) })
        }
      }
      Mock Find-VmBatchForeignOperation {
        $script:seen.Add("resume $($Context.Serial) $($Context.Baseline.runs) $($Context.CheckpointIds.Count)")
        $false
      }
    }

    It "records a checkpoint that appears once, and goes on" {
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      Get-Summary -Run $run |
        Should -Be "C-002 pass expected-commit-observed 1; C-003 pass expected-commit-observed 1"
      $added = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "checkpoints-added" })
      $added.Count | Should -Be 1
      $added[0].data.checkpoint_ids | Should -Be $script:added
    }

    It "gives the next case the serial of the stamp of the case before it" {
      $run = Get-SyntheticRun -Case @("C-002", "C-003")

      Invoke-SyntheticStart -Run $run | Out-Null

      $started = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "case-started" })
      ($script:seen[1] -split " ")[0] | Should -Be "$($started[0].seq)"
    }

    It "gives the serial of the last stamp, the baseline, and the known checkpoints" {
      $script:world.Observation["C-002"] = @(@{ Status = "failing-skip" })
      $run = Get-SyntheticRun -Case @("C-002")
      Invoke-SyntheticStart -Run $run | Out-Null
      $stamped = $script:world.Stamp.Serial
      $placed = @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "stamp-placed" })[0].seq

      Resume-SyntheticRun -Run $run | Out-Null

      $script:seen[0] | Should -Be "$placed old 1"
      $script:seen[1] | Should -Be "resume $stamped old 2"
      Get-EventCount -Run $run -Name "checkpoints-added" | Should -Be 1
    }
  }

  Context "a resume in which no case starts (design 5.4)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "records a checkpoint that appeared while the run waited" {
      $run = Get-WaitingRun
      $script:world.Recovery = $false
      Mock Find-VmBatchForeignOperation {
        $Context.NewCheckpointIds = [string[]]@("bbbbbbbb-bbbb-cccc-dddd-eeeeeeeeeeee")
        $false
      }

      Resume-SyntheticRun -Run $run | Out-Null

      Get-CallCount "Invoke-VmBatchCase" | Should -Be 1
      Get-EventCount -Run $run -Name "checkpoints-added" | Should -Be 1
    }
  }

  Context "a resume whose step 6 cannot be done (design 4.3)" {
    BeforeEach {
      $script:world = Get-SyntheticWorld
      Register-SyntheticOperation
    }

    It "blocks the cases and waits for a person" {
      $run = Get-WaitingRun
      $script:world.InputMethod = $false
      Mock Enable-VmBatchInputMethod { throw "the console is locked" }

      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      $script:world.Stage | Should -Be "awaiting_human"
      Get-CallCount "Invoke-VmBatchCase" | Should -Be 1
      # Step 6 can have changed the default input method before it failed.
      Get-EventCount -Run $run -Name "input-method-reactivated" | Should -Be 1
      @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "case-not-started" })[-1].data.reason |
        Should -Be "precondition-not-met"
    }

    It "does not try step 6 in a guest that stopped answering" {
      $run = Get-WaitingRun
      Mock Test-VmBatchPrecondition {
        [pscustomobject]@{ Ok = $false; InputMethodIsAzooKey = $null; Message = "host-timeout"; GuestLost = $true }
      }

      (Resume-SyntheticRun -Run $run).Outcome | Should -Be "awaiting-human"

      Get-CallCount "Enable-VmBatchInputMethod" | Should -Be 0
      Get-EventCount -Run $run -Name "input-method-reactivated" | Should -Be 0
      @((Get-Journal -Run $run).Events | Where-Object { $_.event -ceq "case-not-started" })[-1].data.reason |
        Should -Be "precondition-not-met"
    }

    It "removes control characters from what a failed step or check says" {
      $script:warnings = New-Object System.Collections.Generic.List[string]
      Mock Write-Warning { $script:warnings.Add($Message) }
      $script:world.Precondition = $false

      Mock Invoke-VmBatchPreparationStep { throw "boom$([char]27)[2J`r`n$('x' * 2000)" }
      Invoke-SyntheticStart -Run (Get-SyntheticRun -Case @("C-002")) | Out-Null
      Mock Invoke-VmBatchPreparationStep {
        [pscustomobject]@{ Ok = $false; Skipped = $false; Message = "boom$([char]27)`n$('x' * 2000)"; Record = $null }
      }
      Invoke-SyntheticStart -Run (Get-SyntheticRun -Case @("C-002")) | Out-Null
      Mock Invoke-VmBatchPreparationStep { [pscustomobject]@{ Ok = $true; Skipped = $false; Message = ""; Record = $null } }
      Mock Test-VmBatchPrecondition {
        [pscustomobject]@{ Ok = $false; InputMethodIsAzooKey = $false; Message = "boom$([char]27)`n$('x' * 2000)" }
      }
      Invoke-SyntheticStart -Run (Get-SyntheticRun -Case @("C-002")) | Out-Null
      Mock Test-VmBatchPrecondition { throw "boom$([char]27)`n$('x' * 2000)" }
      Invoke-SyntheticStart -Run (Get-SyntheticRun -Case @("C-002")) | Out-Null
      Mock Write-VmBatchGuestStamp { throw "boom$([char]27)`n$('x' * 2000)" }
      Invoke-SyntheticStart -Run (Get-SyntheticRun -Case @("C-002")) | Out-Null

      $shown = @($script:warnings | Where-Object { $_ -like "*boom*" })
      $shown.Count | Should -Be 5
      foreach ($text in $shown) {
        $text | Should -Not -Match "[\x00-\x1f]"
        $text.Length | Should -BeLessThan 700
      }
    }

    It "removes control characters from what a failed check of a resume says" {
      $run = Get-WaitingRun
      $script:warnings = New-Object System.Collections.Generic.List[string]
      Mock Write-Warning { $script:warnings.Add($Message) }
      Mock Test-VmBatchPrecondition { throw "boom$([char]27)`n$('x' * 2000)" }

      Resume-SyntheticRun -Run $run | Out-Null

      $shown = @($script:warnings | Where-Object { $_ -like "*boom*" })
      $shown.Count | Should -Be 1
      $shown[0] | Should -Not -Match "[\x00-\x1f]"
      $shown[0].Length | Should -BeLessThan 700
    }
  }

  Context "the stamp that is read from the guest" {
    It "removes control characters from why it cannot be read" {
      $script:warnings = New-Object System.Collections.Generic.List[string]
      Mock Write-Warning { $script:warnings.Add($Message) }
      Mock Invoke-VmBatchWithSession { throw "boom$([char]27)`n$('x' * 2000)" }

      Get-VmBatchGuestStamp -StartInput ([pscustomobject]@{}) | Should -BeNullOrEmpty

      $script:warnings.Count | Should -Be 1
      $script:warnings[0] | Should -Not -Match "[\x00-\x1f]"
      $script:warnings[0].Length | Should -BeLessThan 700
    }
  }

  Context "the entry script" {
    BeforeAll {
      $script:entry = Join-Path $repoRoot "scripts\vm-batch.ps1"
      . $script:entry
    }

    BeforeEach {
      $script:called = $null
      $script:outcome = "awaiting-human"
      Mock Get-VmVerifySessionCredential {
        New-Object System.Management.Automation.PSCredential("asked", (New-Object System.Security.SecureString))
      }
      foreach ($name in @("Invoke-VmBatchStart", "Invoke-VmBatchResume", "Invoke-VmBatchRestore")) {
        Mock $name {
          $script:called = [pscustomobject]@{
            StartInput = $StartInput; RunsRoot = $RunsRoot; Results = $ResultsDirectory; RunId = $RunId
          }
          Get-VmBatchOutcome -Outcome $script:outcome -Stage 2 -Message "why" `
            -Failures @([pscustomobject]@{ Condition = 3; Message = "the stamp" })
        }
      }

      function Get-TestEntryInput {
        return @{
          VMName = "verify-vm"; VMId = $VmBatchSyntheticVMId.ToUpperInvariant(); PackagePath = "C:\host\verify.zip"
          PackageSha256 = $VmBatchSyntheticSha; CheckpointName = "pre-run"; PlanPath = "plan.json"
          ResultsDirectory = "C:\host\results"
        }
      }
    }

    It "asks for the credential and starts with the records of the VM" {
      $inputs = Get-TestEntryInput

      (Invoke-VmBatchEntry -Operation "start" @inputs).Outcome | Should -Be "awaiting-human"

      Should -Invoke Invoke-VmBatchStart -Times 1 -Exactly
      $script:called.StartInput.Credential.UserName | Should -Be "asked"
      $script:called.StartInput.VMId | Should -Be $VmBatchSyntheticVMId
      [System.IO.Path]::IsPathRooted($script:called.StartInput.PlanPath) | Should -BeTrue
      $script:called.RunsRoot | Should -Be (Get-VmBatchRunsRoot -VMId $VmBatchSyntheticVMId)
      $script:called.Results | Should -Be "C:\host\results"
    }

    It "resumes and restores the run it is given" {
      $inputs = Get-TestEntryInput
      Invoke-VmBatchEntry -Operation "resume" -RunId "vm-20260101-0000abcd" @inputs | Out-Null
      $script:called.StartInput.RunId | Should -Be "vm-20260101-0000abcd"

      $script:outcome = "restored"
      Invoke-VmBatchEntry -Operation "restore" -VMName "verify-vm" -VMId $VmBatchSyntheticVMId `
        -RunId "vm-20260101-0000abcd" | Out-Null
      Should -Invoke Invoke-VmBatchRestore -Times 1 -Exactly
      $script:called.RunId | Should -Be "vm-20260101-0000abcd"
      Should -Invoke Get-VmVerifySessionCredential -Times 1 -Exactly
    }

    # The mocks also replace what the script defines again when it runs. They
    # take no variable of the test, because the script has a script scope of its
    # own.
    It "gives the switch and the arguments of the script to the operation" {
      Mock Invoke-VmBatchStart { Get-VmBatchOutcome -Outcome "awaiting-human" -Stage 10 }
      Mock Invoke-VmBatchResume { Get-VmBatchOutcome -Outcome "awaiting-human" -Stage 10 }
      Mock Invoke-VmBatchRestore { Get-VmBatchOutcome -Outcome "restored" -Stage 12 }
      $inputs = Get-TestEntryInput
      $credential = New-Object System.Management.Automation.PSCredential(
        "given", (New-Object System.Security.SecureString))

      (& $script:entry -Start -Credential $credential @inputs).Outcome | Should -Be "awaiting-human"
      Should -Invoke Invoke-VmBatchStart -Times 1 -Exactly -ParameterFilter {
        $StartInput.VMName -ceq "verify-vm" -and $StartInput.VMId -ceq $VmBatchSyntheticVMId -and
        $StartInput.PackagePath -ceq "C:\host\verify.zip" -and $StartInput.PackageSha256 -eq $VmBatchSyntheticSha -and
        $StartInput.CheckpointName -ceq "pre-run" -and (Split-Path -Leaf $StartInput.PlanPath) -ceq "plan.json" -and
        $StartInput.Credential.UserName -ceq "given" -and $ResultsDirectory -ceq "C:\host\results"
      }

      & $script:entry -Resume -RunId "vm-20260101-0000abcd" -Credential $credential @inputs | Out-Null
      Should -Invoke Invoke-VmBatchResume -Times 1 -Exactly -ParameterFilter {
        $StartInput.RunId -ceq "vm-20260101-0000abcd"
      }

      & $script:entry -Restore -VMName "verify-vm" -VMId $VmBatchSyntheticVMId -RunId "vm-20260101-0000ffff" `
        -ResultsDirectory "C:\host\results" | Out-Null
      Should -Invoke Invoke-VmBatchRestore -Times 1 -Exactly -ParameterFilter {
        $VMName -ceq "verify-vm" -and $VMId -ceq $VmBatchSyntheticVMId -and
        $RunId -ceq "vm-20260101-0000ffff" -and $ResultsDirectory -ceq "C:\host\results"
      }
    }

    It "takes no argument that it does not know, so -WhatIf restores nothing" {
      $script:outcome = "restored"
      $restore = @{ Restore = $true; VMName = "verify-vm"; VMId = $VmBatchSyntheticVMId }
      { & $script:entry @restore -RunId "vm-20260101-0000abcd" -WhatIf } |
        Should -Throw -ExpectedMessage "*WhatIf*"
      { & $script:entry @restore -RunId "vm-20260101-0000abcd" extra } |
        Should -Throw -ExpectedMessage "*extra*"

      Should -Invoke Invoke-VmBatchRestore -Times 0 -Exactly
    }

    It "returns the outcome and then fails when the batch did not get through" {
      foreach ($name in @("stopped", "resume-refused", "restore-failed", "restore-not-closable")) {
        $script:outcome = $name
        $returned = New-Object System.Collections.Generic.List[object]
        $inputs = Get-TestEntryInput

        { Invoke-VmBatchEntry -Operation "start" @inputs | ForEach-Object { $returned.Add($_) } } |
          Should -Throw -ExpectedMessage "*$name. why condition 3: the stamp*"

        $returned[0].Outcome | Should -Be $name
      }
    }

    It "takes the example plan of the runbook" {
      $runbook = [System.IO.File]::ReadAllText((Join-Path $repoRoot "docs\handoff\hyper-v-tip-verification.md"),
        [System.Text.Encoding]::UTF8)
      $found = [regex]::Match($runbook, '(?s)## VM [^\r\n]*vm-batch\.ps1.*?```json\r?\n(.*?)```')
      $path = Join-Path $TestDrive "runbook-plan.json"
      [System.IO.File]::WriteAllText($path, $found.Groups[1].Value, (New-Object System.Text.UTF8Encoding($false)))

      $plan = Read-VmBatchPlan -Path $path

      ($plan.Cases | ForEach-Object { $_.Id }) -join " " |
        Should -Be "diag scenario.nihongo C-001 C-002 human.candidate-window"
    }

    It "refuses inputs before anything is called" {
      $inputs = Get-TestEntryInput
      $inputs.VMName = "verify*"
      { Invoke-VmBatchEntry -Operation "start" @inputs } | Should -Throw -ExpectedMessage "*-VMName*"
      $inputs = Get-TestEntryInput
      $inputs.VMId = "not-a-guid"
      { Invoke-VmBatchEntry -Operation "restore" -RunId "vm-20260101-0000abcd" @inputs } |
        Should -Throw -ExpectedMessage "*-VMId is required*"
      $inputs = Get-TestEntryInput
      { Invoke-VmBatchEntry -Operation "restore" -RunId "vm-20260101-0000abcd" @inputs } |
        Should -Throw -ExpectedMessage "*-Restore takes only*"
      { & $script:entry } | Should -Throw -ExpectedMessage "*exactly one of*"
      { & $script:entry -Start -Restore } | Should -Throw -ExpectedMessage "*exactly one of*"

      Should -Invoke Invoke-VmBatchStart -Times 0 -Exactly
      Should -Invoke Invoke-VmBatchRestore -Times 0 -Exactly
    }
  }

  Context "the names that become guest paths" {
    It "refuses a package or a fixture with a name that cannot be used" {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      $rows = @(@("a b.zip", ""), @("verify.zip", "a&b.json"), @("batch.zip", ""), @("RUNS.zip", ""), @("runs..zip", ""),
        @("batch..zip", ""))
      foreach ($row in $rows) {
        $fixture = if ($row[1]) { [pscustomobject]@{ Path = (Join-Path $root $row[1]); Sha256 = "cd" * 32 } }
        $plan = [pscustomobject]@{ Cases = @([pscustomobject]@{ Id = "C-002"; Fixture = $fixture }) }
        $startInput = [pscustomobject]@{ PackagePath = Join-Path $root $row[0]; PackageSha256 = "ab" * 32 }

        $result = Test-VmBatchArtifact -StartInput $startInput -Plan $plan

        $result.Ok | Should -BeFalse
        $result.Message | Should -BeLike "*may hold only letters*"
      }
    }
  }

}
