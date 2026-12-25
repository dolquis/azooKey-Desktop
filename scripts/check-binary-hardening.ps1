#requires -Version 7.0
<#
.SYNOPSIS
  Inspects x64 Release binaries with a pinned BinSkim and with dumpbin.

.DESCRIPTION
  BinSkim has no rule for the PE DependentLoadFlags field, so dumpbin verifies
  that invariant. RequiredBinary must have CFG and the 0B00 dependent load flag.
  ReportOnlyBinary only appears in the report. dumpbin must be on PATH.
#>
[CmdletBinding()]
param(
  [string[]]$RequiredBinary = @(),
  [string[]]$ReportOnlyBinary = @(),
  [string]$OutputDirectory,
  # Holds binskim-cache/ (the verified package) and the extracted tool.
  [string]$ToolDirectory,
  # Markdown file that also receives the report, such as GITHUB_STEP_SUMMARY.
  [string]$SummaryPath
)

$ErrorActionPreference = "Stop"
$script:BinSkimVersion = "4.4.9.14"
$script:BinSkimSha256 = "EA2F48ED02E6D7FF569614D0895B80C2669FBC261C8B386639DE551AF049BCF4"

function Install-BinSkim {
  param([string]$ToolDirectory)

  $cacheRoot = Join-Path $ToolDirectory "binskim-cache"
  $package = Join-Path $cacheRoot "Microsoft.CodeAnalysis.BinSkim.$script:BinSkimVersion.nupkg"
  $toolRoot = Join-Path $ToolDirectory "binskim-$script:BinSkimVersion"
  $binskim = Join-Path $toolRoot "tools/win-x64/BinSkim.exe"
  New-Item -ItemType Directory -Force -Path $cacheRoot | Out-Null
  if (-not (Test-Path -LiteralPath $package -PathType Leaf)) {
    $uri = "https://api.nuget.org/v3-flatcontainer/microsoft.codeanalysis.binskim/$script:BinSkimVersion/microsoft.codeanalysis.binskim.$script:BinSkimVersion.nupkg"
    Invoke-WebRequest -Uri $uri -OutFile $package
  }
  $actualHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $package).Hash
  if ($actualHash -ne $script:BinSkimSha256) {
    throw "BinSkim package SHA-256 mismatch: expected $script:BinSkimSha256, got $actualHash"
  }
  if (-not (Test-Path -LiteralPath $binskim -PathType Leaf)) {
    [System.IO.Compression.ZipFile]::ExtractToDirectory($package, $toolRoot, $true)
  }
  return $binskim
}

function Invoke-BinSkim {
  param([string]$ToolDirectory, [string[]]$Path, [string]$SarifPath)

  $binskim = Install-BinSkim -ToolDirectory $ToolDirectory
  $config = Join-Path $PSScriptRoot "../.github/binskim.config.xml"
  & $binskim analyze @Path `
    --output $SarifPath `
    --config $config `
    --ignorePdbLoadError true `
    --kind "Fail;Pass;Review;Open;NotApplicable;Informational" `
    --level "Error;Warning;Note" `
    --log "ForceOverwrite;PrettyPrint" `
    --disable-telemetry true `
    --quiet true | Out-Host
  if ($LASTEXITCODE -ne 0) {
    throw "BinSkim failed with exit code $LASTEXITCODE"
  }
  $sarif = Get-Content -Raw -LiteralPath $SarifPath | ConvertFrom-Json -Depth 100
  return @($sarif.runs | ForEach-Object { $_.results })
}

function Invoke-Dumpbin {
  param([string]$Path, [string]$ReportPath)

  $output = @(& dumpbin /headers /loadconfig $Path 2>&1)
  $exitCode = $LASTEXITCODE
  $output | Set-Content -LiteralPath $ReportPath -Encoding utf8
  if ($exitCode -ne 0) {
    throw "dumpbin failed for $Path with exit code $exitCode"
  }
  return $output -join [Environment]::NewLine
}

