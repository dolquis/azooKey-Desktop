#requires -Version 5.1
<#
.SYNOPSIS
  The lock and the record of an unfinished run for one verification VM
  (docs/vm-batch-runner-design.md 5, 6, and 7.2), shared by
  vm-verify-session.ps1 and the VM batch runner. Nothing runs on its own.

.DESCRIPTION
  Everything is kept under %ProgramData%\azookey-vm-verify\<VM ID>, so that a
  worktree can be removed without losing track of who holds the VM.

  Keep this file ASCII-only, for Windows PowerShell 5.1.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-judge.ps1")
. (Join-Path $PSScriptRoot "vm-batch-host.ps1")
. (Join-Path $PSScriptRoot "vm-verify-guest.ps1")

# ---------------------------------------------------------------------------
# The VM that a person named (design 3.1)
# ---------------------------------------------------------------------------

# The one VM of that name, whose ID must be VMId when it is given. Wildcard
# characters are refused, because Hyper-V cmdlets would expand them.
function Get-VmBatchNamedVM {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMName,
    [string]$VMId = ""
  )

  if (-not (Test-VmBatchVMName -VMName $VMName)) { throw "The VM name must not contain wildcard characters." }
  $found = @(Get-VmVerifySessionVM -VMName $VMName)
  if ($found.Count -ne 1) { throw "$($found.Count) VMs are named '$VMName', so none is operated on." }
  $id = [string]$found[0].Id
  if (-not (Test-VmBatchGuid -Value $id)) { throw "The ID of the VM '$VMName' could not be read." }
  if ($VMId -and $id -ne $VMId) { throw "The VM '$VMName' has the ID $id, not $VMId." }
  return $found[0]
}

# ---------------------------------------------------------------------------
# Directories and the lock (design 5.1)
# ---------------------------------------------------------------------------

function Get-VmBatchStateRoot {
  if (-not $env:ProgramData) { throw "%ProgramData% is not set, so the lock cannot be placed." }
  return Join-Path $env:ProgramData "azookey-vm-verify"
}

# The VM ID names a directory, so only a GUID is accepted.
function Get-VmBatchVMStateDirectory {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  if (-not (Test-VmBatchGuid -Value $VMId)) { throw "The VM ID is not a GUID." }
  return Join-Path (Get-VmBatchStateRoot) $VMId.ToLowerInvariant()
}

function Get-VmBatchRunsRoot {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  return Join-Path (Get-VmBatchVMStateDirectory -VMId $VMId) "runs"
}

function Get-VmBatchActiveRunPath {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  return Join-Path (Get-VmBatchVMStateDirectory -VMId $VMId) "active-run.json"
}

