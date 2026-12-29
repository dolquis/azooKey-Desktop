# The values of BeforeAll are read by the It blocks.
[Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseDeclaredVarsMoreThanAssignments", "")]
param()

Describe "VM batch evidence JSON (vm-batch-runner-design.md 8.3 and 8.4)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-evidence.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $contract = Join-Path $PSScriptRoot "fixtures\evidence-contract"
    $checker = Join-Path $contract "scripts\evidence_contract.py"
    $runId = "vm-20000101-0123abcd"

    # Identifiers planted where the adapter must not copy from. All invented.
    $secretVM = "secretvm-kestrel"
    $secretUser = "secretuser-heron"
    $secretText = "secretbody-osprey"

    function Get-Sha {
      param([string]$Digit)
      return $Digit * 64
    }

    function Get-Artifact {
      param([string]$Format = "compat_report.1", [string]$Name = "report.json")
      return @{ path = $Name; format = $Format; sha256 = (Get-Sha "c") }
    }

    function Get-Attempt {
      param([string]$CaseId, [hashtable]$Data, [int]$Attempt = 1)
      $ended = @{ case_id = $CaseId; attempt = $Attempt }
      foreach ($entry in $Data.GetEnumerator()) { $ended[$entry.Key] = $entry.Value }
      return @(
        @{ Name = "case-started"; Data = @{ case_id = $CaseId; attempt = $Attempt } },
        @{ Name = "case-ended"; Data = $ended })
    }

    # Writes a run directory with the journal functions of the runner.
    function Get-SyntheticRecord {
      param(
        [object[]]$Case,
        [object[]]$Line = @(),
        [AllowNull()]$Baseline = @{
          os_build = "26100.1234"; display_scale_percent = 150; live_conversion = $true; prediction = $false
        },
        [string]$Ending = "restored",
        [string]$Cleanup = "done",
        [hashtable]$PlanChange = @{}
      )

      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      $planPath = Write-VmBatchSyntheticPlan -Path (Join-Path $root "plan.json") -Case $Case -Change $PlanChange
      $plan = Read-VmBatchPlan -Path $planPath
      $run = Join-Path $root $runId
      $writer = Initialize-VmBatchJournal -RunDirectory $run -PlanBytes $plan.Bytes -Header @{
        run_id = $runId; vm_id = $VmBatchSyntheticVMId; checkpoint_id = $VmBatchSyntheticCheckpointId
        checkpoint_ids_at_start = [string[]]@($VmBatchSyntheticCheckpointId); zip_sha256 = (Get-Sha "a")
        commit = $VmBatchSyntheticCommit; plan_sha256 = $plan.Sha256; stamp_nonce = "0" * 32
      }
      if ($null -ne $Baseline) {
        Write-VmBatchJournalEvent -Writer $writer -Name "step-ended" `
          -Data @{ step = 7; outcome = "ok"; record = $Baseline } | Out-Null
      }
      foreach ($item in $Line) {
        Write-VmBatchJournalEvent -Writer $writer -Name $item.Name -Data $item.Data | Out-Null
      }
      if ($Ending) {
        Write-VmBatchJournalEvent -Writer $writer -Name "run-closed" `
          -Data @{ ending = $Ending; cleanup = $Cleanup } | Out-Null
      }
      return [pscustomobject]@{ Run = $run; Results = Join-Path $root "results" }
    }

    # Every state of the contract that the batch writes, and a diag with each
    # status of a check.
    function Get-FullRecord {
      $cases = @("diag", "scenario.nihongo", "C-001", "C-002", "C-003", "C-004", "C-005", "C-006",
        "C-007", "human.feel")
      $events = @()
      $events += Get-Attempt -CaseId "diag" -Data @{
        status = "completed"; reason = $null
        artifacts = @((Get-Artifact -Format "diag_report.1" -Name "diag.json"))
        observations = @{ host_restarted = $true }
        diag_checks = @(
          @{ id = "D-001"; status = "ok" }, @{ id = "D-002"; status = "error" },
          @{ id = "D-003"; status = "warning" }, @{ id = "D-004"; status = "brand_new" })
      }
      $events += Get-Attempt -CaseId "scenario.nihongo" -Data @{
        status = "pass"; reason = "expected-commit-observed"; report_schema_version = 1
        observations = @{ duration_ms = 7; actual_code_points = 3; expected_code_points = 3 }
        artifacts = @((Get-Artifact), (Get-Artifact -Format "png" -Name "shot.png"))
      }
      $events += Get-Attempt -CaseId "C-001" -Data @{
        status = "fail"; reason = "expected-commit-not-observed"; observations = @{ host_restarted = $true }
      }
      $events += Get-Attempt -CaseId "C-002" -Data @{ status = "unobservable"; reason = "focus-lost" }
      $events += Get-Attempt -CaseId "C-003" -Data @{ status = "blocked"; reason = "baseline-case-excluded" }
      $events += Get-Attempt -CaseId "C-004" -Data @{ status = "timeout"; reason = "case-time-limit" }
      $events += Get-Attempt -CaseId "C-005" -Data @{ status = "interrupted"; reason = "stopped-by-person" }
      $events += Get-Attempt -CaseId "C-006" -Data @{ status = "error"; reason = "runner-crashed" }
      $events += @{ Name = "case-not-started"; Data = @{ case_id = "C-007"; status = "blocked"; reason = "preparation-failed" } }
      $events += @{ Name = "case-not-started"; Data = @{ case_id = "human.feel"; status = "not_run"; reason = "human-check-required" } }
      return Get-SyntheticRecord -Case $cases -Line $events
    }

    function Export-Synthetic {
      param($Record, [switch]$Share, [hashtable]$Change = @{})
      $arguments = @{
        RunDirectory = $Record.Run; ResultsDirectory = $Record.Results; EnvironmentClass = "synthetic"
      }
      if ($Share) {
        $arguments.CheckerPath = $checker
        $arguments.VMName = $secretVM
        $arguments.GuestUserName = "SECRETHOST\$secretUser"
      }
      foreach ($entry in $Change.GetEnumerator()) { $arguments[$entry.Key] = $entry.Value }
      return Export-VmBatchEvidenceFile @arguments -WarningAction SilentlyContinue
    }

    function Read-Json {
      param([string]$Path)
      return [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    }

    function Get-CaseOf {
      param($Document, [string]$Id)
      return @($Document.cases | Where-Object { $_.id -ceq $Id })[0]
    }

    function Copy-Contract {
      $copy = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      Copy-Item -LiteralPath $contract -Destination $copy -Recurse
      return $copy
    }
  }

  It "has Python, without which the checker tests would prove nothing" {
    # Not skipped: a skip would read as success.
    Get-Command python -ErrorAction SilentlyContinue | Should -Not -BeNullOrEmpty
  }

  It "pins the checker and the schema of the fixtures" {
    $pin = Get-VmBatchEvidencePin
    $pin.Count | Should -Be 2
    foreach ($relative in $pin.Keys) {
      Get-VmBatchSha256 -Bytes (Get-VmBatchEvidenceLfByte -Path (Join-Path $contract $relative)) |
        Should -Be $pin[$relative]
    }
  }

  It "maps every state and passes the pinned checker" {
    $record = Get-FullRecord
    $result = Export-Synthetic -Record $record -Share
    $result.Message | Should -Be ""
    $result.Ok | Should -Be $true
    $result.SharedPath | Should -Be (Join-Path $record.Results "evidence.json")
    $shared = Read-Json $result.SharedPath

    $shared.schema_version | Should -Be 1
    $shared.run_id | Should -Be $runId
    $shared.source.commit | Should -Be $VmBatchSyntheticCommit
    $shared.environment.class | Should -Be "synthetic"
    $shared.environment.host | Should -Be "vm"
    $shared.environment.os.build | Should -Be "26100.1234"
    $shared.environment.tools.compat_test | Should -Be "1"
    $shared.environment.conditions.dpi_percent | Should -Be 150
    $shared.environment.conditions.live_conversion | Should -Be $true
    $shared.environment.conditions.prediction | Should -Be $false
    # On the text: PowerShell 7 reads a time back as a DateTime.
    $text = [System.IO.File]::ReadAllText($result.SharedPath)
    foreach ($key in @("started_at", "ended_at")) {
      $text | Should -Match "`"$key`": `"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z`""
    }
    $shared.cleanup | Should -Be "done"
    $shared.human_gate.status | Should -Be "pending"
    @($shared.PSObject.Properties.Name) -contains "local" | Should -Be $false

    $expected = @{
      "diag.D-001" = @("pass", $null, 1); "diag.D-002" = @("fail", "diag-check-failed", 1)
      "diag.D-003" = @("recorded", $null, 1); "diag.D-004" = @("unobservable", "diag-check-status-unknown", 1)
      "scenario.nihongo" = @("pass", "expected-commit-observed", 1)
      "C-001" = @("fail", "expected-commit-not-observed", 1); "C-002" = @("unobservable", "focus-lost", 1)
      "C-003" = @("blocked", "baseline-case-excluded", 0); "C-004" = @("timeout", "case-time-limit", 1)
      "C-005" = @("interrupted", "stopped-by-person", 1); "C-006" = @("error", "runner-crashed", 1)
      "C-007" = @("blocked", "preparation-failed", 0); "human.feel" = @("not_run", "human-check-required", 0)
    }
    @($shared.cases).Count | Should -Be $expected.Count
    foreach ($id in $expected.Keys) {
      $case = Get-CaseOf $shared $id
      "$id $($case.status)" | Should -Be "$id $($expected[$id][0])"
      "$id $($case.reason)" | Should -Be "$id $($expected[$id][1])"
      "$id $($case.attempts)" | Should -Be "$id $($expected[$id][2])"
    }

    $scenario = Get-CaseOf $shared "scenario.nihongo"
    $points = @($scenario.observations | Where-Object { $_.name -ceq "actual_code_points" })[0]
    $points.value | Should -Be 3
    $points.expected.value | Should -Be 3
    @($scenario.evidence).Count | Should -Be 2
    @((Get-CaseOf $shared "C-001").observations)[0].name | Should -Be "host_restarted"
    @((Get-CaseOf $shared "diag.D-003").observations | ForEach-Object { $_.name }) -join "," |
      Should -Be "host_restarted,warning"
    @((Get-CaseOf $shared "diag.D-001").observations)[0].name | Should -Be "host_restarted"

    # Only the reports keep a SHA-256, and the checker accepts null for the rest.
    $hashed = @($shared.evidence | Where-Object { $_.sha256 })
    @($hashed | ForEach-Object { $_.format } | Sort-Object) -join "," | Should -Be "compat_report.1,diag_report.1"
    $picture = @($shared.evidence | Where-Object { $_.format -ceq "png" })[0]
    $picture.sha256 | Should -BeNullOrEmpty
  }

  It "keeps planted identifiers and text out of the shareable form" {
    $secretPath = "C:\Users\$secretUser\Documents\$secretText.txt"
    $events = @()
    $events += Get-Attempt -CaseId "C-002" -Data @{
      status = "fail"; reason = "expected-commit-not-observed"
      message = $secretPath; details = "$secretVM $secretUser $secretText"
      observations = @{ duration_ms = 7; actual = $secretText; vm = $secretVM }
      artifacts = @(@{ path = "$secretUser/$secretText.txt"; format = $secretVM; sha256 = (Get-Sha "d") })
    }
    $events += @{ Name = "evidence-failed"; Data = @{ detail = "no file at $secretPath on $secretVM" } }
    $record = Get-SyntheticRecord -Case @("C-002", "scenario.nihongo") -Line $events -Baseline @{
      os_build = $secretVM; display_scale_percent = $secretUser; live_conversion = $secretText
      prediction = $secretPath; host_name = $secretVM
    }
    $result = Export-Synthetic -Record $record -Share
    $result.Ok | Should -Be $true
    $text = [System.IO.File]::ReadAllText($result.SharedPath, [System.Text.Encoding]::UTF8)
    foreach ($planted in @("secretvm", "kestrel", "secretuser", "heron", "secrethost", "secretbody", "osprey",
        $VmBatchSyntheticWord, $VmBatchSyntheticVMId, $VmBatchSyntheticCheckpointId, "Documents", "Users",
        [System.Environment]::UserName, [System.Environment]::MachineName)) {
      "$planted $($text.IndexOf($planted, [System.StringComparison]::OrdinalIgnoreCase))" | Should -Be "$planted -1"
    }
    $shared = $text | ConvertFrom-Json
    $shared.environment.os | Should -BeNullOrEmpty
    $shared.environment.conditions.dpi_percent | Should -BeNullOrEmpty
    $shared.environment.conditions.live_conversion | Should -BeNullOrEmpty
    @($shared.evidence)[0].format | Should -Be "other"
  }

  It "writes no shareable form when an identifier reaches a copied field" {
    $record = Get-SyntheticRecord -Case @("C-002") -PlanChange @{ machine_ref = $secretVM }
    $result = Export-Synthetic -Record $record -Share
    $result.Ok | Should -Be $false
    $result.Message | Should -Match "denied_value /environment/machine_ref"
    $result.Message.Contains($secretVM) | Should -Be $false
    Test-Path -LiteralPath (Join-Path $record.Results "evidence.json") | Should -Be $false
    @(Get-ChildItem -LiteralPath $record.Results -Filter "*.pending").Count | Should -Be 0
  }

  It "writes only the local form, marked unchecked, without a checker" {
    $record = Get-SyntheticRecord -Case @("C-002")
    $result = Export-VmBatchEvidenceFile -RunDirectory $record.Run -ResultsDirectory $record.Results `
      -WarningVariable warnings -WarningAction SilentlyContinue
    $result.Ok | Should -Be $true
    $result.SharedPath | Should -Be ""
    [string]$warnings | Should -Match "unchecked"
    $local = Read-Json $result.LocalPath
    $local.local.vm_id | Should -Be $VmBatchSyntheticVMId
    $local.environment.class | Should -Be "preliminary"
  }

  It "shares nothing when the checker or the schema is not the pinned one" {
    foreach ($relative in @("scripts\evidence_contract.py", "schemas\evidence\v1.schema.json")) {
      $copy = Copy-Contract
      [System.IO.File]::AppendAllText((Join-Path $copy $relative), "`n")
      $record = Get-SyntheticRecord -Case @("C-002")
      $result = Export-Synthetic -Record $record -Share -Change @{
        CheckerPath = (Join-Path $copy "scripts\evidence_contract.py")
      }
      $result.Ok | Should -Be $false
      $result.Message | Should -Match "pinned"
      $result.SharedPath | Should -Be ""
      Test-Path -LiteralPath (Join-Path $record.Results "evidence.json") | Should -Be $false
    }
  }

  It "accepts the pinned contract in a CRLF checkout" {
    $copy = Copy-Contract
    foreach ($relative in @((Get-VmBatchEvidencePin).Keys)) {
      $path = Join-Path $copy $relative
      $latin = [System.Text.Encoding]::GetEncoding(28591)
      $text = $latin.GetString((Get-VmBatchEvidenceLfByte -Path $path)).Replace("`n", "`r`n")
      [System.IO.File]::WriteAllBytes($path, $latin.GetBytes($text))
    }
    $record = Get-SyntheticRecord -Case @("C-002")
    $result = Export-Synthetic -Record $record -Share -Change @{
      CheckerPath = (Join-Path $copy "scripts\evidence_contract.py")
    }
    $result.Message | Should -Be ""
    $result.Ok | Should -Be $true
  }

  It "needs the VM and user names before it shares" {
    $record = Get-SyntheticRecord -Case @("C-002")
    foreach ($missing in @("VMName", "GuestUserName")) {
      $result = Export-Synthetic -Record $record -Share -Change @{ $missing = "" }
      $result.Ok | Should -Be $false
      $result.Message | Should -Match "deny list"
    }
  }

  It "does not share a run that is not closed" {
    $record = Get-SyntheticRecord -Case @("C-002", "human.feel") -Ending ""
    $result = Export-Synthetic -Record $record -Share
    $result.Ok | Should -Be $false
    $result.SharedPath | Should -Be ""
    $local = Read-Json $result.LocalPath
    $local.cleanup | Should -Be "not_done"
    $local.ended_at | Should -BeNullOrEmpty
    (Get-CaseOf $local "C-002").status | Should -Be "not_run"
    (Get-CaseOf $local "human.feel").reason | Should -Be "human-check-required"
  }

  It "says that the cleanup failed after a failed restore" {
    $record = Get-SyntheticRecord -Case @("C-002") -Ending "" -Line @(
      @{ Name = "restore-started"; Data = @{} }, @{ Name = "restore-failed"; Data = @{} })
    $result = Export-Synthetic -Record $record
    (Read-Json $result.LocalPath).cleanup | Should -Be "failed"
  }

  It "refuses each identifier that reaches a copied field" {
    $plain = @($secretVM, "SECRETHOST", $secretUser, $VmBatchSyntheticVMId, $VmBatchSyntheticCheckpointId)
    foreach ($identifier in $plain) {
      $record = Get-SyntheticRecord -Case @("C-002") -PlanChange @{ machine_ref = $identifier }
      $result = Export-Synthetic -Record $record -Share
      "$identifier $($result.Ok)" | Should -Be "$identifier False"
      $result.Message | Should -Match "denied_value /environment/machine_ref"
    }
  }

  It "puts the identifiers of this host on the deny list" {
    # The checker adds the host and user name itself, so the list is read directly.
    $terms = Get-VmBatchEvidenceDenyTerm -VMName $secretVM -GuestUserName "SECRETHOST\$secretUser" `
      -Header ([pscustomobject]@{ vm_id = $VmBatchSyntheticVMId; checkpoint_id = $VmBatchSyntheticCheckpointId })
    foreach ($expected in @($secretVM, "SECRETHOST\$secretUser", "SECRETHOST", $secretUser, $VmBatchSyntheticVMId,
        $VmBatchSyntheticCheckpointId, [System.Environment]::MachineName, [System.Net.Dns]::GetHostName(),
        [System.Environment]::UserName)) {
      "$expected $($terms -contains $expected)" | Should -Be "$expected True"
    }
  }

  It "maps the cleanup, the gates, the artifacts, and a stopped run" {
    $case = Get-VmBatchSyntheticCase -Id "C-002" -Change @{ fixture = @{ path = "f.txt"; sha256 = (Get-Sha "e") } }
    $record = Get-SyntheticRecord -Case @($case, "C-003") -PlanChange @{ gates = @() } `
      -Ending "restored_externally" -Cleanup "unknown" -Line @(@{ Name = "run-stopped-by-person"; Data = @{} })
    $result = Export-Synthetic -Record $record -Share
    $result.Message | Should -Be ""
    $shared = Read-Json $result.SharedPath
    $shared.cleanup | Should -Be "unknown"
    $shared.human_gate.status | Should -Be "not_required"
    @($shared.human_gate.gates).Count | Should -Be 0
    @($shared.artifacts | ForEach-Object { "$($_.role) $($_.sha256)" }) -join "," |
      Should -Be "package $(Get-Sha "a"),fixture $(Get-Sha "e")"
    (Get-CaseOf $shared "C-003").status | Should -Be "not_run"
    (Get-CaseOf $shared "C-003").reason | Should -Be "run-interrupted"
  }

  It "writes nothing for a journal of another run or VM" {
    $record = Get-SyntheticRecord -Case @("C-002")
    foreach ($change in @(@{ RunId = "vm-20000101-ffffffff"; VMId = $VmBatchSyntheticVMId },
        @{ RunId = $runId; VMId = "99999999-2222-3333-4444-555555555555" })) {
      $result = Export-Synthetic -Record $record -Change $change
      $result.Ok | Should -Be $false
      $result.Message | Should -Match "another"
      $result.LocalPath | Should -Be ""
    }
    (Export-Synthetic -Record $record -Change @{ RunId = $runId; VMId = $VmBatchSyntheticVMId }).Ok |
      Should -Be $true
  }

  It "reads a journal while it is written, and lets a line be appended while it is read" {
    $record = Get-SyntheticRecord -Case @("C-002") -Ending ""
    $path = Join-Path $record.Run "journal-0001.jsonl"
    $writing = New-Object System.IO.FileStream(
      $path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read)
    try {
      (Export-Synthetic -Record $record).Ok | Should -Be $true
    } finally {
      $writing.Dispose()
    }
    $reading = Open-VmBatchJournalReader -Path $path
    try {
      { Write-VmBatchDurableFile -Path $path -Mode ([System.IO.FileMode]::Open) -Bytes ([byte[]]@(10)) } |
        Should -Not -Throw
    } finally {
      $reading.Dispose()
    }
  }

  It "runs as the operation that names a run" {
    $record = Get-SyntheticRecord -Case @("C-002")
    $refused = Get-SyntheticRecord -Case @("C-002") -PlanChange @{ machine_ref = $secretUser }
    $script = Join-Path $repoRoot "scripts\vm-batch-export-evidence.ps1"
    $shell = (Get-Process -Id $PID).Path
    $programData = $env:ProgramData
    try {
      foreach ($entry in @(@{ Record = $record; Exit = 0 }, @{ Record = $refused; Exit = 1 })) {
        $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
        $runs = Join-Path $root "azookey-vm-verify\$VmBatchSyntheticVMId\runs"
        New-Item -ItemType Directory -Path $runs -Force | Out-Null
        Copy-Item -LiteralPath $entry.Record.Run -Destination $runs -Recurse
        $env:ProgramData = $root
        # Windows PowerShell 5.1 turns a redirected stderr line into an error.
        $previous = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        try {
          & $shell -NoProfile -ExecutionPolicy Bypass -File $script -VMId $VmBatchSyntheticVMId -RunId $runId `
            -CheckerPath $checker -VMName $secretVM -GuestUserName $secretUser `
            -ResultsDirectory (Join-Path $root "results") > $null 2>&1
          $exit = $LASTEXITCODE
        } finally {
          $ErrorActionPreference = $previous
        }
        $exit | Should -Be $entry.Exit
        Test-Path -LiteralPath (Join-Path $root "results\$runId\evidence.local.json") | Should -Be $true
        Test-Path -LiteralPath (Join-Path $root "results\$runId\evidence.json") | Should -Be ($entry.Exit -eq 0)
      }
    } finally {
      $env:ProgramData = $programData
    }
  }

  It "keeps the last attempt when a case could not start after a resume" {
    $events = @()
    $events += Get-Attempt -CaseId "C-002" -Data @{
      status = "timeout"; reason = "case-time-limit"; observations = @{ duration_ms = 9 }
    }
    $events += @{ Name = "case-not-started"; Data = @{ case_id = "C-002"; status = "blocked"; reason = "precondition-not-met" } }
    $record = Get-SyntheticRecord -Case @("C-002") -Line $events
    $case = Get-CaseOf (Read-Json (Export-Synthetic -Record $record).LocalPath) "C-002"
    $case.status | Should -Be "timeout"
    $case.attempts | Should -Be 1
    @($case.observations)[0].value | Should -Be 9
  }

  It "keeps the observations of the last attempt after a blocked result" {
    $events = @()
    $events += Get-Attempt -CaseId "C-002" -Data @{
      status = "unobservable"; reason = "focus-lost"; observations = @{ duration_ms = 9 }
    }
    $events += Get-Attempt -CaseId "C-002" -Attempt 2 -Data @{
      status = "blocked"; reason = "baseline-case-excluded"; observations = @{ duration_ms = 4 }
    }
    $record = Get-SyntheticRecord -Case @("C-002") -Line $events
    $case = Get-CaseOf (Read-Json (Export-Synthetic -Record $record).LocalPath) "C-002"
    $case.status | Should -Be "unobservable"
    $case.attempts | Should -Be 1
    @($case.observations)[0].value | Should -Be 9
  }

  It "takes nothing from an earlier attempt when the last one has no end" {
    $events = @()
    $events += Get-Attempt -CaseId "C-002" -Data @{
      status = "unobservable"; reason = "focus-lost"; observations = @{ duration_ms = 9 }
      artifacts = @((Get-Artifact))
    }
    $events += @{ Name = "case-started"; Data = @{ case_id = "C-002"; attempt = 2 } }
    $record = Get-SyntheticRecord -Case @("C-002") -Line $events
    $case = Get-CaseOf (Read-Json (Export-Synthetic -Record $record).LocalPath) "C-002"
    $case.status | Should -Be "error"
    $case.reason | Should -Be "case-end-not-recorded"
    $case.attempts | Should -Be 2
    @($case.observations).Count | Should -Be 0
    @($case.evidence).Count | Should -Be 0
  }

  It "writes a diag without output under its planned ID" {
    $events = Get-Attempt -CaseId "diag" -Data @{ status = "error"; reason = "runner-output-missing" }
    $record = Get-SyntheticRecord -Case @("diag") -Line $events -Baseline $null
    $result = Export-Synthetic -Record $record -Share
    $result.Ok | Should -Be $true
    $shared = Read-Json $result.SharedPath
    (Get-CaseOf $shared "diag").status | Should -Be "error"
    $shared.environment.os | Should -BeNullOrEmpty
    $shared.environment.tools.compat_test | Should -BeNullOrEmpty
  }

  It "stops at a diagnostics check that is not listed" {
    $events = Get-Attempt -CaseId "diag" -Data @{
      status = "completed"; reason = $null; diag_checks = @(@{ id = "D-999"; status = "ok" })
    }
    $record = Get-SyntheticRecord -Case @("diag") -Line $events
    $result = Export-Synthetic -Record $record
    $result.Ok | Should -Be $false
    $result.LocalPath | Should -Be ""
  }

  It "refuses a journal or a plan copy that it cannot trust, without quoting them" {
    $record = Get-SyntheticRecord -Case @("C-002")
    Add-Content -LiteralPath (Join-Path $record.Run "plan.json") -Value " "
    $result = Export-Synthetic -Record $record
    $result.Ok | Should -Be $false
    $result.Message | Should -Match "copy of the plan"

    [System.IO.File]::WriteAllText((Join-Path $record.Run "plan.json"), "{ `"$secretText`": ")
    $result = Export-Synthetic -Record $record
    $result.Ok | Should -Be $false
    $result.Message.Contains($secretText) | Should -Be $false
    $result.Message.Contains($record.Run) | Should -Be $false

    Remove-Item -LiteralPath (Join-Path $record.Run "journal-0001.jsonl")
    (Export-Synthetic -Record $record).Message | Should -Match "journal"
  }

  It "never overwrites an existing file" {
    $record = Get-SyntheticRecord -Case @("C-002")
    New-Item -ItemType Directory -Path $record.Results | Out-Null
    foreach ($name in @("evidence.local.json", "evidence.json")) {
      Set-Content -LiteralPath (Join-Path $record.Results $name) -Value "keep"
    }
    $result = Export-Synthetic -Record $record -Share
    $result.LocalPath | Should -Be (Join-Path $record.Results "evidence-2.local.json")
    $result.SharedPath | Should -Be (Join-Path $record.Results "evidence-2.json")
    foreach ($name in @("evidence.local.json", "evidence.json")) {
      Get-Content -LiteralPath (Join-Path $record.Results $name) | Should -Be "keep"
    }
  }

  It "leaves no file under a final name when a write stops halfway" {
    $record = Get-SyntheticRecord -Case @("C-002")
    Mock Write-VmBatchDurableFile {
      [System.IO.File]::WriteAllBytes($Path, [byte[]]@(123))
      throw "disk full at $Path"
    }
    $result = Export-Synthetic -Record $record
    $result.Ok | Should -Be $false
    $result.Message.Contains($record.Results) | Should -Be $false
    @(Get-ChildItem -LiteralPath $record.Results).Count | Should -Be 0
  }

  It "leaves no shareable file when the checker process stops halfway" {
    $record = Get-SyntheticRecord -Case @("C-002")
    Mock Invoke-VmBatchEvidenceShare {
      [System.IO.File]::WriteAllText($OutputPath, "{")
      return [pscustomobject]@{ Ok = $false; Message = "stopped" }
    }
    $result = Export-Synthetic -Record $record -Share
    $result.Ok | Should -Be $false
    @(Get-ChildItem -LiteralPath $record.Results | ForEach-Object { $_.Name }) -join "," |
      Should -Be "evidence.local.json"
  }

  It "can be made again after the artifacts under build/ are gone" {
    $record = Get-FullRecord
    $first = Export-Synthetic -Record $record -Share
    Remove-Item -LiteralPath $record.Results -Recurse -Force
    $second = Export-Synthetic -Record $record -Share
    $second.Ok | Should -Be $true
    $second.SharedPath | Should -Be $first.SharedPath
  }

  It "creates the local file through the operation of the runner" {
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    $record = Get-SyntheticRecord -Case @("C-002")
    $result = Export-VmBatchEvidence -RunDirectory $record.Run -ResultsDirectory $record.Results `
      -WarningAction SilentlyContinue
    $result.Ok | Should -Be $true
    Test-Path -LiteralPath (Join-Path $record.Results "evidence.local.json") | Should -Be $true
  }
}
