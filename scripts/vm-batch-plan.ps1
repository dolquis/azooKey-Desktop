#requires -Version 5.1
<#
.SYNOPSIS
  Start inputs and plan check of the VM batch runner
  (docs/vm-batch-runner-design.md 3).

.DESCRIPTION
  Everything here reads only the host: no VM, guest, or application is touched.
  Plan and input strings come from outside, so each one is checked before use.
  Error messages never echo an expected string or a free-text value.
#>

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "vm-batch-catalog.ps1")

# \A and \z instead of ^ and $: $ also matches before a trailing newline.
function Test-VmBatchPattern {
  param(
    [AllowNull()]
    $Value,
    [Parameter(Mandatory = $true)]
    [string]$Pattern
  )

  return ($Value -is [string]) -and ($Value -cmatch "\A(?:$Pattern)\z")
}

function Get-VmBatchRandomHex {
  param(
    [Parameter(Mandatory = $true)]
    [int]$ByteCount
  )

  $bytes = New-Object byte[] $ByteCount
  $generator = [System.Security.Cryptography.RandomNumberGenerator]::Create()
  try {
    $generator.GetBytes($bytes)
  } finally {
    $generator.Dispose()
  }
  return -join ($bytes | ForEach-Object { $_.ToString("x2") })
}

# The run ID carries no VM, host, or user name (design 7.1).
function Get-VmBatchNextRunId {
  $date = [DateTime]::UtcNow.ToString("yyyyMMdd", [System.Globalization.CultureInfo]::InvariantCulture)
  return "vm-$date-$(Get-VmBatchRandomHex -ByteCount 4)"
}

function Test-VmBatchRunId {
  param(
    [AllowNull()]
    $RunId
  )

  return Test-VmBatchPattern -Value $RunId -Pattern "vm-[0-9]{8}-[0-9a-f]{8}"
}

function Get-VmBatchSha256 {
  param(
    [Parameter(Mandatory = $true)]
    [AllowEmptyCollection()]
    [byte[]]$Bytes
  )

  $algorithm = [System.Security.Cryptography.SHA256]::Create()
  try {
    return -join ($algorithm.ComputeHash($Bytes) | ForEach-Object { $_.ToString("x2") })
  } finally {
    $algorithm.Dispose()
  }
}

function Test-VmBatchVMName {
  param(
    [AllowNull()]
    $VMName
  )

  return (Test-VmBatchPattern -Value $VMName -Pattern "[^\x00-\x1f*?\[\]]{1,200}") -and $VMName.Trim().Length -ne 0
}

function Test-VmBatchGuid {
  param(
    [AllowNull()]
    $Value
  )

  return Test-VmBatchPattern -Value $Value -Pattern "[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}"
}

# Design 3.1: every input of a start or a resume is given explicitly. Names that
# Hyper-V cmdlets would treat as wildcards are refused, because they could select
# a VM or checkpoint other than the one a person named.
function Assert-VmBatchStartInput {
  param(
    [string]$VMName = "",
    [string]$VMId = "",
    [string]$PackagePath = "",
    [string]$PackageSha256 = "",
    [string]$CheckpointName = "",
    [string]$PlanPath = "",
    [System.Management.Automation.PSCredential]$Credential = $null,
    [string]$RunId = "",
    [switch]$Resume
  )

  $errors = @()
  $nameRule = "[^\x00-\x1f*?\[\]]{1,200}"
  if (-not (Test-VmBatchVMName -VMName $VMName)) {
    $errors += "-VMName is required and must not contain wildcard characters."
  }
  if (-not (Test-VmBatchGuid -Value $VMId)) {
    $errors += "-VMId is required and must be a GUID."
  }
  if (-not (Test-VmBatchPattern -Value $PackagePath -Pattern "[^\x00-\x1f*?\[\]<>|`"]+\.[zZ][iI][pP]")) {
    $errors += "-PackagePath is required and must name the verification zip."
  }
  if (-not (Test-VmBatchPattern -Value $PackageSha256 -Pattern "[0-9a-fA-F]{64}")) {
    $errors += "-PackageSha256 is required and must be 64 hexadecimal digits."
  }
  if (-not (Test-VmBatchPattern -Value $CheckpointName -Pattern $nameRule) -or -not $CheckpointName.Trim()) {
    $errors += "-CheckpointName is required and must not contain wildcard characters."
  }
  if (-not $PlanPath.Trim()) {
    $errors += "-PlanPath is required."
  }
  if (-not $Credential) {
    $errors += "-Credential is required."
  }
  if ($Resume) {
    if (-not (Test-VmBatchRunId -RunId $RunId)) {
      $errors += "-RunId is required to resume and must look like vm-yyyyMMdd-xxxxxxxx."
    }
  } elseif ($RunId) {
    $errors += "-RunId applies only to a resume."
  }
  if ($errors.Count -ne 0) {
    throw ((@("The batch cannot start with these inputs.") + $errors) -join [Environment]::NewLine)
  }

  return [pscustomobject][ordered]@{
    VMName = $VMName
    VMId = $VMId.ToLowerInvariant()
    PackagePath = $PackagePath
    PackageSha256 = $PackageSha256.ToLowerInvariant()
    CheckpointName = $CheckpointName
    PlanPath = $PlanPath
    Credential = $Credential
    RunId = $RunId
  }
}