# Returns Acquired, Stream, and Message. The file is held open without any
# sharing, so the OS releases it when the process ends, however it ends. Only a
# sharing violation means that another process holds it; any other failure is not
# taken as free either (design 5.1).
function Enter-VmBatchLock {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  $busy = $false
  try {
    $directory = Get-VmBatchVMStateDirectory -VMId $VMId
    [System.IO.Directory]::CreateDirectory($directory) | Out-Null
    $stream = New-Object System.IO.FileStream(
      (Join-Path $directory "session.lock"), [System.IO.FileMode]::OpenOrCreate,
      [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    return [pscustomobject]@{ Acquired = $true; Stream = $stream; Message = "" }
  } catch {
    $cause = $_.Exception
    while ($cause.InnerException) { $cause = $cause.InnerException }
    $busy = $cause -is [System.IO.IOException] -and ($cause.HResult -band 0xFFFF) -eq 32
    $reason = $cause.Message
  }

  if ($busy) {
    $holder = ""
    try {
      $record = (Read-VmBatchActiveRunText -VMId $VMId) | ConvertFrom-Json
      if (Test-VmBatchRunId -RunId $record.run_id) { $holder = " The unfinished run is $($record.run_id)." }
    } catch {
      $holder = ""
    }
    $message = ("Another process is operating on this VM, so nothing was done.$holder " +
      "To restore in a hurry, stop that process first.")
  } else {
    $message = ("The lock of this VM cannot be taken, so it is not treated as free: $reason " +
      "If an earlier operation ran in an elevated shell, run this one with the same rights. " +
      "A VM can still be returned to the checkpoint of its run in Hyper-V Manager.")
  }
  return [pscustomobject]@{ Acquired = $false; Stream = $null; Message = $message }
}

function Exit-VmBatchLock {
  param(
    [AllowNull()]
    $Lock
  )

  if ($Lock -and $Lock.Stream) { $Lock.Stream.Dispose() }
}

# ---------------------------------------------------------------------------
# The record of an unfinished run (design 5.2)
# ---------------------------------------------------------------------------

# $null means that there is no record. A record that cannot be read is an error:
# it must not be taken as none.
function Read-VmBatchActiveRunText {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId
  )

  $path = Get-VmBatchActiveRunPath -VMId $VMId
  try {
    return [string][System.IO.File]::ReadAllText($path)
  } catch {
    $cause = $_.Exception
    while ($cause.InnerException) { $cause = $cause.InnerException }
    if ($cause -is [System.IO.FileNotFoundException] -or $cause -is [System.IO.DirectoryNotFoundException]) {
      return $null
    }
    throw
  }
}

# Replaces the record as a whole, so that a stop leaves the old or the new one.
function Save-VmBatchActiveRunContent {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path,
    [Parameter(Mandatory = $true)]
    $Record
  )

  $json = ConvertTo-Json -InputObject $Record -Depth 4 -Compress
  $pending = "$Path.$(Get-VmBatchRandomHex -ByteCount 4).pending"
  try {
    Write-VmBatchDurableFile -Path $pending -Mode ([System.IO.FileMode]::CreateNew) `
      -Bytes ([System.Text.Encoding]::UTF8.GetBytes($json))
    if (Test-Path -LiteralPath $Path) {
      [System.IO.File]::Replace($pending, $Path, [NullString]::Value)
    } else {
      [System.IO.File]::Move($pending, $Path)
    }
  } finally {
    if (Test-Path -LiteralPath $pending) { Remove-Item -LiteralPath $pending -Force -ErrorAction SilentlyContinue }
  }
}

# The parsed record, or $null when there is none or it cannot be read as one.
# Throws when it belongs to another run than the caller names.
function Get-VmBatchOwnActiveRun {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId
  )

  $verdict = Get-VmBatchActiveRunVerdict -Text (Read-VmBatchActiveRunText -VMId $VMId) -GuestStamp "unknown" `
    -UsesGuestCredential $false -RunsRoot (Get-VmBatchRunsRoot -VMId $VMId)
  if (-not $verdict.Record) { return $null }
  if ($verdict.Record.run_id -cne $RunId) {
    throw "The unfinished run on this VM is $($verdict.Record.run_id), not $RunId."
  }
  return $verdict.Record
}

function Write-VmBatchActiveRun {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [ValidateSet("running", "awaiting_human", "restoring")]
    [string]$Stage,
    [Parameter(Mandatory = $true)]
    [string]$CheckpointId,
    [Parameter(Mandatory = $true)]
    [string[]]$CheckpointIdsAtStart,
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory
  )

  # A record that points elsewhere would read as damaged, so it is not written.
  $expected = Join-Path (Get-VmBatchAbsolutePath -Path (Get-VmBatchRunsRoot -VMId $VMId)) $RunId
  if (-not [string]::Equals($RunDirectory, $expected, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "The journal of a run must be under $expected."
  }
  $path = Get-VmBatchActiveRunPath -VMId $VMId
  if (Test-Path -LiteralPath $path) { throw "This VM already has a record of an unfinished run." }
  Save-VmBatchActiveRunContent -Path $path -Record ([ordered]@{
      run_id = $RunId
      stage = $Stage
      checkpoint_id = $CheckpointId
      checkpoint_ids_at_start = [string[]]$CheckpointIdsAtStart
      run_directory = $RunDirectory
    })
}

# Neither this nor Clear-VmBatchActiveRun changes a record that cannot be read
# (design 6.2 and 7.2).
function Write-VmBatchActiveRunStage {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [ValidateSet("running", "awaiting_human", "restoring")]
    [string]$Stage
  )

  $record = Get-VmBatchOwnActiveRun -VMId $VMId -RunId $RunId
  if (-not $record) {
    if ($null -eq (Read-VmBatchActiveRunText -VMId $VMId)) { throw "There is no record of run $RunId to update." }
    return
  }
  $record.stage = $Stage
  Save-VmBatchActiveRunContent -Path (Get-VmBatchActiveRunPath -VMId $VMId) -Record $record
}

