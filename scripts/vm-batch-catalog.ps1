#requires -Version 5.1
<#
.SYNOPSIS
  The closed word lists of the VM batch runner (docs/vm-batch-runner-design.md).

.DESCRIPTION
  This file is the canonical list of the case IDs and reason words that the plan
  check, the journal, and the evidence adapter accept (design 3.2, 8.2, 8.3).
  The evidence contract requires a reason for every status other than pass and
  recorded, and only words from a list owned by the repository may be written.

  It is a .ps1 rather than a data file so that a change to it runs the
  PowerShell quality job in CI.
#>

$ErrorActionPreference = "Stop"

# Membership by ordinal characters. -ccontains and switch compare by culture,
# which ignores characters such as U+00AD, so a value that is not the listed one
# would pass. A value that is not a string is never a member.
function Test-VmBatchListed {
  param(
    [AllowNull()]
    $Value,
    [AllowNull()]
    [AllowEmptyCollection()]
    [object[]]$List
  )

  if ($Value -isnot [string]) { return $false }
  foreach ($item in $List) {
    if ([string]::Equals([string]$item, $Value, [System.StringComparison]::Ordinal)) { return $true }
  }
  return $false
}

# compat cases. requires_baseline must equal the runner's definition
# (compat-test/cases); scripts/tests/vm-batch-plan.Tests.ps1 compares the two and
# fails when the runner gains a case that is missing here.
function Get-VmBatchCompatCase {
  $cases = [ordered]@{}
  foreach ($number in 1..19) {
    $id = "C-{0:D3}" -f $number
    $cases[$id] = [pscustomobject]@{
      RequiresBaseline = -not ($id -ceq "C-001" -or $id -ceq "C-011")
      # Restarting or suspending the Host affects every later case and the
      # recorded baseline, so these run through vm-verify-session.ps1 -Run.
      StopsHost = ($id -ceq "C-010" -or $id -ceq "C-013")
      RequiredSideEffects = @(if ($id -ceq "C-011") { "clipboard" })
    }
  }
  return $cases
}

function Get-VmBatchScenarioCaseId { return @("scenario.nihongo") }

function Get-VmBatchHumanCaseId {
  return @("human.candidate-window", "human.display-scale", "human.feel", "human.emoji-commit")
}

# The plan names the diagnostics run "diag"; the evidence adapter expands it into
# one "diag.<check id>" case per check.
function Get-VmBatchDiagCaseId { return "diag" }

function Get-VmBatchDiagCheckId {
  return @(1..15 | ForEach-Object { "D-{0:D3}" -f $_ })
}

function Get-VmBatchTarget { return @("notepad", "edge", "vscode", "chrome") }

function Get-VmBatchSideEffectKind { return @("clipboard", "settings", "display_scale") }

# Whether a string is synthetic cannot be decided mechanically, so the plan may
# only expect strings listed here. Written as code points to keep this file ASCII.
function Get-VmBatchSyntheticExpectation {
  return @(
    # "nihongo" committed as the three-character Japanese word for the language.
    (-join [char[]]@(0x65E5, 0x672C, 0x8A9E))
  )
}