function Get-VmBatchPropertyName {
  param(
    [AllowNull()]
    $InputObject
  )

  if ($InputObject -isnot [System.Management.Automation.PSCustomObject]) { return }
  return @($InputObject.PSObject.Properties | ForEach-Object { $_.Name })
}

# Returns one message per missing or unknown key. Unknown keys are refused so that
# a misspelled key is not silently ignored.
function Test-VmBatchKeySet {
  param(
    [Parameter(Mandatory = $true)]
    $InputObject,
    [Parameter(Mandatory = $true)]
    [string[]]$Required,
    [string[]]$Optional = @(),
    [Parameter(Mandatory = $true)]
    [string]$Where
  )

  $names = @(Get-VmBatchPropertyName -InputObject $InputObject)
  foreach ($key in $Required) {
    if ($names -cnotcontains $key) { "${Where}: '$key' is missing." }
  }
  foreach ($name in $names) {
    if (($Required + $Optional) -cnotcontains $name) { "${Where}: unknown key." }
  }
}

function Test-VmBatchStringArray {
  param(
    [AllowNull()]
    $Value,
    [Parameter(Mandatory = $true)]
    [string]$Pattern
  )

  if ($Value -isnot [array]) { return $false }
  foreach ($item in $Value) {
    if (-not (Test-VmBatchPattern -Value $item -Pattern $Pattern)) { return $false }
  }
  return $true
}

function Test-VmBatchInteger {
  param(
    [AllowNull()]
    $Value,
    [long]$Minimum = 0,
    [long]$Maximum = [long]::MaxValue
  )

  return ($Value -is [int] -or $Value -is [long]) -and $Value -ge $Minimum -and $Value -le $Maximum
}

# A key sequence of compat_test --scenario. Only the documented key names pass, so
# a value can never carry quoting or command characters to the guest.
function Test-VmBatchScenarioKey {
  param(
    [AllowNull()]
    $Keys
  )

  if ($Keys -isnot [string] -or $Keys.Length -gt 1000) { return $false }
  $tokens = @($Keys -split " " | Where-Object { $_ })
  if ($tokens.Count -eq 0) { return $false }
  $named = ("Space|Enter|Esc|Escape|Tab|Backspace|Delete|Insert|Home|End|Left|Right|Up|Down|" +
    "PageUp|PageDown|Convert|NonConvert|Kanji|F1[0-2]|F[1-9]|VK_[0-9A-F]{2}|[A-Z0-9]")
  foreach ($token in $tokens) {
    if ($token -notmatch "\A((Ctrl|Shift|Alt)\+){0,3}($named)\z") { return $false }
  }
  return $true
}

# A host path written in the plan: relative to the plan's directory or on a local
# drive. UNC and device paths, parent segments, and wildcards are refused.
function Test-VmBatchFixturePath {
  param(
    [AllowNull()]
    $Path
  )

  if (-not (Test-VmBatchPattern -Value $Path -Pattern "([A-Za-z]:[\\/])?[^\x00-\x1f:*?<>|`"]+")) {
    return $false
  }
  if ($Path -match "\A[\\/]") { return $false }
  return @($Path -split "[\\/]" | Where-Object { $_ -match "\A\s*\.\.[\s.]*\z" }).Count -eq 0
}

