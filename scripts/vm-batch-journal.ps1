#requires -Version 5.1
<#
.SYNOPSIS
  The run journal of the VM batch runner and its reading rules
  (docs/vm-batch-runner-design.md 7.1 and 7.2).

.DESCRIPTION
  A run directory holds plan.json and journal-0001.jsonl, journal-0002.jsonl, ...
  Each line is flushed to disk before the caller goes on, so a missing line means
  that the step it describes did not start or left no result. A half-written line
  stays as it is: appending later always starts a new file.

  The caller supplies the run directory; where it lives is the business of the
  lock and active-run layer (design 5).
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-plan.ps1")

# Every event and its required data keys. An event that is not listed makes the
# journal undecidable (design 7.2), so a later stage adds its events here.
function Get-VmBatchJournalEventField {
  return @{
    "run-started" = @("run_id", "vm_id", "checkpoint_id", "checkpoint_ids_at_start",
      "zip_sha256", "commit", "plan_sha256", "stamp_nonce")
    "journal-continued" = @("previous_lines", "previous_sha256")
    "stamp-placed" = @()
    "step-started" = @("step")
    "step-ended" = @("step", "outcome")
    "run-resumed" = @()
    "input-method-reactivated" = @()
    "case-started" = @("case_id", "attempt")
    "case-ended" = @("case_id", "attempt", "status", "reason")
    "case-not-started" = @("case_id", "status", "reason")
    "checkpoints-added" = @("checkpoint_ids")
    "host-baseline-changed" = @("host_process_id", "host_started_ticks")
    "run-stopped-by-person" = @()
    "foreign-operation" = @()
    "evidence-failed" = @("detail")
    "awaiting-human" = @()
    "restore-started" = @()
    "restore-failed" = @()
    "run-closed" = @("ending", "cleanup")
  }
}

# A path below a directory the runner owns. Guest file names reach the record, so
# parent segments, drive letters, streams, and rooted paths are refused.
function Test-VmBatchRelativePath {
  param(
    [AllowNull()]
    $Path
  )

  if (-not (Test-VmBatchPattern -Value $Path -Pattern "[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*")) {
    return $false
  }
  return @($Path -split "/" | Where-Object { $_ -match "\A\.+\z" -or $_.EndsWith(".") }).Count -eq 0
}

# Returns why a line's data cannot be used, or nothing.
function Test-VmBatchJournalData {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Name,
    # A line without data must be judged, not refused by parameter binding.
    [AllowNull()]
    $Data
  )

  if ($Data -isnot [System.Management.Automation.PSCustomObject]) { return "data is not an object" }
  $names = @(Get-VmBatchPropertyName -InputObject $Data)
  foreach ($key in (Get-VmBatchJournalEventField)[$Name]) {
    if (-not (Test-VmBatchListed -Value $key -List $names)) { return "'$key' is missing" }
  }

  $guid = "[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}"
  $sha = "[0-9a-f]{64}"
  $rules = @{
    run_id = "vm-[0-9]{8}-[0-9a-f]{8}"
    vm_id = $guid
    checkpoint_id = $guid
    zip_sha256 = $sha
    plan_sha256 = $sha
    previous_sha256 = $sha
    commit = "[0-9a-f]{40}"
    stamp_nonce = "[0-9a-f]{32}"
    case_id = "[A-Za-z][A-Za-z0-9._-]{0,63}"
    ending = "restored|restored_externally"
    cleanup = "done|unknown"
    outcome = "ok|failed|skipped"
  }
  foreach ($key in $rules.Keys) {
    if ($names -ccontains $key -and -not (Test-VmBatchPattern -Value $Data.$key -Pattern $rules[$key])) {
      return "'$key' is not valid"
    }
  }
  foreach ($key in "checkpoint_ids_at_start", "checkpoint_ids") {
    if ($names -ccontains $key -and -not (Test-VmBatchStringArray -Value $Data.$key -Pattern $guid)) {
      return "'$key' is not valid"
    }
  }
  $ranges = @{
    previous_lines = @(1, [long]::MaxValue); attempt = @(1, 1000000); step = @(1, 7)
    host_process_id = @(1, [int]::MaxValue); host_started_ticks = @(1, [long]::MaxValue)
    target_processes = @(0, 100000)
  }
  foreach ($key in $ranges.Keys) {
    if ($names -ccontains $key -and
        -not (Test-VmBatchInteger -Value $Data.$key -Minimum $ranges[$key][0] -Maximum $ranges[$key][1])) {
      return "'$key' is not valid"
    }
  }

  if ($Name -eq "case-ended" -or $Name -eq "case-not-started") {
    $statuses = if ($Name -eq "case-ended") {
      "pass|fail|unobservable|blocked|error|timeout|interrupted|completed"
    } else {
      "blocked|not_run"
    }
    if (-not (Test-VmBatchPattern -Value $Data.status -Pattern $statuses)) { return "'status' is not valid" }
    if ($null -eq $Data.reason) {
      if ($Data.status -cne "pass" -and $Data.status -cne "completed") { return "'reason' is required" }
    } elseif (-not (Test-VmBatchListed -Value $Data.reason -List @(Get-VmBatchReasonWord))) {
      return "'reason' is not a listed word"
    }
    # The only blocked result of a case that was started.
    if ($Name -eq "case-ended" -and $Data.status -ceq "blocked" -and $Data.reason -cne "baseline-case-excluded") {
      return "'status' and 'reason' do not agree"
    }
  }
  if ($names -ccontains "artifacts") {
    foreach ($artifact in @($Data.artifacts)) {
      if (-not (Test-VmBatchRelativePath -Path $artifact.path) -or
          -not (Test-VmBatchPattern -Value $artifact.format -Pattern "[a-z][a-z0-9_.-]{0,47}") -or
          -not (Test-VmBatchPattern -Value $artifact.sha256 -Pattern $sha)) {
        return "'artifacts' is not valid"
      }
    }
  }
}

