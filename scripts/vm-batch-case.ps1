#requires -Version 5.1
<#
.SYNOPSIS
  Host side of running one case of the VM batch runner and of what follows it
  (docs/vm-batch-runner-design.md 4.4, 4.5, and condition 7 of 7.3).

.DESCRIPTION
  vm-batch-runner.ps1 dot-sources this file. It stops only what the run can be
  shown to have started (design 5.5). Nothing runs on its own.

  Keep this file ASCII-only, for Windows PowerShell 5.1.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-operations.ps1")

# How many processes the target application has in the guest, or $null when they
# cannot be counted.
function Get-VmBatchTargetProcessCount {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan, [string]$RunId)

  try {
    $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
    $answer = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmBatchGuestTargetProcessCount" `
        -ArgumentList @($paths.PackageRoot, $Plan.Target)
    }
    if ($answer.Completed -eq $true -and (Test-VmBatchInteger -Value $answer.Count -Minimum 0 -Maximum 100000)) {
      return [long]$answer.Count
    }
    Write-Warning "The processes of the target could not be counted."
  } catch {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The processes of the target could not be counted: $why"
  }
  return $null
}

# What the run has left in the guest, over an open session: Own, Foreign, or
# $null when the guest cannot tell.
function Get-VmBatchRunProcess {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$RunId
  )

  $answer = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmVerifyGuestResidualRun" `
    -ArgumentList @($RunId)
  if ($answer.Completed -ne $true) { return $null }
  return [pscustomobject]@{
    Own = @($answer.Own | Where-Object { $_ })
    Foreign = @($answer.Foreign | Where-Object { $_ })
  }
}

# Stops what was reported as Own.
function Stop-VmBatchRunProcess {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [object[]]$Item
  )

  if ($Item.Count -eq 0) { return }
  $stopped = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Stop-VmBatchGuestRunProcess" `
    -ArgumentList @($RunId, [object[]]$Item)
  foreach ($failure in @($stopped.Failed | Where-Object { $_ })) {
    Write-Warning "It could not be stopped: $(ConvertTo-VmBatchShownText -Text $failure)"
  }
}

