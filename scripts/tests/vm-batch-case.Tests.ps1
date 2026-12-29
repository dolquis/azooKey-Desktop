# The values of BeforeAll are read by the tests.
[Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseDeclaredVarsMoreThanAssignments", "")]
param()

Describe "VM batch runner case operations (vm-batch-runner-design.md 4.4, 4.5, 5.5, 7.3)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-host-stubs.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $runId = "vm-20260101-0000abcd"
    $credential = New-Object System.Management.Automation.PSCredential(
      "tester", (New-Object System.Security.SecureString))

    function Get-TestStartInput {
      return [pscustomobject]@{
        VMName = "verify-vm"; VMId = $VmBatchSyntheticVMId; PackagePath = "C:\host\verify.zip"
        PackageSha256 = $VmBatchSyntheticSha; CheckpointName = "pre-run"; Credential = $credential; RunId = ""
      }
    }

    function Get-TestPlan {
      return [pscustomobject]@{ Target = "notepad"; Cases = @() }
    }

    function Get-TestCase {
      param([string]$Id = "C-002", [string]$Kind = "compat")
      return [pscustomobject]@{
        Id = $Id; Kind = $Kind; Keys = "n i Enter"; Expected = "text"; TimeLimitSeconds = 300
      }
    }

    function Get-TestItem {
      param([string]$Type, [int]$Id = 0, [bool]$Running = $true, [string]$Name = "x")
      return [pscustomobject]@{ Type = $Type; Name = $Name; Id = [long]$Id; Ticks = [long]1000; Running = $Running }
    }
  }

  # Nothing here may reach the machine that runs the tests.
  BeforeEach {
    Mock Stop-ScheduledTask { throw "Stop-ScheduledTask is not replaced in this test." }
    Mock Unregister-ScheduledTask { throw "Unregister-ScheduledTask is not replaced in this test." }
    Mock Start-Process { throw "Start-Process is not replaced in this test." }
    Mock Stop-Process { throw "Stop-Process is not replaced in this test." }
    Mock Start-Sleep {}
    Mock Open-VmVerifySessionGuestSession { [pscustomobject]@{ State = "Opened" } }
    Mock Close-VmVerifySessionGuestSession {}
    Mock Invoke-VmVerifySessionGuestStep { throw "The guest step $Name is not replaced in this test." }
    Mock Start-VmVerifySessionGuestJob { throw "The guest job $Name is not replaced in this test." }
    Mock Copy-VmVerifySessionGuestArtifact { throw "The file transfer is not replaced in this test." }
  }

  Context "the functions of a case in the guest" {
    BeforeEach {
      $script:package = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      $script:attempt = Join-Path $script:package "attempt-1"
      New-Item -ItemType Directory -Path $script:attempt -Force | Out-Null
      $script:started = $null
      Mock Start-Process {
        $script:started = [pscustomobject]@{ FilePath = $FilePath; Arguments = [string]$ArgumentList }
        $process = [pscustomobject]@{
          Id = 42; Handle = 1; ExitCode = 2; StartTime = [DateTime]"2026-01-01T00:00:00Z"
        }
        $process | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {} -PassThru
      }
    }

    It "starts compat_test with the output directory of the attempt" {
      $result = Invoke-VmBatchGuestCompatCase -PackageRoot $script:package -AttemptDirectory $script:attempt `
        -Target "notepad" -CaseId "C-002"

      $result.exit_code | Should -Be 2
      $script:started.FilePath | Should -Be (Join-Path $script:package "compat_test.exe")
      $script:started.Arguments | Should -Be (
        "--target `"$(Join-Path $script:package 'targets\notepad.json')`" " +
        "--output `"$(Join-Path $script:attempt 'compat')`" --cases C-002")

      Invoke-VmBatchGuestCompatCase -PackageRoot $script:package -AttemptDirectory $script:attempt `
        -Target "notepad" -Keys "n i Enter" -Expected "text" | Out-Null
      $script:started.Arguments | Should -BeLike "*--scenario `"n i Enter`" --expect `"text`""
    }

    It "records which process the diagnostics of the run is" {
      $result = Invoke-VmBatchGuestDiagCase -PackageRoot $script:package -AttemptDirectory $script:attempt

      $result.exit_code | Should -Be 2
      $script:started.Arguments | Should -Be "--json"
      $record = Get-Content -Raw -LiteralPath (Join-Path $script:attempt "diag-process.json") | ConvertFrom-Json
      $record.process_id | Should -Be 42
      $record.started_ticks | Should -Be ([DateTime]"2026-01-01T00:00:00Z").ToUniversalTime().Ticks
    }

    It "lists the files of an attempt with their SHA-256, without the record of the process" {
      New-Item -ItemType Directory -Path (Join-Path $script:attempt "compat") | Out-Null
      Set-Content -LiteralPath (Join-Path $script:attempt "compat\report.json") -Value "{}"
      Set-Content -LiteralPath (Join-Path $script:attempt "diag-process.json") -Value "{}"

      $listed = Get-VmBatchGuestOutput -Directory $script:attempt

      $listed.Completed | Should -BeTrue
      @($listed.Files).Count | Should -Be 1
      $listed.Files[0].path | Should -Be "compat/report.json"
      $listed.Files[0].sha256 | Should -Be (
        (Get-FileHash -LiteralPath (Join-Path $script:attempt "compat\report.json")).Hash.ToLowerInvariant())
      @((Get-VmBatchGuestOutput -Directory "$($script:attempt)-none").Files).Count | Should -Be 0
    }

    It "counts the processes of the executable that the target definition names" {
      New-Item -ItemType Directory -Path (Join-Path $script:package "targets") | Out-Null
      Set-Content -LiteralPath (Join-Path $script:package "targets\notepad.json") `
        -Value '{"launch":{"executable":"notepad.exe"}}'
      Set-Content -LiteralPath (Join-Path $script:package "targets\empty.json") -Value '{}'
      Mock Get-Process {
        @([pscustomobject]@{ ProcessName = "notepad" }, [pscustomobject]@{ ProcessName = "other" },
          [pscustomobject]@{ ProcessName = "Notepad" })
      }

      (Get-VmBatchGuestTargetProcessCount -PackageRoot $script:package -Target "notepad").Count | Should -Be 2
      { Get-VmBatchGuestTargetProcessCount -PackageRoot $script:package -Target "empty" } | Should -Throw
    }

    It "stops only a task of this run and a process that is still the one seen" {
      $script:stopped = New-Object System.Collections.Generic.List[string]
      Mock Stop-ScheduledTask { $script:stopped.Add("stop $TaskName") }
      Mock Unregister-ScheduledTask { $script:stopped.Add("unregister $TaskName") }
      Mock Stop-Process { $script:stopped.Add("kill $Id") }
      $script:seenTicks = ([DateTime]"2026-01-01T00:00:00Z").ToUniversalTime().Ticks
      Mock Get-Process {
        if ($Id -eq 3) { return }
        $process = [pscustomobject]@{ StartTime = ([DateTime]"2026-01-01T00:00:00Z").AddTicks(3) }
        $process | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { $true } -PassThru
      }
      $mine = "azooKey-vm-batch-$runId-case-C-002-1"
      $items = @(
        [pscustomobject]@{ Type = "process"; Name = "a"; Id = 1; Ticks = $script:seenTicks },
        # Its ID has been reused since it was seen.
        [pscustomobject]@{ Type = "process"; Name = "b"; Id = 2; Ticks = $script:seenTicks - 10 },
        [pscustomobject]@{ Type = "process"; Name = "gone"; Id = 3; Ticks = $script:seenTicks },
        [pscustomobject]@{ Type = "task"; Name = $mine; Id = 0; Ticks = 0 },
        [pscustomobject]@{ Type = "task"; Name = "azooKey-vm-batch-vm-20260101-0000ffff-probe"; Id = 0; Ticks = 0 })

      $result = Stop-VmBatchGuestRunProcess -RunId $runId -Item $items

      ($script:stopped -join "; ") | Should -Be "stop $mine; unregister $mine; kill 1"
      @($result.Failed).Count | Should -Be 1
      $result.Failed[0] | Should -BeLike "*not a task of this run*"
    }
  }

  Context "what this run has left (design 5.5 and 7.3)" {
    BeforeEach {
      # One answer of the residual run per call; the last one stays.
      $script:answers = @()
      $script:asked = 0
      $script:stopped = New-Object System.Collections.Generic.List[string]
      $script:requests = New-Object System.Collections.Generic.List[string]
      $script:requestFails = $false
      Mock Invoke-VmVerifySessionGuestStep {
        if ($Name -eq "Set-VmBatchGuestStopRequest") {
          # The number of lists that were asked for before the request.
          $script:requests.Add("$($ArgumentList[0]) $($script:asked)")
          if ($script:requestFails) { throw "the disk of the guest is full" }
          return [pscustomobject]@{ Completed = $true }
        }
        if ($Name -eq "Stop-VmBatchGuestRunProcess") {
          foreach ($item in @($ArgumentList[1])) { $script:stopped.Add("$($item.Type) $($item.Id)") }
          return [pscustomobject]@{ Completed = $true; Failed = @() }
        }
        $answer = $script:answers[[Math]::Min($script:asked, $script:answers.Count - 1)]
        $script:asked++
        # A wait that does not end fails the test instead of hanging it.
        if ($script:asked -gt 20) { throw "asked too often" }
        if ($answer -is [string]) { throw $answer }
        return $answer
      }

      function Get-TestLeft {
        param([object[]]$Own = @(), [string[]]$Foreign = @())
        return [pscustomobject]@{ Completed = $true; Own = $Own; Foreign = $Foreign }
      }
    }

    It "stops what is its own, and says whether nothing is left" {
      $own = Get-TestItem -Type "process" -Id 7
      $rows = @(
        @(@((Get-TestLeft)), $true, ""),
        @(@((Get-TestLeft -Foreign "another")), $true, ""),
        @(@((Get-TestLeft -Own $own -Foreign "another"), (Get-TestLeft)), $true, "process 7"),
        @(@((Get-TestLeft -Own $own), (Get-TestLeft -Own $own)), $false, "process 7"),
        @(@([pscustomobject]@{ Completed = $false }), $false, ""),
        @(@("the guest went away"), $false, ""))
      foreach ($row in $rows) {
        $script:answers = $row[0]
        $script:asked = 0
        $script:stopped.Clear()

        $result = Stop-VmBatchOwnRunProcess -StartInput (Get-TestStartInput) -RunId $runId `
          -WarningAction SilentlyContinue

        "$result $($script:stopped -join ',')" | Should -Be "$($row[1]) $($row[2])"
      }
    }

    It "shows what it leaves running because this run cannot be shown to have started it" {
      $script:answers = @((Get-TestLeft -Foreign "process compat_test.exe (PID 9)"))

      Mock Write-Warning {}

      Stop-VmBatchOwnRunProcess -StartInput (Get-TestStartInput) -RunId $runId | Out-Null

      Should -Invoke Write-Warning -Times 1 -Exactly -ParameterFilter {
        $Message -like "Left running*compat_test.exe (PID 9)*"
      }
      $script:stopped.Count | Should -Be 0
    }

    It "tells the guest not to start a task before it lists what is left" {
      $script:answers = @((Get-TestLeft))

      Stop-VmBatchOwnRunProcess -StartInput (Get-TestStartInput) -RunId $runId | Out-Null

      $script:requests -join "," | Should -Be "C:\azookey-verify\batch\$runId 0"
    }

    It "stops what is listed also when the request cannot be left, and does not report success" {
      $script:requestFails = $true
      foreach ($row in @(@(@((Get-TestLeft -Own (Get-TestItem -Type "process" -Id 7)), (Get-TestLeft)), "process 7"),
          @(@((Get-TestLeft)), ""))) {
        $script:answers = $row[0]
        $script:asked = 0
        $script:stopped.Clear()

        $result = Stop-VmBatchOwnRunProcess -StartInput (Get-TestStartInput) -RunId $runId `
          -WarningAction SilentlyContinue

        "$result $($script:stopped -join ',')" | Should -Be "False $($row[1])"
      }
    }

    It "waits for a running process until the time limit of the case, and then stops it" {
      $running = Get-TestItem -Type "process" -Id 7
      $ended = Get-TestItem -Type "task" -Running $false
      $rows = @(
        # Items in turn, the time limit, then: settled, foreign, stopped, sleeps.
        @(@((Get-TestLeft)), 300, "True False [] 0"),
        @(@((Get-TestLeft -Own $running), (Get-TestLeft)), 300, "True False [] 1"),
        @(@((Get-TestLeft -Own $running), (Get-TestLeft)), 0, "True False [process 7] 0"),
        @(@((Get-TestLeft -Own $running), (Get-TestLeft -Own $running)), 0, "False False [process 7] 0"),
        @(@((Get-TestLeft -Own $ended), (Get-TestLeft)), 300, "True False [task 0] 0"),
        @(@((Get-TestLeft -Own $running -Foreign "another")), 300, " True [] 0"),
        @(@([pscustomobject]@{ Completed = $false }), 300, "  [] 0"),
        @(@("the guest went away"), 300, "  [] 0"))
      $script:sleeps = 0
      Mock Start-Sleep { $script:sleeps++ }
      foreach ($row in $rows) {
        $script:answers = $row[0]
        $script:asked = 0
        $script:sleeps = 0
        $script:stopped.Clear()

        $result = Wait-VmBatchOwnRunProcess -StartInput (Get-TestStartInput) -RunId $runId `
          -TimeLimitSeconds $row[1] -WarningAction SilentlyContinue

        "$($result.Settled) $($result.ForeignOperationDetected) [$($script:stopped -join ',')] $script:sleeps" |
          Should -Be $row[2]
      }
    }

    It "counts the processes of the target, or says that it could not" {
      $rows = @(
        @([pscustomobject]@{ Completed = $true; Count = [long]2 }, "2"),
        @([pscustomobject]@{ Completed = $false; Count = [long]2 }, ""),
        @([pscustomobject]@{ Completed = $true; Count = "2" }, ""),
        @([pscustomobject]@{ Completed = $true; Count = [long]-1 }, ""),
        @("the guest went away", ""))
      foreach ($row in $rows) {
        $script:answers = @($row[0])
        $script:asked = 0

        $count = Get-VmBatchTargetProcessCount -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -RunId $runId `
          -WarningAction SilentlyContinue

        "$count" | Should -Be $row[1]
      }
    }
  }

  Context "one case on the host (design 4.4)" {
    BeforeEach {
      $script:output = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $script:output | Out-Null
      $script:completion = "exited"
      $script:listed = @()
      $script:lostAt = ""
      $script:calls = New-Object System.Collections.Generic.List[string]
      $script:content = '{"schema_version":1}'
      $script:sha = Get-VmBatchSha256 -Bytes ([System.Text.Encoding]::UTF8.GetBytes($script:content))
      Mock Invoke-VmVerifySessionGuestStep {
        $script:calls.Add($Name)
        if ($Name -eq $script:lostAt) {
          throw (New-Object System.Management.Automation.Remoting.PSRemotingTransportException("gone"))
        }
        switch ($Name) {
          "Get-VmBatchGuestOutput" { return [pscustomobject]@{ Completed = $true; Files = $script:listed } }
          "Get-VmVerifyGuestResidualRun" {
            return [pscustomobject]@{ Completed = $true; Own = @((Get-TestItem -Type "process" -Id 7)); Foreign = @() }
          }
          "Stop-VmBatchGuestRunProcess" { return [pscustomobject]@{ Completed = $true; Failed = @() } }
        }
      }
      Mock Copy-VmVerifySessionGuestArtifact {
        [System.IO.File]::WriteAllBytes($Destination, [System.Text.Encoding]::UTF8.GetBytes($script:content))
      }
      Mock Invoke-VmBatchInteractive {
        $script:interactive = [pscustomobject]@{
          Purpose = $Purpose; FunctionName = $FunctionName; Argument = $Argument; Limit = $TimeLimitSeconds
        }
        $value = if ($script:completion -eq "exited") { [pscustomobject]@{ exit_code = 1 } } else { $null }
        [pscustomobject]@{ Completion = $script:completion; Value = $value; Error = "" }
      }

      function Invoke-TestCase {
        param($Case = (Get-TestCase))
        return Invoke-VmBatchCase -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -RunId $runId -Case $Case `
          -Attempt 2 -OutputDirectory $script:output -WarningAction SilentlyContinue
      }

      function Get-TestListed {
        param([string]$Path, [string]$Sha = $script:sha)
        return [pscustomobject]@{ path = $Path; sha256 = $Sha }
      }
    }

    It "runs the case in a task of the run and reads what it wrote" {
      $script:listed = @((Get-TestListed -Path "compat/report.json"), (Get-TestListed -Path "compat/shot.png"),
        (Get-TestListed -Path "compat.stdout.log"))

      $observation = Invoke-TestCase

      "$($observation.Completion) $($observation.ExitCode)" | Should -Be "exited 1"
      $observation.ReportText | Should -Be $script:content
      $observation.DiagText | Should -Be ""
      ($observation.Artifacts | ForEach-Object { "$($_.path) $($_.format)" }) -join "; " |
        Should -Be "compat/report.json compat_report.1; compat/shot.png png; compat.stdout.log other"
      $script:interactive.Purpose | Should -Be "case-C-002-2"
      $script:interactive.Limit | Should -Be 300
      $script:interactive.FunctionName | Should -Be "Invoke-VmBatchGuestCompatCase"
      $script:interactive.Argument.AttemptDirectory |
        Should -Be "C:\azookey-verify\batch\$runId\cases\C-002\attempt-2"
      $script:interactive.Argument.PackageRoot | Should -Be "C:\azookey-verify\verify"
      "$($script:interactive.Argument.Target) $($script:interactive.Argument.CaseId)" | Should -Be "notepad C-002"
      $script:calls[0] | Should -Be "New-VmBatchGuestDirectory"
    }

    It "gives the keys of a scenario, and runs the diagnostics with its own function" {
      Invoke-TestCase -Case (Get-TestCase -Id "scenario.nihongo" -Kind "scenario") | Out-Null
      "$($script:interactive.Argument.Keys) $($script:interactive.Argument.Expected)" | Should -Be "n i Enter text"
      $script:interactive.Argument.ContainsKey("CaseId") | Should -BeFalse

      $script:listed = @(Get-TestListed -Path "diag.json")
      $observation = Invoke-TestCase -Case (Get-TestCase -Id "diag" -Kind "diag")
      $script:interactive.FunctionName | Should -Be "Invoke-VmBatchGuestDiagCase"
      $script:interactive.Argument.ContainsKey("Target") | Should -BeFalse
      $observation.DiagText | Should -Be $script:content
      $observation.Artifacts[0].format | Should -Be "diag_report.1"
    }

    It "asks nothing more of a guest that does not answer" {
      foreach ($completion in @("host-timeout", "connection-lost")) {
        $script:completion = $completion
        $script:calls.Clear()

        (Invoke-TestCase).Completion | Should -Be $completion

        $script:calls -join "," | Should -Be "New-VmBatchGuestDirectory"
      }
    }

    It "stops what the run started after the time limit of the guest, and then collects" {
      $script:completion = "guest-timeout"

      (Invoke-TestCase).Completion | Should -Be "guest-timeout"

      $script:calls -join "," | Should -Be ("New-VmBatchGuestDirectory,Get-VmVerifyGuestResidualRun," +
        "Stop-VmBatchGuestRunProcess,Get-VmBatchGuestOutput")
    }

    It "keeps a file that it cannot take as it is in the guest from counting" {
      $script:listed = @((Get-TestListed -Path "../report.json"), (Get-TestListed -Path "C:/x.json"),
        (Get-TestListed -Path "compat/report.json" -Sha ("00" * 32)))

      $observation = Invoke-TestCase

      @($observation.Artifacts).Count | Should -Be 3
      @($observation.Artifacts | Where-Object { $_.path }).Count | Should -Be 0
      $observation.ReportText | Should -Be ""
      Should -Invoke Copy-VmVerifySessionGuestArtifact -Times 1 -Exactly
    }

    It "keeps the time limit that the guest answered when the connection is lost after it" {
      $script:completion = "guest-timeout"
      foreach ($step in @("Get-VmVerifyGuestResidualRun", "Get-VmBatchGuestOutput")) {
        $script:lostAt = $step

        $observation = Invoke-TestCase

        "$step $($observation.Completion) $($observation.ConnectionLost)" | Should -Be "$step guest-timeout True"
      }
    }

    It "tells a lost connection from a case that could not be run" {
      Mock Copy-VmVerifySessionGuestArtifact {
        throw (New-Object System.Management.Automation.Remoting.PSRemotingTransportException("gone"))
      }
      $script:listed = @(Get-TestListed -Path "compat/report.json")
      $observation = Invoke-TestCase
      "$($observation.Completion) $($observation.ConnectionLost)" | Should -Be "connection-lost False"

      Mock Invoke-VmBatchInteractive { throw "nobody is signed in" }
      $observation = Invoke-TestCase
      "$($observation.Completion) [$($observation.ExitCode)]" | Should -Be "exited []"
    }
  }

  Context "the checks after a case (design 4.4 and 4.5)" {
    BeforeEach {
      $script:precondition = @{
        Ok = $true; InputMethodIsAzooKey = $true; Message = ""; ModifiersDown = $false; GuestLost = $false
        HostProcess = [pscustomobject]@{ host_process_id = 100; host_started_ticks = 1000 }
      }
      $script:left = [pscustomobject]@{ Own = @(); Foreign = @() }
      $script:count = 1
      Mock Test-VmBatchPrecondition { [pscustomobject]$script:precondition }
      Mock Get-VmBatchGuestObservation {
        [pscustomobject]@{ ForeignOperationDetected = $false; NewCheckpointIds = @("new") }
      }
      Mock Get-VmBatchRunProcess { $script:left }
      Mock Get-VmBatchTargetProcessCount { $script:count }

      function Get-TestContext {
        param($Targets = 1)
        return [pscustomobject]@{
          RunId = $runId; TargetProcessCount = $Targets
          Baseline = [pscustomobject]@{ host_process_id = 100; host_started_ticks = 1000 }
        }
      }
    }

    It "reports what holds after the case, and a Host that was started again" {
      $after = Test-VmBatchAfterCase -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -Context (Get-TestContext)

      "$($after.InputMethodIsAzooKey) $($after.PreconditionsMet) $($after.ForeignOperationDetected)" |
        Should -Be "True True False"
      $after.NewCheckpointIds | Should -Be "new"
      $after.HostRestarted | Should -BeFalse
      foreach ($served in @(@(101, 1000), @(100, 1001))) {
        $script:precondition.HostProcess = [pscustomobject]@{
          host_process_id = $served[0]; host_started_ticks = $served[1]
        }
        (Test-VmBatchAfterCase -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) `
            -Context (Get-TestContext)).HostRestarted | Should -BeTrue
      }
      $script:precondition.HostProcess = $null
      $script:precondition.Ok = $false
      $after = Test-VmBatchAfterCase -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) `
        -Context (Get-TestContext) -WarningAction SilentlyContinue
      "$($after.HostRestarted) $($after.PreconditionsMet)" | Should -Be "False False"
    }

    It "does not observe a guest that stopped answering during the check" {
      $script:precondition.GuestLost = $true
      $script:precondition.Ok = $false

      $after = Test-VmBatchAfterCase -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) `
        -Context (Get-TestContext) -WarningAction SilentlyContinue

      $after.ForeignOperationDetected | Should -BeNullOrEmpty
      Should -Invoke Get-VmBatchGuestObservation -Times 0 -Exactly
    }

    It "goes on after a failure only when nothing of it is left" {
      $own = [pscustomobject]@{ Own = @((Get-TestItem -Type "process" -Id 7)); Foreign = @() }
      $rows = @(
        @{ Expected = $true },
        @{ Expected = $false; Ok = $false },
        @{ Expected = $false; ModifiersDown = $true },
        @{ Expected = $false; ModifiersDown = $null },
        @{ Expected = $false; Left = $own },
        @{ Expected = $false; Left = $null },
        @{ Expected = $false; Count = 2 },
        @{ Expected = $false; Count = $null },
        @{ Expected = $true; Count = 0 },
        # Those before the case were not counted: only none is known to be back.
        @{ Expected = $false; Targets = -1; Count = 1 },
        @{ Expected = $true; Targets = -1; Count = 0 },
        # No case has started: there is nothing to compare with.
        @{ Expected = $true; Targets = $null; Count = 5 })
      foreach ($row in $rows) {
        $script:precondition.Ok = if ($row.ContainsKey("Ok")) { $row.Ok } else { $true }
        $script:precondition.ModifiersDown =
          if ($row.ContainsKey("ModifiersDown")) { $row.ModifiersDown } else { $false }
        $script:left = if ($row.ContainsKey("Left")) { $row.Left } else {
          [pscustomobject]@{ Own = @(); Foreign = @() }
        }
        $script:count = if ($row.ContainsKey("Count")) { $row.Count } else { 1 }
        $targets = if ($row.ContainsKey("Targets")) { $row.Targets } else { 1 }

        $result = Test-VmBatchRecovery -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) `
          -Context (Get-TestContext -Targets $targets) -WarningAction SilentlyContinue

        "$(($row.Keys | Sort-Object) -join ',') $result" | Should -Be "$(($row.Keys | Sort-Object) -join ',') $($row.Expected)"
      }
      Mock Test-VmBatchPrecondition { throw "the guest went away" }
      Test-VmBatchRecovery -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -Context (Get-TestContext) `
        -WarningAction SilentlyContinue | Should -BeFalse
    }
  }
}
