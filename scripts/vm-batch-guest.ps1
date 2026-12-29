#requires -Version 5.1
<#
.SYNOPSIS
  Functions that the VM batch runner runs inside the guest
  (docs/vm-batch-runner-design.md 4.2, 4.3, and 5.3).

.DESCRIPTION
  Each body is sent to PowerShell Direct Invoke-Command, or written into the
  script of an interactive task together with the functions it calls. Use only
  syntax that runs on the guest's Windows PowerShell 5.1, and depend on no script
  variable of the host. On its own this file executes nothing.

  Keep this file ASCII-only, for Windows PowerShell 5.1.
#>

# ---------------------------------------------------------------------------
# Over PowerShell Direct
# ---------------------------------------------------------------------------

function New-VmBatchGuestDirectory {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  New-Item -ItemType Directory -Path $Path -Force -ErrorAction Stop | Out-Null
}

# The SHA-256 of a guest file, or an empty string when there is no such file.
function Get-VmBatchGuestFileHash {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return "" }
  return [string](Get-FileHash -LiteralPath $Path -Algorithm SHA256 -ErrorAction Stop).Hash
}

# Design 5.3. The file is replaced as a whole, so that a stop leaves the old or
# the new stamp.
function Write-VmBatchGuestStampFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$Nonce,
    [Parameter(Mandatory = $true)]
    [long]$Serial,
    [string]$Path = "C:\azookey-verify\batch-owner.json"
  )

  $ErrorActionPreference = "Stop"
  New-Item -ItemType Directory -Path (Split-Path -Parent $Path) -Force | Out-Null
  $json = ConvertTo-Json -Compress -InputObject ([ordered]@{ run_id = $RunId; nonce = $Nonce; serial = $Serial })
  $pending = "$Path.pending"
  [System.IO.File]::WriteAllText($pending, $json)
  if (Test-Path -LiteralPath $Path) {
    [System.IO.File]::Replace($pending, $Path, [NullString]::Value)
  } else {
    [System.IO.File]::Move($pending, $Path)
  }
}

# The names under the output directory of -Run (design 4.2 step 7 and 5.4).
function Get-VmBatchGuestRunName {
  param(
    [string]$Path = "C:\azookey-verify\runs"
  )

  $names = @()
  if (Test-Path -LiteralPath $Path -PathType Container) {
    $names = @(Get-ChildItem -LiteralPath $Path -Directory -Force -ErrorAction Stop |
        ForEach-Object { [string]$_.Name })
  }
  return [pscustomobject]@{ Completed = $true; Names = [string[]]$names }
}

