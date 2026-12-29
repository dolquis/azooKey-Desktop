#requires -Version 5.1
<#
.SYNOPSIS
  The evidence JSON of a VM batch run (docs/vm-batch-runner-design.md 8.3 and 8.4).

.DESCRIPTION
  Reads only the journal and the copy of the plan of a run; no VM or guest is
  touched. It writes the local form of the evidence contract of
  dolquis/agent-ops, and derives the shareable form with the checker of that
  repository when the caller gives its path and it is the pinned one.

  The adapter picks every value it copies. Text from the journal, the plan, or
  an exception never reaches the shareable form or the returned message.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-judge.ps1")

# The pinned contract: SHA-256 of the LF form of the checker and of the schema it
# reads. scripts/tests/fixtures/evidence-contract/README.md says where they are from.
function Get-VmBatchEvidencePin {
  return @{
    "scripts/evidence_contract.py" = "dda8d7a7d07b1a499902d507b402c37661d4158a92305065d9cd6fe340e5e0e2"
    "schemas/evidence/v1.schema.json" = "3bcb6a71ca65255e009cce1deaf124abef571b6681aa94bf115fee64d1f7a604"
  }
}

# Artifact format names. Another word becomes "other", and only the reports,
# which are too large to be guessed, keep their SHA-256.
function Get-VmBatchEvidenceFormat {
  return @{ "compat_report.1" = $true; "diag_report.1" = $true; "png" = $false }
}

function Get-VmBatchEvidenceLfByte {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  # Latin-1 maps every byte to one character, so only CR LF changes.
  $latin = [System.Text.Encoding]::GetEncoding(28591)
  return , $latin.GetBytes($latin.GetString([System.IO.File]::ReadAllBytes($Path)).Replace("`r`n", "`n"))
}

function ConvertTo-VmBatchEvidenceTime {
  param(
    [AllowNull()]
    $Value
  )

  $format = "yyyy-MM-dd'T'HH:mm:ss'Z'"
  $culture = [System.Globalization.CultureInfo]::InvariantCulture
  # PowerShell 7 reads the time of a journal line back as a DateTime.
  if ($Value -is [datetime]) { return $Value.ToUniversalTime().ToString($format, $culture) }
  if (Test-VmBatchPattern -Value $Value -Pattern "[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]+)?Z") {
    return $Value.Substring(0, 19) + "Z"
  }
  return $null
}

# What the baseline of preparation step 7 says, or null where it says nothing.
function Get-VmBatchEvidenceEnvironment {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [object[]]$Events,
    [Parameter(Mandatory = $true)]
    $Plan,
    [Parameter(Mandatory = $true)]
    [string]$EnvironmentClass
  )

  $baseline = @($Events | Where-Object {
      $_.event -ceq "step-ended" -and $_.data.step -eq 7 -and $_.data.outcome -ceq "ok"
    }) | Select-Object -Last 1
  $record = if ($baseline) { $baseline.data.record } else { $null }

  $os = $null
  if (Test-VmBatchPattern -Value $record.os_build -Pattern "[0-9]+(\.[0-9]+){0,3}") {
    $os = [ordered]@{ family = "windows"; build = $record.os_build }
  }
  $scale = $null
  if (Test-VmBatchInteger -Value $record.display_scale_percent -Minimum 50 -Maximum 1000) {
    $scale = [long]$record.display_scale_percent
  }
  $schema = @($Events | Where-Object { $_.event -ceq "case-ended" -and $_.data.report_schema_version -eq 1 })
  return [ordered]@{
    class = $EnvironmentClass
    host = "vm"
    machine_ref = $Plan.MachineRef
    os = $os
    tools = [ordered]@{ compat_test = $(if ($schema.Count -ne 0) { "1" } else { $null }) }
    conditions = [ordered]@{
      target = $Plan.Target
      dpi_percent = $scale
      live_conversion = $(if ($record.live_conversion -is [bool]) { $record.live_conversion } else { $null })
      prediction = $(if ($record.prediction -is [bool]) { $record.prediction } else { $null })
    }
  }
}