function Clear-VmBatchActiveRun {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId
  )

  if (Get-VmBatchOwnActiveRun -VMId $VMId -RunId $RunId) {
    Remove-Item -LiteralPath (Get-VmBatchActiveRunPath -VMId $VMId) -Force
  }
}

# ---------------------------------------------------------------------------
# Read-only checks in the guest (design 5.3 and 5.5)
# ---------------------------------------------------------------------------

# Returns State (present, absent, or unknown), Stamp (RunId, Nonce, Serial, or
# $null when it cannot be read as a stamp), and Message.
function Get-VmBatchSessionStamp {
  param(
    [Parameter(Mandatory = $true)]
    $Session
  )

  function Get-StampResult {
    param([string]$State, $Stamp = $null, [string]$Message = "")
    return [pscustomobject]@{ State = $State; Stamp = $Stamp; Message = $Message }
  }

  try {
    $answer = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmVerifyGuestBatchStamp"
  } catch {
    return Get-StampResult -State "unknown" -Message $_.Exception.Message
  }
  if (Test-VmBatchListed -Value $answer.State -List @("absent")) { return Get-StampResult -State "absent" }
  if (-not (Test-VmBatchListed -Value $answer.State -List @("present"))) {
    return Get-StampResult -State "unknown" -Message "the guest gave no answer about the stamp"
  }

  $stamp = $null
  try {
    $data = ([string]$answer.Text).TrimStart([char]0xFEFF) | ConvertFrom-Json
    if ((Test-VmBatchRunId -RunId $data.run_id) -and
        (Test-VmBatchPattern -Value $data.nonce -Pattern "[0-9a-f]{32}") -and
        (Test-VmBatchInteger -Value $data.serial -Minimum 1)) {
      $stamp = [pscustomobject]@{ RunId = $data.run_id; Nonce = $data.nonce; Serial = [long]$data.serial }
    }
  } catch {
    $stamp = $null
  }
  return Get-StampResult -State "present" -Stamp $stamp
}

# Text from the guest, without control characters and cut, before it is shown.
function ConvertTo-VmBatchShownText {
  param(
    [AllowNull()]
    [AllowEmptyString()]
    [string]$Text,
    [int]$Limit = 200
  )

  $shown = $Text -replace "[\x00-\x1f\x7f]", " "
  return $shown.Substring(0, [Math]::Min($Limit, $shown.Length))
}

# Returns why the guest must not be changed or typed into, or an empty string
# (design 5.5). A guest that cannot be checked is not taken as clear.
function Get-VmBatchResidualRunProblem {
  param(
    [Parameter(Mandatory = $true)]
    $Session
  )

  try {
    $answer = Invoke-VmVerifySessionGuestStep -Session $Session -Name "Get-VmVerifyGuestResidualRun"
  } catch {
    return "It could not be checked whether an earlier run is left in the guest: $($_.Exception.Message)"
  }
  if ($answer.Completed -ne $true) {
    return "It could not be checked whether an earlier run is left in the guest."
  }
  # Names come from the guest, so control characters are removed before display.
  $found = @($answer.Found | Where-Object { $_ } | ForEach-Object { ConvertTo-VmBatchShownText -Text $_ })
  if ($found.Count -eq 0) { return "" }
  return ((@("An earlier run is left in the guest. Nothing was stopped. Wait for it to end or restore.") +
      @($found | ForEach-Object { "  $_" })) -join [Environment]::NewLine)
}

# ---------------------------------------------------------------------------
# Closing a run (design 6.2, 6.3, and 6.4)
# ---------------------------------------------------------------------------

function Get-VmBatchOutcome {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Outcome,
    [int]$Stage = 0,
    [string]$Message = "",
    [string]$RunId = "",
    [string]$RunDirectory = "",
    [object[]]$Failures = @(),
    [string]$Cleanup = ""
  )

  return [pscustomobject][ordered]@{
    Outcome = $Outcome
    Stage = $Stage
    Message = $Message
    RunId = $RunId
    RunDirectory = $RunDirectory
    Failures = $Failures
    Cleanup = $Cleanup
  }
}

