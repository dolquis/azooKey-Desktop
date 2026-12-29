Describe "VM batch exclusion (vm-batch-runner-design.md 5, 6, and 7.2)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    . (Join-Path $repoRoot "scripts\vm-verify-session.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-host-stubs.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $script:vmId = $VmBatchSyntheticVMId
    $script:runCheckpoint = $VmBatchSyntheticCheckpointId
    $script:olderCheckpoint = "22222222-2222-2222-2222-222222222222"
    $script:laterCheckpoint = "33333333-3333-3333-3333-333333333333"
    Mock Get-VmBatchStateRoot { $script:stateRoot }
    Mock Write-Host {}
    Mock Write-Warning {}

    function Initialize-TestState {
      $script:stateRoot = Join-Path $TestDrive ("state-" + [guid]::NewGuid().ToString("N"))
    }

    # A run that holds the VM: a journal with the given lines and its record.
    function Initialize-TestRun {
      param(
        [string]$Stage = "awaiting_human",
        [string[]]$Line = @("stamp-placed"),
        [string]$PackageSha256 = $VmBatchSyntheticSha
      )

      $plan = Read-VmBatchPlan -Path (Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "plan.json"))
      $runId = Get-VmBatchNextRunId
      $directory = Join-Path (Get-VmBatchRunsRoot -VMId $script:vmId) $runId
      $writer = Initialize-VmBatchJournal -RunDirectory $directory -PlanBytes $plan.Bytes -Header @{
        run_id = $runId
        vm_id = $script:vmId
        checkpoint_id = $script:runCheckpoint
        checkpoint_ids_at_start = [string[]]@($script:runCheckpoint, $script:olderCheckpoint)
        zip_sha256 = $PackageSha256.ToLowerInvariant()
        commit = $VmBatchSyntheticCommit
        plan_sha256 = $plan.Sha256
        stamp_nonce = "ab" * 16
      }
      foreach ($name in $Line) { Write-VmBatchJournalEvent -Writer $writer -Name $name | Out-Null }
      Write-VmBatchActiveRun -VMId $script:vmId -RunId $runId -Stage $Stage -CheckpointId $script:runCheckpoint `
        -CheckpointIdsAtStart @($script:runCheckpoint, $script:olderCheckpoint) -RunDirectory $directory
      return [pscustomobject]@{ RunId = $runId; Directory = $directory }
    }

    function Get-TestRecord {
      $text = Read-VmBatchActiveRunText -VMId $script:vmId
      if ($null -eq $text) { return $null }
      return $text | ConvertFrom-Json
    }

    function Get-TestEvent {
      param($Run)
      return @((Read-VmBatchJournal -RunDirectory $Run.Directory).Events | ForEach-Object { $_.event })
    }
  }

  BeforeEach {
    Initialize-TestState
  }

  Context "the lock (design 5.1)" {
    It "is held by one operation at a time, and is free again after its release" {
      $first = Enter-VmBatchLock -VMId $script:vmId
      $second = Enter-VmBatchLock -VMId $script:vmId.ToUpperInvariant()

      $first.Acquired | Should -BeTrue
      $second.Acquired | Should -BeFalse
      $second.Message | Should -BeLike "*Another process*"

      Exit-VmBatchLock -Lock $first
      $third = Enter-VmBatchLock -VMId $script:vmId
      $third.Acquired | Should -BeTrue
      Exit-VmBatchLock -Lock $third
    }

    It "names the unfinished run of a busy VM" {
      $run = Initialize-TestRun
      $first = Enter-VmBatchLock -VMId $script:vmId
      try {
        (Enter-VmBatchLock -VMId $script:vmId).Message | Should -BeLike "*$($run.RunId)*"
      } finally {
        Exit-VmBatchLock -Lock $first
      }
    }

    It "does not take a lock that cannot be opened as free" {
      # A file where the directory of the VM belongs.
      New-Item -ItemType Directory -Path $script:stateRoot -Force | Out-Null
      Set-Content -LiteralPath (Join-Path $script:stateRoot $script:vmId) -Value "x"

      $lock = Enter-VmBatchLock -VMId $script:vmId

      $lock.Acquired | Should -BeFalse
      $lock.Message | Should -BeLike "*not treated as free*with the same rights*Hyper-V Manager*"
    }

    It "refuses a VM ID that could name another directory" {
      $lock = Enter-VmBatchLock -VMId "..\..\x"

      $lock.Acquired | Should -BeFalse
      Test-Path -LiteralPath $script:stateRoot | Should -BeFalse
    }
  }

  Context "the record of an unfinished run (design 5.2)" {
    It "keeps what it was given and rewrites only the stage" {
      $run = Initialize-TestRun -Stage "running"

      Write-VmBatchActiveRunStage -VMId $script:vmId -RunId $run.RunId -Stage "awaiting_human"
      $record = Get-TestRecord

      "$($record.run_id) $($record.stage) $($record.checkpoint_id)" |
        Should -Be "$($run.RunId) awaiting_human $($script:runCheckpoint)"
      @($record.checkpoint_ids_at_start).Count | Should -Be 2
      $record.run_directory | Should -Be $run.Directory
      @(Get-ChildItem -LiteralPath (Get-VmBatchVMStateDirectory -VMId $script:vmId) -Filter "*.pending").Count |
        Should -Be 0
    }

    It "does not overwrite the record of another run or point outside the runs of the VM" {
      $run = Initialize-TestRun

      { Write-VmBatchActiveRun -VMId $script:vmId -RunId $run.RunId -Stage "running" `
          -CheckpointId $script:runCheckpoint -CheckpointIdsAtStart @($script:runCheckpoint) `
          -RunDirectory $run.Directory } | Should -Throw -ExpectedMessage "*already has a record*"
      { Write-VmBatchActiveRunStage -VMId $script:vmId -RunId "vm-20260101-00000000" -Stage "running" } |
        Should -Throw -ExpectedMessage "*is $($run.RunId), not*"
      { Clear-VmBatchActiveRun -VMId $script:vmId -RunId "vm-20260101-00000000" } |
        Should -Throw -ExpectedMessage "*is $($run.RunId), not*"

      Initialize-TestState
      { Write-VmBatchActiveRun -VMId $script:vmId -RunId $run.RunId -Stage "running" `
          -CheckpointId $script:runCheckpoint -CheckpointIdsAtStart @($script:runCheckpoint) `
          -RunDirectory (Join-Path $TestDrive $run.RunId) } | Should -Throw -ExpectedMessage "*must be under*"
    }

    It "changes nothing in a record that cannot be read" {
      $run = Initialize-TestRun
      Set-Content -LiteralPath (Get-VmBatchActiveRunPath -VMId $script:vmId) -Value "{broken" -Encoding ASCII

      Write-VmBatchActiveRunStage -VMId $script:vmId -RunId $run.RunId -Stage "restoring"
      Clear-VmBatchActiveRun -VMId $script:vmId -RunId $run.RunId

      (Read-VmBatchActiveRunText -VMId $script:vmId).Trim() | Should -Be "{broken"
    }
  }

  Context "the table of design 6" {
    It "<Operation> at <Stage> is accepted: <Ok>" -TestCases @(
      @{ Operation = "start"; Stage = "running"; Ok = $false }
      @{ Operation = "start"; Stage = "awaiting_human"; Ok = $false }
      @{ Operation = "start"; Stage = "restoring"; Ok = $false }
      @{ Operation = "resume"; Stage = "running"; Ok = $true }
      @{ Operation = "resume"; Stage = "awaiting_human"; Ok = $true }
      @{ Operation = "resume"; Stage = "restoring"; Ok = $false }
      @{ Operation = "prepare"; Stage = "running"; Ok = $false }
      @{ Operation = "prepare"; Stage = "awaiting_human"; Ok = $false }
      @{ Operation = "prepare"; Stage = "restoring"; Ok = $false }
      @{ Operation = "run"; Stage = "running"; Ok = $false }
      @{ Operation = "run"; Stage = "awaiting_human"; Ok = $true }
      @{ Operation = "run"; Stage = "restoring"; Ok = $false }
      @{ Operation = "collect"; Stage = "running"; Ok = $false }
      @{ Operation = "collect"; Stage = "awaiting_human"; Ok = $false }
      @{ Operation = "collect"; Stage = "restoring"; Ok = $false }
      @{ Operation = "restore"; Stage = "running"; Ok = $true }
      @{ Operation = "restore"; Stage = "awaiting_human"; Ok = $true }
      @{ Operation = "restore"; Stage = "restoring"; Ok = $true }
    ) {
      $run = Initialize-TestRun -Stage $Stage

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation $Operation -RunId $run.RunId `
        -GuestStamp "present" -PackageSha256 $VmBatchSyntheticSha.ToUpperInvariant()

      $gate.Ok | Should -Be $Ok
      if (-not $Ok) { $gate.Message | Should -BeLike "*$($run.RunId)*$Stage*" }
      (Get-TestRecord).run_id | Should -Be $run.RunId
    }

    It "needs the run ID for -Run and a resume, and the ID or the switch for a restore of a waiting run" {
      $run = Initialize-TestRun -Stage "awaiting_human"
      $common = @{ VMId = $script:vmId; GuestStamp = "present"; PackageSha256 = $VmBatchSyntheticSha }

      (Resolve-VmBatchGate @common -Operation "run").Message | Should -BeLike "*-RunId*agent*"
      (Resolve-VmBatchGate @common -Operation "resume").Ok | Should -BeFalse
      $restore = Resolve-VmBatchGate @common -Operation "restore"
      $restore.Ok | Should -BeFalse
      $restore.Message | Should -BeLike "*discards*-RunId $($run.RunId)*-DiscardAwaitingRun*"
      (Resolve-VmBatchGate @common -Operation "restore" -DiscardAwaitingRun $true).Ok | Should -BeTrue
      foreach ($operation in @("run", "resume", "restore")) {
        $gate = Resolve-VmBatchGate @common -Operation $operation -RunId "vm-20260101-00000000"
        "$operation $($gate.Ok)" | Should -Be "$operation False"
      }
    }

    It "restores a run that is not waiting with the arguments as before" {
      $null = Initialize-TestRun -Stage "running"

      (Resolve-VmBatchGate -VMId $script:vmId -Operation "restore").Ok | Should -BeTrue
    }

    It "refuses -Run with a package of another run" {
      $run = Initialize-TestRun -Stage "awaiting_human"

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "run" -RunId $run.RunId `
        -GuestStamp "present" -PackageSha256 ("cd" * 32)

      $gate.Ok | Should -BeFalse
      $gate.Message | Should -BeLike "*not the zip of that run*"
    }

    It "refuses -Run for a journal that cannot be judged, and still restores it" {
      $run = Initialize-TestRun -Stage "awaiting_human"
      Set-Content -LiteralPath (Join-Path $run.Directory "journal-0002.jsonl") -Value "x" -Encoding ASCII

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "run" -RunId $run.RunId `
        -GuestStamp "present" -PackageSha256 $VmBatchSyntheticSha

      $gate.Ok | Should -BeFalse
      $gate.Message | Should -BeLike "*cannot be judged*"
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "restore" -RunId $run.RunId).Ok | Should -BeTrue
    }

    It "takes a restore that did not succeed as restoring, even when the stage was not rewritten" {
      $run = Initialize-TestRun -Stage "awaiting_human" -Line @("stamp-placed", "restore-started", "restore-failed")

      foreach ($operation in @("run", "resume")) {
        $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation $operation -RunId $run.RunId `
          -GuestStamp "present" -PackageSha256 $VmBatchSyntheticSha
        "$operation $($gate.Ok) $($gate.Stage)" | Should -Be "$operation False restoring"
      }
    }

    It "removes the record of a run that is already closed" {
      $run = Initialize-TestRun -Stage "running" -Line @()
      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $writer = Add-VmBatchJournalFile -RunDirectory $run.Directory -Journal $journal
      Write-VmBatchJournalEvent -Writer $writer -Name "run-closed" `
        -Data @{ ending = "restored"; cleanup = "done" } | Out-Null

      (Resolve-VmBatchGate -VMId $script:vmId -Operation "start" -GuestStamp "absent").Ok | Should -BeTrue

      Get-TestRecord | Should -Be $null
    }

    It "judges a VM without a record by the stamp (design 7.2)" {
      $gate = { param($Operation, $Stamp)
        Resolve-VmBatchGate -VMId $script:vmId -Operation $Operation -GuestStamp $Stamp
      }

      (& $gate "start" "absent").Ok | Should -BeTrue
      (& $gate "start" "present").Message | Should -BeLike "*no record of it*"
      (& $gate "run" "present").Ok | Should -BeFalse
      (& $gate "collect" "unknown").Message | Should -BeLike "*cannot be read*"
      (& $gate "prepare" "unknown").Ok | Should -BeTrue
      (& $gate "restore" "unknown").Ok | Should -BeTrue
      (& $gate "resume" "absent").Message | Should -BeLike "*no unfinished run*"
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "restore" -RunId "vm-20260101-00000000").Ok |
        Should -BeFalse
    }

    It "accepts only a restore with the switch for a damaged record" {
      $run = Initialize-TestRun
      Set-Content -LiteralPath (Get-VmBatchActiveRunPath -VMId $script:vmId) -Value "" -Encoding ASCII

      foreach ($operation in @("start", "resume", "prepare", "run", "collect")) {
        $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation $operation -RunId $run.RunId -GuestStamp "present"
        "$operation $($gate.Ok)" | Should -Be "$operation False"
      }
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "restore" -RunId $run.RunId).Ok | Should -BeFalse
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "restore" -DiscardAwaitingRun $true).Kind |
        Should -Be "unreadable"
    }
  }

  Context "a restore outside the records (design 6.3)" {
    It "closes the run as restored_externally when the guest lost its stamp, and goes on" {
      $run = Initialize-TestRun -Stage "awaiting_human"

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "start" -GuestStamp "absent"

      $gate.Ok | Should -BeTrue
      Get-TestRecord | Should -Be $null
      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $journal.Closed | Should -BeTrue
      "$($journal.Events[-1].data.ending) $($journal.Events[-1].data.cleanup)" |
        Should -Be "restored_externally unknown"
    }

    It "stops a resume, because the run is gone" {
      $run = Initialize-TestRun -Stage "awaiting_human"

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "resume" -RunId $run.RunId -GuestStamp "absent"

      $gate.Ok | Should -BeFalse
      $gate.Message | Should -BeLike "*restored outside the batch*"
    }

    It "does not close a run whose stamp was never recorded" {
      $run = Initialize-TestRun -Stage "running" -Line @()

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "start" -GuestStamp "absent"

      $gate.Ok | Should -BeFalse
      (Get-TestRecord).run_id | Should -Be $run.RunId
      (Read-VmBatchJournal -RunDirectory $run.Directory).Closed | Should -BeFalse
    }

    It "does not close anything when the stamp cannot be read, or for a command without a credential" {
      $run = Initialize-TestRun -Stage "awaiting_human"

      (Resolve-VmBatchGate -VMId $script:vmId -Operation "collect" -GuestStamp "unknown").Message |
        Should -BeLike "*cannot be read*"
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "prepare" -GuestStamp "absent").Ok | Should -BeFalse

      (Get-TestRecord).run_id | Should -Be $run.RunId
      (Read-VmBatchJournal -RunDirectory $run.Directory).Closed | Should -BeFalse
    }

    It "keeps the record when the run cannot be closed" {
      $run = Initialize-TestRun -Stage "awaiting_human"
      Mock Write-VmBatchJournalEvent { throw "disk full" }

      $gate = Resolve-VmBatchGate -VMId $script:vmId -Operation "start" -GuestStamp "absent"

      $gate.Ok | Should -BeFalse
      $gate.Message | Should -BeLike "*could not be closed*disk full*"
      (Get-TestRecord).run_id | Should -Be $run.RunId
    }
  }

  Context "-Restore of vm-verify-session.ps1 during a run (design 6.2)" {
    BeforeEach {
      $script:target = $script:runCheckpoint
      $script:restoreError = ""
      Mock Get-VmVerifySessionVM { [pscustomobject]@{ Name = "azooKey-VM"; Id = $script:vmId; State = "Off" } }
      Mock Get-VmVerifySessionCheckpoint { [pscustomobject]@{ Name = "checkpoint"; Id = $script:target } }
      Mock Invoke-VmVerifySessionCheckpointRestore { if ($script:restoreError) { throw $script:restoreError } }

      function Invoke-TestRestore {
        param([string]$RunId = "", [switch]$Discard)
        Invoke-VmVerifySessionRestore -RepositoryRoot $TestDrive -VMName "azooKey-VM" -CheckpointName "checkpoint" `
          -RunId $RunId -DiscardAwaitingRun:$Discard
      }
    }

    It "restores nothing for a waiting run without the run ID or the switch" {
      $null = Initialize-TestRun

      { Invoke-TestRestore } | Should -Throw -ExpectedMessage "*waits for a person*"

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 0 -Exactly
    }

    It "closes the run at its checkpoint with cleanup done" {
      $run = Initialize-TestRun

      Invoke-TestRestore -RunId $run.RunId | Out-Null

      Get-TestRecord | Should -Be $null
      $journal = Read-VmBatchJournal -RunDirectory $run.Directory
      $journal.Closed | Should -BeTrue
      "$($journal.Events[-1].data.ending) $($journal.Events[-1].data.cleanup)" | Should -Be "restored done"
    }

    It "closes the run at an earlier checkpoint with cleanup unknown" {
      $run = Initialize-TestRun
      $script:target = $script:olderCheckpoint

      Invoke-TestRestore -Discard | Out-Null

      Get-TestRecord | Should -Be $null
      (Read-VmBatchJournal -RunDirectory $run.Directory).Events[-1].data.cleanup | Should -Be "unknown"
      Should -Invoke Write-Warning -ParameterFilter { $Message -like "*may remain*" }
    }

    It "keeps the run waiting after a restore to a checkpoint taken after it started" {
      $run = Initialize-TestRun
      $script:target = $script:laterCheckpoint

      Invoke-TestRestore -RunId $run.RunId | Out-Null

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly
      (Get-TestRecord).stage | Should -Be "awaiting_human"
      Get-TestEvent -Run $run | Should -Contain "foreign-operation"
      (Read-VmBatchJournal -RunDirectory $run.Directory).Closed | Should -BeFalse
      (Resolve-VmBatchGate -VMId $script:vmId -Operation "prepare").Ok | Should -BeFalse
    }

    It "stays restoring when the restore fails, and accepts another one" {
      $run = Initialize-TestRun
      $script:restoreError = "checkpoint chain is broken"

      { Invoke-TestRestore -RunId $run.RunId } | Should -Throw -ExpectedMessage "*checkpoint chain is broken*"
      (Get-TestRecord).stage | Should -Be "restoring"
      Get-TestEvent -Run $run | Should -Contain "restore-failed"

      $script:restoreError = ""
      Invoke-TestRestore | Out-Null
      Get-TestRecord | Should -Be $null
    }

    It "restores even when the stage of the record cannot be written" {
      $run = Initialize-TestRun
      Mock Write-VmBatchActiveRunStage { throw "access denied" }

      Invoke-TestRestore -RunId $run.RunId | Out-Null

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly
      Get-TestRecord | Should -Be $null
      Should -Invoke Write-Warning -ParameterFilter { $Message -like "*the restore goes on*" }
    }

    It "restores without touching a damaged record, only with the switch" {
      $run = Initialize-TestRun
      Set-Content -LiteralPath (Get-VmBatchActiveRunPath -VMId $script:vmId) -Value "{broken" -Encoding ASCII

      { Invoke-TestRestore -RunId $run.RunId } | Should -Throw -ExpectedMessage "*empty or damaged*"
      Invoke-TestRestore -Discard | Out-Null

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly
      (Read-VmBatchActiveRunText -VMId $script:vmId).Trim() | Should -Be "{broken"
    }

    It "restores with the switch even when the record cannot be opened" {
      $null = Initialize-TestRun
      $path = Get-VmBatchActiveRunPath -VMId $script:vmId
      Remove-Item -LiteralPath $path
      New-Item -ItemType Directory -Path $path | Out-Null

      { Invoke-TestRestore } | Should -Throw -ExpectedMessage "*cannot be opened or removed*"
      Invoke-TestRestore -Discard | Out-Null

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly
    }

    It "restores nothing while another operation holds the lock" {
      $lock = Enter-VmBatchLock -VMId $script:vmId
      try {
        { Invoke-TestRestore } | Should -Throw -ExpectedMessage "*Another process*"
      } finally {
        Exit-VmBatchLock -Lock $lock
      }
      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 0 -Exactly
    }

    It "refuses a wildcard checkpoint name, a duplicated one, and another VM ID" {
      { Invoke-VmVerifySessionRestore -RepositoryRoot $TestDrive -VMName "azooKey-VM" -CheckpointName "pre-*" } |
        Should -Throw -ExpectedMessage "*wildcard*"
      { Invoke-VmVerifySessionRestore -RepositoryRoot $TestDrive -VMName "azooKey-*" -CheckpointName "checkpoint" } |
        Should -Throw -ExpectedMessage "*wildcard*"
      { Invoke-VmVerifySessionRestore -RepositoryRoot $TestDrive -VMName "azooKey-VM" -CheckpointName "checkpoint" `
          -VMId $script:olderCheckpoint } | Should -Throw -ExpectedMessage "*has the ID*"
      Mock Get-VmVerifySessionCheckpoint { @([pscustomobject]@{ Name = "c" }, [pscustomobject]@{ Name = "c" }) }
      { Invoke-TestRestore } | Should -Throw -ExpectedMessage "*2 checkpoints*"

      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 0 -Exactly
    }
  }

  Context "the other operations of vm-verify-session.ps1 during a run" {
    BeforeEach {
      $script:stamp = [pscustomobject]@{ State = "present"; Text = "" }
      $script:residual = [pscustomobject]@{ Completed = $true; Found = @() }
      $script:archiveInGuest = $true
      $script:user = [pscustomobject]@{
        ConsoleUser = "VM\verifier"; SessionUser = "VM\verifier"; IsAdministrator = $true; Locked = $false
      }
      Mock Get-VmVerifySessionVM { [pscustomobject]@{ Name = "azooKey-VM"; Id = $script:vmId; State = "Running" } }
      Mock Get-VmVerifySessionCheckpoint { [pscustomobject]@{ Name = "checkpoint"; Id = $script:runCheckpoint } }
      Mock Get-VmVerifySessionGuestServiceInterface { [pscustomobject]@{ Enabled = $true } }
      Mock Invoke-VmVerifySessionCheckpoint {}
      Mock Invoke-VmVerifySessionFileCopy {}
      Mock Open-VmVerifySessionGuestSession { [pscustomobject]@{ Id = 7 } }
      Mock Close-VmVerifySessionGuestSession {}
      Mock Copy-VmVerifySessionGuestArtifact {}
      Mock Invoke-VmVerifySessionGuestStep {
        switch ($Name) {
          "Get-VmVerifyGuestBatchStamp" { return $script:stamp }
          "Get-VmVerifyGuestResidualRun" { return $script:residual }
          "Get-VmVerifyGuestInteractiveUser" { return $script:user }
          "Test-VmVerifyGuestPackageArchive" { return $script:archiveInGuest }
          "Initialize-VmVerifyGuestPackage" { throw "stop after the checks" }
          "Copy-VmVerifyGuestLog" { return "no-run-root" }
          default { return $null }
        }
      }

      $root = Join-Path $TestDrive ("package-" + [guid]::NewGuid().ToString("N"))
      New-Item -ItemType Directory -Path $root -Force | Out-Null
      $script:zip = Join-Path $root "azookey-verify-0123456789ab-windows-release.zip"
      Set-Content -LiteralPath $script:zip -Value "zip" -Encoding ASCII
      @{ commit = $VmBatchSyntheticCommit; preset = "windows-release" } | ConvertTo-Json |
        Set-Content -LiteralPath (Join-Path $root "azookey-verify-0123456789ab-windows-release.manifest.json")
      $script:zipSha = (Get-FileHash -LiteralPath $script:zip -Algorithm SHA256).Hash

      function Invoke-TestGuestRun {
        param([string]$RunId = "", [string[]]$CompatCases = @())
        $secret = New-Object System.Security.SecureString
        $secret.AppendChar("x")
        Invoke-VmVerifySessionRun -RepositoryRoot $TestDrive -VMName "azooKey-VM" -PackagePath $script:zip `
          -GuestDestination "C:\azookey-verify" -RunId $RunId -CompatCases $CompatCases `
          -Credential ([System.Management.Automation.PSCredential]::new("VM\verifier", $secret))
      }
    }

    It "records -Run as an operation from outside just before it changes the guest" {
      $run = Initialize-TestRun -PackageSha256 $script:zipSha

      { Invoke-TestGuestRun -RunId $run.RunId } | Should -Throw -ExpectedMessage "*stop after the checks*"

      Get-TestEvent -Run $run | Should -Contain "foreign-operation"
      (Get-TestRecord).stage | Should -Be "awaiting_human"
    }

    It "checks what would stop -Run before it records itself on a waiting run" {
      $targets = Join-Path (Split-Path -Parent $script:zip) "targets"
      New-Item -ItemType Directory -Path $targets -Force | Out-Null
      Set-Content -LiteralPath (Join-Path $targets "notepad.json") -Value '{"cases":["C-001","C-004"]}' `
        -Encoding ASCII
      Compress-Archive -LiteralPath $targets -DestinationPath $script:zip -Force
      $run = Initialize-TestRun -PackageSha256 (Get-FileHash -LiteralPath $script:zip -Algorithm SHA256).Hash

      { Invoke-TestGuestRun -RunId $run.RunId -CompatCases "C-999" } |
        Should -Throw -ExpectedMessage "*No target defines C-999*"
      $script:archiveInGuest = $false
      { Invoke-TestGuestRun -RunId $run.RunId } | Should -Throw -ExpectedMessage "*not in the guest*"

      Get-TestEvent -Run $run | Should -Not -Contain "foreign-operation"
      Should -Invoke Invoke-VmVerifySessionGuestStep -Times 0 -Exactly -ParameterFilter {
        $Name -eq "Initialize-VmVerifyGuestPackage"
      }

      $script:archiveInGuest = $true
      { Invoke-TestGuestRun -RunId $run.RunId -CompatCases "C-004" } |
        Should -Throw -ExpectedMessage "*stop after the checks*"
      Get-TestEvent -Run $run | Should -Contain "foreign-operation"
    }

    It "records nothing and changes nothing when -Run is refused by <Case>" -TestCases @(
      @{ Case = "a missing run ID"; Expected = "*-RunId*" }
      @{ Case = "a left-over run"; Expected = "*left in the guest*scheduled task azooKey-vm-verify-1*" }
      @{ Case = "an unchecked guest"; Expected = "*could not be checked*" }
      @{ Case = "the console user"; Expected = "*locked*" }
      @{ Case = "an unreadable stamp"; Expected = "*cannot be read*" }
    ) {
      $run = Initialize-TestRun -PackageSha256 $script:zipSha
      $id = $run.RunId
      switch ($Case) {
        "a missing run ID" { $id = "" }
        "a left-over run" {
          $script:residual = [pscustomobject]@{ Completed = $true; Found = @("scheduled task azooKey-vm-verify-1") }
        }
        "an unchecked guest" { $script:residual = $null }
        "the console user" { $script:user.Locked = $true }
        "an unreadable stamp" { $script:stamp = $null }
      }

      { Invoke-TestGuestRun -RunId $id } | Should -Throw -ExpectedMessage $Expected

      Get-TestEvent -Run $run | Should -Not -Contain "foreign-operation"
      Should -Invoke Invoke-VmVerifySessionGuestStep -Times 0 -Exactly -ParameterFilter {
        $Name -eq "Initialize-VmVerifyGuestPackage"
      }
      Should -Invoke Close-VmVerifySessionGuestSession -Times 1 -Exactly
      $lock = Enter-VmBatchLock -VMId $script:vmId
      $lock.Acquired | Should -BeTrue
      Exit-VmBatchLock -Lock $lock
    }

    It "checks for a left-over run when there is no unfinished run" {
      $script:stamp = [pscustomobject]@{ State = "absent"; Text = "" }
      $script:residual = [pscustomobject]@{ Completed = $true; Found = @("process compat_test.exe (PID 1)") }

      { Invoke-TestGuestRun } | Should -Throw -ExpectedMessage "*compat_test.exe (PID 1)*"

      Should -Invoke Invoke-VmVerifySessionGuestStep -Times 0 -Exactly -ParameterFilter {
        $Name -eq "Initialize-VmVerifyGuestPackage"
      }
    }

    It "does not take a checkpoint or copy while a run is unfinished" {
      $run = Initialize-TestRun

      { Invoke-VmVerifySessionPrepare -RepositoryRoot $TestDrive -VMName "azooKey-VM" -PackagePath $script:zip `
          -GuestDestination "C:\azookey-verify" } |
        Should -Throw -ExpectedMessage "*$($run.RunId)*run -Restore once*"

      Should -Invoke Invoke-VmVerifySessionCheckpoint -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifySessionFileCopy -Times 0 -Exactly
    }

    It "does not prepare an MSI or collect its logs while a run is unfinished" {
      $null = Initialize-TestRun
      $msi = Join-Path $TestDrive "azooKey.msi"
      Set-Content -LiteralPath $msi -Value "msi" -Encoding ASCII
      $secret = New-Object System.Security.SecureString
      $secret.AppendChar("x")
      $credential = [System.Management.Automation.PSCredential]::new("VM\verifier", $secret)

      { Invoke-VmVerifyMsiPrepare -RepositoryRoot $TestDrive -VMName "azooKey-VM" -PackagePath $msi `
          -CleanCheckpointName "clean" -GuestDestination "C:\azookey-verify" -VMId $script:vmId `
          -ExpectedSha256 (Get-FileHash -LiteralPath $msi -Algorithm SHA256).Hash } |
        Should -Throw -ExpectedMessage "*unfinished*"
      { Invoke-VmVerifyMsiCollect -RepositoryRoot $TestDrive -VMName "azooKey-VM" -PackagePath $msi `
          -GuestDestination "C:\azookey-verify" -Credential $credential } |
        Should -Throw -ExpectedMessage "*unfinished*"

      Should -Invoke Invoke-VmVerifySessionFileCopy -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifySessionCheckpoint -Times 0 -Exactly
      Should -Invoke Invoke-VmVerifySessionGuestStep -Times 0 -Exactly -ParameterFilter {
        $Name -eq "Get-VmVerifyGuestMsiState"
      }
    }
  }

  Context "the operations of stages 1 to 5 and 11" {
    BeforeEach {
      $script:machines = @([pscustomobject]@{
          Name = "verify-vm"; Id = $script:vmId; State = "Running"; ParentSnapshotId = $script:runCheckpoint
        })
      $script:checkpoints = @(
        [pscustomobject]@{ Name = "clean"; Id = $script:runCheckpoint }
        [pscustomobject]@{ Name = "older"; Id = $script:olderCheckpoint })
      $script:stamp = [pscustomobject]@{ State = "absent"; Text = "" }
      $script:tip = [pscustomobject]@{ Completed = $true; Found = @() }
      $script:residual = [pscustomobject]@{ Completed = $true; Found = @() }
      Mock Get-VmVerifySessionVM { $script:machines }
      Mock Get-VmVerifySessionCheckpointList { $script:checkpoints }
      Mock Invoke-VmVerifySessionCheckpointRestore {}
      Mock Open-VmVerifySessionGuestSession { [pscustomobject]@{ Id = 7 } }
      Mock Close-VmVerifySessionGuestSession {}
      Mock Invoke-VmVerifySessionGuestStep {
        switch ($Name) {
          "Get-VmVerifyGuestBatchStamp" { return $script:stamp }
          "Get-VmVerifyGuestTipRegistration" { return $script:tip }
          "Get-VmVerifyGuestResidualRun" { return $script:residual }
          "Get-VmVerifyGuestInteractiveUser" {
            return [pscustomobject]@{
              ConsoleUser = "VM\verifier"; SessionUser = "VM\verifier"; IsAdministrator = $true; Locked = $false
            }
          }
        }
      }
      $secret = New-Object System.Security.SecureString
      $secret.AppendChar("x")
      $script:startInput = [pscustomobject]@{
        VMName = "verify-vm"
        VMId = $script:vmId
        CheckpointName = "clean"
        Credential = [System.Management.Automation.PSCredential]::new("VM\verifier", $secret)
        PackagePath = ""
        PackageSha256 = ""
      }
    }

    It "operates only on the one VM that has the name and the ID" {
      (Invoke-VmBatchPermissionCheck -VMName "verify-vm" -VMId $script:vmId).Ok | Should -BeTrue
      (Invoke-VmBatchPermissionCheck -VMName "verify-vm" -VMId $script:olderCheckpoint).Message |
        Should -BeLike "*has the ID*"
      $script:machines = @($script:machines[0], $script:machines[0])
      (Invoke-VmBatchPermissionCheck -VMName "verify-vm" -VMId $script:vmId).Message | Should -BeLike "2 VMs*"
      (Invoke-VmBatchPermissionCheck -VMName "verify-*" -VMId $script:vmId).Ok | Should -BeFalse
    }

    It "takes the lock for a start and releases it when the start ends" {
      $entered = Enter-VmBatchExclusion -VMId $script:vmId -Operation "start" -StartInput $script:startInput

      $entered.Ok | Should -BeTrue
      (Enter-VmBatchLock -VMId $script:vmId).Acquired | Should -BeFalse

      Exit-VmBatchExclusion -VMId $script:vmId
      $lock = Enter-VmBatchLock -VMId $script:vmId
      $lock.Acquired | Should -BeTrue
      Exit-VmBatchLock -Lock $lock
    }

    It "keeps no lock after a refusal, and tells why the guest could not be read" {
      Mock Open-VmVerifySessionGuestSession { throw "The credential is invalid." }

      $entered = Enter-VmBatchExclusion -VMId $script:vmId -Operation "start" -StartInput $script:startInput

      $entered.Ok | Should -BeFalse
      $entered.Message | Should -BeLike "*cannot be read*The credential is invalid.*"
      $lock = Enter-VmBatchLock -VMId $script:vmId
      $lock.Acquired | Should -BeTrue
      Exit-VmBatchLock -Lock $lock
    }

    It "returns the stage of the run for a resume, and does not open the guest for a restore" {
      $run = Initialize-TestRun -Stage "awaiting_human"
      $script:stamp = [pscustomobject]@{ State = "present"; Text = "" }

      $entered = Enter-VmBatchExclusion -VMId $script:vmId -Operation "resume" -RunId $run.RunId `
        -StartInput $script:startInput
      Exit-VmBatchExclusion -VMId $script:vmId
      $restoring = Enter-VmBatchExclusion -VMId $script:vmId -Operation "restore" -RunId $run.RunId
      Exit-VmBatchExclusion -VMId $script:vmId

      "$($entered.Ok) $($entered.Stage) $($restoring.Ok)" | Should -Be "True awaiting_human True"
      Should -Invoke Open-VmVerifySessionGuestSession -Times 1 -Exactly
    }

    It "reads a stamp only when its fields have the documented shape" {
      $nonce = "0f" * 16
      $script:stamp = [pscustomobject]@{
        State = "present"; Text = "{`"run_id`":`"vm-20260101-0000abcd`",`"nonce`":`"$nonce`",`"serial`":7}"
      }
      $stamp = Get-VmBatchGuestStamp -StartInput $script:startInput
      "$($stamp.RunId) $($stamp.Nonce) $($stamp.Serial)" | Should -Be "vm-20260101-0000abcd $nonce 7"

      $script:stamp = [pscustomobject]@{ State = "present"; Text = "{`"run_id`":`"x;y`",`"serial`":7}" }
      Get-VmBatchGuestStamp -StartInput $script:startInput | Should -Be $null
    }

    It "needs a running VM that continues from the one checkpoint of that name" {
      $state = Get-VmBatchCheckpointState -StartInput $script:startInput
      $state.Ok | Should -BeTrue
      $state.CheckpointId | Should -Be $script:runCheckpoint
      @($state.CheckpointIdsAtStart).Count | Should -Be 2

      $script:machines[0].ParentSnapshotId = $script:olderCheckpoint
      (Get-VmBatchCheckpointState -StartInput $script:startInput).Message | Should -BeLike "*does not continue*"
      $script:machines[0].State = "Off"
      (Get-VmBatchCheckpointState -StartInput $script:startInput).Message | Should -BeLike "*not Running*"
      $script:machines[0].State = "Running"
      $script:checkpoints = @($script:checkpoints[0], $script:checkpoints[0])
      (Get-VmBatchCheckpointState -StartInput $script:startInput).Message | Should -BeLike "2 checkpoints*"
    }

    It "accepts a clean guest and refuses a guest with <Case>" -TestCases @(
      @{ Case = "a stamp"; Expected = "*stamp*" }
      @{ Case = "a registered TIP"; Expected = "*TIP is registered*Restore*" }
      @{ Case = "an unchecked registration"; Expected = "*could not be checked whether the TIP*" }
      @{ Case = "a left-over run"; Expected = "*azooKey-vm-batch-x*Restore*" }
    ) {
      (Test-VmBatchGuestState -StartInput $script:startInput).Ok | Should -BeTrue
      switch ($Case) {
        "a stamp" { $script:stamp = [pscustomobject]@{ State = "present"; Text = "" } }
        "a registered TIP" { $script:tip = [pscustomobject]@{ Completed = $true; Found = @("HKLM:\x") } }
        "an unchecked registration" { $script:tip = $null }
        "a left-over run" {
          $script:residual = [pscustomobject]@{ Completed = $true; Found = @("scheduled task azooKey-vm-batch-x") }
        }
      }

      $state = Test-VmBatchGuestState -StartInput $script:startInput

      $state.Ok | Should -BeFalse
      $state.Message | Should -BeLike $Expected
    }

    It "verifies the zip, takes the commit from inside it, and checks the fixtures" {
      $root = Join-Path $TestDrive ("artifact-" + [guid]::NewGuid().ToString("N"))
      New-Item -ItemType Directory -Path $root -Force | Out-Null
      @{ commit = $VmBatchSyntheticCommit } | ConvertTo-Json |
        Set-Content -LiteralPath (Join-Path $root "manifest.json") -Encoding ASCII
      $zip = Join-Path $root "package.zip"
      Compress-Archive -LiteralPath (Join-Path $root "manifest.json") -DestinationPath $zip
      $fixture = Join-Path $root "words.tsv"
      Set-Content -LiteralPath $fixture -Value "x" -Encoding ASCII
      $plan = [pscustomobject]@{ Cases = @([pscustomobject]@{
            Id = "C-001"
            Fixture = [pscustomobject]@{
              Path = $fixture; Sha256 = (Get-FileHash -LiteralPath $fixture -Algorithm SHA256).Hash
            }
          })
      }
      $script:startInput.PackagePath = $zip
      $script:startInput.PackageSha256 = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()

      $artifact = Test-VmBatchArtifact -StartInput $script:startInput -Plan $plan
      "$($artifact.Ok) $($artifact.Commit)" | Should -Be "True $VmBatchSyntheticCommit"

      $expected = $script:startInput.PackageSha256
      $script:startInput.PackageSha256 = "cd" * 32
      (Test-VmBatchArtifact -StartInput $script:startInput -Plan $plan).Message |
        Should -BeLike "*not the expected one*"
      $script:startInput.PackageSha256 = $expected

      Set-Content -LiteralPath $fixture -Value "y" -Encoding ASCII
      (Test-VmBatchArtifact -StartInput $script:startInput -Plan $plan).Message | Should -BeLike "*fixture*C-001*"

      $empty = Join-Path $root "no-manifest.zip"
      Compress-Archive -LiteralPath $fixture -DestinationPath $empty
      $script:startInput.PackagePath = $empty
      $script:startInput.PackageSha256 = (Get-FileHash -LiteralPath $empty -Algorithm SHA256).Hash.ToLowerInvariant()
      (Test-VmBatchArtifact -StartInput $script:startInput -Plan $plan).Message | Should -BeLike "*manifest.json*"
    }

    It "restores the checkpoint of the run by its ID" {
      $run = Initialize-TestRun
      $script:checkpoints = @(
        [pscustomobject]@{ Name = "clean"; Id = $script:olderCheckpoint }
        [pscustomobject]@{ Name = "clean"; Id = $script:runCheckpoint })

      $restored = Restore-VmBatchCheckpoint -VMName "verify-vm" -VMId $script:vmId -RunId $run.RunId

      "$($restored.Ok) $($restored.Closable) $($restored.Cleanup)" | Should -Be "True True done"
      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly -ParameterFilter {
        $Checkpoint.Id -eq $script:runCheckpoint
      }

      $script:checkpoints = @($script:checkpoints[0])
      $missing = Restore-VmBatchCheckpoint -VMName "verify-vm" -VMId $script:vmId -RunId $run.RunId
      $missing.Ok | Should -BeFalse
      $missing.Message | Should -BeLike "*is not on this VM*"
      Should -Invoke Invoke-VmVerifySessionCheckpointRestore -Times 1 -Exactly
    }

    It "restores a batch run through the runner and closes it" {
      $run = Initialize-TestRun
      Mock Export-VmBatchEvidence { [pscustomobject]@{ Ok = $true; Message = "" } }

      $outcome = Invoke-VmBatchRestore -VMName "verify-vm" -VMId $script:vmId -RunId $run.RunId `
        -RunsRoot (Get-VmBatchRunsRoot -VMId $script:vmId) -ResultsDirectory (Join-Path $TestDrive "results")

      "$($outcome.Outcome) $($outcome.Cleanup)" | Should -Be "restored done"
      Get-TestRecord | Should -Be $null
      Should -Invoke Export-VmBatchEvidence -Times 1 -Exactly
      $lock = Enter-VmBatchLock -VMId $script:vmId
      $lock.Acquired | Should -BeTrue
      Exit-VmBatchLock -Lock $lock
    }
  }

  Context "the entry point of vm-verify-session.ps1" {
    BeforeAll {
      $script:entryRoot = Join-Path $PSScriptRoot "fixtures"
    }

    BeforeEach {
      $script:programData = Join-Path $TestDrive ("entry-" + [guid]::NewGuid().ToString("N"))
      New-Item -ItemType Directory -Path $script:programData -Force | Out-Null
      $script:restoreLog = Join-Path $script:programData "restored.txt"

      # The record that the child process reads under its own %ProgramData%.
      function Initialize-EntryRecord {
        param([string]$Content = "")
        $state = Join-Path (Join-Path $script:programData "azookey-vm-verify") $script:vmId
        New-Item -ItemType Directory -Path $state -Force | Out-Null
        if (-not $Content) {
          $Content = @{
            run_id = "vm-20261229-11111111"; stage = "awaiting_human"; checkpoint_id = $script:runCheckpoint
            checkpoint_ids_at_start = @($script:runCheckpoint)
            run_directory = Join-Path (Join-Path $state "runs") "vm-20261229-11111111"
          } | ConvertTo-Json
        }
        Set-Content -LiteralPath (Join-Path $state "active-run.json") -Value $Content -Encoding ASCII
      }

      function Invoke-TestEntry {
        param([string[]]$Arguments)
        $env:AZOOKEY_TEST_SCRIPT = Join-Path (Join-Path $script:entryRoot "..") "..\vm-verify-session.ps1"
        $env:AZOOKEY_TEST_PROGRAMDATA = $script:programData
        $env:AZOOKEY_TEST_VMID = $script:vmId
        try {
          $hostExe = (Get-Process -Id $PID).Path
          $output = & $hostExe -NoProfile -NonInteractive -ExecutionPolicy Bypass `
            -File (Join-Path $script:entryRoot "vm-entrypoint-host.ps1") @Arguments
          return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Text = @($output) -join "`n" }
        } finally {
          Remove-Item Env:AZOOKEY_TEST_SCRIPT, Env:AZOOKEY_TEST_PROGRAMDATA, Env:AZOOKEY_TEST_VMID
        }
      }
    }

    It "refuses <Case> before any VM operation" -TestCases @(
      @{ Case = "a -VMId that is not a GUID"; Arguments = @("-Restore", "-VMId", "abc"); Expected = "must be a GUID" }
      @{ Case = "-RunId with -Prepare"; Arguments = @("-Prepare", "-RunId", "vm-20261229-11111111")
        Expected = "-RunId applies only to -Run and -Restore" }
      @{ Case = "-DiscardAwaitingRun without -Restore"; Arguments = @("-Prepare", "-DiscardAwaitingRun")
        Expected = "-DiscardAwaitingRun applies only to -Restore" }
      @{ Case = "-ExpectedSha256 outside MSI -Prepare"; Arguments = @("-Restore", "-ExpectedSha256", "ab")
        Expected = "-ExpectedSha256 applies only to -Prepare" }
    ) {
      $result = Invoke-TestEntry -Arguments (@("-VMName", "azooKey-VM", "-CheckpointName", "checkpoint") + $Arguments)

      $result.ExitCode | Should -Not -Be 0
      $result.Text | Should -Match $Expected
      Test-Path -LiteralPath $script:restoreLog | Should -BeFalse
    }

    It "hands -VMId, -RunId, and -DiscardAwaitingRun to the restore of <Kind>" -TestCases @(
      @{ Kind = "a zip" }
      @{ Kind = "an MSI" }
    ) {
      $arguments = @("-Restore", "-VMName", "azooKey-VM", "-CheckpointName", "checkpoint")
      if ($Kind -eq "an MSI") { $arguments += @("-PackagePath", (Join-Path $script:programData "azooKey.msi")) }

      (Invoke-TestEntry -Arguments ($arguments + @("-VMId", $script:olderCheckpoint))).Text |
        Should -Match "has the ID"

      Initialize-EntryRecord
      (Invoke-TestEntry -Arguments ($arguments + @("-RunId", "vm-20261229-22222222"))).Text |
        Should -Match "not vm-20261229-22222222"

      Initialize-EntryRecord -Content "{broken"
      (Invoke-TestEntry -Arguments $arguments).Text | Should -Match "empty or damaged"
      Test-Path -LiteralPath $script:restoreLog | Should -BeFalse

      $result = Invoke-TestEntry -Arguments ($arguments + "-DiscardAwaitingRun")
      $result.ExitCode | Should -Be 0
      Test-Path -LiteralPath $script:restoreLog | Should -BeTrue
    }

    It "hands -ExpectedSha256 and -VMId to MSI -Prepare" {
      $msi = Join-Path $script:programData "azooKey.msi"
      Set-Content -LiteralPath $msi -Value "msi" -Encoding ASCII
      $sha = (Get-FileHash -LiteralPath $msi -Algorithm SHA256).Hash
      $arguments = @("-Prepare", "-VMName", "azooKey-VM", "-PackagePath", $msi, "-CleanCheckpointName", "clean")

      (Invoke-TestEntry -Arguments ($arguments + @("-VMId", $script:vmId, "-ExpectedSha256", ("ab" * 32)))).Text |
        Should -Match "not the expected"
      (Invoke-TestEntry -Arguments ($arguments + @("-VMId", $script:olderCheckpoint, "-ExpectedSha256", $sha))).Text |
        Should -Match "has the ID"
    }
  }

  Context "the Hyper-V wrappers" {
    It "hands the checkpoint object itself to Restore-VMSnapshot" {
      Mock Restore-VMSnapshot {}
      $script:checkpoint = [pscustomobject]@{ Name = "checkpoint"; Id = $script:runCheckpoint }

      Invoke-VmVerifySessionCheckpointRestore -Checkpoint $script:checkpoint

      Should -Invoke Restore-VMSnapshot -Times 1 -Exactly -ParameterFilter {
        [object]::ReferenceEquals($VMSnapshot, $script:checkpoint) -and
          $PesterBoundParameters.ContainsKey("Confirm") -and -not $Confirm
      }
    }
  }

  Context "the read-only checks in the guest" {
    It "reports a stamp as absent only when the file is not there" {
      $path = Join-Path $TestDrive ("stamp-" + [guid]::NewGuid().ToString("N"))

      (Get-VmVerifyGuestBatchStamp -Path $path).State | Should -Be "absent"
      Set-Content -LiteralPath $path -Value '{"serial":1}' -Encoding ASCII
      $present = Get-VmVerifyGuestBatchStamp -Path $path
      "$($present.State) $($present.Text.Trim())" | Should -Be 'present {"serial":1}'
      Set-Content -LiteralPath $path -Value ("x" * 5000) -Encoding ASCII
      $large = Get-VmVerifyGuestBatchStamp -Path $path
      "$($large.State) $($large.Text.Length)" | Should -Be "present 0"
    }

    It "lists what an earlier run left, and nothing else" {
      $bootstrap = [Convert]::ToBase64String(
        [System.Text.Encoding]::Unicode.GetBytes("& 'C:\x\verify-bootstrap.ps1' -Json"))
      $script:processes = @(
        [pscustomobject]@{ Name = "compat_test.exe"; ProcessId = 1; CommandLine = "" }
        [pscustomobject]@{
          Name = "powershell.exe"; ProcessId = 2; CommandLine = "powershell -NoProfile -enc $bootstrap"
        }
        [pscustomobject]@{
          Name = "powershell.exe"; ProcessId = 3; CommandLine = "powershell -File C:\x\host-supervisor.ps1"
        }
        [pscustomobject]@{ Name = "pwsh.exe"; ProcessId = 4; CommandLine = $null }
        [pscustomobject]@{ Name = "notepad.exe"; ProcessId = 5; CommandLine = $null }
      )
      Mock Get-ScheduledTask {
        [pscustomobject]@{ TaskName = "azooKey-vm-verify-20260101" }
        [pscustomobject]@{ TaskName = "azooKey-vm-batch-vm-1" }
        [pscustomobject]@{ TaskName = "OneDrive" }
      }
      Mock Get-CimInstance { $script:processes }
      Mock Start-Sleep {}

      $answer = Get-VmVerifyGuestResidualRun

      $answer.Completed | Should -BeTrue
      $answer.Found.Count | Should -Be 5
      ($answer.Found -join "; ") | Should -BeLike ("*vm-verify-20260101*vm-batch-vm-1*compat_test.exe (PID 1)*" +
        "verify-bootstrap.ps1 (PID 2)*cannot be read (PID 4)*")
      Should -Invoke Get-CimInstance -Times 2 -Exactly
    }

    It "finds the interactive runner of -Run after its task is gone" {
      $runner = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes(
          "& 'C:\azookey-verify\interactive-runner.ps1' -Root 'C:\azookey-verify'"))
      Mock Get-ScheduledTask {}
      Mock Get-CimInstance {
        [pscustomobject]@{ Name = "powershell.exe"; ProcessId = 7; CommandLine = "powershell -EncodedCommand $runner" }
      }

      $answer = Get-VmVerifyGuestResidualRun

      ($answer.Found -join "; ") | Should -Be "process powershell.exe running interactive-runner.ps1 (PID 7)"
    }

    It "reports the registration keys that exist, and fails when one cannot be read" {
      $script:failure = ""
      Mock Get-Item {
        if ($script:failure) { throw $script:failure }
        if ($LiteralPath -like "*WOW6432Node*") {
          throw [System.Management.Automation.ItemNotFoundException]::new("missing")
        }
        [pscustomobject]@{}
      }

      $answer = Get-VmVerifyGuestTipRegistration

      "$($answer.Completed) $($answer.Found.Count)" | Should -Be "True 2"
      $script:failure = "Requested registry access is not allowed."
      { Get-VmVerifyGuestTipRegistration } | Should -Throw -ExpectedMessage "*not allowed*"
    }
  }
}