function Get-VmBatchEvidenceObservation {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [Parameter(Mandatory = $true)]
    [string]$Unit,
    [AllowNull()]
    $Value,
    [AllowNull()]
    $Expected = $null
  )

  $expectation = if ($null -eq $Expected) { $null } else { [ordered]@{ op = "eq"; value = $Expected } }
  return [ordered]@{ name = $Name; unit = $Unit; value = $Value; expected = $expectation }
}

# The observations of one case-ended line. Only the names below are copied.
function Get-VmBatchEvidenceCaseObservation {
  param(
    [AllowNull()]
    $Data
  )

  $source = $Data.observations
  if ($null -eq $source) { return }
  if (Test-VmBatchInteger -Value $source.duration_ms) {
    Get-VmBatchEvidenceObservation -Name "duration" -Unit "milliseconds" -Value ([long]$source.duration_ms)
  }
  if (@(Get-VmBatchPropertyName -InputObject $source) -ccontains "actual_code_points") {
    $actual = if (Test-VmBatchInteger -Value $source.actual_code_points) { [long]$source.actual_code_points }
    $expected = if (Test-VmBatchInteger -Value $source.expected_code_points) { [long]$source.expected_code_points }
    Get-VmBatchEvidenceObservation -Name "actual_code_points" -Unit "count" -Value $actual -Expected $expected
  }
  if ($source.host_restarted -eq $true) {
    Get-VmBatchEvidenceObservation -Name "host_restarted" -Unit "flag" -Value $true
  }
}

# The cases and the evidence list of the shareable document (design 8.3). Each
# entry also gets its local part.
function Get-VmBatchEvidenceCase {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [object[]]$Events,
    [Parameter(Mandatory = $true)]
    $Plan
  )

  $formats = Get-VmBatchEvidenceFormat
  $states = Get-VmBatchCaseState -Events $Events -Plan $Plan
  $stopped = @($Events | Where-Object { $_.event -ceq "run-stopped-by-person" }).Count -ne 0
  $cases = New-Object System.Collections.ArrayList
  $evidence = New-Object System.Collections.ArrayList

  foreach ($case in $Plan.Cases) {
    $state = $states[$case.Id]
    $status = $state.Status
    $reason = $state.Reason
    if ($null -eq $status) {
      $status = "not_run"
      $reason = if ($state.Kind -ceq "human") {
        "human-check-required"
      } elseif ($stopped) {
        "run-interrupted"
      } else {
        "run-closed-before-case"
      }
    }

    # The line of the last attempt. A start without an end has none, and a later
    # blocked line is not an attempt.
    $line = $null
    if (-not $state.Open -and $state.Attempts -gt 0) {
      $line = @($Events | Where-Object {
          $_.event -ceq "case-ended" -and $_.data.case_id -ceq $case.Id -and $_.data.status -cne "blocked"
        }) | Select-Object -Last 1
    }

    $references = @()
    foreach ($artifact in @($line.data.artifacts | Where-Object { $null -ne $_ })) {
      $format = "other"
      $sha = $null
      if (Test-VmBatchListed -Value $artifact.format -List @($formats.Keys)) {
        $format = $artifact.format
        if ($formats[$format]) { $sha = $artifact.sha256 }
      }
      $id = "ev-$($evidence.Count + 1)"
      $references += $id
      [void]$evidence.Add([ordered]@{
          id = $id; format = $format; sha256 = $sha
          local = [ordered]@{ path = "$($case.Id)/attempt-$($line.data.attempt)/$($artifact.path)" }
        })
    }

    $observations = @()
    if ($line) { $observations = @(Get-VmBatchEvidenceCaseObservation -Data $line.data) }

    if ($state.Kind -ceq "diag" -and $status -ceq "completed") {
      $listed = @(Get-VmBatchDiagCheckId)
      foreach ($check in @($line.data.diag_checks)) {
        if (-not (Test-VmBatchListed -Value $check.id -List $listed)) {
          throw "A diagnostics check is not in the list."
        }
        $checkStatus = "unobservable"
        $checkReason = "diag-check-status-unknown"
        $flags = @()
        switch -CaseSensitive ([string]$check.status) {
          "ok" { $checkStatus = "pass"; $checkReason = $null }
          "error" { $checkStatus = "fail"; $checkReason = "diag-check-failed" }
          "warning" {
            $checkStatus = "recorded"
            $checkReason = $null
            $flags = @(Get-VmBatchEvidenceObservation -Name "warning" -Unit "flag" -Value $true)
          }
        }
        [void]$cases.Add([ordered]@{
            id = "diag.$($check.id)"; status = $checkStatus; reason = $checkReason; attempts = $state.Attempts
            observations = [object[]](@($observations) + @($flags)); evidence = [object[]]$references
          })
      }
      continue
    }

    if ($null -ne $reason) { $reason = ConvertTo-VmBatchReasonWord -Reason $reason }
    [void]$cases.Add([ordered]@{
        id = $case.Id; status = $status; reason = $reason; attempts = $state.Attempts
        observations = [object[]]$observations; evidence = [object[]]$references
      })
  }
  return [pscustomobject]@{ Cases = [object[]]$cases.ToArray(); Evidence = [object[]]$evidence.ToArray() }
}