function Write-VmBatchDurableFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path,
    [Parameter(Mandatory = $true)]
    [byte[]]$Bytes,
    [Parameter(Mandatory = $true)]
    [System.IO.FileMode]$Mode
  )

  $stream = New-Object System.IO.FileStream(
    $Path, $Mode, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read)
  try {
    if ($Mode -eq [System.IO.FileMode]::Open) {
      [void]$stream.Seek(0, [System.IO.SeekOrigin]::End)
    }
    $stream.Write($Bytes, 0, $Bytes.Length)
    $stream.Flush($true)
  } finally {
    $stream.Dispose()
  }
}

function ConvertTo-VmBatchJournalLine {
  param(
    [Parameter(Mandatory = $true)]
    [long]$Sequence,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [System.Collections.IDictionary]$Data = @{}
  )

  if (-not (Get-VmBatchJournalEventField).ContainsKey($Name)) {
    throw "Unknown journal event: $Name"
  }
  $record = [ordered]@{
    v = 1
    seq = $Sequence
    time = [DateTime]::UtcNow.ToString(
      "yyyy-MM-dd'T'HH:mm:ss.fff'Z'", [System.Globalization.CultureInfo]::InvariantCulture)
    event = $Name
    data = $Data
  }
  $line = ConvertTo-Json -InputObject $record -Depth 8 -Compress
  # Never write a line that the reader would reject.
  $problem = Test-VmBatchJournalData -Name $Name -Data ($line | ConvertFrom-Json).data
  if ($problem) {
    throw "Journal event '$Name' was not written: $problem."
  }
  return $line
}

function Initialize-VmBatchJournalFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [int]$Number,
    [Parameter(Mandatory = $true)]
    [long]$Sequence,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [Parameter(Mandatory = $true)]
    [System.Collections.IDictionary]$Data
  )

  $path = Join-Path $RunDirectory ("journal-{0:D4}.jsonl" -f $Number)
  $line = ConvertTo-VmBatchJournalLine -Sequence $Sequence -Name $Name -Data $Data
  # A journal file without its first line would make the whole journal
  # undecidable, so the file gets its name only after the line is on disk. A name
  # that does not end in .jsonl is not read.
  $pending = "$path.$(Get-VmBatchRandomHex -ByteCount 4).pending"
  try {
    Write-VmBatchDurableFile -Path $pending -Mode ([System.IO.FileMode]::CreateNew) `
      -Bytes ([System.Text.Encoding]::UTF8.GetBytes($line + "`n"))
    # Fails when the journal file already exists.
    [System.IO.File]::Move($pending, $path)
  } finally {
    # A file that cannot be removed is harmless, and the first failure is the one to report.
    if (Test-Path -LiteralPath $pending) { Remove-Item -LiteralPath $pending -Force -ErrorAction SilentlyContinue }
  }
  return [pscustomobject]@{ Path = $path; NextSequence = $Sequence + 1; Broken = $false }
}

