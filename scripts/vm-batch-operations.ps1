#requires -Version 5.1
<#
.SYNOPSIS
  Host side of the guest operations of the VM batch runner
  (docs/vm-batch-runner-design.md 4.2, 4.3, 5.3, 5.4, and 5.5).

.DESCRIPTION
  vm-batch-runner.ps1 dot-sources this file. Every guest path is built here from
  values that were checked before (the run ID, the case IDs, and the file names
  of the package and the fixtures) and is passed to the guest as an argument.
  Nothing runs on its own.

  Keep this file ASCII-only, for Windows PowerShell 5.1.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-exclusion.ps1")
. (Join-Path $PSScriptRoot "vm-batch-guest.ps1")

function Get-VmBatchInputMethodTip {
  return "0411:{71EE04FA-B35D-4EB8-87A1-582D44A9A58C}{A8F74D91-8DF3-4DA1-B80B-01F7C73D4A90}"
}

# Runs Action with a guest session and closes it. A session whose guest stopped
# answering is left open: closing it would wait for that guest. So is one of a
# stop by a person, which may have been made for such a guest, so that the record
# of the stop does not wait for it (design 4.5).
function Invoke-VmBatchWithSession {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [scriptblock]$Action
  )

  $session = Open-VmVerifySessionGuestSession -VMName $StartInput.VMName -Credential $StartInput.Credential
  # The name is long because Action can read the variables of this function.
  $vmBatchActionEnded = $false
  try {
    & $Action $session
    $vmBatchActionEnded = $true
  } catch {
    $vmBatchActionEnded = $true
    throw
  } finally {
    # A stop by a person runs no catch.
    if ($vmBatchActionEnded -and -not $session.VmBatchNoAnswer) {
      Close-VmVerifySessionGuestSession -Session $session
    }
  }
}

# The names of the package and of the fixtures become guest paths and reach the
# command line of compat_test.exe.
function Test-VmBatchGuestFileName {
  param(
    [AllowNull()]
    [string]$Name
  )

  return $Name -cmatch "\A[A-Za-z0-9._-]{1,128}\z" -and $Name -notmatch "\A\.|\.\z"
}

# The package is unpacked into the directory of its name without the extension,
# which must not be one that the guest already uses.
function Test-VmBatchPackageName {
  param(
    [AllowNull()]
    [string]$Name
  )

  # Windows drops a trailing '.', so "runs..zip" would be unpacked into runs\.
  $stem = [System.IO.Path]::GetFileNameWithoutExtension($Name)
  return (Test-VmBatchGuestFileName -Name $Name) -and $Name -like "*.zip" -and
    (Test-VmBatchGuestFileName -Name $stem) -and @("batch", "runs", "batch-owner.json") -notcontains $stem
}

# The package goes where -Run looks for it, so that a -Run during the wait for a
# person finds it (design 6.1). The output of the batch is apart from that of -Run.
function Get-VmBatchGuestPath {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [string]$RunId
  )

  if (-not (Test-VmBatchRunId -RunId $RunId)) { throw "The run ID is not valid." }
  $leaf = [System.IO.Path]::GetFileName($StartInput.PackagePath)
  if (-not (Test-VmBatchPackageName -Name $leaf)) { throw "The file name of the package cannot be used." }
  $root = "C:\azookey-verify"
  return [pscustomobject]@{
    Zip = "$root\$leaf"
    PackageRoot = "$root\$([System.IO.Path]::GetFileNameWithoutExtension($leaf))"
    RunRoot = "$root\batch\$RunId"
  }
}