# The local form of the evidence of one run.
function Get-VmBatchEvidenceDocument {
  param(
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    $Plan,
    [Parameter(Mandatory = $true)]
    [string]$EnvironmentClass
  )

  $events = $Journal.Events
  $closing = @($events | Where-Object { $_.event -ceq "run-closed" }) | Select-Object -Last 1
  $restore = @($events | Where-Object { @("restore-started", "restore-failed") -ccontains $_.event }) |
    Select-Object -Last 1
  $cleanup = if ($closing) {
    [string]$closing.data.cleanup
  } elseif ($restore.event -ceq "restore-failed") {
    "failed"
  } else {
    "not_done"
  }

  $artifacts = @([ordered]@{ role = "package"; sha256 = [string]$Journal.Header.zip_sha256 })
  $fixtures = @($Plan.Cases | Where-Object { $_.Fixture } | ForEach-Object { $_.Fixture.Sha256 } | Sort-Object -Unique)
  foreach ($fixture in $fixtures) { $artifacts += [ordered]@{ role = "fixture"; sha256 = $fixture } }

  $cases = Get-VmBatchEvidenceCase -Events $events -Plan $Plan
  return [ordered]@{
    schema_version = 1
    run_id = [string]$Journal.Header.run_id
    repo = "dolquis/azooKey-Desktop"
    issues = [object[]]@($Plan.Issues)
    requirements = [object[]]@($Plan.Requirements)
    source = [ordered]@{ commit = [string]$Journal.Header.commit; clean = $null; version = $null }
    artifacts = [object[]]$artifacts
    environment = Get-VmBatchEvidenceEnvironment -Events $events -Plan $Plan -EnvironmentClass $EnvironmentClass
    started_at = ConvertTo-VmBatchEvidenceTime -Value $events[0].time
    ended_at = ConvertTo-VmBatchEvidenceTime -Value $closing.time
    human_gate = [ordered]@{
      status = $(if (@($Plan.Gates).Count -ne 0) { "pending" } else { "not_required" })
      gates = [object[]]@($Plan.Gates)
    }
    cleanup = $cleanup
    cases = $cases.Cases
    evidence = $cases.Evidence
    local = [ordered]@{
      vm_id = [string]$Journal.Header.vm_id
      checkpoint_id = [string]$Journal.Header.checkpoint_id
    }
  }
}

# Gives a finished file the first free name of <Name>, <Name>-2, ... A move does
# not replace a file, and a file under its final name is always complete.
function Move-VmBatchEvidenceFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$PendingPath,
    [Parameter(Mandatory = $true)]
    [string]$Directory,
    [Parameter(Mandatory = $true)]
    [string]$Suffix
  )

  foreach ($number in 1..999) {
    $name = if ($number -eq 1) { "evidence$Suffix" } else { "evidence-$number$Suffix" }
    $path = Join-Path $Directory $name
    if (Test-Path -LiteralPath $path) { continue }
    try {
      [System.IO.File]::Move($PendingPath, $path)
      return $path
    } catch [System.IO.IOException] {
      if (-not (Test-Path -LiteralPath $path)) { throw }
    }
  }
  throw "No free file name is left."
}