function Test-VmBatchPlanCase {
  param(
    [Parameter(Mandatory = $true)]
    $Case,
    [Parameter(Mandatory = $true)]
    [int]$Index
  )

  $where = "cases[$Index]"
  if ($Case -isnot [System.Management.Automation.PSCustomObject]) {
    "${where}: not an object."
    return
  }
  # The ID is echoed only after it matches the shape of the evidence contract.
  if (-not (Test-VmBatchPattern -Value $Case.id -Pattern "[A-Za-z][A-Za-z0-9._-]{0,63}")) {
    "${where}: 'id' does not match the evidence contract (a letter, then letters, digits, '.', '_', '-'; 64 at most)."
    return
  }
  $where = "case '$($Case.id)'"
  $kind = $Case.kind
  $compatCases = Get-VmBatchCompatCase
  $allowed = switch -CaseSensitive ([string]$kind) {
    "compat" { @($compatCases.Keys) }
    "scenario" { @(Get-VmBatchScenarioCaseId) }
    "human" { @(Get-VmBatchHumanCaseId) }
    "diag" { @(Get-VmBatchDiagCaseId) }
    default { $null }
  }
  if ($null -eq $allowed) {
    "${where}: 'kind' must be compat, scenario, diag, or human."
    return
  }

  $required = @("id", "kind", "time_limit_seconds", "side_effects", "fixture")
  if ($kind -ceq "scenario") { $required += @("keys", "expected", "tip_events") }
  Test-VmBatchKeySet -InputObject $Case -Required $required -Optional @("order", "cleanup") -Where $where

  if (@($allowed) -cnotcontains $Case.id) {
    "${where}: the ID is not in the list of $kind case IDs (scripts/vm-batch-catalog.ps1)."
    return
  }
  if ($kind -ceq "compat" -and $compatCases[$Case.id].StopsHost) {
    "${where}: it stops the Inference Host, so it cannot be planned; run it with vm-verify-session.ps1 -Run."
  }
  if (-not (Test-VmBatchInteger -Value $Case.time_limit_seconds -Minimum 1 -Maximum 14400)) {
    "${where}: 'time_limit_seconds' must be an integer from 1 to 14400."
  }

  $sideEffects = $Case.side_effects
  if (-not (Test-VmBatchStringArray -Value $sideEffects -Pattern ((Get-VmBatchSideEffectKind) -join "|"))) {
    "${where}: 'side_effects' must be an array of $((Get-VmBatchSideEffectKind) -join ', ')."
    $sideEffects = @()
  }
  if ($kind -ceq "compat") {
    foreach ($effect in $compatCases[$Case.id].RequiredSideEffects) {
      if (@($sideEffects) -cnotcontains $effect) {
        "${where}: the case has the '$effect' side effect, which the plan does not declare."
      }
    }
  }
  foreach ($key in @("order", "cleanup")) {
    $text = $Case.$key
    $written = (Test-VmBatchPattern -Value $text -Pattern "[^\x00-\x1f]{1,500}") -and $text.Trim()
    if ($null -ne $text -and -not $written) {
      "${where}: '$key' must be a non-blank single line of at most 500 characters."
    } elseif (@($sideEffects).Count -ne 0 -and -not $written) {
      "${where}: it has side effects, so '$key' must be written."
    }
  }

  if ($null -ne $Case.fixture) {
    if ($Case.fixture -isnot [System.Management.Automation.PSCustomObject]) {
      "${where}: 'fixture' must be null or an object."
    } else {
      Test-VmBatchKeySet -InputObject $Case.fixture -Required @("path", "sha256") -Where "$where fixture"
      if (-not (Test-VmBatchFixturePath -Path $Case.fixture.path)) {
        "${where}: the fixture path must be relative to the plan or on a local drive, without '..' or wildcards."
      }
      if (-not (Test-VmBatchPattern -Value $Case.fixture.sha256 -Pattern "[0-9a-fA-F]{64}")) {
        "${where}: the fixture SHA-256 must be 64 hexadecimal digits."
      }
    }
  }

  if ($kind -ceq "scenario") {
    if (-not (Test-VmBatchScenarioKey -Keys $Case.keys)) {
      "${where}: 'keys' is not a key sequence of compat_test --scenario."
    }
    if ($Case.expected -isnot [string] -or @(Get-VmBatchSyntheticExpectation) -cnotcontains $Case.expected) {
      "${where}: 'expected' is not one of the synthetic strings listed in scripts/vm-batch-catalog.ps1."
    }
    if (-not (Test-VmBatchStringArray -Value $Case.tip_events -Pattern "[a-z][a-z0-9_]{0,63}") -or
        @($Case.tip_events).Count -eq 0) {
      "${where}: 'tip_events' must be a non-empty array of TIP event names."
    }
  }
}