# Registers, runs, and removes the interactive task of the batch. The task has
# the same time limit as this wait, so it ends even when the host is gone
# (design 4.4). Returns State (exited, guest-timeout, or not-started) and the
# text of result.json that the script wrote.
function Invoke-VmBatchGuestTask {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Directory,
    [Parameter(Mandatory = $true)]
    [string]$TaskName,
    [Parameter(Mandatory = $true)]
    [string]$UserName,
    [Parameter(Mandatory = $true)]
    [string]$ScriptText,
    [Parameter(Mandatory = $true)]
    [string]$ArgumentJson,
    [Parameter(Mandatory = $true)]
    [int]$TimeoutSeconds,
    [int]$StartTimeoutSeconds = 60,
    [int]$PollSeconds = 1
  )

  $ErrorActionPreference = "Stop"
  $entered = [DateTime]::UtcNow
  # <run>\tasks\<purpose>: Set-VmBatchGuestStopRequest writes into <run>.
  $stopRequest = Join-Path (Split-Path -Parent (Split-Path -Parent $Directory)) "stop-requested"
  New-Item -ItemType Directory -Path $Directory -Force | Out-Null
  $script = Join-Path $Directory "interactive-runner.ps1"
  $resultPath = Join-Path $Directory "result.json"
  # A result of an earlier attempt must not be read as this one.
  if (Test-Path -LiteralPath $resultPath) { Remove-Item -LiteralPath $resultPath -Force }
  Set-Content -LiteralPath $script -Value $ScriptText -Encoding UTF8
  Set-Content -LiteralPath (Join-Path $Directory "arguments.json") -Value $ArgumentJson -Encoding UTF8

  $argument = "-NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$script`""
  $action = New-ScheduledTaskAction -Execute "powershell.exe" -Argument $argument
  $principal = New-ScheduledTaskPrincipal -UserId $UserName -LogonType Interactive -RunLevel Limited
  $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -ExecutionTimeLimit ([TimeSpan]::FromSeconds($TimeoutSeconds)) -MultipleInstances IgnoreNew
  Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal `
    -Settings $settings -ErrorAction Stop | Out-Null

  $state = "exited"
  try {
    # A stop by a person can come before the task is registered, and then finds
    # nothing to stop. A request of an earlier process does not count.
    if ((Test-Path -LiteralPath $stopRequest) -and
        (Get-Item -LiteralPath $stopRequest).LastWriteTimeUtc -ge $entered) {
      return [pscustomobject]@{ State = "not-started"; Text = "" }
    }
    $previousRun = (Get-ScheduledTaskInfo -TaskName $TaskName).LastRunTime
    $limit = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    Start-ScheduledTask -TaskName $TaskName -ErrorAction Stop
    $started = $false
    $deadline = [DateTime]::UtcNow.AddSeconds($StartTimeoutSeconds)
    do {
      if ([string](Get-ScheduledTask -TaskName $TaskName).State -eq "Running" -or
          (Get-ScheduledTaskInfo -TaskName $TaskName).LastRunTime -ne $previousRun) {
        $started = $true
        break
      }
      Start-Sleep -Seconds 1
    } while ([DateTime]::UtcNow -lt $deadline)

    if (-not $started) {
      $state = "not-started"
      Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    } else {
      $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
      while ([string](Get-ScheduledTask -TaskName $TaskName).State -eq "Running") {
        if ([DateTime]::UtcNow -ge $deadline) {
          $state = "guest-timeout"
          Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
          break
        }
        Start-Sleep -Seconds $PollSeconds
      }
    }
  } finally {
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
  }

  $text = ""
  if (Test-Path -LiteralPath $resultPath -PathType Leaf) {
    $text = [string](Get-Content -Raw -Encoding UTF8 -LiteralPath $resultPath)
  } elseif ($state -ceq "exited" -and [DateTime]::UtcNow -ge $limit) {
    # The task has the same limit and can be ended by it before this wait is.
    $state = "guest-timeout"
  }
  return [pscustomobject]@{ State = $state; Text = $text }
}

# ---------------------------------------------------------------------------
# In the interactive task
# ---------------------------------------------------------------------------

function Save-VmBatchGuestUserVariable {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [Parameter(Mandatory = $true)]
    [string]$Value
  )

  [Environment]::SetEnvironmentVariable($Name, $Value, "User")
  if ([Environment]::GetEnvironmentVariable($Name, "User") -cne $Value) {
    throw "The user environment variable $Name could not be set."
  }
}

# Step 4 of design 4.2: a restore removes these again.
function Enable-VmBatchGuestTipLog {
  Save-VmBatchGuestUserVariable -Name "AZOOKEY_LOG" -Value "1"
  Save-VmBatchGuestUserVariable -Name "AZOOKEY_LOG_LEVEL" -Value "info"
}

# Step 5 of design 4.2: the TIP is registered by now, so this only starts the
# Host in the interactive session and checks it there.
function Start-VmBatchGuestInteractiveHost {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot,
    [Parameter(Mandatory = $true)]
    [string]$OutputPath
  )

  $exitCode = Invoke-VmVerifyGuestBootstrap -PackageRoot $PackageRoot -OutputPath $OutputPath `
    -CheckpointConfirmed $true
  $bootstrap = Get-Content -Raw -Encoding UTF8 -LiteralPath $OutputPath | ConvertFrom-Json
  if (@("pass", "warning") -cnotcontains [string]$bootstrap.overallStatus) {
    throw "verify-bootstrap.ps1 did not pass in the interactive session (exit $exitCode)."
  }
  $processId = [int]$bootstrap.hostBinary.processId
  if ($processId -le 0) { throw "verify-bootstrap.ps1 did not identify the serving inference host." }
  $hostSession = (Get-Process -Id $processId -ErrorAction Stop).SessionId
  $session = (Get-Process -Id $PID).SessionId
  if ($hostSession -ne $session) {
    throw "The inference host runs in session $hostSession, not in the interactive session $session."
  }
}