# The identifiers that must not appear in the shareable form (design 8.4).
function Get-VmBatchEvidenceDenyTerm {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [Parameter(Mandatory = $true)]
    [string]$GuestUserName,
    [Parameter(Mandatory = $true)]
    $Header
  )

  $terms = @($VMName, $GuestUserName) + @($GuestUserName -split "[\\@]") + @(
    [string]$Header.vm_id, [string]$Header.checkpoint_id,
    [System.Environment]::MachineName, [System.Net.Dns]::GetHostName(), [System.Environment]::UserName)
  # The checker refuses an entry without a letter or a digit.
  return @($terms | Where-Object { $_ -match "[\p{L}\p{Nd}]" } | Sort-Object -Unique)
}

# Runs `share` of the pinned checker. The bytes that were hashed are the bytes
# that run: they are copied to a directory of their own first. Returns Ok and
# Message.
function Invoke-VmBatchEvidenceShare {
  param(
    [Parameter(Mandatory = $true)]
    [string]$CheckerPath,
    [Parameter(Mandatory = $true)]
    [string]$PythonPath,
    [Parameter(Mandatory = $true)]
    [string]$LocalPath,
    [Parameter(Mandatory = $true)]
    [string]$OutputPath,
    [Parameter(Mandatory = $true)]
    [string[]]$DenyTerm
  )

  $work = Join-Path ([System.IO.Path]::GetTempPath()) "vm-batch-evidence-$(Get-VmBatchRandomHex -ByteCount 8)"
  try {
    New-Item -ItemType Directory -Path (Join-Path $work "scripts"), (Join-Path $work "schemas/evidence") -Force |
      Out-Null
    # The checker lives in <root>/scripts and reads <root>/schemas/evidence.
    $checker = Get-VmBatchAbsolutePath -Path $CheckerPath
    $root = Split-Path -Parent (Split-Path -Parent $checker)
    $pin = Get-VmBatchEvidencePin
    foreach ($relative in @($pin.Keys)) {
      $source = if ($relative -ceq "scripts/evidence_contract.py") { $checker } else { Join-Path $root $relative }
      if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        return [pscustomobject]@{ Ok = $false; Message = "The checker or its schema was not found." }
      }
      $bytes = Get-VmBatchEvidenceLfByte -Path $source
      if ((Get-VmBatchSha256 -Bytes $bytes) -cne $pin[$relative]) {
        return [pscustomobject]@{
          Ok = $false; Message = "The checker or its schema is not the pinned one, so nothing was shared."
        }
      }
      [System.IO.File]::WriteAllBytes((Join-Path $work $relative), $bytes)
    }

    $deny = Join-Path $work "deny.txt"
    [System.IO.File]::WriteAllLines($deny, $DenyTerm, (New-Object System.Text.UTF8Encoding($false)))
    $output = @()
    $exit = -1
    # Windows PowerShell 5.1 turns a redirected stderr line into an error.
    $previous = $ErrorActionPreference
    try {
      $ErrorActionPreference = "Continue"
      $output = @(& $PythonPath -I (Join-Path $work "scripts/evidence_contract.py") share $LocalPath $OutputPath `
          --deny-file $deny 2>$null)
      $exit = $LASTEXITCODE
    } catch {
      return [pscustomobject]@{ Ok = $false; Message = "Python could not be started." }
    } finally {
      $ErrorActionPreference = $previous
    }
    if ($exit -ne 0) {
      # Only the "rule position" lines are passed on; they carry no value.
      $findings = @($output | Where-Object { $_ -cmatch "\A[a-z_]+ /[A-Za-z0-9_<>/]*\z" })
      return [pscustomobject]@{
        Ok = $false; Message = (@("The checker refused the shareable form (exit $exit).") + $findings) -join " "
      }
    }
    return [pscustomobject]@{ Ok = $true; Message = "" }
  } finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue }
  }
}

# Writes the local form into ResultsDirectory, and the shareable form when
# CheckerPath is given. Returns Ok, Message (safe to record: it never holds a
# path or an exception text), LocalPath, and SharedPath.
function Export-VmBatchEvidenceFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [string]$ResultsDirectory,
    [string]$CheckerPath = "",
    [string]$VMName = "",
    [string]$GuestUserName = "",
    [string]$PythonPath = "python",
    # The run and VM that the caller asked for; the journal must belong to them.
    [string]$RunId = "",
    [string]$VMId = "",
    # A dry run on synthetic inputs says so; a real run is preliminary (design 8.3).
    [ValidateSet("preliminary", "synthetic")]
    [string]$EnvironmentClass = "preliminary"
  )

  function Get-ExportResult {
    param([bool]$Ok, [string]$Message, [string]$Local = "", [string]$Shared = "")
    return [pscustomobject]@{ Ok = $Ok; Message = $Message; LocalPath = $Local; SharedPath = $Shared }
  }

  if ($CheckerPath -and (-not $VMName.Trim() -or -not $GuestUserName.Trim())) {
    return Get-ExportResult -Ok $false -Message "Sharing needs the VM name and the credential user name for the deny list."
  }

  $localPath = ""
  $pending = @()
  try {
    $run = Get-VmBatchAbsolutePath -Path $RunDirectory
    $journal = Read-VmBatchJournal -RunDirectory $run
    if (-not $journal.Decidable) { return Get-ExportResult -Ok $false -Message "The journal of the run cannot be judged." }
    if ($RunId -or $VMId) {
      $owner = Test-VmBatchJournalOwner -Journal $journal -RunId $RunId -VMId $VMId
      if ($owner) { return Get-ExportResult -Ok $false -Message "Nothing was written: $($owner.Message)." }
    }
    $plan = Read-VmBatchPlan -Path (Join-Path $run "plan.json")
    if ($plan.Sha256 -cne $journal.Header.plan_sha256) {
      return Get-ExportResult -Ok $false -Message "The copy of the plan is not the one the run started with."
    }

    $document = Get-VmBatchEvidenceDocument -Journal $journal -Plan $plan -EnvironmentClass $EnvironmentClass
    $results = Get-VmBatchAbsolutePath -Path $ResultsDirectory
    New-Item -ItemType Directory -Path $results -Force | Out-Null

    $pendingLocal = Join-Path $results "evidence.local.$(Get-VmBatchRandomHex -ByteCount 4).pending"
    $pending += $pendingLocal
    $json = (ConvertTo-Json -InputObject $document -Depth 10) + "`n"
    Write-VmBatchDurableFile -Path $pendingLocal -Mode ([System.IO.FileMode]::CreateNew) `
      -Bytes ([System.Text.Encoding]::UTF8.GetBytes($json))
    $localPath = Move-VmBatchEvidenceFile -PendingPath $pendingLocal -Directory $results -Suffix ".local.json"

    if (-not $CheckerPath) {
      Write-Warning "The evidence JSON is local only and unchecked; do not share it."
      return Get-ExportResult -Ok $true -Message "" -Local $localPath
    }
    if (-not $journal.Closed) {
      return Get-ExportResult -Ok $false -Message "The run is not closed, so only the local form was written." -Local $localPath
    }

    # The checker writes to a name of our own, so that a process that dies while it
    # writes leaves no broken file under the final name.
    $pendingShared = Join-Path $results "evidence.$(Get-VmBatchRandomHex -ByteCount 4).pending"
    $pending += $pendingShared
    $share = Invoke-VmBatchEvidenceShare -CheckerPath $CheckerPath -PythonPath $PythonPath -LocalPath $localPath `
      -OutputPath $pendingShared -DenyTerm (Get-VmBatchEvidenceDenyTerm -VMName $VMName `
        -GuestUserName $GuestUserName -Header $journal.Header)
    if (-not $share.Ok) { return Get-ExportResult -Ok $false -Message $share.Message -Local $localPath }
    # The checker does not flush, and the name must not outlive its content.
    $stream = [System.IO.File]::Open($pendingShared, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite)
    try { $stream.Flush($true) } finally { $stream.Dispose() }
    $sharedPath = Move-VmBatchEvidenceFile -PendingPath $pendingShared -Directory $results -Suffix ".json"
    return Get-ExportResult -Ok $true -Message "" -Local $localPath -Shared $sharedPath
  } catch {
    # The text of an exception can hold a path or an input, so it is not passed on.
    return Get-ExportResult -Ok $false -Message "It failed with $($_.Exception.GetType().Name)." -Local $localPath
  } finally {
    foreach ($file in $pending) {
      if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue }
    }
  }
}