function ConvertFrom-VmBatchPlanCase {
  param(
    [Parameter(Mandatory = $true)]
    $Case,
    [Parameter(Mandatory = $true)]
    [string]$PlanDirectory
  )

  $fixture = $null
  if ($null -ne $Case.fixture) {
    $fixturePath = [string]$Case.fixture.path
    if ($fixturePath -notmatch "\A[A-Za-z]:") {
      $fixturePath = Join-Path $PlanDirectory $fixturePath
    }
    $fixture = [pscustomobject][ordered]@{
      Path = $fixturePath
      Sha256 = ([string]$Case.fixture.sha256).ToLowerInvariant()
    }
  }
  return [pscustomobject][ordered]@{
    Id = [string]$Case.id
    Kind = [string]$Case.kind
    TimeLimitSeconds = [int]$Case.time_limit_seconds
    SideEffects = [string[]]@($Case.side_effects)
    Order = [string]$Case.order
    Cleanup = [string]$Case.cleanup
    Fixture = $fixture
    Keys = [string]$Case.keys
    Expected = [string]$Case.expected
    TipEvents = [string[]]@($Case.tip_events | Where-Object { $_ })
  }
}

# Reads and checks a plan. A plan with any error is refused as a whole, with every
# reason listed, before anything is done to a VM (design 3.2, 4.1).
function Read-VmBatchPlan {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path
  )

  $fullPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
  if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
    throw "The plan was not found: $fullPath"
  }
  $bytes = [System.IO.File]::ReadAllBytes($fullPath)
  $plan = $null
  try {
    $text = (New-Object System.Text.UTF8Encoding($false, $true)).GetString($bytes).TrimStart([char]0xFEFF).Trim()
    if ($text.StartsWith("{")) { $plan = $text | ConvertFrom-Json }
  } catch {
    $plan = $null
  }
  if ($plan -isnot [System.Management.Automation.PSCustomObject]) {
    throw "The plan was refused: it is not a UTF-8 JSON object."
  }

  $errors = @(Test-VmBatchKeySet -InputObject $plan -Where "plan" -Required @(
      "schema_version", "target", "issues", "requirements", "gates", "machine_ref", "cases"))
  if (-not (Test-VmBatchInteger -Value $plan.schema_version -Minimum 1 -Maximum 1)) {
    $errors += "plan: 'schema_version' must be 1."
  }
  if (@(Get-VmBatchTarget) -cnotcontains $plan.target) {
    $errors += "plan: 'target' must be one of $((Get-VmBatchTarget) -join ', ')."
  }
  # The shapes of the evidence contract, so a bad value is found before the run.
  if (-not (Test-VmBatchStringArray -Value $plan.issues -Pattern "DEV-[0-9]{1,6}")) {
    $errors += "plan: 'issues' must be an array of DEV-n."
  }
  if (-not (Test-VmBatchStringArray -Value $plan.requirements -Pattern "M[0-9]{1,3}|[A-Z]{1,8}(-[A-Z]{1,8}){0,2}-[0-9]{1,4}")) {
    $errors += "plan: 'requirements' must be an array of requirement IDs."
  }
  if (-not (Test-VmBatchStringArray -Value $plan.gates -Pattern "(HG|DEV)-[0-9]{1,6}")) {
    $errors += "plan: 'gates' must be an array of HG-n or DEV-n."
  }
  if (-not (Test-VmBatchPattern -Value $plan.machine_ref -Pattern "[A-Za-z0-9][A-Za-z0-9._-]{0,39}")) {
    $errors += "plan: 'machine_ref' must be a short reference word."
  }

  $cases = @()
  if ($plan.cases -isnot [array] -or @($plan.cases).Count -eq 0 -or @($plan.cases).Count -gt 200) {
    $errors += "plan: 'cases' must be an array of 1 to 200 cases."
  } else {
    $cases = @($plan.cases)
  }
  $seen = @{}
  for ($index = 0; $index -lt $cases.Count; $index++) {
    $errors += @(Test-VmBatchPlanCase -Case $cases[$index] -Index $index)
    $id = $cases[$index].id
    if (Test-VmBatchPattern -Value $id -Pattern "[A-Za-z][A-Za-z0-9._-]{0,63}") {
      if ($seen.ContainsKey($id)) { $errors += "case '$id': the ID appears more than once." }
      $seen[$id] = $true
    }
  }
  if ($errors.Count -ne 0) {
    throw ((@("The plan was refused.") + $errors) -join [Environment]::NewLine)
  }

  $directory = Split-Path -Parent $fullPath
  $converted = @($cases | ForEach-Object { ConvertFrom-VmBatchPlanCase -Case $_ -PlanDirectory $directory })
  return [pscustomobject][ordered]@{
    Path = $fullPath
    Bytes = $bytes
    Sha256 = Get-VmBatchSha256 -Bytes $bytes
    Target = [string]$plan.target
    Issues = [string[]]@($plan.issues)
    Requirements = [string[]]@($plan.requirements)
    Gates = [string[]]@($plan.gates)
    MachineRef = [string]$plan.machine_ref
    Cases = $converted
    HasScenario = @($converted | Where-Object { $_.Kind -ceq "scenario" }).Count -ne 0
  }
}
