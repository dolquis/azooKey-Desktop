#requires -Version 5.1
# Synthetic inputs of the VM batch runner tests. No VM, guest, or application is
# involved; the strings below are all invented.

# The values below are read by the test files that dot-source this one.
[Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseDeclaredVarsMoreThanAssignments", "")]
param()

$VmBatchSyntheticWord = -join [char[]]@(0x65E5, 0x672C, 0x8A9E)
$VmBatchSyntheticVMId = "11111111-2222-3333-4444-555555555555"
$VmBatchSyntheticCheckpointId = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
$VmBatchSyntheticCommit = "0123456789" * 4
$VmBatchSyntheticSha = "ab" * 32

# One case of a plan as a hashtable; Change adds or replaces keys.
function Get-VmBatchSyntheticCase {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Id,
    [System.Collections.IDictionary]$Change = @{}
  )

  $kind = if ($Id -like "C-*") { "compat" } elseif ($Id -eq "diag") { "diag" } else { $Id.Split(".")[0] }
  $case = [ordered]@{
    id = $Id; kind = $kind; time_limit_seconds = 300; side_effects = @(); fixture = $null
  }
  if ($kind -eq "scenario") {
    $case.keys = "n i h o n g o Space Enter"
    $case.expected = $VmBatchSyntheticWord
    $case.tip_events = @("conversion_selected")
  }
  # GetEnumerator, because a change named "keys" hides the Keys property.
  foreach ($entry in $Change.GetEnumerator()) { $case[$entry.Key] = $entry.Value }
  return $case
}

# Writes a plan and returns its path. Cases are IDs or hashtables.
function Write-VmBatchSyntheticPlan {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path,
    [object[]]$Case = @("diag", "scenario.nihongo", "C-001", "C-002", "C-003", "C-012"),
    [System.Collections.IDictionary]$Change = @{}
  )

  $cases = @(foreach ($item in $Case) {
      if ($item -is [string]) { Get-VmBatchSyntheticCase -Id $item } else { $item }
    })
  $plan = [ordered]@{
    schema_version = 1
    target = "notepad"
    issues = @("DEV-2600")
    requirements = @("M50")
    gates = @("DEV-2604")
    machine_ref = "vm-reference-1"
    cases = $cases
  }
  foreach ($entry in $Change.GetEnumerator()) { $plan[$entry.Key] = $entry.Value }
  $json = ConvertTo-Json -InputObject $plan -Depth 8
  [System.IO.File]::WriteAllBytes($Path, [System.Text.Encoding]::UTF8.GetBytes($json))
  return $Path
}

# The report.json that compat_test writes for one planned case.
function Get-VmBatchSyntheticReport {
  param(
    [Parameter(Mandatory = $true)]
    [string]$CaseId,
    [string]$Status = "pass",
    [string]$Reason = "expected-commit-observed",
    # "" leaves the prerequisite out; otherwise its status.
    [string]$Prerequisite = "",
    [string]$PrerequisiteReason = "expected-commit-observed",
    [string[]]$TipEvents = @("conversion_selected"),
    [string]$Target = "notepad",
    [int]$SchemaVersion = 1
  )

  $results = @()
  if ($Prerequisite) {
    $results += @{ id = "C-001"; status = $Prerequisite; reason_code = $PrerequisiteReason; duration_ms = 5 }
  }
  $main = @{ id = $CaseId; status = $Status; reason_code = $Reason; duration_ms = 7 }
  if ($CaseId -eq "scenario") {
    $main.actual_code_points = 3
    $main.expected_code_points = 3
    $main.tip_events = $TipEvents
  }
  $results += $main
  return ConvertTo-Json -Depth 6 -InputObject @{
    schema_version = $SchemaVersion
    target = @{ id = $Target }
    case_selection = @{ prerequisites_added = @(if ($Prerequisite) { "C-001" }) }
    results = $results
  }
}

function Get-VmBatchSyntheticDiag {
  return ConvertTo-Json -Depth 4 -InputObject @{
    status = "warning"
    checks = @(
      @{ id = "D-001"; status = "ok"; name = "tip_dll" },
      @{ id = "D-007"; status = "warning"; name = "model_path" })
  }
}