function Get-VmBatchReasonWord {
  # Words the runner itself writes.
  $batch = @(
    "input-method-changed", "prerequisite-not-passed", "tsf-path-not-observed",
    "target-already-running", "case-time-limit", "guest-not-responding",
    "guest-connection-lost", "stopped-by-person", "run-interrupted",
    "case-end-not-recorded", "foreign-operation-detected", "run-closed-before-case",
    "human-check-required", "unlisted-reason",
    "runner-exit-error", "runner-crashed", "runner-output-missing", "runner-report-mismatch",
    "preparation-failed", "precondition-not-met", "recovery-check-failed",
    "diag-check-failed", "diag-check-status-unknown")

  # reason_code values of compat_test (compat-test/runner and compat-test/cases).
  $compat = @(
    "alt-menu-routing-not-observed", "alternate-focus-target-unavailable",
    "baseline-case-excluded", "baseline-conversion-not-verified",
    "candidate-clamped-to-monitor", "candidate-control-n-mismatch",
    "candidate-control-p-mismatch", "candidate-digit-commit-mismatch",
    "candidate-down-mismatch", "candidate-dpi-position-out-of-range",
    "candidate-escape-did-not-cancel-input", "candidate-keys-and-single-escape-observed",
    "candidate-near-caret", "candidate-outside-monitor", "candidate-position-out-of-range",
    "candidate-preedit-unobservable", "candidate-scaled-at-150-percent",
    "candidate-shift-space-mismatch", "candidate-space-cycle-mismatch", "candidate-up-mismatch",
    "candidate-window-not-found", "caret-rectangle-unavailable", "case-not-registered",
    "clipboard-backup-unavailable", "clipboard-observation-unavailable",
    "clipboard-restore-failed", "clipboard-test-data-unavailable", "committed-text-unobservable",
    "composition-cleared", "composition-remained", "control-backspace-preedit-unobservable",
    "control-copy-routing-not-observed", "control-h-deleted-preedit-unit",
    "control-h-preedit-transition-mismatch", "control-l-routing-not-observed",
    "control-s-routing-not-observed", "control-v-routing-not-observed",
    "degraded-input-and-host-recovery-observed",
    "degraded-input-same-host-and-tip-recovery-observed", "degraded-input-unavailable",
    "dpi-150-monitor-unavailable", "dpi-geometry-unavailable", "editor-element-not-found",
    "editor-focus-failed", "expected-backspace-transition", "expected-commit-not-observed",
    "expected-commit-observed", "extra-romaji-commit-mismatch",
    "extra-romaji-preedit-and-commit-observed", "extra-romaji-preedit-mismatch",
    "fast-input-candidate-and-recovery-observed", "fast-input-candidate-mismatch",
    "fast-input-candidate-window-not-found", "fast-input-commit-mismatch",
    "fast-input-recovery-commit-mismatch", "fast-input-recovery-preedit-mismatch", "focus-lost",
    "focus-transition-not-observed", "focus-transition-safe",
    "host-identity-changed-or-hang-expired", "host-recovery-failed",
    "host-restarted-before-degraded-check", "host-resume-failed", "host-suspend-failed",
    "host-termination-failed", "inference-host-not-running", "input-injection-failed",
    "live-backspace-preedit-mismatch", "live-backspace-preedit-unobservable",
    "live-backspace-result-unobservable", "live-backspace-transition-mismatch",
    "live-commit-mismatch", "live-commit-unobservable", "live-conversion-disabled",
    "live-conversion-enabled", "live-conversion-setting-unavailable",
    "live-escape-did-not-clear-composition", "live-escape-result-unobservable",
    "live-preedit-enter-backspace-escape-observed", "live-preedit-mismatch",
    "live-preedit-unobservable", "monitor-edge-precondition-not-observed",
    "new-target-window-not-found", "none", "post-resume-conversion-failed",
    "prediction-escape-did-not-cancel-input", "prediction-escape-did-not-close-window",
    "prediction-escape-preedit-unobservable", "prediction-escape-result-unobservable",
    "prediction-or-caret-rectangle-unavailable", "prediction-position-out-of-range",
    "prediction-preedit-unobservable", "prediction-row-count-unobservable",
    "prediction-second-candidate-unavailable", "prediction-shift-tab-not-accepted",
    "prediction-shift-tab-preedit-unobservable", "prediction-shift-tab-result-unobservable",
    "prediction-tab-not-accepted", "prediction-tab-result-unobservable",
    "prediction-window-remained", "prediction-window-tab-shift-tab-and-escape-observed",
    "prediction-window-unavailable", "prediction-window-unavailable-for-escape",
    "prediction-window-unavailable-for-shift-tab", "preedit-text-unobservable",
    "punctuation-candidate-window-unobservable", "punctuation-fixture-unavailable",
    "recovery-commit-unobservable", "recovery-preedit-unobservable", "redacted-detail",
    "romanization-commit-mismatch", "romanization-preedit-and-commit-observed",
    "romanization-preedit-mismatch", "secondary-monitor-unavailable",
    "shortcut-routing-not-observed", "shortcuts-routed-and-clipboard-restored",
    "surrogate-pair-not-observed", "surrogate-pair-tip-path-unverified",
    "target-document-ownership-not-established", "target-launch-failed",
    "target-lost-after-focus-transition", "target-process-unavailable",
    "target-surface-selection-failed", "target-unresponsive-after-focus-transition",
    "temporary-document-create-failed", "text-pattern-unavailable",
    "tip-info-log-not-confirmed-for-target", "tip-info-log-unavailable",
    "tip-transition-not-observed", "tip-transition-process-ambiguous",
    "uia-initialization-failed", "undo-redo-roundtrip-mismatch",
    "undo-redo-roundtrip-observed", "undo-redo-text-unobservable",
    "unexpected-backspace-transition", "win-dialog-close-failed",
    "win-shortcut-routing-not-observed", "window-placement-unavailable")

  return @($batch) + @($compat)
}

# A reason_code that is not listed is never copied into a record (design 8.3).
function ConvertTo-VmBatchReasonWord {
  param(
    [AllowNull()]
    $Reason
  )

  if (Test-VmBatchListed -Value $Reason -List @(Get-VmBatchReasonWord)) {
    return $Reason
  }
  return "unlisted-reason"
}