# Runs one guest function with a limit on the host. Returns State (ok,
# host-timeout, or connection-lost) and Value. Any other failure is an error.
function Invoke-VmBatchGuestLimited {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [object[]]$ArgumentList = @(),
    [Parameter(Mandatory = $true)]
    [int]$LimitSeconds
  )

  $job = Start-VmVerifySessionGuestJob -Session $Session -Name $Name -ArgumentList $ArgumentList
  $answered = $false
  try {
    $answered = [bool](Wait-Job -Job $job -Timeout $LimitSeconds)
  } finally {
    # The job is left as it is: stopping or removing it would wait for the guest
    # that does not answer. The task in the guest has its own time limit. The same
    # holds for a stop by a person, whose record comes first (design 4.5).
    if (-not $answered) {
      $Session | Add-Member -NotePropertyName VmBatchNoAnswer -NotePropertyValue $true -Force
    }
  }
  if (-not $answered) { return [pscustomobject]@{ State = "host-timeout"; Value = $null } }
  try {
    $value = Receive-Job -Job $job -ErrorAction Stop
    return [pscustomobject]@{ State = "ok"; Value = $value }
  } catch {
    if ($_.Exception -is [System.Management.Automation.Remoting.PSRemotingTransportException] -or
        [string]$Session.State -cne "Opened") {
      return [pscustomobject]@{ State = "connection-lost"; Value = $null }
    }
    throw
  } finally {
    Remove-Job -Job $job -Force -ErrorAction SilentlyContinue
  }
}

# The script of one interactive task: the named functions, and a call of the
# first one with the arguments of arguments.json.
function Get-VmBatchGuestScript {
  param(
    [Parameter(Mandatory = $true)]
    [string[]]$FunctionName
  )

  $definitions = foreach ($name in $FunctionName) {
    $body = (Get-Command -Name $name -CommandType Function -ErrorAction Stop).ScriptBlock.ToString()
    "function $name {$body}"
  }
  $main = @'
$ErrorActionPreference = "Stop"
$result = [ordered]@{ ok = $false; value = $null; error = "" }
try {
  $given = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $PSScriptRoot "arguments.json") |
    ConvertFrom-Json
  $arguments = @{}
  foreach ($property in $given.PSObject.Properties) { $arguments[$property.Name] = $property.Value }
  $result.value = ENTRY @arguments
  $result.ok = $true
} catch {
  $result.error = $_.Exception.Message
}
ConvertTo-Json -InputObject $result -Depth 6 |
  Set-Content -LiteralPath (Join-Path $PSScriptRoot "result.json") -Encoding UTF8
'@
  return (@($definitions) + $main.Replace("ENTRY", $FunctionName[0])) -join [Environment]::NewLine
}

# Runs FunctionName[0] in an interactive task of the console user. Returns
# Completion (exited, guest-timeout, host-timeout, or connection-lost), Value,
# and Error.
function Invoke-VmBatchInteractive {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$Purpose,
    [Parameter(Mandatory = $true)]
    [string[]]$FunctionName,
    [System.Collections.IDictionary]$Argument = @{},
    [Parameter(Mandatory = $true)]
    [int]$TimeLimitSeconds
  )

  $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
  $user = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmVerifyGuestInteractiveUser"
  Assert-VmVerifySessionInteractiveUser -Info $user -VMName $StartInput.VMName
  # The host waits 180 seconds longer: the task may take 60 seconds to start,
  # and the result has to come back (design 4.4).
  $answer = Invoke-VmBatchGuestLimited -Session $Session -Name "Invoke-VmBatchGuestTask" `
    -LimitSeconds ($TimeLimitSeconds + 180) -ArgumentList @(
      "$($paths.RunRoot)\tasks\$Purpose",
      "azooKey-vm-batch-$RunId-$Purpose",
      [string]$user.ConsoleUser,
      (Get-VmBatchGuestScript -FunctionName $FunctionName),
      (ConvertTo-Json -InputObject $Argument -Depth 4 -Compress),
      $TimeLimitSeconds)

  $result = [pscustomobject]@{ Completion = $answer.State; Value = $null; Error = "" }
  if ($answer.State -cne "ok") { return $result }
  if ([string]$answer.Value.State -ceq "guest-timeout") {
    $result.Completion = "guest-timeout"
    return $result
  }
  $result.Completion = "exited"
  $output = ConvertFrom-VmBatchOutputText -Text $answer.Value.Text
  if ($output.ok -isnot [bool]) {
    $result.Error = "The interactive task left no result ($($answer.Value.State))."
  } elseif (-not $output.ok) {
    $result.Error = "The interactive task failed: $(ConvertTo-VmBatchShownText -Text $output.error -Limit 500)"
  } else {
    $result.Value = $output.value
  }
  return $result
}

# Like Invoke-VmBatchInteractive, but anything other than a result is an error.
function Get-VmBatchInteractiveValue {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$Purpose,
    [Parameter(Mandatory = $true)]
    [string[]]$FunctionName,
    [System.Collections.IDictionary]$Argument = @{},
    [int]$TimeLimitSeconds = 120
  )

  $answer = Invoke-VmBatchInteractive -Session $Session -StartInput $StartInput -RunId $RunId `
    -Purpose $Purpose -FunctionName $FunctionName -Argument $Argument -TimeLimitSeconds $TimeLimitSeconds
  if ($answer.Completion -cne "exited") {
    $ended = "The interactive task ended with $($answer.Completion)."
    # A caller can tell from the type that nothing more is to be tried in the guest.
    if (@("host-timeout", "connection-lost") -ccontains $answer.Completion) { throw [System.TimeoutException]$ended }
    throw $ended
  }
  if ($answer.Error) { throw $answer.Error }
  return $answer.Value
}