# Creates the run directory with the copy of the plan and the header line.
function Initialize-VmBatchJournal {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [byte[]]$PlanBytes,
    [Parameter(Mandatory = $true)]
    [System.Collections.IDictionary]$Header
  )

  if (Test-Path -LiteralPath $RunDirectory) {
    throw "The run directory already exists: $RunDirectory"
  }
  # A header that would be refused stops the run before anything is created.
  ConvertTo-VmBatchJournalLine -Sequence 1 -Name "run-started" -Data $Header | Out-Null
  New-Item -ItemType Directory -Path $RunDirectory | Out-Null
  Write-VmBatchDurableFile -Path (Join-Path $RunDirectory "plan.json") -Bytes $PlanBytes `
    -Mode ([System.IO.FileMode]::CreateNew)
  return Initialize-VmBatchJournalFile -RunDirectory $RunDirectory -Number 1 -Sequence 1 `
    -Name "run-started" -Data $Header
}

# Appending after a restart goes into a new file that pins the previous one.
function Add-VmBatchJournalFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    $Journal
  )

  if (-not $Journal.Decidable) {
    throw "Nothing is appended to a journal that cannot be judged."
  }
  $previous = $Journal.Files[$Journal.Files.Count - 1]
  return Initialize-VmBatchJournalFile -RunDirectory $RunDirectory -Number ($previous.Number + 1) `
    -Sequence $Journal.NextSequence -Name "journal-continued" `
    -Data @{ previous_lines = $previous.LineCount; previous_sha256 = $previous.Sha256 }
}

# Appends one line and returns its sequence number. After a failed write the line
# may be partial, so the same writer is never used again.
function Write-VmBatchJournalEvent {
  param(
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    [string]$Name,
    [System.Collections.IDictionary]$Data = @{}
  )

  if ($Writer.Broken) {
    throw "An earlier write to the journal failed; no more lines are appended to it."
  }
  $sequence = $Writer.NextSequence
  $line = ConvertTo-VmBatchJournalLine -Sequence $sequence -Name $Name -Data $Data
  try {
    Write-VmBatchDurableFile -Path $Writer.Path -Mode ([System.IO.FileMode]::Open) `
      -Bytes ([System.Text.Encoding]::UTF8.GetBytes($line + "`n"))
  } catch {
    $Writer.Broken = $true
    throw
  }
  $Writer.NextSequence = $sequence + 1
  return $sequence
}

function ConvertFrom-VmBatchJournalLine {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [byte[]]$Bytes
  )

  try {
    $text = (New-Object System.Text.UTF8Encoding($false, $true)).GetString($Bytes)
    if (-not ($text.StartsWith("{") -and $text.EndsWith("}"))) { return $null }
    return $text | ConvertFrom-Json
  } catch {
    return $null
  }
}

# Opens a journal file for reading while it may be appended to. A reader that
# shares only reading would refuse the writer, and a failed append ends a run.
function Open-VmBatchJournalReader {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  return New-Object System.IO.FileStream(
    $Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
}

# Splits a journal file into its complete lines and notes a half-written tail: a
# last line without a newline, or a last line that is not JSON.
function Read-VmBatchJournalFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  $stream = Open-VmBatchJournalReader -Path $Path
  try {
    $copy = New-Object System.IO.MemoryStream
    $stream.CopyTo($copy)
    $bytes = $copy.ToArray()
  } finally {
    $stream.Dispose()
  }
  $segments = @()
  $start = 0
  for ($index = 0; $index -lt $bytes.Length; $index++) {
    if ($bytes[$index] -eq 10) {
      $length = $index - $start
      $segment = New-Object byte[] $length
      [Array]::Copy($bytes, $start, $segment, 0, $length)
      $segments += [pscustomobject]@{ Bytes = $segment; Terminated = $true }
      $start = $index + 1
    }
  }
  if ($start -lt $bytes.Length) {
    $segments += [pscustomobject]@{ Bytes = [byte[]]@(); Terminated = $false }
  }

  $records = @()
  $unreadableInside = $false
  $partialTail = $false
  for ($index = 0; $index -lt $segments.Count; $index++) {
    $record = $null
    if ($segments[$index].Terminated) {
      $record = ConvertFrom-VmBatchJournalLine -Bytes $segments[$index].Bytes
    }
    if ($null -ne $record) {
      $records += $record
    } elseif ($index -eq $segments.Count - 1) {
      $partialTail = $true
    } else {
      $unreadableInside = $true
    }
  }
  return [pscustomobject]@{
    Path = $Path
    Records = $records
    LineCount = $records.Count
    HeaderReadable = $segments.Count -ne 0 -and $segments[0].Terminated -and
      $null -ne (ConvertFrom-VmBatchJournalLine -Bytes $segments[0].Bytes)
    UnreadableInside = $unreadableInside
    PartialTail = $partialTail
    Sha256 = Get-VmBatchSha256 -Bytes $bytes
    Number = 0
  }
}

