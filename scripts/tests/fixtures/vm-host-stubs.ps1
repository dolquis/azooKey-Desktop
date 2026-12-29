# Dot-sourced after the scripts under test: a replacement that a test forgets
# fails here instead of reaching Hyper-V, PowerShell Direct, or %ProgramData%.
# A test replaces the wrappers, and Mocks Get-VmBatchStateRoot to use TestDrive.

function Get-VM { throw "Get-VM is not replaced in this test." }
function Get-VMSnapshot { throw "Get-VMSnapshot is not replaced in this test." }
function Get-VMIntegrationService { throw "Get-VMIntegrationService is not replaced in this test." }
function Checkpoint-VM { throw "Checkpoint-VM is not replaced in this test." }
function Restore-VMSnapshot {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSReviewUnusedParameter", "")]
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseSupportsShouldProcess", "")]
  param($VMSnapshot, [switch]$Confirm)
  throw "Restore-VMSnapshot is not replaced in this test."
}
function Copy-VMFile { throw "Copy-VMFile is not replaced in this test." }
function New-PSSession {
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSAvoidOverwritingBuiltInCmdlets", "")]
  [Diagnostics.CodeAnalysis.SuppressMessageAttribute("PSUseShouldProcessForStateChangingFunctions", "")]
  param()
  throw "New-PSSession is not replaced in this test."
}
function Get-VmBatchStateRoot { throw "Get-VmBatchStateRoot is not replaced in this test." }