# Design 5.3.
function Write-VmBatchGuestStamp {
  # Used in the action of the session.
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId, [string]$Nonce, [long]$Serial)

  Invoke-VmBatchWithSession -StartInput $StartInput -Action {
    param($session)
    Invoke-VmVerifySessionGuestStep -Session $session -Name "Write-VmBatchGuestStampFile" `
      -ArgumentList @($RunId, $Nonce, $Serial) | Out-Null
  } | Out-Null
}

# Sends a host file unless the guest already holds those bytes, and checks them
# in the guest.
function Send-VmBatchGuestFile {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    [string]$SourcePath,
    [Parameter(Mandatory = $true)]
    [string]$GuestPath,
    [Parameter(Mandatory = $true)]
    [string]$Sha256
  )

  $held = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmBatchGuestFileHash" `
    -ArgumentList @($GuestPath)
  if ([string]$held -eq $Sha256) { return }
  Copy-VmVerifySessionHostFile -Session $Session -SourcePath $SourcePath -GuestPath $GuestPath
  $held = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmBatchGuestFileHash" `
    -ArgumentList @($GuestPath)
  if ([string]$held -ne $Sha256) { throw "A file sent to the guest does not have the expected SHA-256." }
}

# Step 1 of design 4.2: the package and the fixtures.
function Copy-VmBatchGuestInput {
  param(
    [Parameter(Mandatory = $true)]
    $Session,
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    $Plan,
    [Parameter(Mandatory = $true)]
    $Path
  )

  Invoke-VmVerifySessionGuestStep -Session $Session -Name "New-VmBatchGuestDirectory" `
    -ArgumentList @($Path.RunRoot) | Out-Null
  Send-VmBatchGuestFile -Session $Session -GuestPath $Path.Zip -Sha256 $StartInput.PackageSha256 `
    -SourcePath (Get-VmBatchAbsolutePath -Path $StartInput.PackagePath)
  $targets = @(Invoke-VmVerifySessionGuestStep -Session $Session -Name "Initialize-VmVerifyGuestPackage" `
      -ArgumentList @($Path.Zip, $Path.PackageRoot, $Path.RunRoot))
  $needsTarget = @($Plan.Cases | Where-Object { @("compat", "scenario") -ccontains $_.Kind }).Count -ne 0
  if ($needsTarget -and $targets -cnotcontains $Plan.Target) {
    throw "The package has no target definition for $($Plan.Target)."
  }
  foreach ($case in $Plan.Cases) {
    if (-not $case.Fixture) { continue }
    $directory = "$($Path.RunRoot)\fixtures\$($case.Id)"
    Invoke-VmVerifySessionGuestStep -Session $Session -Name "New-VmBatchGuestDirectory" `
      -ArgumentList @($directory) | Out-Null
    Send-VmBatchGuestFile -Session $Session -Sha256 $case.Fixture.Sha256 `
      -SourcePath (Get-VmBatchAbsolutePath -Path $case.Fixture.Path) `
      -GuestPath "$directory\$([System.IO.Path]::GetFileName($case.Fixture.Path))"
  }
}