# The order of events that this runner can produce. Anything else would let a
# damaged journal hand a result to a case that was never started.
function Test-VmBatchJournalOrder {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [object[]]$Events
  )

  $started = @{}
  $open = $null
  $closed = $false
  foreach ($entry in $Events) {
    if ($closed -and $entry.event -cne "journal-continued") { return "a line follows run-closed" }
    switch -CaseSensitive ($entry.event) {
      "case-started" {
        if ($null -ne $open) { return "a case starts while another has no end" }
        $id = $entry.data.case_id
        $started[$id] = 1 + [int]$started[$id]
        if ($entry.data.attempt -ne $started[$id]) { return "the attempt numbers are not consecutive" }
        $open = $entry.data
      }
      "case-ended" {
        if ($null -eq $open -or $open.case_id -cne $entry.data.case_id -or
            $open.attempt -ne $entry.data.attempt) {
          return "a case ends without a matching start"
        }
        $open = $null
      }
      "run-closed" { $closed = $true }
    }
  }
}

# Judges a journal by the table of design 7.2: the violation of the lowest row
# wins, and only rows 4 and 5 are decidable.
function Read-VmBatchJournal {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory
  )

  $violations = @()
  $files = @()
  if (Test-Path -LiteralPath $RunDirectory -PathType Container) {
    $files = @(Get-ChildItem -LiteralPath $RunDirectory -File |
        Where-Object { $_.Name -match "\Ajournal-[0-9]{4}\.jsonl\z" } |
        Sort-Object Name)
  }
  if ($files.Count -eq 0) {
    $violations += @{ Row = 1; Message = "there is no journal file" }
  }

  $read = @()
  $events = @()
  $partialTail = $false
  $expected = 1
  $previous = $null
  for ($index = 0; $index -lt $files.Count; $index++) {
    $number = [int]$files[$index].Name.Substring(8, 4)
    if ($number -ne $index + 1) {
      $violations += @{ Row = 1; Message = "a journal file number is missing" }
    }
    $file = Read-VmBatchJournalFile -Path $files[$index].FullName
    $file.Number = $number
    $read += $file
    if (-not $file.HeaderReadable) {
      $violations += @{ Row = 1; Message = "the first line of $($files[$index].Name) cannot be read" }
    }
    if ($file.UnreadableInside) {
      $violations += @{ Row = 2; Message = "a line before the last one cannot be read" }
    }
    if ($file.PartialTail) { $partialTail = $true }

    for ($line = 0; $line -lt $file.Records.Count; $line++) {
      $record = $file.Records[$line]
      if (-not (Test-VmBatchInteger -Value $record.seq -Minimum 1) -or $record.seq -ne $expected) {
        $violations += @{ Row = 2; Message = "a sequence number is missing or repeated" }
      }
      $expected++
      if (-not (Test-VmBatchInteger -Value $record.v -Minimum 1 -Maximum 1) -or
          -not (Test-VmBatchListed -Value $record.event -List @((Get-VmBatchJournalEventField).Keys))) {
        $violations += @{ Row = 3; Message = "an unknown version or event name" }
        continue
      }
      $problem = Test-VmBatchJournalData -Name $record.event -Data $record.data
      if ($problem) {
        $violations += @{ Row = 2; Message = "the data of a '$($record.event)' line: $problem" }
        continue
      }
      $header = if ($index -eq 0) { "run-started" } else { "journal-continued" }
      if (($line -eq 0 -and $record.event -cne $header) -or
          ($line -ne 0 -and ($record.event -ceq "run-started" -or $record.event -ceq "journal-continued"))) {
        $violations += @{ Row = 2; Message = "a header line is missing or misplaced" }
      }
      if ($line -eq 0 -and $index -ne 0 -and $record.event -ceq "journal-continued" -and
          ($record.data.previous_lines -ne $previous.LineCount -or
          $record.data.previous_sha256 -cne $previous.Sha256)) {
        $violations += @{ Row = 2; Message = "a previous file does not match its line count and SHA-256" }
      }
      $events += $record
    }
    $previous = $file
  }
  if ($violations.Count -eq 0) {
    $problem = Test-VmBatchJournalOrder -Events $events
    if ($problem) { $violations += @{ Row = 2; Message = $problem } }
  }

  $first = @($violations | Sort-Object { $_.Row })[0]
  $decidable = $null -eq $first
  return [pscustomobject][ordered]@{
    Decidable = $decidable
    Row = if (-not $decidable) { $first.Row } elseif ($partialTail) { 4 } else { 5 }
    Problem = if ($decidable) { "" } else { $first.Message }
    # A journal that cannot be judged hands out no events.
    Events = @(if ($decidable) { $events })
    Header = if ($decidable) { $events[0].data } else { $null }
    Closed = $decidable -and @($events | Where-Object { $_.event -ceq "run-closed" }).Count -ne 0
    Files = $read
    NextSequence = $expected
  }
}

