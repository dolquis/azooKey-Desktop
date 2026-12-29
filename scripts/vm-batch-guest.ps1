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
  return [pscustomobject][ordered]@{
    session_id = [long](Get-Process -Id $PID).SessionId
    active_input_method = $active
    host_session_id = $serving.session_id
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