function Join-VmBatchNote {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [System.Collections.Generic.List[string]]$Note
  )

  return ($Note.ToArray() -join [Environment]::NewLine)
}

# Writes the lines of the cases and then run-closed. Throws when a line cannot be
# written.
function Write-VmBatchRunClose {
  param(
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    $Journal,
    [Parameter(Mandatory = $true)]
    $Writer,
    [Parameter(Mandatory = $true)]
    [string]$Ending,
    [Parameter(Mandatory = $true)]
    [string]$Cleanup,
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [System.Collections.Generic.List[string]]$Note
  )

  # The copy of the plan is used only when it is the plan the run started with.
  # The VM is already restored, so a copy that cannot be used must not keep the
  # run open: it is closed without the lines of its cases.
  $lines = @()
  try {
    $copy = Join-Path $RunDirectory "plan.json"
    if ((Get-VmBatchSha256 -Bytes ([System.IO.File]::ReadAllBytes($copy))) -cne $Journal.Header.plan_sha256) {
      throw "The copy of the plan does not match the journal."
    }
    $lines = @(Get-VmBatchCloseEvent -Journal $Journal -Plan (Read-VmBatchPlan -Path $copy))
  } catch {
    $Note.Add("The cases are not closed one by one: $($_.Exception.Message)")
    Write-Warning $Note[$Note.Count - 1]
  }
  foreach ($line in $lines) {
    Write-VmBatchJournalEvent -Writer $Writer -Name $line.Name -Data $line.Data | Out-Null
  }
  Write-VmBatchJournalEvent -Writer $Writer -Name "run-closed" `
    -Data @{ ending = $Ending; cleanup = $Cleanup } | Out-Null
}

# Design 6.2: rewrites the stage to restoring, restores, closes the journal, and
# removes the record, in this order. Restore returns Ok, Closable (false when the
# restore target can keep the registration), Cleanup (done or unknown), and
# Message. Evidence, when given, returns why no evidence file was created.
# The record of this run must be readable.
function Invoke-VmBatchRestoreSequence {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [string]$RunId,
    [Parameter(Mandatory = $true)]
    [string]$RunDirectory,
    [Parameter(Mandatory = $true)]
    [scriptblock]$Restore,
    [AllowNull()]
    [scriptblock]$Evidence = $null
  )

  # What could not be done is told to the person who restores.
  $notes = New-Object System.Collections.Generic.List[string]
  # A journal that could not be read may still be read later and allow a resume.
  $unread = $false
  try {
    $journal = Read-VmBatchJournal -RunDirectory $RunDirectory
  } catch {
    $unread = $true
    $notes.Add("The journal could not be read: $($_.Exception.Message)")
    $journal = [pscustomobject]@{ Decidable = $false; Closed = $false; Header = $null }
  }
  $owner = Test-VmBatchJournalOwner -Journal $journal -RunId $RunId -VMId $VMId
  if ($owner) {
    return Get-VmBatchOutcome -Outcome "stopped" -Stage 2 `
      -Message ("Nothing was restored: $($owner.Message). The record of the unfinished run is " +
        "$(Get-VmBatchActiveRunPath -VMId $VMId).") `
      -RunId $RunId -RunDirectory $RunDirectory
  }
  # Neither a stage nor a journal that cannot be written keeps the VM from being
  # restored: a person must always be able to get it back (design 6.2).
  try {
    Write-VmBatchActiveRunStage -VMId $VMId -RunId $RunId -Stage "restoring"
  } catch {
    $notes.Add("The stage of the run could not be written; the restore goes on: $($_.Exception.Message)")
  }
  $writer = $null
  if ($journal.Decidable -and -not $journal.Closed) {
    try {
      $writer = Add-VmBatchJournalFile -RunDirectory $RunDirectory -Journal $journal
      Write-VmBatchJournalEvent -Writer $writer -Name "restore-started" | Out-Null
    } catch {
      $writer = $null
      $notes.Add("The journal could not be written: $($_.Exception.Message)")
    }
  }

  $result = & $Restore
  if ($result.Message) { $notes.Insert(0, [string]$result.Message) }
  if ($result.Ok -ne $true) {
    if ($writer) {
      try {
        Write-VmBatchJournalEvent -Writer $writer -Name "restore-failed" | Out-Null
      } catch {
        $notes.Add("The journal could not be written: $($_.Exception.Message)")
      }
    }
    return Get-VmBatchOutcome -Outcome "restore-failed" -Stage 11 -Message (Join-VmBatchNote -Note $notes) `
      -RunId $RunId -RunDirectory $RunDirectory -Cleanup "failed"
  }
  if ($result.Closable -ne $true) {
    # An open journal that can be judged, or one that was not read, must hold
    # what forbids a resume. When it cannot, the run stays at the stage
    # restoring, which forbids it too.
    $unrecorded = $unread -or ($journal.Decidable -and -not $journal.Closed)
    if ($writer) {
      try {
        Write-VmBatchJournalEvent -Writer $writer -Name "foreign-operation" | Out-Null
        $unrecorded = $false
      } catch {
        $notes.Add("The journal could not be written: $($_.Exception.Message)")
      }
    }
    if (-not $unrecorded) {
      try {
        Write-VmBatchActiveRunStage -VMId $VMId -RunId $RunId -Stage "awaiting_human"
      } catch {
        $notes.Add("The stage of the run could not be written: $($_.Exception.Message)")
      }
    } else {
      $notes.Add("Do not resume run ${RunId}: the restore could not be recorded.")
    }
    return Get-VmBatchOutcome -Outcome "restore-not-closable" -Stage 11 -Message (Join-VmBatchNote -Note $notes) `
      -RunId $RunId -RunDirectory $RunDirectory -Cleanup "not_done"
  }

  $cleanup = if ($result.Cleanup -ceq "done") { "done" } else { "unknown" }
  $closed = $journal.Closed
  if ($writer) {
    try {
      Write-VmBatchRunClose -RunDirectory $RunDirectory -Journal $journal -Writer $writer `
        -Ending "restored" -Cleanup $cleanup -Note $notes
      $closed = $true
    } catch {
      $notes.Add("The journal could not be written: $($_.Exception.Message)")
    }
  }
  try {
    Clear-VmBatchActiveRun -VMId $VMId -RunId $RunId
  } catch {
    $notes.Add("The record of the unfinished run could not be removed: $($_.Exception.Message)")
  }

  if (-not $journal.Decidable) {
    $notes.Add("The evidence JSON cannot be created for run $RunId, because its journal cannot be judged.")
  } elseif (-not $closed) {
    $notes.Add("The evidence JSON was not created for run $RunId, because its journal was not closed.")
  } elseif ($writer -and $Evidence) {
    # Nothing may follow run-closed, so a failure here is only reported.
    $problem = & $Evidence
    if ($problem) { $notes.Add($problem) }
  }
  $outcome = if ($closed) { "restored" } else { "restored-without-record" }
  return Get-VmBatchOutcome -Outcome $outcome -Stage 12 -Message (Join-VmBatchNote -Note $notes) `
    -RunId $RunId -RunDirectory $RunDirectory -Cleanup $cleanup
}

# ---------------------------------------------------------------------------
# The table of design 6
# ---------------------------------------------------------------------------

# The last restore that did not succeed counts as restoring even when the stage
# of the record could not be rewritten.
function Get-VmBatchEffectiveStage {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Stage,
    [Parameter(Mandatory = $true)]
    $Journal
  )

  if (-not $Journal.Decidable -or $Journal.Closed) { return $Stage }
  $last = @($Journal.Events | Where-Object {
      @("restore-started", "restore-failed", "foreign-operation") -ccontains $_.event
    }) | Select-Object -Last 1
  if ($last -and $last.event -cne "foreign-operation") { return "restoring" }
  return $Stage
}

# Design 6.3: the record remains and the running guest has no stamp, although the
# journal says that one was placed. Returns Closed, or Problem when the run could
# not be closed.
function Close-VmBatchRestoredElsewhere {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    $Record
  )

  $result = [pscustomobject]@{ Closed = $false; Problem = "" }
  try {
    $journal = Read-VmBatchJournal -RunDirectory $Record.run_directory
    # A run that may have stopped just before the stamp is left to the table.
    if (-not $journal.Decidable -or $journal.Closed -or
        @($journal.Events | Where-Object { $_.event -ceq "stamp-placed" }).Count -eq 0 -or
        (Test-VmBatchJournalOwner -Journal $journal -RunId $Record.run_id -VMId $VMId)) {
      return $result
    }
    $writer = Add-VmBatchJournalFile -RunDirectory $Record.run_directory -Journal $journal
    Write-VmBatchRunClose -RunDirectory $Record.run_directory -Journal $journal -Writer $writer `
      -Ending "restored_externally" -Cleanup "unknown" `
      -Note (New-Object System.Collections.Generic.List[string])
    Clear-VmBatchActiveRun -VMId $VMId -RunId $Record.run_id
    $result.Closed = $true
  } catch {
    $result.Problem = "Run $($Record.run_id) was restored outside the batch, but it could not be closed: " +
      $_.Exception.Message
  }
  return $result
}

# Judges one operation by design 6 and 7.2. The caller holds the lock. Operations
# that use the guest credential give the state of the stamp that they read.
# Returns Ok, Message, Kind (none, occupied, or unreadable), Stage, Record, and
# Journal. A record that is already closed is removed here.
function Resolve-VmBatchGate {
  param(
    [Parameter(Mandatory = $true)]
    [string]$VMId,
    [Parameter(Mandatory = $true)]
    [ValidateSet("start", "resume", "prepare", "run", "collect", "restore")]
    [string]$Operation,
    [string]$RunId = "",
    [ValidateSet("present", "absent", "unknown")]
    [string]$GuestStamp = "unknown",
    [string]$PackageSha256 = "",
    [bool]$DiscardAwaitingRun = $false
  )

  function Get-Gate {
    param([bool]$Ok, [string]$Message = "", [string]$Kind = "none")
    return [pscustomobject]@{ Ok = $Ok; Message = $Message; Kind = $Kind; Stage = ""; Record = $null; Journal = $null }
  }

  # The answer about the run that holds the VM; reads $unfinished, $record, and
  # $journal of this function. No refusal means that the operation is accepted.
  function Get-RunGate {
    param([string]$Refusal = "")
    return [pscustomobject]@{
      Ok = (-not $Refusal); Message = $Refusal; Kind = "occupied"; Stage = $unfinished; Record = $record
      Journal = $journal
    }
  }

  $usesCredential = @("start", "resume", "run", "collect") -contains $Operation
  $stamp = if ($usesCredential) { $GuestStamp } else { "unknown" }
  $runsRoot = Get-VmBatchRunsRoot -VMId $VMId
  $path = Get-VmBatchActiveRunPath -VMId $VMId
  try {
    $text = Read-VmBatchActiveRunText -VMId $VMId
    $verdict = Get-VmBatchActiveRunVerdict -Text $text -GuestStamp $stamp `
      -UsesGuestCredential $usesCredential -RunsRoot $runsRoot
    if ($verdict.Kind -eq "stale-closed") {
      Clear-VmBatchActiveRun -VMId $VMId -RunId $verdict.Record.run_id
      $verdict = Get-VmBatchActiveRunVerdict -Text $null -GuestStamp $stamp `
        -UsesGuestCredential $usesCredential -RunsRoot $runsRoot
    }
  } catch {
    # The confirmation switch works whatever the state of the record is
    # (design 6.2): a person must always be able to get the VM back.
    if ($Operation -eq "restore" -and $DiscardAwaitingRun) { return Get-Gate -Ok $true -Kind "unreadable" }
    return Get-Gate -Ok $false -Kind "unreadable" -Message ("The record of the unfinished run cannot be " +
      "opened or removed: $path. $($_.Exception.Message) Only a restore is accepted: " +
      "-Restore -DiscardAwaitingRun.")
  }

  $closedElsewhere = ""
  if ($verdict.Kind -eq "occupied" -and $usesCredential) {
    if ($GuestStamp -eq "unknown") {
      return Get-Gate -Ok $false -Kind "occupied" -Message ("The stamp in the guest cannot be read, so it " +
        "is not known whether run $($verdict.Record.run_id) is still on this VM. Nothing was done.")
    }
    if ($GuestStamp -eq "absent") {
      $closed = Close-VmBatchRestoredElsewhere -VMId $VMId -Record $verdict.Record
      if ($closed.Problem) { return Get-Gate -Ok $false -Kind "occupied" -Message $closed.Problem }
      if ($closed.Closed) {
        $closedElsewhere = "Run $($verdict.Record.run_id) was restored outside the batch and is now closed."
        Write-Warning $closedElsewhere
        $verdict = Get-VmBatchActiveRunVerdict -Text $null -GuestStamp $stamp `
          -UsesGuestCredential $true -RunsRoot $runsRoot
      }
    }
  }

  switch ($verdict.Kind) {
    "none" {
      if ($Operation -eq "resume") {
        return Get-Gate -Ok $false -Message "There is no unfinished run to resume on this VM. $closedElsewhere".Trim()
      }
      if ($RunId -and -not $closedElsewhere) {
        return Get-Gate -Ok $false -Message "There is no unfinished run $RunId on this VM, so -RunId does not apply."
      }
      return Get-Gate -Ok $true
    }
    "records-lost" {
      return Get-Gate -Ok $false -Message ("The guest has the stamp of a batch run, but this host has no record of it, " +
        "so the guest may hold a registration. Restore the VM with -Restore before using it.")
    }
    "cannot-verify-stamp" {
      return Get-Gate -Ok $false -Message "The stamp in the guest cannot be read, so nothing was done."
    }
    "unreadable" {
      if ($Operation -eq "restore" -and $DiscardAwaitingRun) {
        return Get-Gate -Ok $true -Kind "unreadable"
      }
      return Get-Gate -Ok $false -Kind "unreadable" -Message ("The record of the unfinished run is empty " +
        "or damaged: $path. Only a restore is accepted: -Restore -DiscardAwaitingRun. It may hold a run " +
        "that waits for a person, and the restore discards what that person is checking.")
    }
  }

  $record = $verdict.Record
  if ($RunId -and $RunId -cne $record.run_id) {
    return Get-Gate -Ok $false -Kind "occupied" `
      -Message "The unfinished run on this VM is $($record.run_id), not $RunId."
  }
  try {
    $journal = Read-VmBatchJournal -RunDirectory $record.run_directory
  } catch {
    $journal = [pscustomobject]@{ Decidable = $false; Closed = $false; Header = $null; Events = @() }
  }
  $unfinished = Get-VmBatchEffectiveStage -Stage $record.stage -Journal $journal
  $refusal = "Run $($record.run_id) is unfinished on this VM at the stage $unfinished."
  $choices = "Resume that batch run, or restore with -Restore."

  switch ($Operation) {
    "start" { return Get-RunGate -Refusal "$refusal $choices" }
    "prepare" {
      return Get-RunGate -Refusal ("$refusal $choices If the VM was restored outside these scripts, run " +
        "-Restore once to remove the record; at the stage awaiting_human it needs -RunId or " +
        "-DiscardAwaitingRun.")
    }
    "collect" { return Get-RunGate -Refusal "$refusal $choices" }
    "resume" {
      if ($unfinished -eq "restoring" -or -not $RunId) {
        return Get-RunGate -Refusal "$refusal Only a restore is accepted."
      }
    }
    "run" {
      if ($unfinished -ne "awaiting_human") { return Get-RunGate -Refusal "$refusal $choices" }
      if (-not $RunId) {
        return Get-RunGate -Refusal ("$refusal A person may be checking it. -Run needs -RunId; an agent " +
          "passes it only when a person hands it over (agent delegation section of " +
          "hyper-v-tip-verification.md).")
      }
      if (-not $journal.Decidable -or (Test-VmBatchJournalOwner -Journal $journal -RunId $RunId -VMId $VMId)) {
        return Get-RunGate -Refusal "$refusal Its journal cannot be judged, so only a restore is accepted."
      }
      if (-not [string]::Equals($PackageSha256, [string]$journal.Header.zip_sha256,
          [System.StringComparison]::OrdinalIgnoreCase)) {
        return Get-RunGate -Refusal "$refusal The package is not the zip of that run."
      }
    }
    "restore" {
      if ($unfinished -eq "awaiting_human" -and -not $RunId -and -not $DiscardAwaitingRun) {
        return Get-RunGate -Refusal ("Run $($record.run_id) waits for a person on this VM. A restore " +
          "discards the registration that the person is checking. Nothing was restored. Pass -RunId " +
          "$($record.run_id), or -DiscardAwaitingRun to confirm that it may be discarded.")
      }
    }
  }
  return Get-RunGate
}