# Step 6 of design 4.2. Activating touches neither the registration nor the Host,
# so a resume may repeat it.
function Enable-VmBatchGuestInputMethod {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Tip
  )

  Invoke-VmVerifyGuestInputMethodSelection | Out-Null
  $activation = Invoke-VmVerifyGuestInputMethodActivation -Tip $Tip
  if ([string]$activation.ActiveInputMethod -ne $Tip) {
    throw "The active input method of the interactive session is not azooKey."
  }
}

# The process that serves the Host pipe of this user, or nulls when it cannot be
# identified.
function Get-VmBatchGuestHostProcess {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot
  )

  $found = [ordered]@{ process_id = $null; session_id = $null; started_ticks = $null }
  try {
    . (Join-Path $PackageRoot "verify-bootstrap.ps1")
    $serving = Get-VmVerifyServingHostProcess -PipeName (Get-VmVerifyPipeName)
    $process = Get-Process -Id $serving.Id -ErrorAction Stop
    $found.process_id = [long]$process.Id
    $found.session_id = [long]$process.SessionId
    $found.started_ticks = [long]$process.StartTime.ToUniversalTime().Ticks
  } catch {
    Write-Warning "The serving inference host was not identified: $($_.Exception.Message)"
  }
  return [pscustomobject]$found
}

# What design 4.3 reads in the interactive session.
function Get-VmBatchGuestSessionProbe {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot
  )

  $active = $null
  try {
    $active = [string](Invoke-VmVerifyGuestInputMethodActivation -QueryOnly).ActiveInputMethod
  } catch {
    Write-Warning "The active input method could not be read: $($_.Exception.Message)"
  }
  $serving = Get-VmBatchGuestHostProcess -PackageRoot $PackageRoot
  $modifiers = $null
  try {
    if (-not ([System.Management.Automation.PSTypeName]"VmBatchKeyState").Type) {
      Add-Type -TypeDefinition @"
using System.Runtime.InteropServices;

public static class VmBatchKeyState {
  [DllImport("user32.dll")]
  public static extern short GetAsyncKeyState(int virtualKey);
}
"@
    }
    # Shift, Control, Alt, and the two Windows keys (design 4.5).
    $modifiers = @(0x10, 0x11, 0x12, 0x5B, 0x5C |
        Where-Object { [VmBatchKeyState]::GetAsyncKeyState($_) -band 0x8000 }).Count -ne 0
  } catch {
    Write-Warning "The state of the modifier keys could not be read: $($_.Exception.Message)"
  }
  return [pscustomobject][ordered]@{
    session_id = [long](Get-Process -Id $PID).SessionId
    active_input_method = $active
    host_session_id = $serving.session_id
    host_process_id = $serving.process_id
    host_started_ticks = $serving.started_ticks
    modifiers_down = $modifiers
  }
}

