#requires -Version 7.0

Describe "Release binary hardening" {
  BeforeAll {
    . (Join-Path (Join-Path $PSScriptRoot "..") "check-binary-hardening.ps1")

    # Field spelling and hexadecimal value match dumpbin /headers /loadconfig.
    $script:hardenedDump = @'
            4160 DLL characteristics
                   Control Flow Guard
  Section contains the following load config:
                0B00 Dependent Load Flag
'@
    function Get-TestResult {
      param([string]$Name, [string]$Kind = "pass", [string]$RuleId = "BA2008")
      [pscustomobject]@{
        ruleId = $RuleId; kind = $Kind; level = "error"
        locations = @([pscustomobject]@{ physicalLocation = [pscustomobject]@{
              artifactLocation = [pscustomobject]@{ uri = "file:///D:/build/$Name" } } })
      }
    }
  }

  BeforeEach {
    $script:tip = Join-Path $TestDrive "tip.dll"
    $script:settings = Join-Path $TestDrive "settings.exe"
    "fixture" | Set-Content -LiteralPath $script:tip
    "fixture" | Set-Content -LiteralPath $script:settings
    $script:out = Join-Path $TestDrive ([Guid]::NewGuid().ToString("N"))
    $script:arguments = @{ OutputDirectory = $script:out; ToolDirectory = $TestDrive }
    $script:results = @((Get-TestResult "tip.dll"), (Get-TestResult "settings.exe" "fail"))
    $script:dump = $script:hardenedDump
    Mock Invoke-BinSkim { $script:results }
    Mock Invoke-Dumpbin { $script:dump }
  }

  It "passes hardened binaries and only reports the others" {
    $summary = Join-Path $TestDrive "step-summary.md"
    Test-BinaryHardening @script:arguments -RequiredBinary $script:tip `
      -ReportOnlyBinary $script:settings -SummaryPath $summary
    $report = Get-Content -Raw -LiteralPath (Join-Path $script:out "summary.md")
    $report | Should -Match ([regex]::Escape("| tip.dll | pass | True | 0B00 |"))
    $report | Should -Match ([regex]::Escape("| settings.exe | finding (error) | True | reported only |"))
    Get-Content -Raw -LiteralPath $summary | Should -Be $report
    Should -Invoke Invoke-BinSkim -Times 1 -Exactly -ParameterFilter { $Path.Count -eq 2 }
  }

  It "fails a required binary without <Name>, and keeps the report" -ForEach @(
    @{ Name = "a BinSkim pass"; Kind = "fail"; Remove = "none" }
    @{ Name = "CFG"; Kind = "pass"; Remove = "Control Flow Guard" }
    @{ Name = "the dependent load flag"; Kind = "pass"; Remove = "0B00" }
  ) {
    $script:results = @(Get-TestResult "tip.dll" $Kind)
    $script:dump = $script:hardenedDump.Replace($Remove, "")
    { Test-BinaryHardening @script:arguments -RequiredBinary $script:tip } |
      Should -Throw "*DEV-876*"
    Get-Content -Raw -LiteralPath (Join-Path $script:out "summary.md") |
      Should -Match "Analysis error: .*DEV-876"
  }

  It "fails when a binary is missing, no binary is given, or BA2022 is reported" {
    { Test-BinaryHardening @script:arguments -RequiredBinary (Join-Path $TestDrive "none.dll") } |
      Should -Throw "*missing*"
    { Test-BinaryHardening @script:arguments } | Should -Throw "*No binary*"
    $script:results += Get-TestResult -Name "tip.dll" -Kind "fail" -RuleId "BA2022"
    { Test-BinaryHardening @script:arguments -RequiredBinary $script:tip } |
      Should -Throw "*BA2022*"
  }
}
