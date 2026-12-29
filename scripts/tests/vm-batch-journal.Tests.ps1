Describe "VM batch journal (vm-batch-runner-design.md 7.1 and 7.2)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-journal.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $runId = "vm-20260101-0000abcd"
    $header = @{
      run_id = $runId; vm_id = $VmBatchSyntheticVMId; checkpoint_id = $VmBatchSyntheticCheckpointId
      checkpoint_ids_at_start = [string[]]@($VmBatchSyntheticCheckpointId); zip_sha256 = $VmBatchSyntheticSha
      commit = $VmBatchSyntheticCommit; plan_sha256 = $VmBatchSyntheticSha; stamp_nonce = "a" * 32
    }
    $planBytes = [System.Text.Encoding]::UTF8.GetBytes("{}")

    # A run directory below TestDrive with a header and one finished case.
    function Get-SampleRun {
      $runsRoot = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $runsRoot | Out-Null
      $directory = Join-Path $runsRoot $runId
      $writer = Initialize-VmBatchJournal -RunDirectory $directory -PlanBytes $planBytes -Header $header
      Write-VmBatchJournalEvent -Writer $writer -Name "case-started" -Data @{ case_id = "C-002"; attempt = 1 } |
        Out-Null
      Write-VmBatchJournalEvent -Writer $writer -Name "case-ended" `
        -Data @{ case_id = "C-002"; attempt = 1; status = "pass"; reason = "expected-commit-observed" } | Out-Null
      return [pscustomobject]@{
        RunsRoot = $runsRoot; Directory = $directory; Writer = $writer
        First = Join-Path $directory "journal-0001.jsonl"
      }
    }

    function Add-RawText {
      param([string]$Path, [string]$Text)
      [System.IO.File]::AppendAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
    }

    function Edit-LineText {
      param([string]$Path, [int]$Index, [string]$Old, [string]$New)
      $lines = [System.IO.File]::ReadAllText($Path) -split "`n"
      $lines[$Index] = $lines[$Index].Replace($Old, $New)
      [System.IO.File]::WriteAllText($Path, ($lines -join "`n"), (New-Object System.Text.UTF8Encoding($false)))
    }

    function Get-ActiveText {
      param($Run, [hashtable]$Change = @{})
      $record = @{
        run_id = $runId; stage = "awaiting_human"; checkpoint_id = $VmBatchSyntheticCheckpointId
        checkpoint_ids_at_start = @($VmBatchSyntheticCheckpointId); run_directory = $Run.Directory
      }
      foreach ($entry in $Change.GetEnumerator()) { $record[$entry.Key] = $entry.Value }
      return ConvertTo-Json -InputObject $record -Compress
    }
  }

  Context "writing" {
    It "writes the plan copy, then one numbered line per event" {
      $run = Get-SampleRun
      $journal = Read-VmBatchJournal -RunDirectory $run.Directory

      Test-Path -LiteralPath (Join-Path $run.Directory "plan.json") | Should -Be $true
      $journal.Row | Should -Be 5
      ($journal.Events | ForEach-Object { $_.seq }) -join "," | Should -Be "1,2,3"
      $journal.Header.run_id | Should -Be $runId
      $journal.Closed | Should -Be $false
      [System.IO.File]::ReadAllText($run.First).EndsWith("`n") | Should -Be $true
    }

    It "creates nothing when the header would be refused, and never reuses a directory" {
      $bad = $header.Clone()
      $bad.commit = "main"
      $directory = Join-Path $TestDrive "refused-run"
      { Initialize-VmBatchJournal -RunDirectory $directory -PlanBytes $planBytes -Header $bad } |
        Should -Throw -ExpectedMessage "*'commit' is not valid*"
      Test-Path -LiteralPath $directory | Should -Be $false

      $run = Get-SampleRun
      { Initialize-VmBatchJournal -RunDirectory $run.Directory -PlanBytes $planBytes -Header $header } |
        Should -Throw -ExpectedMessage "*already exists*"
    }

    It "does not write a line that the reader would refuse" {
      $run = Get-SampleRun
      $checks = @(
        @("case-ended", @{ case_id = "C-002"; attempt = 1; status = "fail"; reason = $null }),
        @("case-ended", @{ case_id = "C-002"; attempt = 1; status = "skipped"; reason = "none" }),
        @("case-ended", @{ case_id = "C-002"; attempt = 1; status = "pass"; reason = "not a listed word" }),
        @("case-ended", @{ case_id = "C-002"; attempt = 1; status = "blocked"; reason = "focus-lost" }),
        @("case-ended", @{ case_id = "C-002"; attempt = 1; status = "error"; reason = "runner-crashed"
            artifacts = @(@{ path = "../a.json"; format = "compat_report"; sha256 = $VmBatchSyntheticSha }) }),
        @("case-not-started", @{ case_id = "C-002"; status = "pass"; reason = "preparation-failed" }),
        @("case-started", @{ case_id = "C-002" }),
        @("case-rewritten", @{}))
      foreach ($check in $checks) {
        { Write-VmBatchJournalEvent -Writer $run.Writer -Name $check[0] -Data $check[1] } | Should -Throw
      }

      (Read-VmBatchJournal -RunDirectory $run.Directory).Events.Count | Should -Be 3
    }

    It "keeps the checkpoints that appeared during a run as GUIDs (design 5.4)" {
      $run = Get-SampleRun
      foreach ($ids in @("not-a-guid", $null)) {
        { Write-VmBatchJournalEvent -Writer $run.Writer -Name "checkpoints-added" -Data @{ checkpoint_ids = $ids } } |
          Should -Throw -ExpectedMessage "*'checkpoint_ids' is not valid*"
      }

      Write-VmBatchJournalEvent -Writer $run.Writer -Name "checkpoints-added" `
        -Data @{ checkpoint_ids = [string[]]@($VmBatchSyntheticCheckpointId) } | Out-Null

      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $journal.Decidable | Should -Be $true
      $journal.Events[-1].data.checkpoint_ids | Should -Be $VmBatchSyntheticCheckpointId
    }

    It "keeps the counted processes and the restarted Host within their ranges (design 7.1)" {
      $run = Get-SampleRun
      foreach ($count in @(-1, 100001, "1")) {
        { Write-VmBatchJournalEvent -Writer $run.Writer -Name "case-started" `
            -Data @{ case_id = "C-001"; attempt = 1; target_processes = $count } } |
          Should -Throw -ExpectedMessage "*'target_processes' is not valid*"
      }
      foreach ($data in @(@{ host_process_id = 0; host_started_ticks = 1 },
          @{ host_process_id = 1; host_started_ticks = 0 })) {
        { Write-VmBatchJournalEvent -Writer $run.Writer -Name "host-baseline-changed" -Data $data } |
          Should -Throw -ExpectedMessage "*is not valid*"
      }
    }

    It "refuses artifact paths that leave their directory" {
      foreach ($path in @("a.json", "sub/a.json")) { Test-VmBatchRelativePath -Path $path | Should -Be $true }
      foreach ($path in @("..", "../a", "a/../b", "C:\a", "\a", "/a", "a:stream", "a.", "a b", "")) {
        Test-VmBatchRelativePath -Path $path | Should -Be $false
      }
    }

    It "stops using a writer after a failed write" {
      $run = Get-SampleRun
      Mock Write-VmBatchDurableFile { throw "disk full" }
      { Write-VmBatchJournalEvent -Writer $run.Writer -Name "foreign-operation" } |
        Should -Throw -ExpectedMessage "*disk full*"
      Mock Write-VmBatchDurableFile { }

      { Write-VmBatchJournalEvent -Writer $run.Writer -Name "foreign-operation" } |
        Should -Throw -ExpectedMessage "*no more lines*"
    }

    It "leaves the journal as it was when a new file cannot be written" {
      $directory = (Get-SampleRun).Directory
      $journal = Read-VmBatchJournal -RunDirectory $directory
      Mock Write-VmBatchDurableFile { [System.IO.File]::WriteAllBytes($Path, [byte[]]@()); throw "disk full" }

      { Add-VmBatchJournalFile -RunDirectory $directory -Journal $journal } | Should -Throw -ExpectedMessage "*disk full*"

      (Read-VmBatchJournal -RunDirectory $directory).Decidable | Should -Be $true
      @(Get-ChildItem -LiteralPath $directory -Filter "journal-*").Count | Should -Be 1
    }

    It "writes text outside ASCII as UTF-8" {
      $directory = (Get-SampleRun).Directory
      $writer = Add-VmBatchJournalFile -RunDirectory $directory -Journal (Read-VmBatchJournal -RunDirectory $directory)

      Write-VmBatchJournalEvent -Writer $writer -Name "evidence-failed" -Data @{ detail = $VmBatchSyntheticWord } |
        Out-Null

      $text = [System.Text.Encoding]::UTF8.GetString([System.IO.File]::ReadAllBytes($writer.Path))
      ($text.Contains($VmBatchSyntheticWord) -or $text -match "\\u65e5\\u672c\\u8a9e") | Should -Be $true
      (Read-VmBatchJournal -RunDirectory $directory).Events[-1].data.detail | Should -Be $VmBatchSyntheticWord
    }

    It "does not write a reason word that only a culture comparison would accept" {
      $directory = (Get-SampleRun).Directory
      $writer = Add-VmBatchJournalFile -RunDirectory $directory -Journal (Read-VmBatchJournal -RunDirectory $directory)

      { Write-VmBatchJournalEvent -Writer $writer -Name "case-not-started" -Data @{
          case_id = "C-002"; status = "blocked"; reason = "preparation-failed$([char]0x00AD)"
        } } | Should -Throw -ExpectedMessage "*not a listed word*"
    }

    It "appends into a new file that pins the previous one" {
      $run = Get-SampleRun
      Add-RawText -Path $run.First -Text '{"v":1,"seq":4,'
      $before = [System.IO.File]::ReadAllBytes($run.First).Length
      $writer = Add-VmBatchJournalFile -RunDirectory $run.Directory `
        -Journal (Read-VmBatchJournal -RunDirectory $run.Directory)
      Write-VmBatchJournalEvent -Writer $writer -Name "run-resumed" | Out-Null

      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $journal.Decidable | Should -Be $true
      ($journal.Events | ForEach-Object { $_.seq }) -join "," | Should -Be "1,2,3,4,5"
      $journal.Events[3].data.previous_lines | Should -Be 3
      [System.IO.File]::ReadAllBytes($run.First).Length | Should -Be $before
    }
  }

  Context "judging a journal (design 7.2, first table)" {
    It "row 1: no file, a missing number, or an unreadable first line" {
      $none = Read-VmBatchJournal -RunDirectory (Join-Path $TestDrive "no-such-run")
      $none.Row | Should -Be 1

      $gap = Get-SampleRun
      Copy-Item -LiteralPath $gap.First -Destination (Join-Path $gap.Directory "journal-0003.jsonl")
      (Read-VmBatchJournal -RunDirectory $gap.Directory).Row | Should -Be 1

      foreach ($content in @("", '{"v":1', "garbage`n")) {
        $run = Get-SampleRun
        [System.IO.File]::WriteAllText((Join-Path $run.Directory "journal-0002.jsonl"), $content)
        $journal = Read-VmBatchJournal -RunDirectory $run.Directory
        $journal.Row | Should -Be 1
        $journal.Decidable | Should -Be $false
        $journal.Events.Count | Should -Be 0
      }
    }

    It "row 2: an unreadable line that is not the last one" {
      $run = Get-SampleRun
      Edit-LineText -Path $run.First -Index 1 -Old '{"v"' -New '"v"'
      (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
    }

    It "row 2: a sequence number that is skipped or repeated" {
      foreach ($replacement in @('"seq":3', '"seq":1', '"seq":"2"')) {
        $run = Get-SampleRun
        Edit-LineText -Path $run.First -Index 1 -Old '"seq":2' -New $replacement
        (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
      }
    }

    It "row 2: a previous file that no longer matches its line count and SHA-256" {
      $run = Get-SampleRun
      $writer = Add-VmBatchJournalFile -RunDirectory $run.Directory `
        -Journal (Read-VmBatchJournal -RunDirectory $run.Directory)
      (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 5
      Edit-LineText -Path $run.First -Index 2 -Old '"pass"' -New '"fail"'

      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $journal.Row | Should -Be 2
      $journal.Problem | Should -BeLike "*previous file*"
      { Add-VmBatchJournalFile -RunDirectory $run.Directory -Journal $journal } | Should -Throw
      $writer.NextSequence | Should -Be 5
    }

    It "row 2: data or an order of events that the runner cannot produce" {
      $edits = @(
        @(1, '"attempt":1', '"attempt":2'),
        @(2, '"case_id":"C-002"', '"case_id":"C-003"'),
        @(2, '"status":"pass"', '"status":"ok"'),
        @(0, '"event":"run-started"', '"event":"stamp-placed"'))
      foreach ($edit in $edits) {
        $run = Get-SampleRun
        Edit-LineText -Path $run.First -Index $edit[0] -Old $edit[1] -New $edit[2]
        (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
      }
    }

    It "row 2: a line without data is judged, not thrown" {
      foreach ($replacement in @('"data":null', '"payload":{}')) {
        $run = Get-SampleRun
        Edit-LineText -Path $run.First -Index 1 -Old '"data":{' -New "$replacement,`"old`":{"

        (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
      }
    }

    It "row 2: a line after run-closed" {
      $run = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $run.Writer -Name "run-closed" `
        -Data @{ ending = "restored"; cleanup = "done" } | Out-Null
      (Read-VmBatchJournal -RunDirectory $run.Directory).Closed | Should -Be $true
      Write-VmBatchJournalEvent -Writer $run.Writer -Name "foreign-operation" | Out-Null

      (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
    }

    It "row 3: an unknown version or event name" {
      foreach ($edit in @(@('"v":1', '"v":2'), @('"event":"case-ended"', '"event":"case-finished"'))) {
        $run = Get-SampleRun
        Edit-LineText -Path $run.First -Index 2 -Old $edit[0] -New $edit[1]
        $journal = Read-VmBatchJournal -RunDirectory $run.Directory
        $journal.Row | Should -Be 3
        $journal.Decidable | Should -Be $false
      }
    }

    It "applies the earlier row when two apply" {
      $run = Get-SampleRun
      Edit-LineText -Path $run.First -Index 2 -Old '"v":1' -New '"v":2'
      Edit-LineText -Path $run.First -Index 1 -Old '"seq":2' -New '"seq":7'

      (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 2
    }

    It "row 4: a half-written last line is not read" {
      foreach ($tail in @('{"v":1,"seq":4', '{"v":1,"seq":4,"event":"run-closed"}', "{`n")) {
        $run = Get-SampleRun
        Add-RawText -Path $run.First -Text $tail
        $journal = Read-VmBatchJournal -RunDirectory $run.Directory

        $journal.Row | Should -Be 4
        $journal.Decidable | Should -Be $true
        $journal.Events.Count | Should -Be 3
        $journal.Closed | Should -Be $false
      }
    }

    It "row 5: a whole journal" {
      $run = Get-SampleRun
      (Read-VmBatchJournal -RunDirectory $run.Directory).Row | Should -Be 5
    }
  }

  Context "judging the active run record (design 7.2, second table)" {
    It "an empty or damaged record does not tell which run holds the VM" {
      $run = Get-SampleRun
      $texts = @(
        "", "{", "[]",
        (Get-ActiveText -Run $run -Change @{ run_id = "..\x" }),
        (Get-ActiveText -Run $run -Change @{ stage = "done" }),
        (Get-ActiveText -Run $run -Change @{ checkpoint_id = "pre-run" }),
        (Get-ActiveText -Run $run -Change @{ checkpoint_ids_at_start = "x" }),
        (Get-ActiveText -Run $run -Change @{ run_directory = $TestDrive.ToString() }))
      foreach ($text in $texts) {
        $verdict = Get-VmBatchActiveRunVerdict -Text $text -GuestStamp "absent" -UsesGuestCredential $true `
          -RunsRoot $run.RunsRoot
        $verdict.Kind | Should -Be "unreadable"
      }
    }

    It "no record but a stamp in the guest means that the records were lost" {
      $verdict = Get-VmBatchActiveRunVerdict -Text $null -GuestStamp "present" -UsesGuestCredential $true `
        -RunsRoot $TestDrive
      $verdict.Kind | Should -Be "records-lost"
    }

    It "no record and an unreadable guest does not count as free when a credential is used" {
      (Get-VmBatchActiveRunVerdict -Text $null -GuestStamp "unknown" -UsesGuestCredential $true `
          -RunsRoot $TestDrive).Kind | Should -Be "cannot-verify-stamp"
      # -Prepare cannot read the stamp; the next -Run or batch start stops instead.
      (Get-VmBatchActiveRunVerdict -Text $null -GuestStamp "unknown" -UsesGuestCredential $false `
          -RunsRoot $TestDrive).Kind | Should -Be "none"
    }

    It "compares the stored directory with the absolute form of a relative RunsRoot" {
      $run = Get-SampleRun
      $text = Get-ActiveText -Run $run
      Push-Location -LiteralPath (Split-Path -Parent $run.RunsRoot)
      try {
        $relative = Join-Path "." (Split-Path -Leaf $run.RunsRoot)
        (Get-VmBatchActiveRunVerdict -Text $text -GuestStamp "absent" -UsesGuestCredential $true `
            -RunsRoot $relative).Kind | Should -Be "occupied"
      } finally {
        Pop-Location
      }
    }

    It "a record that points to a closed journal is left over" {
      $run = Get-SampleRun
      Write-VmBatchJournalEvent -Writer $run.Writer -Name "run-closed" `
        -Data @{ ending = "restored"; cleanup = "done" } | Out-Null
      $verdict = Get-VmBatchActiveRunVerdict -Text (Get-ActiveText -Run $run) -GuestStamp "absent" `
        -UsesGuestCredential $true -RunsRoot $run.RunsRoot

      $verdict.Kind | Should -Be "stale-closed"
    }

    It "an open or undecidable journal keeps the VM occupied" {
      $run = Get-SampleRun
      $text = Get-ActiveText -Run $run
      (Get-VmBatchActiveRunVerdict -Text $text -GuestStamp "present" -UsesGuestCredential $true `
          -RunsRoot $run.RunsRoot).Kind | Should -Be "occupied"
      [System.IO.File]::WriteAllText($run.First, "")

      $verdict = Get-VmBatchActiveRunVerdict -Text $text -GuestStamp "absent" -UsesGuestCredential $true `
        -RunsRoot $run.RunsRoot
      $verdict.Kind | Should -Be "occupied"
      $verdict.Record.stage | Should -Be "awaiting_human"
    }

    It "no record and only an open journal does not occupy the VM" {
      (Get-VmBatchActiveRunVerdict -Text $null -GuestStamp "absent" -UsesGuestCredential $true `
          -RunsRoot (Get-SampleRun).RunsRoot).Kind | Should -Be "none"
    }
  }
}