# Step 7 of design 4.2. A value that cannot be read is null. Only the named
# fields of the preflight report are kept.
function Get-VmBatchGuestBaseline {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot,
    [Parameter(Mandatory = $true)]
    [string]$OutputDirectory,
    [string]$RunsPath = "C:\azookey-verify\runs",
    [string]$SettingsPath = (Join-Path $env:LOCALAPPDATA "azooKey\config\settings.json"),
    [string]$VersionKey = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion",
    [string]$MetricsKey = "HKCU:\Control Panel\Desktop\WindowMetrics"
  )

  $record = [ordered]@{
    runs = $null
    host_process_id = $null
    host_started_ticks = $null
    os_build = $null
    display_scale_percent = $null
    live_conversion = $null
    prediction = $null
    preflight = $null
  }
  try {
    $record.runs = [string[]]@((Get-VmBatchGuestRunName -Path $RunsPath).Names)
  } catch {
    Write-Warning "The runs directory could not be listed: $($_.Exception.Message)"
  }
  $serving = Get-VmBatchGuestHostProcess -PackageRoot $PackageRoot
  $record.host_process_id = $serving.process_id
  $record.host_started_ticks = $serving.started_ticks
  try {
    $version = Get-ItemProperty -LiteralPath $VersionKey -ErrorAction Stop
    if ("$($version.CurrentBuildNumber)" -match "\A[0-9]+\z" -and "$($version.UBR)" -match "\A[0-9]+\z") {
      $record.os_build = "$($version.CurrentBuildNumber).$($version.UBR)"
    }
  } catch {
    Write-Warning "The OS build could not be read: $($_.Exception.Message)"
  }
  try {
    $dpi = [int](Get-ItemProperty -LiteralPath $MetricsKey -ErrorAction Stop).AppliedDPI
    if ($dpi -gt 0) { $record.display_scale_percent = [int][Math]::Round($dpi * 100 / 96) }
  } catch {
    Write-Warning "The display scale could not be read: $($_.Exception.Message)"
  }
  try {
    # The defaults of settings/mvp-settings.schema.json apply to what is not set.
    $settings = $null
    if (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
      $settings = Get-Content -Raw -Encoding UTF8 -LiteralPath $SettingsPath -ErrorAction Stop |
        ConvertFrom-Json
    }
    if ($null -eq $settings.liveConversion) {
      $record.live_conversion = $false
    } elseif ($settings.liveConversion -is [bool]) {
      $record.live_conversion = $settings.liveConversion
    }
    if ($null -eq $settings.predictionEnabled) {
      $record.prediction = $true
    } elseif ($settings.predictionEnabled -is [bool]) {
      $record.prediction = $settings.predictionEnabled
    }
  } catch {
    Write-Warning "The settings could not be read: $($_.Exception.Message)"
  }
  try {
    $diag = Join-Path $PackageRoot "azookey_diag.exe"
    $output = Join-Path $OutputDirectory "preflight.json"
    $process = Start-Process -FilePath $diag -ArgumentList "--json --preflight" `
      -RedirectStandardOutput $output -NoNewWindow -PassThru -ErrorAction Stop
    $null = $process.Handle
    # Design 5.5: this is how a diagnostics process is told to be of this run.
    try {
      Set-Content -LiteralPath (Join-Path $OutputDirectory "diag-process.json") -Encoding UTF8 -Value (
        ConvertTo-Json -Compress -InputObject @{
          process_id = $process.Id; started_ticks = $process.StartTime.ToUniversalTime().Ticks
        })
    } catch {
      Write-Warning "The diagnostics process could not be recorded: $($_.Exception.Message)"
    }
    if (-not $process.WaitForExit(60000)) {
      $process.Kill()
      throw "azookey_diag.exe --preflight did not finish within 60 seconds."
    }
    $report = Get-Content -Raw -Encoding UTF8 -LiteralPath $output -ErrorAction Stop | ConvertFrom-Json
    $record.preflight = [ordered]@{
      status = [string]$report.status
      tip_active = [string]$report.tip_active
      ime_open = [string]$report.ime_open
      tip_log_enabled = [string]$report.tip_log_enabled
      host_status = [string]$report.host.status
    }
  } catch {
    Write-Warning "The preflight report could not be read: $($_.Exception.Message)"
  }
  return [pscustomobject]$record
}

# ---------------------------------------------------------------------------
# One case (design 4.4). The first two run in the interactive task, whose time
# limit ends them.
# ---------------------------------------------------------------------------

# compat_test.exe writes into its own empty directory below the attempt, so that
# its --output names the run (design 5.5).
function Invoke-VmBatchGuestCompatCase {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot,
    [Parameter(Mandatory = $true)]
    [string]$AttemptDirectory,
    [Parameter(Mandatory = $true)]
    [string]$Target,
    # One case ID, or the keys and the expected text of a scenario.
    [string]$CaseId = "",
    [string]$Keys = "",
    [string]$Expected = ""
  )

  $target = Join-Path $PackageRoot "targets\$Target.json"
  $arguments = "--target `"$target`" --output `"$(Join-Path $AttemptDirectory "compat")`""
  if ($CaseId) {
    $arguments += " --cases $CaseId"
  } else {
    $arguments += " --scenario `"$Keys`" --expect `"$Expected`""
  }
  $process = Start-Process -FilePath (Join-Path $PackageRoot "compat_test.exe") -ArgumentList $arguments `
    -RedirectStandardOutput (Join-Path $AttemptDirectory "compat.stdout.log") `
    -RedirectStandardError (Join-Path $AttemptDirectory "compat.stderr.log") `
    -NoNewWindow -PassThru -ErrorAction Stop
  $null = $process.Handle
  # Not -Wait: the target application that the runner started may stay.
  $process.WaitForExit()
  return [pscustomobject]@{ exit_code = [int]$process.ExitCode }
}

function Invoke-VmBatchGuestDiagCase {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot,
    [Parameter(Mandatory = $true)]
    [string]$AttemptDirectory
  )

  $process = Start-Process -FilePath (Join-Path $PackageRoot "azookey_diag.exe") -ArgumentList "--json" `
    -RedirectStandardOutput (Join-Path $AttemptDirectory "diag.json") `
    -RedirectStandardError (Join-Path $AttemptDirectory "diag.stderr.log") `
    -NoNewWindow -PassThru -ErrorAction Stop
  $null = $process.Handle
  # Design 5.5: this is how a diagnostics process is told to be of this run.
  try {
    Set-Content -LiteralPath (Join-Path $AttemptDirectory "diag-process.json") -Encoding UTF8 -Value (
      ConvertTo-Json -Compress -InputObject @{
        process_id = $process.Id; started_ticks = $process.StartTime.ToUniversalTime().Ticks
      })
  } catch {
    Write-Warning "The diagnostics process could not be recorded: $($_.Exception.Message)"
  }
  $process.WaitForExit()
  return [pscustomobject]@{ exit_code = [int]$process.ExitCode }
}

