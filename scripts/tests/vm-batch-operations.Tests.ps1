# The values of BeforeAll are read by the tests.
[Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseDeclaredVarsMoreThanAssignments", "")]
param()

Describe "VM batch runner guest operations (vm-batch-runner-design.md 4.2, 4.3, 5.3 to 5.5)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-runner.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-host-stubs.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    $tip = Get-VmBatchInputMethodTip
    $runId = "vm-20260101-0000abcd"
    $nonce = "0123456789abcdef" * 2
    $credential = New-Object System.Management.Automation.PSCredential(
      "tester", (New-Object System.Security.SecureString))

    function Get-TestStartInput {
      param([string]$PackagePath = "C:\host\verify.zip")
      return [pscustomobject]@{
        VMName = "verify-vm"; VMId = $VmBatchSyntheticVMId; PackagePath = $PackagePath
        PackageSha256 = $VmBatchSyntheticSha; CheckpointName = "pre-run"; Credential = $credential; RunId = ""
      }
    }

    function Get-TestPlan {
      param([string[]]$Case = @("diag", "scenario.nihongo"), [string]$Fixture = "")
      $cases = @(foreach ($id in $Case) {
          [pscustomobject]@{
            Id = $id; Kind = if ($id -like "C-*") { "compat" } else { $id.Split(".")[0] }; Fixture = $null
          }
        })
      if ($Fixture) { $cases[0].Fixture = [pscustomobject]@{ Path = $Fixture; Sha256 = "cd" * 32 } }
      return [pscustomobject]@{
        Target = "notepad"; Cases = $cases
        HasScenario = @($cases | Where-Object { $_.Kind -ceq "scenario" }).Count -ne 0
      }
    }
  }

  # Nothing here may reach the machine that runs the tests.
  BeforeEach {
    Mock Register-ScheduledTask { throw "Register-ScheduledTask is not replaced in this test." }
    Mock Start-ScheduledTask { throw "Start-ScheduledTask is not replaced in this test." }
    Mock Stop-ScheduledTask { throw "Stop-ScheduledTask is not replaced in this test." }
    Mock Unregister-ScheduledTask { throw "Unregister-ScheduledTask is not replaced in this test." }
    Mock Get-ScheduledTask { throw "Get-ScheduledTask is not replaced in this test." }
    Mock Get-ScheduledTaskInfo { throw "Get-ScheduledTaskInfo is not replaced in this test." }
    Mock Start-Process { throw "Start-Process is not replaced in this test." }
    Mock Invoke-VmVerifyGuestBootstrap { throw "bootstrap is not replaced in this test." }
    Mock Invoke-VmVerifyGuestInputMethodSelection { throw "the input method is not replaced in this test." }
    Mock Invoke-VmVerifyGuestInputMethodActivation { throw "the input method is not replaced in this test." }
    Mock Save-VmBatchGuestUserVariable { throw "the user environment is not replaced in this test." }
    Mock Open-VmVerifySessionGuestSession { [pscustomobject]@{ State = "Opened" } }
    Mock Close-VmVerifySessionGuestSession {}
    Mock Invoke-VmVerifySessionGuestStep { throw "The guest step $Name is not replaced in this test." }
    Mock Start-VmVerifySessionGuestJob { throw "The guest job $Name is not replaced in this test." }
    Mock Copy-VmVerifySessionHostFile { throw "The file transfer is not replaced in this test." }
    Mock Get-VmVerifySessionCheckpointList { throw "The checkpoint list is not replaced in this test." }
  }

  Context "the stamp and the files in the guest" {
    It "writes a stamp that the gate reads, and replaces the earlier one" {
      $path = Join-Path $TestDrive "stamp\batch-owner.json"

      Write-VmBatchGuestStampFile -RunId $runId -Nonce $nonce -Serial 2 -Path $path
      Write-VmBatchGuestStampFile -RunId $runId -Nonce $nonce -Serial 11 -Path $path

      $script:text = (Get-VmVerifyGuestBatchStamp -Path $path).Text
      Mock Invoke-VmVerifySessionGuestStep { [pscustomobject]@{ State = "present"; Text = $script:text } }
      $stamp = (Get-VmBatchSessionStamp -Session "session").Stamp
      "$($stamp.RunId) $($stamp.Nonce) $($stamp.Serial)" | Should -Be "$runId $nonce 11"
      @(Get-ChildItem -LiteralPath (Split-Path -Parent $path)).Name | Should -Be "batch-owner.json"
    }

    It "gives an empty hash for a missing file and lists only the run directories" {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path (Join-Path $root "runs\one") -Force | Out-Null
      Set-Content -LiteralPath (Join-Path $root "runs\file.txt") -Value "x" -Encoding ASCII

      Get-VmBatchGuestFileHash -Path (Join-Path $root "none") | Should -Be ""
      (Get-VmBatchGuestFileHash -Path (Join-Path $root "runs\file.txt")).Length | Should -Be 64
      (Get-VmBatchGuestRunName -Path (Join-Path $root "runs")).Names | Should -Be "one"
      $none = Get-VmBatchGuestRunName -Path (Join-Path $root "none")
      "$($none.Completed) $(@($none.Names).Count)" | Should -Be "True 0"
    }

    It "accepts only names that can be part of a guest path" {
      foreach ($name in "verify.zip", "azooKey-verify_1.2.zip") {
        Test-VmBatchGuestFileName -Name $name | Should -BeTrue
      }
      foreach ($name in "", "..", ".hidden", "a b.zip", "a;b.zip", 'a$b.zip', "a.", "x\y", ("a" * 129)) {
        Test-VmBatchGuestFileName -Name $name | Should -BeFalse
      }
    }

    It "builds the guest paths of -Run for the package and its own directory for the run" {
      $paths = Get-VmBatchGuestPath -StartInput (Get-TestStartInput) -RunId $runId

      $paths.Zip | Should -Be "C:\azookey-verify\verify.zip"
      $paths.PackageRoot | Should -Be "C:\azookey-verify\verify"
      $paths.RunRoot | Should -Be "C:\azookey-verify\batch\$runId"
      { Get-VmBatchGuestPath -StartInput (Get-TestStartInput) -RunId "..\x" } | Should -Throw
      { Get-VmBatchGuestPath -StartInput (Get-TestStartInput -PackagePath "C:\host\a b.zip") -RunId $runId } |
        Should -Throw -ExpectedMessage "*file name*"
    }
  }

  # New-ScheduledTask* only build local CIM objects, so the real ones are used.
  Context "the interactive task in the guest" -Skip:(-not (Get-Command New-ScheduledTaskAction -ErrorAction SilentlyContinue)) {
    BeforeEach {
      $script:states = @("Running", "Ready")
      $script:stateIndex = 0
      $script:directory = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      $script:answer = '{"ok":true}'
      Mock Register-ScheduledTask {}
      Mock Start-ScheduledTask {
        if ($script:answer) {
          Set-Content -LiteralPath (Join-Path $script:directory "result.json") -Value $script:answer -Encoding UTF8
        }
      }
      Mock Stop-ScheduledTask {}
      Mock Unregister-ScheduledTask {}
      Mock Start-Sleep {}
      Mock Get-ScheduledTask {
        $index = [Math]::Min($script:stateIndex, $script:states.Count - 1)
        $script:stateIndex++
        [pscustomobject]@{ State = $script:states[$index] }
      }
      Mock Get-ScheduledTaskInfo { [pscustomobject]@{ LastRunTime = [DateTime]"1999-11-30"; LastTaskResult = 0 } }

      function Invoke-TestTask {
        param([int]$TimeoutSeconds = 60, [int]$StartTimeoutSeconds = 60)
        return Invoke-VmBatchGuestTask -Directory $script:directory -TaskName "azooKey-vm-batch-test" `
          -UserName "VM\verifier" -ScriptText "# script" -ArgumentJson "{}" -TimeoutSeconds $TimeoutSeconds `
          -StartTimeoutSeconds $StartTimeoutSeconds
      }
    }

    It "runs a limited interactive task with its own time limit and removes it" {
      $result = Invoke-TestTask

      $result.State | Should -Be "exited"
      $result.Text.Trim() | Should -BeLike '*{"ok":true}'
      Should -Invoke Register-ScheduledTask -Times 1 -Exactly -ParameterFilter {
        "$($Principal.LogonType)" -eq "Interactive" -and "$($Principal.RunLevel)" -eq "Limited" -and
        $Principal.UserId -eq "VM\verifier" -and $Settings.ExecutionTimeLimit -eq "PT1M" -and
        $Action.Arguments -like '*-File "*interactive-runner.ps1"'
      }
      Should -Invoke Unregister-ScheduledTask -Times 1 -Exactly
      Should -Invoke Stop-ScheduledTask -Times 0 -Exactly
    }

    It "stops the task that does not end in time and reports it" {
      $script:states = @("Running")

      (Invoke-TestTask -TimeoutSeconds 0).State | Should -Be "guest-timeout"

      Should -Invoke Stop-ScheduledTask -Times 1 -Exactly
      Should -Invoke Unregister-ScheduledTask -Times 1 -Exactly
    }

    It "takes a task that its own limit ended without a result as timed out" {
      $script:answer = ""

      (Invoke-TestTask -TimeoutSeconds 0).State | Should -Be "guest-timeout"

      Should -Invoke Stop-ScheduledTask -Times 0 -Exactly
    }

    It "reports a task that never started" {
      $script:states = @("Ready")
      $script:answer = ""

      $result = Invoke-TestTask -StartTimeoutSeconds 0

      "$($result.State) [$($result.Text)]" | Should -Be "not-started []"
      Should -Invoke Unregister-ScheduledTask -Times 1 -Exactly
    }

    It "does not start a task after a stop request of this call" {
      $script:directory = Join-Path $TestDrive "$([Guid]::NewGuid().ToString("n"))\tasks\case-C-002-1"
      $run = Split-Path -Parent (Split-Path -Parent $script:directory)
      # A request of an earlier process does not count.
      Set-VmBatchGuestStopRequest -RunRoot $run | Out-Null
      (Get-Item -LiteralPath (Join-Path $run "stop-requested")).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-5)
      (Invoke-TestTask).State | Should -Be "exited"
      Should -Invoke Start-ScheduledTask -Times 1 -Exactly

      Mock Register-ScheduledTask {
        Set-VmBatchGuestStopRequest -RunRoot $run | Out-Null
        (Get-Item -LiteralPath (Join-Path $run "stop-requested")).LastWriteTimeUtc = [DateTime]::UtcNow.AddSeconds(1)
      }

      (Invoke-TestTask).State | Should -Be "not-started"

      Should -Invoke Start-ScheduledTask -Times 1 -Exactly
      Should -Invoke Unregister-ScheduledTask -Times 2 -Exactly
    }

    It "does not read the result of an earlier attempt" {
      New-Item -ItemType Directory -Path $script:directory | Out-Null
      Set-Content -LiteralPath (Join-Path $script:directory "result.json") -Value '{"ok":true}' -Encoding UTF8
      $script:answer = ""

      (Invoke-TestTask).Text | Should -Be ""
    }

    It "removes the task when waiting for it fails" {
      Mock Start-ScheduledTask { throw "no desktop" }

      { Invoke-TestTask } | Should -Throw -ExpectedMessage "*no desktop*"

      Should -Invoke Unregister-ScheduledTask -Times 1 -Exactly
    }
  }

  Context "the script of an interactive task" {
    It "passes the arguments from the file and writes the result of the function" {
      function Get-TestAnswer {
        param([string]$Name, [int]$Count)
        return [pscustomobject]@{ text = "$Name $Count" }
      }
      $directory = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $directory | Out-Null
      $script = Join-Path $directory "interactive-runner.ps1"
      Set-Content -LiteralPath $script -Value (Get-VmBatchGuestScript -FunctionName "Get-TestAnswer") -Encoding UTF8
      # A value that would break out of a command line stays a value.
      $name = 'a"; throw "x'
      Set-Content -LiteralPath (Join-Path $directory "arguments.json") -Encoding UTF8 `
        -Value (ConvertTo-Json -InputObject @{ Name = $name; Count = 3 } -Compress)

      & $script

      $result = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $directory "result.json") | ConvertFrom-Json
      $result.ok | Should -BeTrue
      $result.value.text | Should -Be "$name 3"
    }

    It "writes why the function failed" {
      function Get-TestAnswer { throw "not ready" }
      $directory = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $directory | Out-Null
      $script = Join-Path $directory "interactive-runner.ps1"
      Set-Content -LiteralPath $script -Value (Get-VmBatchGuestScript -FunctionName "Get-TestAnswer") -Encoding UTF8
      Set-Content -LiteralPath (Join-Path $directory "arguments.json") -Value "{}" -Encoding UTF8

      & $script

      $result = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $directory "result.json") | ConvertFrom-Json
      "$($result.ok) $($result.error)" | Should -Be "False not ready"
    }

    It "holds every guest function that each task calls" {
      $script:scripts = New-Object System.Collections.Generic.List[string]
      Mock Invoke-VmVerifySessionGuestStep {
        if ($Name -eq "Get-VmVerifyGuestInteractiveUser") {
          return [pscustomobject]@{
            ConsoleUser = "VM\verifier"; SessionUser = "VM\verifier"; IsAdministrator = $true; Locked = $false
          }
        }
        return $null
      }
      Mock Invoke-VmBatchGuestLimited {
        $script:scripts.Add($ArgumentList[3])
        [pscustomobject]@{
          State = "ok"; Value = [pscustomobject]@{ State = "exited"; Text = '{"ok":true,"value":{}}' }
        }
      }
      $startInput = Get-TestStartInput
      $plan = Get-TestPlan
      foreach ($step in 4, 5, 6, 7) {
        Invoke-VmBatchPreparationStep -StartInput $startInput -Plan $plan -RunId $runId -Step $step | Out-Null
      }
      Enable-VmBatchInputMethod -StartInput $startInput -RunId $runId
      Test-VmBatchPrecondition -StartInput $startInput -Plan $plan -RunId $runId | Out-Null

      $script:scripts.Count | Should -Be 6
      foreach ($text in $script:scripts) {
        $tokens = $null
        $errors = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$tokens, [ref]$errors)
        @($errors).Count | Should -Be 0
        $defined = @($ast.FindAll({
              param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst]
            }, $true) | ForEach-Object { $_.Name })
        $called = @($ast.FindAll({
              param($node) $node -is [System.Management.Automation.Language.CommandAst]
            }, $true) | ForEach-Object { $_.GetCommandName() } |
            Where-Object { $_ -match "-Vm(Batch|Verify)" } |
            # Those of verify-bootstrap.ps1, which the guest function dot-sources.
            Where-Object { @("Get-VmVerifyServingHostProcess", "Get-VmVerifyPipeName") -notcontains $_ })
        @($called | Where-Object { $defined -notcontains $_ }) -join ", " | Should -Be ""
      }
    }
  }

  Context "what the interactive task does" {
    It "only reads the input method back in the probe" {
      $script:activeInputMethod = $tip
      Mock Invoke-VmVerifyGuestInputMethodActivation {
        [pscustomobject]@{ ActiveInputMethod = $script:activeInputMethod }
      }
      Mock Get-VmBatchGuestHostProcess {
        [pscustomobject]@{ process_id = [long]4; session_id = [long]2; started_ticks = [long]5 }
      }

      $probe = Get-VmBatchGuestSessionProbe -PackageRoot "C:\x"

      "$($probe.active_input_method) $($probe.host_session_id)" | Should -Be "$tip 2"
      Should -Invoke Invoke-VmVerifyGuestInputMethodActivation -Times 1 -Exactly -ParameterFilter { $QueryOnly }
    }

    It "identifies the Host that serves the pipe, or gives nulls" {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      Set-Content -LiteralPath (Join-Path $root "verify-bootstrap.ps1") -Encoding ASCII -Value @(
        'function Get-VmVerifyPipeName { "pipe" }',
        'function Get-VmVerifyServingHostProcess { param($PipeName) [pscustomobject]@{ Id = $PID } }')

      $serving = Get-VmBatchGuestHostProcess -PackageRoot $root
      $self = Get-Process -Id $PID

      "$($serving.process_id) $($serving.session_id) $($serving.started_ticks)" |
        Should -Be "$PID $($self.SessionId) $($self.StartTime.ToUniversalTime().Ticks)"
      $none = Get-VmBatchGuestHostProcess -PackageRoot (Join-Path $root "none") -WarningAction SilentlyContinue
      "[$($none.process_id)][$($none.session_id)][$($none.started_ticks)]" | Should -Be "[][][]"
    }

    It "passes each task the arguments that its entry function takes, with its time limit" {
      $script:calls = New-Object System.Collections.Generic.List[string]
      Mock Invoke-VmBatchInteractive {
        $script:calls.Add("$Purpose $($FunctionName[0]) [$((@($Argument.Keys) | Sort-Object) -join ',')] $TimeLimitSeconds")
        [pscustomobject]@{ Completion = "exited"; Value = $null; Error = "" }
      }
      Mock Invoke-VmVerifySessionGuestStep { "cd" * 32 }
      $startInput = Get-TestStartInput
      $plan = Get-TestPlan
      foreach ($step in 4, 5, 6, 7) {
        Invoke-VmBatchPreparationStep -StartInput $startInput -Plan $plan -RunId $runId -Step $step | Out-Null
      }
      Test-VmBatchPrecondition -StartInput $startInput -Plan $plan -RunId $runId | Out-Null

      ($script:calls -join "; ") | Should -Be (
        "step-4 Enable-VmBatchGuestTipLog [] 120; " +
        "step-5 Start-VmBatchGuestInteractiveHost [OutputPath,PackageRoot] 960; " +
        "step-6 Enable-VmBatchGuestInputMethod [Tip] 120; " +
        "step-7 Get-VmBatchGuestBaseline [OutputDirectory,PackageRoot] 180; " +
        "probe Get-VmBatchGuestSessionProbe [PackageRoot] 120")
      foreach ($pair in @(
          @("Start-VmBatchGuestInteractiveHost", "OutputPath,PackageRoot"),
          @("Enable-VmBatchGuestInputMethod", "Tip"),
          @("Get-VmBatchGuestBaseline", "OutputDirectory,PackageRoot"),
          @("Get-VmBatchGuestSessionProbe", "PackageRoot"))) {
        $parameters = (Get-Command -Name $pair[0]).Parameters.Keys
        foreach ($key in $pair[1].Split(",")) { $parameters | Should -Contain $key }
      }
    }

    It "sets the TIP log variables of the user" {
      Mock Save-VmBatchGuestUserVariable {}

      Enable-VmBatchGuestTipLog

      Should -Invoke Save-VmBatchGuestUserVariable -Times 1 -Exactly -ParameterFilter {
        $Name -eq "AZOOKEY_LOG" -and $Value -eq "1"
      }
      Should -Invoke Save-VmBatchGuestUserVariable -Times 1 -Exactly -ParameterFilter {
        $Name -eq "AZOOKEY_LOG_LEVEL" -and $Value -eq "info"
      }
    }

    It "activates azooKey and fails when it is not the active input method" {
      Mock Invoke-VmVerifyGuestInputMethodSelection { "switched" }
      Mock Invoke-VmVerifyGuestInputMethodActivation {
        [pscustomobject]@{ ActiveInputMethod = $script:activeInputMethod }
      }
      $script:activeInputMethod = $tip
      { Enable-VmBatchGuestInputMethod -Tip $tip } | Should -Not -Throw

      $script:activeInputMethod = "0411:HKL:4110411"
      { Enable-VmBatchGuestInputMethod -Tip $tip } | Should -Throw -ExpectedMessage "*not azooKey*"
    }

    It "accepts the Host only when bootstrap passes and it runs in the interactive session" {
      Mock Invoke-VmVerifyGuestBootstrap {
        Set-Content -LiteralPath $OutputPath -Encoding UTF8 -Value (ConvertTo-Json -InputObject @{
            overallStatus = $script:overall; hostBinary = @{ processId = 100 }
          })
        return 0
      }
      Mock Get-Process {
        [pscustomobject]@{ SessionId = if ($Id -eq 100) { $script:hostSession } else { 2 } }
      }
      $output = Join-Path $TestDrive "bootstrap.json"
      $rows = @(
        @("pass", 2, ""), @("warning", 2, ""), @("fail", 2, "*did not pass*"),
        @("pass", 0, "*not in the interactive session*"))
      foreach ($row in $rows) {
        $script:overall = $row[0]
        $script:hostSession = $row[1]
        if ($row[2]) {
          { Start-VmBatchGuestInteractiveHost -PackageRoot "C:\x" -OutputPath $output } |
            Should -Throw -ExpectedMessage $row[2]
        } else {
          { Start-VmBatchGuestInteractiveHost -PackageRoot "C:\x" -OutputPath $output } | Should -Not -Throw
        }
      }
    }

    It "reports the sessions and the active input method, and null for what it cannot read" {
      $script:active = $tip
      Mock Invoke-VmVerifyGuestInputMethodActivation { [pscustomobject]@{ ActiveInputMethod = $script:active } }
      Mock Get-VmBatchGuestHostProcess {
        [pscustomobject]@{ process_id = 100; session_id = 2; started_ticks = 5 }
      }
      Mock Get-Process { [pscustomobject]@{ SessionId = 2 } }

      $probe = Get-VmBatchGuestSessionProbe -PackageRoot "C:\x"
      "$($probe.session_id) $($probe.host_session_id) $($probe.active_input_method)" | Should -Be "2 2 $tip"

      Mock Invoke-VmVerifyGuestInputMethodActivation { throw "no profile" }
      (Get-VmBatchGuestSessionProbe -PackageRoot "C:\x" -WarningAction SilentlyContinue).active_input_method |
        Should -Be $null
    }

    It "records the baseline, with the defaults of the settings that are not set" {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path (Join-Path $root "runs\old") -Force | Out-Null
      Mock Get-VmBatchGuestHostProcess {
        [pscustomobject]@{ process_id = 100; session_id = 2; started_ticks = 638000000000000000 }
      }
      Mock Get-ItemProperty { [pscustomobject]@{ CurrentBuildNumber = "26100"; UBR = 1234; AppliedDPI = 144 } }
      Mock Start-Process {
        Set-Content -LiteralPath $RedirectStandardOutput -Encoding UTF8 -Value (
          '{"status":"warning","tip_active":"unknown","ime_open":"unknown","tip_log_enabled":"yes",' +
          '"host":{"status":"ok"},"foreground_window":"secret title"}')
        $process = [pscustomobject]@{ Handle = 1; Id = 77; StartTime = [DateTime]"2026-01-01T00:00:00Z" }
        $process | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { return $true }
        $process
      }
      $arguments = @{
        PackageRoot = "C:\x"; OutputDirectory = $root; RunsPath = (Join-Path $root "runs")
        SettingsPath = (Join-Path $root "settings.json")
      }

      $record = Get-VmBatchGuestBaseline @arguments

      (@($record.runs) -join ",") | Should -Be "old"
      "$($record.host_process_id) $($record.host_started_ticks)" | Should -Be "100 638000000000000000"
      "$($record.os_build) $($record.display_scale_percent)" | Should -Be "26100.1234 150"
      "$($record.live_conversion) $($record.prediction)" | Should -Be "False True"
      "$($record.preflight.status) $($record.preflight.host_status)" | Should -Be "warning ok"
      (ConvertTo-Json -InputObject $record -Depth 4) | Should -Not -BeLike "*secret title*"
      $diag = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $root "diag-process.json") | ConvertFrom-Json
      "$($diag.process_id) $($diag.started_ticks)" |
        Should -Be "77 $(([DateTime]'2026-01-01T00:00:00Z').ToUniversalTime().Ticks)"

      Set-Content -LiteralPath $arguments.SettingsPath -Encoding UTF8 `
        -Value '{"liveConversion":true,"predictionEnabled":false}'
      $record = Get-VmBatchGuestBaseline @arguments
      "$($record.live_conversion) $($record.prediction)" | Should -Be "True False"
    }

    It "records null for what cannot be read" {
      $root = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      New-Item -ItemType Directory -Path $root | Out-Null
      Set-Content -LiteralPath (Join-Path $root "settings.json") -Value "not json" -Encoding ASCII
      Mock Get-VmBatchGuestRunName { throw "denied" }
      Mock Get-VmBatchGuestHostProcess {
        [pscustomobject]@{ process_id = $null; session_id = $null; started_ticks = $null }
      }
      Mock Get-ItemProperty { throw "no such key" }

      $record = Get-VmBatchGuestBaseline -PackageRoot "C:\x" -OutputDirectory $root `
        -SettingsPath (Join-Path $root "settings.json") -WarningAction SilentlyContinue

      foreach ($name in $record.PSObject.Properties.Name) {
        "$name=$($record.$name)" | Should -Be "$name="
      }
    }
  }

  Context "what is left of a run in the guest (design 5.5)" {
    BeforeEach {
      $script:batch = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
      $script:created = [DateTime]"2026-01-01T00:00:00Z"
      $script:tasks = @()
      $script:processes = @()
      Mock Get-ScheduledTask { $script:tasks }
      Mock Get-CimInstance { $script:processes }
      Mock Start-Sleep {}

      function Get-TestProcess {
        param([string]$Name, [int]$Id, $CommandLine = "", $Created = $script:created)
        return [pscustomobject]@{ Name = $Name; ProcessId = $Id; CommandLine = $CommandLine; CreationDate = $Created }
      }

      function Write-TestDiagRecord {
        param([string]$Run, [string]$Text)
        $directory = Join-Path $script:batch "$Run\cases\diag\attempt-1"
        New-Item -ItemType Directory -Path $directory -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $directory "diag-process.json") -Value $Text -Encoding UTF8
      }

      function Get-TestForeign {
        param([string]$Run = $runId)
        return Get-VmVerifyGuestResidualRun -RunId $Run -BatchRoot $script:batch -WarningAction SilentlyContinue
      }
    }

    It "takes only the tasks and processes of this run as its own" {
      $script:tasks = @(
        [pscustomobject]@{ TaskName = "azooKey-vm-batch-$runId-probe" },
        [pscustomobject]@{ TaskName = "azooKey-vm-batch-vm-20260101-0000ffff-probe" },
        [pscustomobject]@{ TaskName = "azooKey-vm-verify-x" })
      $script:processes = @(
        (Get-TestProcess -Name "compat_test.exe" -Id 1 `
            -CommandLine "compat_test.exe --target a.json --output $($script:batch)\$runId\cases\C-002"),
        (Get-TestProcess -Name "compat_test.exe" -Id 2 `
            -CommandLine "compat_test.exe --output `"$($script:batch)\vm-20260101-0000ffff\x`""),
        (Get-TestProcess -Name "compat_test.exe" -Id 3 `
            -CommandLine "compat_test.exe --target $($script:batch)\$runId\t.json --output C:\elsewhere"),
        (Get-TestProcess -Name "powershell.exe" -Id 4 `
            -CommandLine "powershell -File `"$($script:batch)\$runId\tasks\probe\interactive-runner.ps1`""),
        (Get-TestProcess -Name "powershell.exe" -Id 5 `
            -CommandLine "powershell -File C:\azookey-verify\interactive-runner.ps1"),
        (Get-TestProcess -Name "powershell.exe" -Id 6 -CommandLine "powershell -File verify-bootstrap.ps1"))

      $answer = Get-TestForeign

      @($answer.Found).Count | Should -Be 9
      ($answer.Foreign -join "; ") | Should -Be (
        "scheduled task azooKey-vm-batch-vm-20260101-0000ffff-probe; scheduled task azooKey-vm-verify-x; " +
        "process compat_test.exe (PID 2); process compat_test.exe (PID 3); " +
        "process powershell.exe running interactive-runner.ps1 (PID 5); " +
        "process powershell.exe running verify-bootstrap.ps1 (PID 6)")
      # What a stop goes by: the task, and the processes of this run.
      (@($answer.Own | ForEach-Object { "$($_.Type) $($_.Id) $($_.Name)" }) -join "; ") | Should -Be (
        "task 0 azooKey-vm-batch-$runId-probe; process 1 compat_test.exe; process 4 powershell.exe")
      @($answer.Own | Where-Object { $_.Type -ceq "process" -and
          $_.Ticks -eq $script:created.ToUniversalTime().Ticks }).Count | Should -Be 2
    }

    It "takes an azookey_diag.exe as its own only when the recorded ID and start time both match" {
      $ticks = $script:created.ToUniversalTime().Ticks
      $script:processes = @(Get-TestProcess -Name "azookey_diag.exe" -Id 8)
      $rows = @(
        @("", 1),
        @("not json", 1),
        @("{`"process_id`":8}", 1),
        @("{`"started_ticks`":$ticks}", 1),
        @("{`"process_id`":9,`"started_ticks`":$ticks}", 1),
        @("{`"process_id`":8,`"started_ticks`":$($ticks + 10)}", 1),
        # Only a record of two integers counts.
        @("{`"process_id`":8,`"started_ticks`":`"abc`"}", 1),
        @("{`"process_id`":8,`"started_ticks`":`"$ticks`"}", 1),
        @("{`"process_id`":`"8`",`"started_ticks`":$ticks}", 1),
        @("{`"process_id`":8,`"started_ticks`":[$ticks]}", 1),
        # CIM drops what is below a microsecond; .NET does not.
        @("{`"process_id`":8,`"started_ticks`":$($ticks + 9)}", 0),
        @("{`"process_id`":8,`"started_ticks`":$ticks}", 0))
      foreach ($row in $rows) {
        $script:batch = Join-Path $TestDrive ([Guid]::NewGuid().ToString("n"))
        if ($row[0]) { Write-TestDiagRecord -Run $runId -Text $row[0] }
        $answer = Get-TestForeign
        $mine = @($answer.Own | Where-Object { $_.Type -eq "process" } | ForEach-Object { $_.Id }) -join ","
        "$($row[0]) $(@($answer.Foreign).Count) $mine" |
          Should -Be "$($row[0]) $($row[1]) $(if ($row[1] -eq 0) { 8 })"
      }
      # The start time of the process is cut the same way.
      $script:processes = @(Get-TestProcess -Name "azookey_diag.exe" -Id 8 -Created $script:created.AddTicks(3))
      @((Get-TestForeign).Foreign).Count | Should -Be 0
    }

    It "does not take the record of another run for the diagnostics process" {
      $script:processes = @(Get-TestProcess -Name "azookey_diag.exe" -Id 8)
      Write-TestDiagRecord -Run "vm-20260101-0000ffff" `
        -Text "{`"process_id`":8,`"started_ticks`":$($script:created.ToUniversalTime().Ticks)}"

      @((Get-TestForeign).Foreign).Count | Should -Be 1
    }

    It "takes a process whose command line cannot be read as foreign, after reading it again" {
      $script:processes = @(
        (Get-TestProcess -Name "compat_test.exe" -Id 1 -CommandLine $null),
        (Get-TestProcess -Name "powershell.exe" -Id 2 -CommandLine $null))

      $answer = Get-TestForeign

      @($answer.Foreign).Count | Should -Be 2
      Should -Invoke Get-CimInstance -Times 2 -Exactly
    }

    It "judges a command line that can be read the second time by what it says" {
      $script:reads = 0
      $own = "compat_test.exe --output $($script:batch)\$runId\cases\C-002"
      $script:processes = @(Get-TestProcess -Name "compat_test.exe" -Id 1 -CommandLine $null)
      $script:later = @(Get-TestProcess -Name "compat_test.exe" -Id 1 -CommandLine $own)
      Mock Get-CimInstance {
        $script:reads++
        if ($script:reads -eq 1) { $script:processes } else { $script:later }
      }

      $answer = Get-TestForeign

      "$(@($answer.Found).Count) $(@($answer.Foreign).Count)" | Should -Be "1 0"
    }

    It "lists azookey_diag.exe for a new run, which owns nothing" {
      $script:processes = @(Get-TestProcess -Name "azookey_diag.exe" -Id 8)

      $script:processes += Get-TestProcess -Name "powershell.exe" -Id 9 `
        -CommandLine "powershell -File C:\azookey-verify\interactive-runner.ps1"

      $answer = Get-VmVerifyGuestResidualRun

      ($answer.Found -join "; ") | Should -Be (
        "process azookey_diag.exe (PID 8); process powershell.exe running interactive-runner.ps1 (PID 9)")
      $answer.Foreign | Should -Be $answer.Found
    }
  }

  Context "the calls over PowerShell Direct" {
    BeforeEach {
      $script:finished = $true
      $script:failure = $null
      $script:session = [pscustomobject]@{ State = "Opened" }
      Mock Start-VmVerifySessionGuestJob { [pscustomobject]@{ Name = $Name } }
      Mock Wait-Job { if ($script:finished) { $Job } } -RemoveParameterType Job
      Mock Receive-Job {
        if ($script:failure) { throw $script:failure }
        "answer"
      } -RemoveParameterType Job
      Mock Remove-Job {} -RemoveParameterType Job

      function Invoke-TestLimited {
        return Invoke-VmBatchGuestLimited -Session $script:session -Name "Get-Something" -LimitSeconds 30
      }
    }

    It "returns what the guest function returned" {
      $result = Invoke-TestLimited

      "$($result.State) $($result.Value)" | Should -Be "ok answer"
      Should -Invoke Wait-Job -Times 1 -Exactly -ParameterFilter { $Timeout -eq 30 }
    }

    It "gives up on a guest that does not answer and leaves the job alone" {
      $script:finished = $false

      (Invoke-TestLimited).State | Should -Be "host-timeout"

      $script:session.VmBatchNoAnswer | Should -BeTrue
      Should -Invoke Receive-Job -Times 0 -Exactly
      Should -Invoke Remove-Job -Times 0 -Exactly
    }

    It "does not close a session whose guest does not answer" {
      $script:finished = $false
      Mock Open-VmVerifySessionGuestSession { $script:session }

      Invoke-VmBatchWithSession -StartInput (Get-TestStartInput) -Action {
        param($session)
        Invoke-VmBatchGuestLimited -Session $session -Name "Get-Something" -LimitSeconds 30
      } | Out-Null

      Should -Invoke Close-VmVerifySessionGuestSession -Times 0 -Exactly
      $script:finished = $true
      $script:session = [pscustomobject]@{ State = "Opened" }
      Invoke-VmBatchWithSession -StartInput (Get-TestStartInput) -Action {
        param($session)
        Invoke-VmBatchGuestLimited -Session $session -Name "Get-Something" -LimitSeconds 30
      } | Out-Null
      Should -Invoke Close-VmVerifySessionGuestSession -Times 1 -Exactly
    }

    It "closes the session when what ran in it fails" {
      Mock Open-VmVerifySessionGuestSession { $script:session }

      { Invoke-VmBatchWithSession -StartInput (Get-TestStartInput) -Action { throw "broken" } } |
        Should -Throw -ExpectedMessage "*broken*"

      Should -Invoke Close-VmVerifySessionGuestSession -Times 1 -Exactly
    }

    It "tells a lost connection from an error of the guest function" {
      $script:failure = New-Object System.Management.Automation.Remoting.PSRemotingTransportException("gone")
      (Invoke-TestLimited).State | Should -Be "connection-lost"

      $script:failure = "broken pipe"
      { Invoke-TestLimited } | Should -Throw -ExpectedMessage "*broken pipe*"

      $script:session.State = "Broken"
      (Invoke-TestLimited).State | Should -Be "connection-lost"
    }

    It "waits 180 seconds longer than the task, and names the task after the run" {
      $script:user = [pscustomobject]@{
        ConsoleUser = "VM\verifier"; SessionUser = "VM\verifier"; IsAdministrator = $true; Locked = $false
      }
      Mock Invoke-VmVerifySessionGuestStep { $script:user }
      Mock Invoke-VmBatchGuestLimited { [pscustomobject]@{ State = $script:state; Value = $script:value } }
      $rows = @(
        @("ok", [pscustomobject]@{ State = "exited"; Text = '{"ok":true,"value":7}' }, "exited 7 "),
        @("ok", [pscustomobject]@{ State = "exited"; Text = '{"ok":false,"error":"no"}' },
          "exited  The interactive task failed: no"),
        @("ok", [pscustomobject]@{ State = "exited"; Text = '{"ok":false,"error":"n\u001bo"}' },
          "exited  The interactive task failed: n o"),
        @("ok", [pscustomobject]@{ State = "exited"; Text = "" }, "exited  The interactive task left no result (exited)."),
        @("ok", [pscustomobject]@{ State = "guest-timeout"; Text = "" }, "guest-timeout  "),
        @("host-timeout", $null, "host-timeout  "),
        @("connection-lost", $null, "connection-lost  "))
      foreach ($row in $rows) {
        $script:state = $row[0]
        $script:value = $row[1]
        $answer = Invoke-VmBatchInteractive -Session $script:session -StartInput (Get-TestStartInput) `
          -RunId $runId -Purpose "probe" -FunctionName "Get-VmBatchGuestHostProcess" -TimeLimitSeconds 60
        "$($answer.Completion) $($answer.Value) $($answer.Error)" | Should -Be $row[2]
      }
      Should -Invoke Invoke-VmBatchGuestLimited -Times 7 -Exactly -ParameterFilter {
        $LimitSeconds -eq 240 -and $ArgumentList[1] -eq "azooKey-vm-batch-$runId-probe" -and
        $ArgumentList[0] -eq "C:\azookey-verify\batch\$runId\tasks\probe" -and $ArgumentList[5] -eq 60
      }
      { Get-VmBatchInteractiveValue -Session $script:session -StartInput (Get-TestStartInput) -RunId $runId `
          -Purpose "probe" -FunctionName "Get-VmBatchGuestHostProcess" } |
        Should -Throw -ExpectedMessage "*connection-lost*"
    }

    It "throws a TimeoutException only for a guest that stopped answering" {
      Mock Invoke-VmBatchInteractive {
        [pscustomobject]@{ Completion = $script:completion; Value = $null; Error = "" }
      }
      foreach ($row in @(@("host-timeout", $true), @("connection-lost", $true), @("guest-timeout", $false))) {
        $script:completion = $row[0]
        $thrown = $null
        try {
          Get-VmBatchInteractiveValue -Session $script:session -StartInput (Get-TestStartInput) -RunId $runId `
            -Purpose "probe" -FunctionName "Get-VmBatchGuestHostProcess"
        } catch {
          $thrown = $_.Exception
        }
        $thrown.Message | Should -BeLike "*$($row[0])*"
        "$($row[0]) $($thrown -is [System.TimeoutException])" | Should -Be "$($row[0]) $($row[1])"
      }
    }

    It "starts no task when nobody is signed in to the console" {
      Mock Invoke-VmVerifySessionGuestStep {
        [pscustomobject]@{ ConsoleUser = ""; SessionUser = "VM\verifier"; IsAdministrator = $true; Locked = $false }
      }
      Mock Invoke-VmBatchGuestLimited {}

      { Invoke-VmBatchInteractive -Session $script:session -StartInput (Get-TestStartInput) -RunId $runId `
          -Purpose "probe" -FunctionName "Get-VmBatchGuestHostProcess" -TimeLimitSeconds 60 } | Should -Throw

      Should -Invoke Invoke-VmBatchGuestLimited -Times 0 -Exactly
    }
  }

  # A real job, so that nothing is called that a job does not have.
  Context "a guest job that does not end" {
    It "is given up after the limit" {
      $script:job = $null
      Mock Start-VmVerifySessionGuestJob {
        $script:job = Start-Job -ScriptBlock { Start-Sleep -Seconds 120 }
        $script:job
      }
      $session = [pscustomobject]@{ State = "Opened" }
      try {
        $result = Invoke-VmBatchGuestLimited -Session $session -Name "Get-Something" -LimitSeconds 1

        "$($result.State) $($script:job.State)" | Should -Be "host-timeout Running"
      } finally {
        if ($script:job) { Remove-Job -Job $script:job -Force }
      }
    }
  }

  Context "preparation (design 4.2)" {
    BeforeEach {
      $script:hashes = @{}
      $script:targets = @("notepad", "edge")
      $script:sent = New-Object System.Collections.Generic.List[string]
      $script:overall = "pass"
      $script:steps = New-Object System.Collections.Generic.List[string]
      Mock Invoke-VmVerifySessionGuestStep {
        $script:steps.Add($Name)
        switch ($Name) {
          "Get-VmBatchGuestFileHash" { return [string]$script:hashes[$ArgumentList[0]] }
          "Initialize-VmVerifyGuestPackage" { return $script:targets }
          "Read-VmVerifyGuestText" { return (ConvertTo-Json -InputObject @{ overallStatus = $script:overall }) }
          default { return $null }
        }
      }
      Mock Copy-VmVerifySessionHostFile {
        $script:sent.Add("$SourcePath>$GuestPath")
        $script:hashes[$GuestPath] = if ($GuestPath -like "*.zip") { $VmBatchSyntheticSha } else { "cd" * 32 }
      }
    }

    It "sends the package and each fixture once, and checks them in the guest" {
      $plan = Get-TestPlan -Fixture "C:\host\fixture.json"
      $paths = Get-VmBatchGuestPath -StartInput (Get-TestStartInput) -RunId $runId

      Copy-VmBatchGuestInput -Session "session" -StartInput (Get-TestStartInput) -Plan $plan -Path $paths
      Copy-VmBatchGuestInput -Session "session" -StartInput (Get-TestStartInput) -Plan $plan -Path $paths

      $script:sent | Should -Be @(
        "C:\host\verify.zip>C:\azookey-verify\verify.zip",
        "C:\host\fixture.json>C:\azookey-verify\batch\$runId\fixtures\diag\fixture.json")
    }

    It "stops when the bytes in the guest are not the expected ones" {
      Mock Copy-VmVerifySessionHostFile {}
      $paths = Get-VmBatchGuestPath -StartInput (Get-TestStartInput) -RunId $runId

      { Copy-VmBatchGuestInput -Session "session" -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -Path $paths } |
        Should -Throw -ExpectedMessage "*SHA-256*"

      $script:steps | Should -Not -Contain "Initialize-VmVerifyGuestPackage"
    }

    It "stops when the package has no definition of the target" {
      $script:targets = @("edge")
      $paths = Get-VmBatchGuestPath -StartInput (Get-TestStartInput) -RunId $runId

      { Copy-VmBatchGuestInput -Session "session" -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -Path $paths } |
        Should -Throw -ExpectedMessage "*no target definition*"
      { Copy-VmBatchGuestInput -Session "session" -StartInput (Get-TestStartInput) -Plan (Get-TestPlan -Case "diag") `
          -Path $paths } | Should -Not -Throw
    }

    It "runs bootstrap and the Session 0 shutdown over PowerShell Direct" {
      foreach ($step in 2, 3) {
        $result = Invoke-VmBatchPreparationStep -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) `
          -RunId $runId -Step $step
        $result.Ok | Should -BeTrue
      }
      ($script:steps -join ",") | Should -Be (
        "Invoke-VmVerifyGuestBootstrap,Read-VmVerifyGuestText,Invoke-VmVerifyGuestSessionZeroHostShutdown")
      Should -Invoke Close-VmVerifySessionGuestSession -Times 2 -Exactly

      $script:overall = "fail"
      { Invoke-VmBatchPreparationStep -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -RunId $runId -Step 2 } |
        Should -Throw -ExpectedMessage "*did not pass*"
    }

    It "skips the TIP log step only for a plan without a scenario" {
      $result = Invoke-VmBatchPreparationStep -StartInput (Get-TestStartInput) -Plan (Get-TestPlan -Case "diag") `
        -RunId $runId -Step 4

      "$($result.Ok) $($result.Skipped)" | Should -Be "False True"
      Should -Invoke Open-VmVerifySessionGuestSession -Times 0 -Exactly
    }

    It "returns the baseline of step 7 as the record, and no record for another step" {
      Mock Get-VmBatchInteractiveValue { [pscustomobject]@{ os_build = "26100.1"; extra = "x" } }

      $seven = Invoke-VmBatchPreparationStep -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -RunId $runId -Step 7
      $six = Invoke-VmBatchPreparationStep -StartInput (Get-TestStartInput) -Plan (Get-TestPlan) -RunId $runId -Step 6

      $seven.Record.os_build | Should -Be "26100.1"
      $seven.Record.PSObject.Properties.Name | Should -Not -Contain "extra"
      $six.Record | Should -Be $null
    }

    It "keeps only the known fields of the baseline, in their expected forms" {
      $record = ConvertTo-VmBatchBaselineRecord -Value ([pscustomobject]@{
          runs = @("a", "b"); host_process_id = 4; host_started_ticks = 638000000000000001
          os_build = "26100.1"; display_scale_percent = 150; live_conversion = $false; prediction = $true
          preflight = [pscustomobject]@{ status = "ok"; host_status = "a title`n"; extra = "x" }; extra = "x"
        })

      ($record.runs -join ",") | Should -Be "a,b"
      "$($record.host_process_id) $($record.host_started_ticks) $($record.display_scale_percent)" |
        Should -Be "4 638000000000000001 150"
      "$($record.os_build) $($record.live_conversion) $($record.prediction)" | Should -Be "26100.1 False True"
      $record.preflight.status | Should -Be "ok"
      $record.preflight.host_status | Should -Be $null
      $record.PSObject.Properties.Name | Should -Not -Contain "extra"
      $record.preflight.PSObject.Properties.Name | Should -Not -Contain "extra"

      $record = ConvertTo-VmBatchBaselineRecord -Value ([pscustomobject]@{
          runs = "a"; host_process_id = "4"; os_build = "26100"; display_scale_percent = 0
          live_conversion = "false"; preflight = "ok"
        })
      foreach ($name in $record.PSObject.Properties.Name) { "$name=$($record.$name)" | Should -Be "$name=" }
      (ConvertTo-VmBatchBaselineRecord -Value $null).os_build | Should -Be $null
      (ConvertTo-VmBatchBaselineRecord -Value ([pscustomobject]@{ runs = @("a", 1) })).runs | Should -Be $null
    }
  }

  Context "the check before the cases (design 4.3)" {
    BeforeEach {
      $script:probe = [pscustomobject]@{ session_id = 2; active_input_method = $tip; host_session_id = 2 }
      $script:held = "cd" * 32
      Mock Get-VmBatchInteractiveValue { $script:probe }
      Mock Invoke-VmVerifySessionGuestStep { $script:held }

      function Invoke-TestPrecondition {
        return Test-VmBatchPrecondition -StartInput (Get-TestStartInput) `
          -Plan (Get-TestPlan -Fixture "C:\host\fixture.json") -RunId $runId
      }
    }

    It "passes with azooKey active, the Host in the session, and the planned fixtures" {
      $result = Invoke-TestPrecondition

      "$($result.Ok) $($result.InputMethodIsAzooKey) $($result.Message)" | Should -Be "True True "
    }

    It "names what is not met" {
      $rows = @(
        @{ Field = "active_input_method"; Value = "0411:HKL:1"; Input = "False"; Message = "*not azooKey*" },
        @{ Field = "active_input_method"; Value = $null; Input = ""; Message = "*not azooKey*" },
        @{ Field = "host_session_id"; Value = 0; Input = "True"; Message = "*interactive session*" },
        @{ Field = "host_session_id"; Value = $null; Input = "True"; Message = "*interactive session*" })
      foreach ($row in $rows) {
        $script:probe = [pscustomobject]@{ session_id = 2; active_input_method = $tip; host_session_id = 2 }
        $script:probe.($row.Field) = $row.Value

        $result = Invoke-TestPrecondition

        "$($result.Ok) $($result.InputMethodIsAzooKey)" | Should -Be "False $($row.Input)"
        $result.Message | Should -BeLike $row.Message
      }
    }

    It "fails for a fixture that differs and for a probe that cannot run" {
      $script:held = "ef" * 32
      (Invoke-TestPrecondition).Message | Should -BeLike "*fixture of case 'diag'*"

      Mock Get-VmBatchInteractiveValue { throw "nobody is signed in" }
      $result = Invoke-TestPrecondition
      "$($result.Ok) [$($result.InputMethodIsAzooKey)]" | Should -Be "False []"
      $result.Message | Should -BeLike "*nobody is signed in*"
    }

    It "removes control characters from what the guest says, and limits its length" {
      Mock Get-VmBatchInteractiveValue { throw "bad$([char]27)[2J`r`n$('x' * 2000)" }

      $message = (Invoke-TestPrecondition).Message

      $message | Should -Not -Match "[\x00-\x1f]"
      $message.Length | Should -BeLessThan 600
      $message | Should -BeLike "bad*"
    }

    It "hands on the Host that serves and whether a modifier key is down" {
      # $null when the probe could not tell.
      $rows = @(@($false, "False"), @($true, "True"), @($null, ""), @("no", ""))
      foreach ($row in $rows) {
        $script:probe = [pscustomobject]@{
          session_id = 2; active_input_method = $tip; host_session_id = 2
          host_process_id = 100; host_started_ticks = 1000; modifiers_down = $row[0]
        }

        $result = Invoke-TestPrecondition

        "$($result.ModifiersDown)" | Should -Be $row[1]
        "$($result.HostProcess.host_process_id) $($result.HostProcess.host_started_ticks)" | Should -Be "100 1000"
      }
    }

    It "says when the guest stopped answering, so that nothing more is tried in it" {
      (Invoke-TestPrecondition).GuestLost | Should -Be $false

      Mock Get-VmBatchInteractiveValue { throw (New-Object System.TimeoutException("host-timeout")) }
      (Invoke-TestPrecondition).GuestLost | Should -Be $true

      Mock Get-VmBatchInteractiveValue {
        throw (New-Object System.Management.Automation.Remoting.PSRemotingTransportException("lost"))
      }
      (Invoke-TestPrecondition).GuestLost | Should -Be $true

      Mock Get-VmBatchInteractiveValue { throw "nobody is signed in" }
      (Invoke-TestPrecondition).GuestLost | Should -Be $false
    }
  }

  Context "operations from outside the batch (design 5.4)" {
    BeforeEach {
      $script:stamp = [pscustomobject]@{ run_id = $runId; nonce = $nonce; serial = 5 }
      $script:stampState = "present"
      $script:foreign = @()
      $script:names = @("old")
      $script:ids = @($VmBatchSyntheticCheckpointId.ToUpperInvariant())
      Mock Get-VmVerifySessionCheckpointList {
        $script:ids | ForEach-Object { [pscustomobject]@{ Id = $_ } }
      }
      Mock Invoke-VmVerifySessionGuestStep {
        switch ($Name) {
          "Get-VmVerifyGuestBatchStamp" {
            return [pscustomobject]@{ State = $script:stampState; Text = (ConvertTo-Json -InputObject $script:stamp) }
          }
          "Get-VmVerifyGuestResidualRun" {
            return [pscustomobject]@{ Completed = $true; Found = $script:foreign; Foreign = $script:foreign }
          }
          "Get-VmBatchGuestRunName" { return [pscustomobject]@{ Completed = $true; Names = $script:names } }
        }
      }

      function Get-TestContext {
        param($Baseline = [pscustomobject]@{ runs = @("old") })
        return Get-VmBatchRunContext -RunId $runId -Nonce $nonce -Serial 5 -Baseline $Baseline `
          -CheckpointIds @($VmBatchSyntheticCheckpointId)
      }

      function Find-TestForeign {
        param($Context = (Get-TestContext))
        return Find-VmBatchForeignOperation -StartInput (Get-TestStartInput) -Context $Context `
          -WarningAction SilentlyContinue
      }
    }

    It "finds nothing in a guest that only this run changed" {
      Find-TestForeign | Should -Be $false
      Should -Invoke Invoke-VmVerifySessionGuestStep -ParameterFilter {
        $Name -eq "Get-VmVerifyGuestResidualRun" -and $ArgumentList[0] -eq $runId
      }
    }

    It "finds a restore by the stamp" {
      $rows = @(@("serial", 4), @("serial", 6), @("nonce", ("f" * 32)), @("run_id", "vm-20260101-0000ffff"))
      foreach ($row in $rows) {
        $script:stamp = [pscustomobject]@{ run_id = $runId; nonce = $nonce; serial = 5 }
        $script:stamp.($row[0]) = $row[1]
        "$($row[0]) $(Find-TestForeign)" | Should -Be "$($row[0]) True"
      }
      $script:stampState = "absent"
      Find-TestForeign | Should -Be $true
    }

    It "finds another process and a new run of -Run" {
      $script:foreign = @("process compat_test.exe (PID 1)")
      Find-TestForeign | Should -Be $true

      $script:foreign = @()
      $script:names = @("old", "new")
      Find-TestForeign | Should -Be $true
    }

    It "cannot tell when a part of the guest cannot be read, unless something was found" {
      Find-TestForeign -Context (Get-TestContext -Baseline $null) | Should -Be $null
      Find-TestForeign -Context (Get-TestContext -Baseline ([pscustomobject]@{ runs = $null })) | Should -Be $null

      $script:stampState = "unknown"
      Find-TestForeign | Should -Be $null

      $script:foreign = @("scheduled task azooKey-vm-verify-x")
      Find-TestForeign | Should -Be $true

      Mock Open-VmVerifySessionGuestSession { throw "the VM is off" }
      Find-TestForeign | Should -Be $null
    }

    It "cannot tell when the guest says that a check was not completed" {
      foreach ($name in "Get-VmVerifyGuestResidualRun", "Get-VmBatchGuestRunName") {
        $script:notCompleted = $name
        Mock Invoke-VmVerifySessionGuestStep {
          $completed = $Name -ne $script:notCompleted
          switch ($Name) {
            "Get-VmVerifyGuestBatchStamp" {
              return [pscustomobject]@{ State = "present"; Text = (ConvertTo-Json -InputObject $script:stamp) }
            }
            "Get-VmVerifyGuestResidualRun" {
              return [pscustomobject]@{ Completed = $completed; Found = @(); Foreign = @() }
            }
            "Get-VmBatchGuestRunName" { return [pscustomobject]@{ Completed = $completed; Names = @("old") } }
          }
        }
        "$name [$(Find-TestForeign)]" | Should -Be "$name []"
      }
    }

    It "goes on with the other checks when the checkpoints cannot be listed" {
      Mock Get-VmVerifySessionCheckpointList { throw "Hyper-V is busy" }

      $seen = Test-VmBatchBeforeCase -StartInput (Get-TestStartInput) -Context (Get-TestContext) `
        -WarningAction SilentlyContinue

      $seen.ForeignOperationDetected | Should -Be $false
      @($seen.NewCheckpointIds).Count | Should -Be 0
    }

    It "removes control characters from why the guest cannot be checked" {
      $script:warnings = New-Object System.Collections.Generic.List[string]
      Mock Write-Warning { $script:warnings.Add($Message) }
      Mock Open-VmVerifySessionGuestSession { throw "off$([char]27)[2J`n$('x' * 2000)" }

      Find-VmBatchForeignOperation -StartInput (Get-TestStartInput) -Context (Get-TestContext) | Out-Null

      $shown = @($script:warnings | Where-Object { $_ -like "It could not be checked*" })[0]
      $shown | Should -BeLike "*off*"
      $shown | Should -Not -Match "[\x00-\x1f]"
      $shown.Length | Should -BeLessThan 700
    }

    It "reports checkpoints that are not known, without taking them as an operation" {
      $script:ids += "BBBBBBBB-BBBB-CCCC-DDDD-EEEEEEEEEEEE"

      $seen = Test-VmBatchBeforeCase -StartInput (Get-TestStartInput) -Context (Get-TestContext)

      $seen.ForeignOperationDetected | Should -Be $false
      $seen.NewCheckpointIds | Should -Be "bbbbbbbb-bbbb-cccc-dddd-eeeeeeeeeeee"
      $context = Get-TestContext
      Find-TestForeign -Context $context | Should -Be $false
      $context.NewCheckpointIds | Should -Be "bbbbbbbb-bbbb-cccc-dddd-eeeeeeeeeeee"
    }

    It "removes control characters from the names that the guest gives" {
      $script:foreign = @("process x`r`n$([char]27)[2J")

      $seen = Test-VmBatchBeforeCase -StartInput (Get-TestStartInput) -Context (Get-TestContext) `
        -WarningAction SilentlyContinue

      $seen.Found | Should -Be "process x   [2J"
    }
  }

  Context "the context of a resumed run" {
    It "takes the last stamp, the baseline, and the recorded checkpoints from the journal" {
      $added = "bbbbbbbb-bbbb-cccc-dddd-eeeeeeeeeeee"
      $journal = [pscustomobject]@{
        Header = [pscustomobject]@{ stamp_nonce = $nonce; checkpoint_ids_at_start = @($VmBatchSyntheticCheckpointId) }
        Events = @(
          [pscustomobject]@{ seq = 2; event = "stamp-placed"; data = [pscustomobject]@{} },
          [pscustomobject]@{
            seq = 3; event = "step-ended"
            data = [pscustomobject]@{ step = 7; outcome = "ok"; record = [pscustomobject]@{ os_build = "1.2" } }
          },
          [pscustomobject]@{ seq = 4; event = "checkpoints-added"; data = [pscustomobject]@{ checkpoint_ids = @($added) } },
          [pscustomobject]@{ seq = 5; event = "case-started"; data = [pscustomobject]@{} },
          [pscustomobject]@{ seq = 6; event = "case-ended"; data = [pscustomobject]@{} })
      }

      $context = Get-VmBatchResumeContext -Journal $journal -RunId $runId

      "$($context.RunId) $($context.Serial) $($context.Baseline.os_build)" | Should -Be "$runId 5 1.2"
      ($context.CheckpointIds -join ",") | Should -Be "$VmBatchSyntheticCheckpointId,$added"
    }
  }
}