# The baseline of step 7 of design 4.2 as the journal keeps it: the known fields
# with values of the expected form, and null for anything else.
function ConvertTo-VmBatchBaselineRecord {
  param(
    [AllowNull()]
    $Value
  )

  $record = [ordered]@{
    runs = $null; host_process_id = $null; host_started_ticks = $null; os_build = $null
    display_scale_percent = $null; live_conversion = $null; prediction = $null; preflight = $null
  }
  if ($Value -isnot [System.Management.Automation.PSCustomObject]) { return [pscustomobject]$record }
  $names = $Value.runs
  if ($names -is [array] -and @($names | Where-Object { $_ -isnot [string] }).Count -eq 0) {
    $record.runs = [string[]]$names
  }
  foreach ($key in "host_process_id", "host_started_ticks", "display_scale_percent") {
    if (Test-VmBatchInteger -Value $Value.$key -Minimum 1) { $record[$key] = [long]$Value.$key }
  }
  if (Test-VmBatchPattern -Value $Value.os_build -Pattern "[0-9]{1,10}\.[0-9]{1,10}") {
    $record.os_build = $Value.os_build
  }
  foreach ($key in "live_conversion", "prediction") {
    if ($Value.$key -is [bool]) { $record[$key] = $Value.$key }
  }
  if ($Value.preflight -is [System.Management.Automation.PSCustomObject]) {
    $preflight = [ordered]@{}
    foreach ($key in "status", "tip_active", "ime_open", "tip_log_enabled", "host_status") {
      $text = [string]$Value.preflight.$key
      $preflight[$key] = if ($text -cmatch "\A[A-Za-z0-9_-]{0,32}\z") { $text } else { $null }
    }
    $record.preflight = [pscustomobject]$preflight
  }
  return [pscustomobject]$record
}