# The files of one attempt and their SHA-256, over PowerShell Direct. The record
# of the diagnostics process is not an output of the case.
function Get-VmBatchGuestOutput {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Directory
  )

  $files = @()
  if (Test-Path -LiteralPath $Directory -PathType Container) {
    $root = (Get-Item -LiteralPath $Directory -Force).FullName.TrimEnd("\")
    $files = @(Get-ChildItem -LiteralPath $root -Recurse -File -Force -ErrorAction Stop |
        Where-Object { $_.Name -ne "diag-process.json" } | Sort-Object FullName | ForEach-Object {
          [pscustomobject]@{
            path = $_.FullName.Substring($root.Length + 1).Replace("\", "/")
            sha256 = ([string](Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash).ToLowerInvariant()
          }
        })
  }
  return [pscustomobject]@{ Completed = $true; Files = [object[]]$files }
}

# Design 4.5: the processes of the target application in the guest.
function Get-VmBatchGuestTargetProcessCount {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PackageRoot,
    [Parameter(Mandatory = $true)]
    [string]$Target
  )

  $ErrorActionPreference = "Stop"
  $config = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $PackageRoot "targets\$Target.json") |
    ConvertFrom-Json
  $name = [System.IO.Path]::GetFileNameWithoutExtension([string]$config.launch.executable)
  if (-not $name) { throw "The target definition names no executable." }
  $count = @(Get-Process | Where-Object { $_.ProcessName -eq $name }).Count
  return [pscustomobject]@{ Completed = $true; Count = [long]$count }
}

# Keeps a task that is about to start from starting (design 4.5).
function Set-VmBatchGuestStopRequest {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunRoot
  )

  $ErrorActionPreference = "Stop"
  New-Item -ItemType Directory -Path $RunRoot -Force | Out-Null
  Set-Content -LiteralPath (Join-Path $RunRoot "stop-requested") -Value "" -Encoding ASCII
  return [pscustomobject]@{ Completed = $true }
}

# Stops what Get-VmVerifyGuestResidualRun reported as Own, and nothing else: a
# task must carry the ID of the run, and a process must still be the one that was
# seen (its ID can have been reused).
function Stop-VmBatchGuestRunProcess {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [object[]]$Item = @()
  )

  $failed = @()
  # Tasks first, so that none starts its process again.
  foreach ($entry in @($Item | Where-Object { $_.Type -eq "task" })) {
    try {
      $name = [string]$entry.Name
      if ($name -notlike "azooKey-vm-batch-$RunId-*") { throw "It is not a task of this run." }
      Stop-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
      Unregister-ScheduledTask -TaskName $name -Confirm:$false -ErrorAction Stop
    } catch {
      $failed += "scheduled task $($entry.Name): $($_.Exception.Message)"
    }
  }
  foreach ($entry in @($Item | Where-Object { $_.Type -eq "process" })) {
    try {
      $process = Get-Process -Id $entry.Id -ErrorAction SilentlyContinue
      if (-not $process) { continue }
      $ticks = $process.StartTime.ToUniversalTime().Ticks
      if (($ticks - $ticks % 10) -ne $entry.Ticks) { continue }
      Stop-Process -Id $entry.Id -Force -ErrorAction Stop
      $null = $process.WaitForExit(10000)
    } catch {
      $failed += "process $($entry.Id): $($_.Exception.Message)"
    }
  }
  return [pscustomobject]@{ Completed = $true; Failed = [string[]]$failed }
}
