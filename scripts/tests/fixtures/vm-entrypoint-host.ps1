# Runs vm-verify-session.ps1 as its own process with the Hyper-V cmdlets replaced,
# so that a test can check what the entry point does with its parameters. The
# arguments of this script are passed on. Anything not replaced throws.

$ErrorActionPreference = "Stop"

if (-not $env:AZOOKEY_TEST_SCRIPT -or -not $env:AZOOKEY_TEST_PROGRAMDATA -or -not $env:AZOOKEY_TEST_VMID) {
  throw "The test did not set the environment of the entry point."
}
$env:ProgramData = $env:AZOOKEY_TEST_PROGRAMDATA

. (Join-Path $PSScriptRoot "vm-host-stubs.ps1")

function Get-VM {
  [pscustomobject]@{ Name = "azooKey-VM"; Id = $env:AZOOKEY_TEST_VMID; State = "Running" }
}
function Get-VMSnapshot {
  [pscustomobject]@{ Name = "checkpoint"; Id = "33333333-3333-3333-3333-333333333333" }
}
function Restore-VMSnapshot {
  Set-Content -LiteralPath (Join-Path $env:AZOOKEY_TEST_PROGRAMDATA "restored.txt") -Value "restored"
}

# The message goes to stdout in one piece. An error record on stderr is wrapped to
# the width of the console, and Windows PowerShell 5.1 throws on it in the caller.
try {
  & $env:AZOOKEY_TEST_SCRIPT @args
} catch {
  [Console]::Out.WriteLine($_.Exception.Message)
  exit 1
}