function Get-BinaryHardeningStatus {
  param([string]$Name, [bool]$Required, [object[]]$BinSkimResult, [string]$DumpText)

  $result = @($BinSkimResult | Where-Object {
      $_.ruleId -eq "BA2008" -and
      $_.locations[0].physicalLocation.artifactLocation.uri.EndsWith(
        $Name, [System.StringComparison]::OrdinalIgnoreCase)
    } | Select-Object -First 1)
  $cfgStatus = if ($result.Count -eq 0) {
    "missing"
  } elseif ($result[0].kind -eq "pass") {
    "pass"
  } else {
    "finding ($($result[0].level))"
  }
  $hasCfg = $DumpText -match '(?m)^\s*Control Flow Guard\s*$'
  $hasDependentLoadFlag = $DumpText -match '(?mi)^\s*0B00 Dependent Load Flag\s*$'
  $dependentStatus = if (-not $Required) {
    "reported only"
  } elseif ($hasDependentLoadFlag) {
    "0B00"
  } else {
    "missing"
  }
  return [pscustomobject]@{
    Row = "| $Name | $cfgStatus | $hasCfg | $dependentStatus |"
    Passed = -not $Required -or ($cfgStatus -eq "pass" -and $hasCfg -and $hasDependentLoadFlag)
  }
}

function Test-BinaryHardening {
  param(
    [string[]]$RequiredBinary = @(),
    [string[]]$ReportOnlyBinary = @(),
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [Parameter(Mandatory = $true)][string]$ToolDirectory,
    [string]$SummaryPath
  )

  New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
  $report = [System.Collections.Generic.List[string]]::new()
  $report.Add("## Release binary hardening (advisory)")
  $report.Add("")
  $report.Add("BinSkim version: $script:BinSkimVersion")
  $report.Add("")
  try {
    $paths = @($RequiredBinary) + @($ReportOnlyBinary)
    if ($paths.Count -eq 0) { throw "No binary to inspect" }
    foreach ($path in $paths) {
      if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Release analysis target is missing: $path"
      }
    }
    $results = @(Invoke-BinSkim -ToolDirectory $ToolDirectory -Path $paths `
        -SarifPath (Join-Path $OutputDirectory "binskim.sarif"))
    if (@($results | Where-Object { $_.ruleId -eq "BA2022" }).Count -ne 0) {
      throw "BA2022 signing results were not suppressed by the committed policy"
    }

    $report.Add("| Binary | BinSkim BA2008 | dumpbin CFG | Dependent load flag |")
    $report.Add("| --- | --- | --- | --- |")
    $passed = $true
    foreach ($path in $paths) {
      $name = Split-Path -Leaf $path
      $dumpText = Invoke-Dumpbin -Path $path `
        -ReportPath (Join-Path $OutputDirectory "dumpbin-$name.txt")
      $status = Get-BinaryHardeningStatus -Name $name -Required ($RequiredBinary -contains $path) `
        -BinSkimResult $results -DumpText $dumpText
      $report.Add($status.Row)
      $passed = $passed -and $status.Passed
    }
    $report.Add("")
    $report.Add('`BA2022.SignSecurely` is disabled because signing occurs after CI packaging.')
    if (-not $passed) {
      throw "One or more DEV-876 binary-hardening invariants were not observed"
    }
  } catch {
    $report.Add("")
    $report.Add("Analysis error: $($_.Exception.Message)")
    throw
  } finally {
    $report | Set-Content -LiteralPath (Join-Path $OutputDirectory "summary.md") -Encoding utf8
    if ($SummaryPath) {
      $report | Add-Content -LiteralPath $SummaryPath -Encoding utf8
    }
  }
}

if ($MyInvocation.InvocationName -ne ".") {
  if (-not $OutputDirectory -or -not $ToolDirectory) {
    throw "Specify -OutputDirectory and -ToolDirectory."
  }
  Test-BinaryHardening -RequiredBinary $RequiredBinary -ReportOnlyBinary $ReportOnlyBinary `
    -OutputDirectory $OutputDirectory -ToolDirectory $ToolDirectory -SummaryPath $SummaryPath
}