# Steps 1 to 7 of design 4.2. Returns Ok, Skipped, Message, and Record (the
# baseline of step 7). A step that cannot be done is an error.
function Invoke-VmBatchPreparationStep {
  param($StartInput, $Plan, [string]$RunId, [int]$Step)

  $done = [pscustomobject]@{ Ok = $true; Skipped = $false; Message = ""; Record = $null }
  if ($Step -eq 4 -and -not $Plan.HasScenario) {
    $done.Ok = $false
    $done.Skipped = $true
    return $done
  }
  $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
  $record = Invoke-VmBatchWithSession -StartInput $StartInput -Action {
    param($session)
    $common = @{ Session = $session; StartInput = $StartInput; RunId = $RunId; Purpose = "step-$Step" }
    switch ($Step) {
      1 { Copy-VmBatchGuestInput -Session $session -StartInput $StartInput -Plan $Plan -Path $paths }
      2 {
        $output = "$($paths.RunRoot)\bootstrap-direct.json"
        Invoke-VmVerifySessionGuestStep -Session $session -Name "Invoke-VmVerifyGuestBootstrap" `
          -ArgumentList @($paths.PackageRoot, $output, $true) | Out-Null
        $text = Invoke-VmVerifySessionGuestStep -Session $session -Name "Read-VmVerifyGuestText" `
          -ArgumentList @($output)
        $bootstrap = ConvertFrom-VmBatchOutputText -Text $text
        if (-not (Test-VmBatchListed -Value $bootstrap.overallStatus -List @("pass", "warning"))) {
          throw "verify-bootstrap.ps1 did not pass over PowerShell Direct."
        }
      }
      3 {
        Invoke-VmVerifySessionGuestStep -Session $session -Name "Invoke-VmVerifyGuestSessionZeroHostShutdown" `
          -ArgumentList @($paths.PackageRoot) | Out-Null
      }
      4 {
        Get-VmBatchInteractiveValue @common `
          -FunctionName "Enable-VmBatchGuestTipLog", "Save-VmBatchGuestUserVariable" | Out-Null
      }
      5 {
        Get-VmBatchInteractiveValue @common -TimeLimitSeconds 960 `
          -FunctionName "Start-VmBatchGuestInteractiveHost", "Invoke-VmVerifyGuestBootstrap" `
          -Argument @{
            PackageRoot = $paths.PackageRoot; OutputPath = "$($paths.RunRoot)\bootstrap-interactive.json"
          } | Out-Null
      }
      6 {
        Get-VmBatchInteractiveValue @common -FunctionName "Enable-VmBatchGuestInputMethod",
          "Invoke-VmVerifyGuestInputMethodSelection", "Invoke-VmVerifyGuestInputMethodActivation" `
          -Argument @{ Tip = Get-VmBatchInputMethodTip } | Out-Null
      }
      7 {
        Get-VmBatchInteractiveValue @common -TimeLimitSeconds 180 `
          -FunctionName "Get-VmBatchGuestBaseline", "Get-VmBatchGuestRunName", "Get-VmBatchGuestHostProcess" `
          -Argument @{ PackageRoot = $paths.PackageRoot; OutputDirectory = $paths.RunRoot }
      }
      default { throw "There is no preparation step $Step." }
    }
  }
  if ($Step -eq 7) { $done.Record = ConvertTo-VmBatchBaselineRecord -Value $record }
  return $done
}

# Design 4.3. Returns Ok, InputMethodIsAzooKey ($null when it could not be read),
# Message, GuestLost (the guest stopped answering), HostProcess, and
# ModifiersDown ($null when it could not be read).
function Test-VmBatchPrecondition {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, $Plan, [string]$RunId)

  $paths = Get-VmBatchGuestPath -StartInput $StartInput -RunId $RunId
  return Invoke-VmBatchWithSession -StartInput $StartInput -Action {
    param($session)
    $problems = @()
    $inputMethod = $null
    $hostProcess = $null
    $modifiers = $null
    $lost = $false
    try {
      # The console user is checked before the task of the probe is started.
      $probe = Get-VmBatchInteractiveValue -Session $session -StartInput $StartInput -RunId $RunId `
        -Purpose "probe" -Argument @{ PackageRoot = $paths.PackageRoot } `
        -FunctionName "Get-VmBatchGuestSessionProbe", "Get-VmBatchGuestHostProcess",
          "Invoke-VmVerifyGuestInputMethodActivation"
      if ($probe.active_input_method) {
        $inputMethod = [string]$probe.active_input_method -eq (Get-VmBatchInputMethodTip)
      }
      if ($inputMethod -ne $true) { $problems += "The active input method is not azooKey." }
      $hostProcess = [pscustomobject]@{
        host_process_id = $probe.host_process_id; host_started_ticks = $probe.host_started_ticks
      }
      if ($probe.modifiers_down -is [bool]) { $modifiers = $probe.modifiers_down }
      if ($null -eq $probe.host_session_id -or $probe.host_session_id -ne $probe.session_id) {
        $problems += "The inference host does not run in the interactive session."
      }
      foreach ($case in $Plan.Cases) {
        if (-not $case.Fixture) { continue }
        $held = Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmBatchGuestFileHash" `
          -ArgumentList @("$($paths.RunRoot)\fixtures\$($case.Id)\$([System.IO.Path]::GetFileName($case.Fixture.Path))")
        if ([string]$held -ne $case.Fixture.Sha256) {
          $problems += "The fixture of case '$($case.Id)' is not the planned file."
        }
      }
    } catch {
      $lost = $_.Exception -is [System.TimeoutException] -or
        $_.Exception -is [System.Management.Automation.Remoting.PSRemotingTransportException]
      $problems += ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500
    }
    return [pscustomobject]@{
      Ok = $problems.Count -eq 0
      InputMethodIsAzooKey = $inputMethod
      Message = $problems -join " "
      # For design 4.4 (a restarted Host) and 4.5 (keys left pressed).
      HostProcess = $hostProcess
      ModifiersDown = $modifiers
      GuestLost = $lost
    }
  }
}