# Judges the content of active-run.json by the second table of design 7.2. The
# caller reads the file and observes the guest; writing the file belongs to the
# lock layer (design 5).
function Get-VmBatchActiveRunVerdict {
  param(
    [AllowNull()]
    [AllowEmptyString()]
    $Text,
    [Parameter(Mandatory = $true)]
    [ValidateSet("present", "absent", "unknown")]
    [string]$GuestStamp,
    [Parameter(Mandatory = $true)]
    [bool]$UsesGuestCredential,
    [Parameter(Mandatory = $true)]
    [string]$RunsRoot
  )

  function Get-Verdict {
    param([string]$Kind, $Record = $null)
    return [pscustomobject]@{ Kind = $Kind; Record = $Record }
  }

  # $null means the file does not exist; an empty file is damaged, not missing.
  if ($null -eq $Text) {
    if ($GuestStamp -eq "present") { return Get-Verdict -Kind "records-lost" }
    if ($GuestStamp -eq "unknown" -and $UsesGuestCredential) { return Get-Verdict -Kind "cannot-verify-stamp" }
    return Get-Verdict -Kind "none"
  }

  $record = $null
  try {
    if (([string]$Text).Trim().StartsWith("{")) { $record = $Text | ConvertFrom-Json }
  } catch {
    $record = $null
  }
  # The record keeps the absolute path that the start resolved.
  $root = Get-VmBatchAbsolutePath -Path $RunsRoot
  $guid = "[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}"
  if ($record -isnot [System.Management.Automation.PSCustomObject] -or
      -not (Test-VmBatchRunId -RunId $record.run_id) -or
      -not (Test-VmBatchPattern -Value $record.stage -Pattern "running|awaiting_human|restoring") -or
      -not (Test-VmBatchPattern -Value $record.checkpoint_id -Pattern $guid) -or
      -not (Test-VmBatchStringArray -Value $record.checkpoint_ids_at_start -Pattern $guid) -or
      $record.run_directory -isnot [string] -or
      # The stored path is compared, never followed.
      -not [string]::Equals($record.run_directory, (Join-Path $root $record.run_id),
        [System.StringComparison]::OrdinalIgnoreCase)) {
    return Get-Verdict -Kind "unreadable"
  }

  # A journal that cannot be read now does not free the VM, and must not keep it
  # from being restored.
  try {
    $journal = Read-VmBatchJournal -RunDirectory (Join-Path $root $record.run_id)
  } catch {
    return Get-Verdict -Kind "occupied" -Record $record
  }
  if ($journal.Closed) { return Get-Verdict -Kind "stale-closed" -Record $record }
  return Get-Verdict -Kind "occupied" -Record $record
}