# Stops the processes and tasks of this run. True only when none is left.
function Stop-VmBatchOwnRunProcess {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId)

  try {
    $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
    return [bool](Invoke-VmBatchWithSession -StartInput $StartInput -Action {
        param($session)
        # Before the list: a task that is not registered yet is not in it. What is
        # listed is stopped also when this request cannot be left.
        $requested = $true
        try {
          Invoke-VmVerifySessionGuestStep -Session $session -Name "Set-VmBatchGuestStopRequest" `
            -ArgumentList @($paths.RunRoot) | Out-Null
        } catch {
          $requested = $false
          $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
          Write-Warning "The guest could not be told not to start a task: $why"
        }
        $seen = Get-VmBatchRunProcess -Session $session -RunId $RunId
        if (-not $seen) { return $false }
        if ($seen.Foreign.Count -ne 0) {
          $others = ConvertTo-VmBatchShownText -Text ($seen.Foreign -join "; ") -Limit 500
          Write-Warning "Left running, because this run cannot be shown to have started it: $others"
        }
        if ($seen.Own.Count -eq 0) { return $requested }
        Stop-VmBatchRunProcess -Session $session -RunId $RunId -Item $seen.Own
        $seen = Get-VmBatchRunProcess -Session $session -RunId $RunId
        return [bool]($requested -and $seen -and $seen.Own.Count -eq 0)
      })
  } catch {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The processes of this run could not be stopped: $why"
    return $false
  }
}

# Condition 7 of design 7.3: waits for, then stops, the processes and tasks of
# this run. TimeLimitSeconds is the limit of the last case that was started, or 0.
# Returns Settled and ForeignOperationDetected (seen while waiting).
function Wait-VmBatchOwnRunProcess {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId, [int]$TimeLimitSeconds, [int]$PollSeconds = 5)

  $result = [pscustomobject]@{ Settled = $null; ForeignOperationDetected = $null }
  try {
    Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      $deadline = [DateTime]::UtcNow.AddSeconds($TimeLimitSeconds)
      $stopped = $false
      while ($true) {
        $seen = Get-VmBatchRunProcess -Session $session -RunId $RunId
        if (-not $seen) {
          $result.Settled = $null
          return
        }
        # Recorded at once: it may leave no trace to find again (design 7.3).
        if ($seen.Foreign.Count -ne 0) {
          $result.ForeignOperationDetected = $true
          return
        }
        $result.ForeignOperationDetected = $false
        if ($seen.Own.Count -eq 0) {
          $result.Settled = $true
          return
        }
        if ($stopped) {
          $result.Settled = $false
          return
        }
        # A task that has ended is only a registration, which is removed at once.
        $running = @($seen.Own | Where-Object { $_.Running -eq $true }).Count
        if ($running -ne 0 -and [DateTime]::UtcNow -lt $deadline) {
          Start-Sleep -Seconds $PollSeconds
          continue
        }
        Stop-VmBatchRunProcess -Session $session -RunId $RunId -Item $seen.Own
        $stopped = $true
      }
    } | Out-Null
  } catch {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "What is left of this run could not be settled: $why"
  }
  return $result
}

# Copies the files of an attempt to the host. A file that cannot be taken as it
# is in the guest is returned without a path, which keeps the case from a result.
function Copy-VmBatchCaseOutput {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$GuestDirectory,
    [Parameter(Mandatory = $true)]
    [string]$OutputDirectory
  )

  $listed = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmBatchGuestOutput" `
    -ArgumentList @($GuestDirectory)
  if ($listed.Completed -ne $true) { throw "The files of the attempt could not be listed." }
  foreach ($file in @($listed.Files | Where-Object { $_ })) {
    $artifact = [pscustomobject]@{ path = $null; format = "other"; sha256 = $null }
    $relative = [string]$file.path
    # The name comes from the guest and becomes a host path.
    if (Test-VmBatchRelativePath -Path $relative) {
      try {
        $local = $relative.Replace("/", "\")
        $destination = Join-Path $OutputDirectory $local
        New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
        Copy-VmVerifySessionGuestArtifact -Session $Session -GuestPath "$GuestDirectory\$local" `
          -Destination $destination
        $sha = Get-VmBatchSha256 -Bytes ([System.IO.File]::ReadAllBytes($destination))
        if ($sha -cne [string]$file.sha256) { throw "Its SHA-256 differs from the one in the guest." }
        $artifact.path = $relative
        $artifact.sha256 = $sha
        if ($relative -ceq "compat/report.json") {
          $artifact.format = "compat_report.1"
        } elseif ($relative -ceq "diag.json") {
          $artifact.format = "diag_report.1"
        } elseif ($relative -like "*.png") {
          $artifact.format = "png"
        }
      } catch [System.Management.Automation.Remoting.PSRemotingTransportException] {
        throw
      } catch {
        $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
        Write-Warning "A file of the attempt was not collected: $why"
      }
    } else {
      Write-Warning "A file of the attempt has a name that is not collected."
    }
    $artifact
  }
}

# Steps 3 to 5 of design 4.4. Returns the Observation that
# Resolve-VmBatchCaseResult reads; artifact paths are relative to OutputDirectory.
function Invoke-VmBatchCase {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan, [string]$RunId, $Case, [int]$Attempt, [string]$OutputDirectory)

  $observation = [pscustomobject]@{
    Completion = "exited"; ExitCode = $null; ReportText = ""; DiagText = ""; Artifacts = @()
    ConnectionLost = $false
  }
  try {
    $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
    $directory = "$($paths.RunRoot)\cases\$($Case.Id)\attempt-$Attempt"
    Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      Invoke-VmVerifySessionGuestStep -Session $session -Name "New-VmBatchGuestDirectory" `
        -ArgumentList @($directory) | Out-Null
      $argument = @{ PackageRoot = $paths.PackageRoot; AttemptDirectory = $directory }
      if ($Case.Kind -ceq "diag") {
        $function = "Invoke-VmBatchGuestDiagCase"
      } else {
        $function = "Invoke-VmBatchGuestCompatCase"
        $argument.Target = $Plan.Target
        if ($Case.Kind -ceq "scenario") {
          $argument.Keys = $Case.Keys
          $argument.Expected = $Case.Expected
        } else {
          $argument.CaseId = $Case.Id
        }
      }
      $answer = Invoke-VmBatchInteractive -Session $session -StartInput $StartInput -RunId $RunId `
        -Purpose "case-$($Case.Id)-$Attempt" -FunctionName $function -Argument $argument `
        -TimeLimitSeconds $Case.TimeLimitSeconds
      $observation.Completion = $answer.Completion
      # A guest that does not answer is left as it is (design 4.4).
      if (@("exited", "guest-timeout") -cnotcontains $answer.Completion) { return }
      if ($answer.Error) { Write-Warning $answer.Error }
      if ($answer.Value.exit_code -is [int] -or $answer.Value.exit_code -is [long]) {
        $observation.ExitCode = [long]$answer.Value.exit_code
      }
      if ($answer.Completion -ceq "guest-timeout") {
        # Ending the task can leave the process that it started.
        $seen = Get-VmBatchRunProcess -Session $session -RunId $RunId
        if ($seen) { Stop-VmBatchRunProcess -Session $session -RunId $RunId -Item $seen.Own }
      }
      $observation.Artifacts = @(Copy-VmBatchCaseOutput -Session $session -GuestDirectory $directory `
          -OutputDirectory $OutputDirectory)
    } | Out-Null
    foreach ($artifact in @($observation.Artifacts | Where-Object { $_.path })) {
      $text = @("compat_report.1", "diag_report.1") -ccontains $artifact.format
      if (-not $text) { continue }
      $content = [System.IO.File]::ReadAllText((Join-Path $OutputDirectory $artifact.path.Replace("/", "\")))
      if ($artifact.format -ceq "compat_report.1") {
        $observation.ReportText = $content
      } else {
        $observation.DiagText = $content
      }
    }
  } catch [System.Management.Automation.Remoting.PSRemotingTransportException] {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The connection to the guest was lost: $why"
    # A time limit that the guest already answered stays the result (design 4.4).
    if ($observation.Completion -ceq "guest-timeout") {
      $observation.ConnectionLost = $true
    } else {
      $observation.Completion = "connection-lost"
    }
  } catch {
    # The case ends without a result; the checks after it decide whether to go on.
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The case could not be run: $why"
  }
  return $observation
}

# Step 6 of design 4.4. Returns InputMethodIsAzooKey, PreconditionsMet,
# ForeignOperationDetected, NewCheckpointIds, HostRestarted, and HostProcess.
function Test-VmBatchAfterCase {
  param($StartInput, $Plan, $Context)

  $precondition = $null
  try {
    $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $Plan -RunId $Context.RunId
    if ($precondition.Ok -ne $true) { Write-Warning "After the case: $($precondition.Message)" }
  } catch {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The check after the case failed: $why"
  }
  # Nothing more is tried in a guest that stopped answering.
  $seen = if ($precondition.GuestLost -eq $true) {
    [pscustomobject]@{ ForeignOperationDetected = $null; NewCheckpointIds = @() }
  } else {
    Get-VmBatchGuestObservation -StartInput $StartInput -Context $Context
  }

  # The Host also restarts on a fault of the product, so this is no operation from
  # outside (design 4.4).
  $now = $precondition.HostProcess
  $known = $Context.Baseline
  $restarted = [bool]($now.host_process_id -and $now.host_started_ticks -and
    $known.host_process_id -and $known.host_started_ticks -and
    ($now.host_process_id -ne $known.host_process_id -or $now.host_started_ticks -ne $known.host_started_ticks))

  return [pscustomobject]@{
    InputMethodIsAzooKey = $precondition.InputMethodIsAzooKey
    PreconditionsMet = [bool]($precondition.Ok -eq $true)
    ForeignOperationDetected = $seen.ForeignOperationDetected
    NewCheckpointIds = $seen.NewCheckpointIds
    HostRestarted = $restarted
    HostProcess = $now
  }
}

# Design 4.5. True only when every check after a timeout or an error passes.
function Test-VmBatchRecovery {
  param($StartInput, $Plan, $Context)

  try {
    $precondition = Test-VmBatchPrecondition -StartInput $StartInput -Plan $Plan -RunId $Context.RunId
    $problems = @()
    if ($precondition.Ok -ne $true) { $problems += $precondition.Message }
    if ($precondition.ModifiersDown -isnot [bool] -or $precondition.ModifiersDown) {
      $problems += "A modifier key is down, or it could not be read."
    }
    $left = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      Get-VmBatchRunProcess -Session $session -RunId $Context.RunId
    }
    if (-not $left -or $left.Own.Count -ne 0) {
      $problems += "A process or task of this run is left, or it could not be checked."
    }
    # With no started case there is nothing to compare with. When those before it
    # were not counted (-1), only a guest without any is known to be back.
    if ($null -ne $Context.TargetProcessCount) {
      $count = Get-VmBatchTargetProcessCount -StartInput $StartInput -Plan $Plan -RunId $Context.RunId
      $allowed = [Math]::Max([long]0, [long]$Context.TargetProcessCount)
      if ($null -eq $count -or $count -gt $allowed) {
        $problems += "The target application has more processes than before the case, or they were not counted."
      }
    }
    if ($problems.Count -eq 0) { return $true }
    Write-Warning "The guest is not back to a state for the next case: $($problems -join ' ')"
  } catch {
    $why = ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    Write-Warning "The check after the failure could not be made: $why"
  }
  return $false
}