# Step 6 of design 4.2, the only preparation step a resume may repeat.
function Enable-VmBatchInputMethod {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  param($StartInput, [string]$RunId)

  Invoke-VmBatchWithSession -StartInput $StartInput -Action {
    param($session)
    Get-VmBatchInteractiveValue -Session $session -StartInput $StartInput -RunId $RunId -Purpose "step-6" `
      -Argument @{ Tip = Get-VmBatchInputMethodTip } -FunctionName "Enable-VmBatchGuestInputMethod",
        "Invoke-VmVerifyGuestInputMethodSelection", "Invoke-VmVerifyGuestInputMethodActivation" | Out-Null
  } | Out-Null
}

# What the batch knows of its run, for the detection of design 5.4. Serial is
# that of the last stamp, and Baseline the record of step 7 of design 4.2.
function Get-VmBatchRunContext {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$Nonce,
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [string[]]$CheckpointIds,
    [long]$Serial = 0,
    $Baseline = $null
  )

  return [pscustomobject]@{
    RunId = $RunId
    Nonce = $Nonce
    Serial = $Serial
    Baseline = $Baseline
    # Processes of the target before the last started case: $null when no case
    # has started, -1 when they could not be counted (design 4.5).
    TargetProcessCount = $null
    CheckpointIds = New-Object System.Collections.Generic.List[string] (, $CheckpointIds)
    # What Find-VmBatchForeignOperation saw, for a resume to record.
    NewCheckpointIds = [string[]]@()
  }
}

# Design 5.4 and 5.5. Returns ForeignOperationDetected ($true, $false, or $null
# when the guest cannot be checked), Found, and NewCheckpointIds: checkpoints
# that are only recorded.
function Get-VmBatchGuestObservation {
  param(
    [Parameter(Mandatory = $true)]
    $StartInput,
    [Parameter(Mandatory = $true)]
    $Context
  )

  $seen = [pscustomobject]@{ ForeignOperationDetected = $null; Found = @(); NewCheckpointIds = @() }
  try {
    $seen.NewCheckpointIds = [string[]]@(Get-VmVerifySessionCheckpointList -VMName $StartInput.VMName |
        ForEach-Object { ([string]$_.Id).ToLowerInvariant() } |
        Where-Object { -not $Context.CheckpointIds.Contains($_) })
  } catch {
    Write-Warning "The checkpoints could not be listed: $($_.Exception.Message)"
  }

  $found = New-Object System.Collections.Generic.List[string]
  $unknown = New-Object System.Collections.Generic.List[string]
  try {
    Invoke-VmBatchWithSession -StartInput $StartInput -Action {
      param($session)
      $stamp = Get-VmBatchSessionStamp -Session $session
      if ($stamp.State -ceq "unknown") {
        $unknown.Add("the stamp")
      } elseif ($stamp.State -ceq "absent" -or $stamp.Stamp.RunId -cne $Context.RunId -or
          $stamp.Stamp.Nonce -cne $Context.Nonce -or $stamp.Stamp.Serial -ne $Context.Serial) {
        $found.Add("the stamp of this run is missing or is not the last one written")
      }
      $processes = Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmVerifyGuestResidualRun" `
        -ArgumentList @($Context.RunId)
      if ($processes.Completed -ne $true) {
        $unknown.Add("the processes and tasks")
      } else {
        foreach ($item in @($processes.Foreign | Where-Object { $_ })) { $found.Add([string]$item) }
      }
      $runs = Invoke-VmVerifySessionGuestStep -Session $session -Name "Get-VmBatchGuestRunName"
      if ($runs.Completed -ne $true -or $null -eq $Context.Baseline.runs) {
        $unknown.Add("the runs directory")
      } else {
        $known = @($Context.Baseline.runs)
        foreach ($name in @($runs.Names | Where-Object { $_ -and $known -notcontains $_ })) {
          $found.Add("a run of -Run that is not in the baseline")
        }
      }
    } | Out-Null
  } catch {
    $unknown.Add("the guest ($(ConvertTo-VmBatchShownText -Text $_.Exception.Message -Limit 500))")
  }

  # Names come from the guest, so control characters are removed before display.
  $seen.Found = [string[]]@($found | ForEach-Object { ConvertTo-VmBatchShownText -Text $_ })
  if ($seen.Found.Count -ne 0) {
    $seen.ForeignOperationDetected = $true
    Write-Warning "An operation from outside the batch was found: $($seen.Found -join '; ')"
  } elseif ($unknown.Count -eq 0) {
    $seen.ForeignOperationDetected = $false
  } else {
    Write-Warning "It could not be checked: $($unknown -join ', ')"
  }
  return $seen
}

# Step 1 of design 4.4.
function Test-VmBatchBeforeCase {
  param($StartInput, $Context)

  return Get-VmBatchGuestObservation -StartInput $StartInput -Context $Context
}

# Design 5.4. Returns $true or $false, or $null when the guest cannot be checked.
function Find-VmBatchForeignOperation {
  param($StartInput, $Context)

  $seen = Get-VmBatchGuestObservation -StartInput $StartInput -Context $Context
  $Context.NewCheckpointIds = [string[]]@($seen.NewCheckpointIds)
  return $seen.ForeignOperationDetected
}
