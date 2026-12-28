Describe "VM batch judgements (vm-batch-runner-design.md 7.3, 8.1 and 8.2)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-judge.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $plan = Read-VmBatchPlan -Path (Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "plan.json") `
        -Case @("diag", "scenario.nihongo", "C-001", "C-002",
          (Get-VmBatchSyntheticCase -Id "C-011" -Change @{
              side_effects = @("clipboard"); order = "after C-002"; cleanup = "the case restores it"
            }), "human.feel"))
    $caseOf = @{}
    foreach ($case in $plan.Cases) { $caseOf[$case.Id] = $case }

    $healthy = [pscustomobject]@{
      InputMethodIsAzooKey = $true; PreconditionsMet = $true
      ForeignOperationDetected = $false; HostRestarted = $false
    }
    $artifact = @{ path = "report.json"; format = "compat_report"; sha256 = $VmBatchSyntheticSha }

    function Get-Observation {
      param([hashtable]$Change = @{})
      $observation = @{
        Completion = "exited"; ExitCode = 0; ReportText = ""; DiagText = ""; Artifacts = @($artifact)
      }
      foreach ($entry in $Change.GetEnumerator()) { $observation[$entry.Key] = $entry.Value }
      return [pscustomobject]$observation
    }

    function Get-Result {
      param(
        [string]$CaseId, [hashtable]$Report = @{}, [hashtable]$Change = @{}, $AfterCase = $healthy)
      $reportId = if ($CaseId -like "scenario.*") { "scenario" } else { $CaseId }
      $text = Get-VmBatchSyntheticReport -CaseId $reportId @Report
      $statuses = @(($text | ConvertFrom-Json).results | ForEach-Object { $_.status })
      $exit = if ($statuses -contains "fail") { 1 } elseif ($statuses -contains "failing-skip") { 2 } else { 0 }
      $merged = @{ ReportText = $text; ExitCode = $exit }
      foreach ($entry in $Change.GetEnumerator()) { $merged[$entry.Key] = $entry.Value }
      return Resolve-VmBatchCaseResult -Case $caseOf[$CaseId] -Target "notepad" `
        -Observation (Get-Observation -Change $merged) -AfterCase $AfterCase
    }

    function Get-After {
      param([hashtable]$Change)
      $after = @{
        InputMethodIsAzooKey = $true; PreconditionsMet = $true
        ForeignOperationDetected = $false; HostRestarted = $false
      }
      foreach ($entry in $Change.GetEnumerator()) { $after[$entry.Key] = $entry.Value }
      return [pscustomobject]$after
    }
  }

  Context "case states (design 8.2)" {
    It "keeps the runner's pass and fail" {
      $pass = Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" }
      $pass.status | Should -Be "pass"
      $pass.runner_status | Should -Be "pass"
      $pass.report_schema_version | Should -Be 1
      $pass.observations.duration_ms | Should -Be 7
      $pass.prerequisite.status | Should -Be "pass"

      $fail = Get-Result -CaseId "C-002" -Report @{
        Status = "fail"; Reason = "expected-commit-not-observed"; Prerequisite = "pass"
      }
      $fail.status | Should -Be "fail"
      $fail.reason | Should -Be "expected-commit-not-observed"
    }

    It "maps failing-skip to unobservable with the runner's reason_code" {
      $result = Get-Result -CaseId "C-002" -Report @{
        Status = "failing-skip"; Reason = "focus-lost"; Prerequisite = "pass"
      }
      $result.status | Should -Be "unobservable"
      $result.reason | Should -Be "focus-lost"
      $result.runner_status | Should -Be "failing-skip"
    }

    It "maps baseline-case-excluded to blocked" {
      $result = Get-Result -CaseId "C-002" -Report @{ Status = "failing-skip"; Reason = "baseline-case-excluded" }
      $result.status | Should -Be "blocked"
      $result.reason | Should -Be "baseline-case-excluded"
    }

    It "never writes a reason that is not listed" {
      $result = Get-Result -CaseId "C-002" -Report @{
        Status = "fail"; Reason = "C:\Users\someone"; Prerequisite = "pass"
      }
      $result.reason | Should -Be "unlisted-reason"
    }

    It "completes diag only when its output is read, kept, and the guest was checked" {
      $change = @{ DiagText = (Get-VmBatchSyntheticDiag) }
      $done = Resolve-VmBatchCaseResult -Case $caseOf["diag"] -Target "notepad" `
        -Observation (Get-Observation -Change $change) -AfterCase $healthy
      $done.status | Should -Be "completed"
      $done.reason | Should -Be $null
      ($done.diag_checks | ForEach-Object { "$($_.id)=$($_.status)" }) -join "," |
        Should -Be "D-001=ok,D-007=warning"

      $checks = @(
        @(@{ DiagText = "" }, "error", "runner-output-missing"),
        @(@{ DiagText = "not json" }, "error", "runner-report-mismatch"),
        @(@{ DiagText = '{"checks":[{"id":"X-1","status":"ok"}]}' }, "error", "runner-report-mismatch"),
        @(@{ DiagText = '{"checks":[{"id":"D-099","status":"ok"}]}' }, "error", "runner-report-mismatch"),
        @(@{ DiagText = (Get-VmBatchSyntheticDiag); Artifacts = @() }, "error", "runner-output-missing"),
        @(@{ DiagText = (Get-VmBatchSyntheticDiag); Completion = "guest-timeout" }, "timeout", "case-time-limit"))
      foreach ($check in $checks) {
        $result = Resolve-VmBatchCaseResult -Case $caseOf["diag"] -Target "notepad" `
          -Observation (Get-Observation -Change $check[0]) -AfterCase $healthy
        "$($result.status) $($result.reason)" | Should -Be "$($check[1]) $($check[2])"
      }

      $unchecked = Resolve-VmBatchCaseResult -Case $caseOf["diag"] -Target "notepad" `
        -Observation (Get-Observation -Change $change) -AfterCase $null
      "$($unchecked.status) $($unchecked.reason)" | Should -Be "unobservable precondition-not-met"
    }

    It "is error for exit 64 or 70, missing output, a mismatch, and a crash" {
      $good = Get-VmBatchSyntheticReport -CaseId "C-002" -Prerequisite "pass"
      $otherCase = Get-VmBatchSyntheticReport -CaseId "C-003" -Prerequisite "pass"
      $otherTarget = Get-VmBatchSyntheticReport -CaseId "C-002" -Prerequisite "pass" -Target "edge"
      $newSchema = Get-VmBatchSyntheticReport -CaseId "C-002" -Prerequisite "pass" -SchemaVersion 2
      $checks = @(
        @(@{ ExitCode = 64; ReportText = $good }, "runner-exit-error"),
        @(@{ ExitCode = 70; ReportText = $good }, "runner-exit-error"),
        @(@{ ReportText = "" }, "runner-output-missing"),
        @(@{ ReportText = $good; Artifacts = @() }, "runner-output-missing"),
        @(@{ ReportText = $good; Artifacts = @($artifact, @{ path = "..\x"; format = "log"; sha256 = "" }) },
          "runner-output-missing"),
        @(@{ ExitCode = 1; ReportText = $good }, "runner-report-mismatch"),
        @(@{ ReportText = $otherCase }, "runner-report-mismatch"),
        @(@{ ReportText = $otherTarget }, "runner-report-mismatch"),
        @(@{ ReportText = $newSchema }, "runner-report-mismatch"),
        @(@{ ReportText = "{}" }, "runner-report-mismatch"),
        @(@{ ExitCode = 3; ReportText = $good }, "runner-crashed"),
        @(@{ ExitCode = -1073740791; ReportText = $good }, "runner-crashed"),
        @(@{ ExitCode = $null; ReportText = $good }, "runner-crashed"))
      foreach ($check in $checks) {
        $result = Resolve-VmBatchCaseResult -Case $caseOf["C-002"] -Target "notepad" `
          -Observation (Get-Observation -Change $check[0]) -AfterCase $healthy
        "$($result.status) $($result.reason)" | Should -Be "error $($check[1])"
      }
    }

    It "is error when an operation from outside was detected, whatever the runner said" {
      $result = Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" } `
        -AfterCase (Get-After -Change @{ ForeignOperationDetected = $true })
      "$($result.status) $($result.reason)" | Should -Be "error foreign-operation-detected"
      $result.runner_status | Should -Be $null
    }

    It "is timeout or error when the case did not exit" {
      $checks = @(
        @("guest-timeout", "timeout case-time-limit"),
        @("host-timeout", "timeout guest-not-responding"),
        @("connection-lost", "error guest-connection-lost"),
        @("stopped-by-person", "interrupted stopped-by-person"))
      foreach ($check in $checks) {
        $result = Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" } `
          -Change @{ Completion = $check[0] } -AfterCase $null
        "$($result.status) $($result.reason)" | Should -Be $check[1]
      }
      { Get-Result -CaseId "C-002" -Change @{ Completion = "done" } } |
        Should -Throw -ExpectedMessage "*Unknown completion*"
    }

    It "records a Host restart as an observation" {
      $result = Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" } `
        -AfterCase (Get-After -Change @{ HostRestarted = $true })
      $result.status | Should -Be "pass"
      $result.observations.host_restarted | Should -Be $true
    }
  }

  Context "words from outside (design 8.3)" {
    It "replaces a reason word of the prerequisite that is not listed" {
      $result = Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass"; PrerequisiteReason = "C:\\someone\\x" }
      $result.prerequisite.reason | Should -Be "unlisted-reason"
    }

    It "takes no diag check ID that only a culture comparison accepts" {
      $text = (Get-VmBatchSyntheticDiag).Replace("D-001", "D-001$([char]0x00AD)")
      $result = Resolve-VmBatchCaseResult -Case $caseOf["diag"] -Target "notepad" `
        -Observation (Get-Observation -Change @{ DiagText = $text }) -AfterCase $healthy
      "$($result.status) $($result.reason)" | Should -Be "error runner-report-mismatch"
    }
  }

  Context "downgrades (design 8.1)" {
    It "row 1: the input method is not azooKey after the case, for pass and fail" {
      foreach ($status in @("pass", "fail")) {
        $result = Get-Result -CaseId "C-002" -Report @{ Status = $status; Prerequisite = "pass" } `
          -AfterCase (Get-After -Change @{ InputMethodIsAzooKey = $false })
        "$($result.status) $($result.reason)" | Should -Be "unobservable input-method-changed"
        $result.runner_status | Should -Be $status
      }
    }

    It "says precondition-not-met when the input method cannot be read back (design 8.2)" {
      foreach ($status in @("pass", "fail")) {
        foreach ($case in @("C-002", "scenario.nihongo")) {
          $result = Get-Result -CaseId $case -Report @{ Status = $status; Prerequisite = "pass" } `
            -AfterCase (Get-After -Change @{ InputMethodIsAzooKey = $null })
          "$($result.status) $($result.reason)" | Should -Be "unobservable precondition-not-met"
        }
      }
      (Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" } -AfterCase $null).reason |
        Should -Be "precondition-not-met"
    }

    It "row 2: the prerequisite C-001 did not pass or has no result, for pass and fail" {
      foreach ($status in @("pass", "fail")) {
        foreach ($prerequisite in @("fail", "failing-skip", "")) {
          $result = Get-Result -CaseId "C-002" -Report @{ Status = $status; Prerequisite = $prerequisite }
          "$($result.status) $($result.reason)" | Should -Be "unobservable prerequisite-not-passed"
        }
      }
    }

    It "row 2 does not apply to C-001, C-011, or a scenario" {
      foreach ($id in @("C-001", "C-011", "scenario.nihongo")) {
        foreach ($status in @("pass", "fail")) {
          (Get-Result -CaseId $id -Report @{ Status = $status }).status | Should -Be $status
        }
      }
    }

    It "row 2 applies when the runner added C-001 to a case that the list says has none" {
      $result = Get-Result -CaseId "C-011" -Report @{ Prerequisite = "fail" }
      "$($result.status) $($result.reason)" | Should -Be "unobservable prerequisite-not-passed"
    }

    It "row 3: a scenario pass without the planned TIP events" {
      foreach ($events in @(@(), @("input_gate"))) {
        $result = Get-Result -CaseId "scenario.nihongo" -Report @{ TipEvents = $events }
        "$($result.status) $($result.reason)" | Should -Be "unobservable tsf-path-not-observed"
        $result.runner_status | Should -Be "pass"
      }
    }

    It "row 3 keeps a scenario fail" {
      $result = Get-Result -CaseId "scenario.nihongo" -Report @{ Status = "fail"; TipEvents = @() }
      $result.status | Should -Be "fail"
      $result.observations.actual_code_points | Should -Be 3
      $result.observations.expected_code_points | Should -Be 3
    }

    It "takes the first row that applies" {
      $result = Get-Result -CaseId "C-002" -AfterCase (Get-After -Change @{ InputMethodIsAzooKey = $false })
      $result.reason | Should -Be "input-method-changed"
    }

    It "does not keep a pass or fail when the guest checks are missing" {
      (Get-Result -CaseId "C-002" -Report @{ Prerequisite = "pass" } -AfterCase $null).status |
        Should -Be "unobservable"
      $unchecked = Get-Result -CaseId "C-002" -Report @{ Status = "fail"; Prerequisite = "pass" } `
        -AfterCase (Get-After -Change @{ ForeignOperationDetected = $null })
      "$($unchecked.status) $($unchecked.reason)" | Should -Be "unobservable precondition-not-met"
    }
  }

  Context "states from the journal, resume, and close (design 6.2, 7.3, 8.2)" {
    BeforeAll {
      $runId = "vm-20260101-0000abcd"
      $nonce = "a" * 32

      # A run that finished the given steps and cases. Each case is @(id, status, reason);
      # "open" leaves the start without an end. Artifacts are real files.
      function Get-SampleRun {
        param([object[]]$Case = @(), [string[]]$Outcome = @("ok", "ok", "ok", "ok", "ok", "ok", "ok"))
        $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
        $results = Join-Path $root "results"
        New-Item -ItemType Directory -Path $results -Force | Out-Null
        $directory = Join-Path $root $runId
        $writer = Initialize-VmBatchJournal -RunDirectory $directory -PlanBytes $plan.Bytes -Header @{
          run_id = $runId; vm_id = $VmBatchSyntheticVMId; checkpoint_id = $VmBatchSyntheticCheckpointId
          checkpoint_ids_at_start = [string[]]@($VmBatchSyntheticCheckpointId); zip_sha256 = $VmBatchSyntheticSha
          commit = $VmBatchSyntheticCommit; plan_sha256 = $plan.Sha256; stamp_nonce = $nonce
        }
        $serial = Write-VmBatchJournalEvent -Writer $writer -Name "stamp-placed"
        for ($step = 1; $step -le $Outcome.Count; $step++) {
          Write-VmBatchJournalEvent -Writer $writer -Name "step-started" -Data @{ step = $step } | Out-Null
          Write-VmBatchJournalEvent -Writer $writer -Name "step-ended" `
            -Data @{ step = $step; outcome = $Outcome[$step - 1] } | Out-Null
        }
        $attempts = @{}
        foreach ($item in $Case) {
          $id = $item[0]
          if ($item[1] -eq "not-started") {
            Write-VmBatchJournalEvent -Writer $writer -Name "case-not-started" `
              -Data @{ case_id = $id; status = $item[2]; reason = $item[3] } | Out-Null
            continue
          }
          $attempts[$id] = 1 + [int]$attempts[$id]
          $serial = Write-VmBatchJournalEvent -Writer $writer -Name "case-started" `
            -Data @{ case_id = $id; attempt = $attempts[$id] }
          if ($item[1] -eq "open") { continue }
          $output = Join-Path (Join-Path $results $id) "attempt-$($attempts[$id])"
          New-Item -ItemType Directory -Path $output -Force | Out-Null
          $file = Join-Path $output "report.json"
          "{}" | Set-Content -LiteralPath $file -Encoding ASCII
          Write-VmBatchJournalEvent -Writer $writer -Name "case-ended" -Data @{
            case_id = $id; attempt = $attempts[$id]; status = $item[1]; reason = $item[2]
            artifacts = @(@{
                path = "report.json"; format = "compat_report"
                sha256 = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
              })
          } | Out-Null
        }
        return [pscustomobject]@{
          Directory = $directory; Results = $results; Writer = $writer
          Stamp = [pscustomobject]@{ RunId = $runId; Nonce = $nonce; Serial = $serial }
        }
      }

      function Get-Condition {
        param($Run, [hashtable]$Change = @{}, $Plan = $plan)
        $inputs = @{
          Journal = Read-VmBatchJournal -RunDirectory $Run.Directory; Plan = $Plan
          VMId = $VmBatchSyntheticVMId; CheckpointId = $VmBatchSyntheticCheckpointId
          PackageSha256 = $VmBatchSyntheticSha; Commit = $VmBatchSyntheticCommit
          Stamp = $Run.Stamp; ResultsDirectory = $Run.Results; Stage = "running"
        }
        foreach ($entry in $Change.GetEnumerator()) { $inputs[$entry.Key] = $entry.Value }
        return (@(Test-VmBatchResumeRecord @inputs | ForEach-Object { $_.Condition }) |
            Sort-Object -Unique) -join ","
      }

      function Get-State {
        param($Run)
        return Get-VmBatchCaseState -Plan $plan `
          -Events (Read-VmBatchJournal -RunDirectory $Run.Directory).Events
      }
    }

    It "keeps the last attempt and counts a start without an end as error" {
      $run = Get-SampleRun -Case @(
        @("C-002", "timeout", "case-time-limit"), @("C-002", "pass", "expected-commit-observed"),
        @("C-011", "open"))
      $states = Get-State -Run $run

      "$($states['C-002'].Status) $($states['C-002'].Attempts)" | Should -Be "pass 2"
      "$($states['C-011'].Status) $($states['C-011'].Reason) $($states['C-011'].Attempts)" |
        Should -Be "error case-end-not-recorded 1"
      $states["C-001"].Status | Should -Be $null
    }

    It "gives blocked and not_run no attempt, and keeps an earlier attempt over them" {
      $run = Get-SampleRun -Case @(
        @("C-001", "not-started", "blocked", "precondition-not-met"),
        @("C-002", "error", "runner-crashed"), @("C-002", "not-started", "blocked", "precondition-not-met"),
        @("C-011", "blocked", "baseline-case-excluded"),
        @("diag", "error", "runner-crashed"), @("diag", "blocked", "baseline-case-excluded"))
      $states = Get-State -Run $run

      "$($states['C-001'].Status) $($states['C-001'].Attempts)" | Should -Be "blocked 0"
      "$($states['C-002'].Status) $($states['C-002'].Attempts)" | Should -Be "error 1"
      "$($states['C-011'].Status) $($states['C-011'].Attempts)" | Should -Be "blocked 0"
      "$($states['diag'].Status) $($states['diag'].Attempts)" | Should -Be "error 1"
    }

    It "refuses a case that is not in the plan" {
      $run = Get-SampleRun -Case @(, @("C-012", "open"))
      { Get-State -Run $run } | Should -Throw -ExpectedMessage "*not in the plan*"
      Get-Condition -Run $run | Should -Be "1"
    }

    It "refuses a result that the batch never writes for the kind of the case" {
      $rows = @(
        @("C-002", "completed", $null), @("diag", "pass", "expected-commit-observed"),
        @("human.feel", "pass", "expected-commit-observed"))
      foreach ($row in $rows) {
        $run = Get-SampleRun -Case @(, $row)

        { Get-State -Run $run } | Should -Throw -ExpectedMessage "*does not fit the kind*"
        Get-Condition -Run $run | Should -Be "1"
      }
    }

    It "resumes a waiting run only when a case is left to run (design 6)" {
      $done = @(
        @("diag", "completed", $null), @("scenario.nihongo", "pass", "expected-commit-observed"),
        @("C-001", "pass", "expected-commit-observed"), @("C-002", "fail", "expected-commit-not-observed"),
        @("C-011", "pass", "expected-commit-observed"))
      $finished = Get-SampleRun -Case $done
      # The run ended before it began to wait, so the resume only hands it over.
      Get-Condition -Run $finished -Change @{ Stage = "running" } | Should -Be ""
      Get-Condition -Run $finished -Change @{ Stage = "awaiting_human" } | Should -Be "0"
      Get-Condition -Run $finished -Change @{ Stage = $null } | Should -Be "0"

      $left = Get-SampleRun -Case @(, @("C-002", "unobservable", "focus-lost"))
      Get-Condition -Run $left -Change @{ Stage = "awaiting_human" } | Should -Be ""
      # A started restore can only be finished (design 6), and a stage that
      # cannot be confirmed refuses as well (design 7.3).
      foreach ($stage in @("restoring", $null, "", "paused", "Running")) {
        Get-Condition -Run $left -Change @{ Stage = $stage } | Should -Be "0"
      }
    }

    It "runs again according to the table of 7.3" {
      $table = @(
        @("compat", "pass", $false), @("compat", "fail", $false), @("diag", "completed", $false),
        @("compat", "error", $true), @("compat", "interrupted", $true), @("compat", "timeout", $true),
        @("compat", "blocked", $true), @("compat", "unobservable", $true),
        @("compat", $null, $true), @("compat", "not_run", $true), @("human", $null, $false),
        @("human", "not_run", $false))
      foreach ($row in $table) {
        $state = [pscustomobject]@{ Kind = $row[0]; Status = $row[1] }
        "$($row[1])=$(Test-VmBatchCaseRunsOnResume -State $state)" | Should -Be "$($row[1])=$($row[2])"
      }
    }

    It "compares the stamp by ordinal characters" {
      $run = Get-SampleRun -Case @(, @("C-002", "open"))
      $mark = [string][char]0x00AD
      foreach ($name in @("RunId", "Nonce")) {
        $stamp = $run.Stamp.PSObject.Copy()
        $stamp.$name = $stamp.$name + $mark
        Get-Condition -Run $run -Change @{ Stamp = $stamp } | Should -Be "3"
      }
    }

    It "allows a resume when every condition holds" {
      $run = Get-SampleRun -Case @(@("diag", "completed", $null), @("C-002", "open"))
      Get-Condition -Run $run | Should -Be ""
    }

    It "condition 1: an undecidable or closed journal" {
      $closed = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $closed.Writer -Name "run-closed" `
        -Data @{ ending = "restored"; cleanup = "done" } | Out-Null
      Get-Condition -Run $closed | Should -Be "1"

      $empty = Get-SampleRun
      Set-Content -LiteralPath (Join-Path $empty.Directory "journal-0002.jsonl") -Value "x" -Encoding ASCII
      Get-Condition -Run $empty | Should -Be "1"
    }

    It "condition 2: each input that differs from the header, or could not be read" {
      $run = Get-SampleRun
      foreach ($name in @("VMId", "CheckpointId", "PackageSha256", "Commit")) {
        foreach ($value in @(("0" * 40), $null)) {
          Get-Condition -Run $run -Change @{ $name = $value } | Should -Be "2"
        }
      }
      $other = $plan.PSObject.Copy()
      $other.Sha256 = "cd" * 32
      Get-Condition -Run $run -Plan $other | Should -Be "2"
    }

    It "condition 3: the stamp must match the last case that was started" {
      $run = Get-SampleRun -Case @(@("C-002", "error", "runner-crashed"), @("C-002", "open"))
      $good = $run.Stamp
      $stamps = @(
        $null,
        [pscustomobject]@{ RunId = "vm-20260101-0000ffff"; Nonce = $good.Nonce; Serial = $good.Serial },
        [pscustomobject]@{ RunId = $good.RunId; Nonce = "b" * 32; Serial = $good.Serial },
        # Stopped after the start was recorded and before the stamp was renewed.
        [pscustomobject]@{ RunId = $good.RunId; Nonce = $good.Nonce; Serial = $good.Serial - 2 })
      foreach ($stamp in $stamps) { Get-Condition -Run $run -Change @{ Stamp = $stamp } | Should -Be "3" }
    }

    It "condition 3: before the first case the stamp carries the serial of stamp-placed" {
      $run = Get-SampleRun
      $run.Stamp.Serial | Should -Be 2
      Get-Condition -Run $run | Should -Be ""
      $run.Stamp.Serial = 3
      Get-Condition -Run $run | Should -Be "3"
    }

    It "condition 4: the preparation must be recorded to its end" {
      foreach ($outcome in @(
          @("ok", "ok", "ok", "ok", "ok", "ok"),
          @("ok", "failed"),
          @("ok", "ok", "ok", "skipped", "ok", "ok", "ok"),
          @("ok", "ok", "ok", "ok", "ok", "skipped", "ok"))) {
        Get-Condition -Run (Get-SampleRun -Outcome $outcome) | Should -Be "4"
      }
    }

    It "condition 4: step 4 may be skipped only when the plan has no scenario" {
      $run = Get-SampleRun -Outcome @("ok", "ok", "ok", "skipped", "ok", "ok", "ok")
      $without = $plan.PSObject.Copy()
      $without.HasScenario = $false
      Get-Condition -Run $run -Plan $without | Should -Be ""
    }

    It "condition 5: an operation from outside is recorded" {
      $run = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $run.Writer -Name "foreign-operation" | Out-Null
      Get-Condition -Run $run | Should -Be "5"
    }

    It "condition 6: an artifact of a finished case is missing or changed" {
      $changed = Get-SampleRun -Case @(, @("C-002", "pass", "expected-commit-observed"))
      Set-Content -LiteralPath (Join-Path $changed.Results "C-002\attempt-1\report.json") -Value "[]"
      Get-Condition -Run $changed | Should -Be "6"

      $removed = Get-SampleRun -Case @(, @("C-002", "fail", "expected-commit-not-observed"))
      Remove-Item -LiteralPath (Join-Path $removed.Results "C-002\attempt-1\report.json")
      Get-Condition -Run $removed | Should -Be "6"

      $unrecorded = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $unrecorded.Writer -Name "case-started" `
        -Data @{ case_id = "C-002"; attempt = 1 } | Out-Null
      $unrecorded.Stamp.Serial = $unrecorded.Writer.NextSequence - 1
      Write-VmBatchJournalEvent -Writer $unrecorded.Writer -Name "case-ended" `
        -Data @{ case_id = "C-002"; attempt = 1; status = "pass"; reason = "expected-commit-observed" } |
        Out-Null
      Get-Condition -Run $unrecorded | Should -Be "6"
    }

    It "conditions 5 and 7: the guest checks must answer" {
      $rows = @(
        @($true, $false, ""), @($false, $false, "7"), @($null, $false, "7"),
        @($true, $true, "5"), @($true, $null, "5"), @($null, $null, "5,7"))
      foreach ($row in $rows) {
        $failures = @(Test-VmBatchResumeGuest -OwnRunSettled $row[0] -ForeignOperationDetected $row[1])
        ($failures | ForEach-Object { $_.Condition }) -join "," | Should -Be $row[2]
      }
    }

    It "closes a restored run: an open case is error and the rest not_run" {
      $run = Get-SampleRun -Case @(@("diag", "completed", $null), @("C-002", "open"))
      $lines = @(Get-VmBatchCloseEvent -Journal (Read-VmBatchJournal -RunDirectory $run.Directory) -Plan $plan)

      ($lines | ForEach-Object { "$($_.Data.case_id) $($_.Data.status) $($_.Data.reason)" }) -join "; " |
        Should -Be ("scenario.nihongo not_run run-closed-before-case; C-001 not_run run-closed-before-case; " +
          "C-002 error case-end-not-recorded; C-011 not_run run-closed-before-case; " +
          "human.feel not_run human-check-required")
    }

    It "keeps run-interrupted as the reason when a person stopped the run" {
      $run = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $run.Writer -Name "run-stopped-by-person" | Out-Null
      $lines = @(Get-VmBatchCloseEvent -Journal (Read-VmBatchJournal -RunDirectory $run.Directory) -Plan $plan)

      ($lines | ForEach-Object { $_.Data.reason } | Sort-Object -Unique) -join "," |
        Should -Be "human-check-required,run-interrupted"
    }
  }
}
