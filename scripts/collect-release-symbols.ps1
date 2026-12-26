#requires -Version 7.0
<#
.SYNOPSIS
  Packs the PDBs of shipped x64 binaries into one zip.

.DESCRIPTION
  A crash dump only resolves with the PDB of the exact build, so each binary must
  name its PDB without a directory, and the PDB next to it must be the one it was
  linked with. dumpbin must be on PATH; it compares the signatures.
#>
[CmdletBinding()]
param(
  [string[]]$BinaryPath = @(),
  [string]$OutputPath
)

$ErrorActionPreference = "Stop"

function Invoke-SymbolDumpbin {
  param([string]$Option, [string]$Path)

  $output = @(& dumpbin /nologo $Option $Path 2>&1)
  if ($LASTEXITCODE -ne 0) {
    throw "dumpbin $Option failed for $Path with exit code $LASTEXITCODE"
  }
  return $output -join "`n"
}

function Get-MatchedPdbPath {
  param([Parameter(Mandatory = $true)][string]$Path)

  $binary = (Resolve-Path -LiteralPath $Path -ErrorAction Stop).ProviderPath
  $name = Split-Path -Leaf $binary
  $record = [regex]::Match((Invoke-SymbolDumpbin "/headers" $binary),
    '(?m)Format: RSDS, \{[0-9A-Fa-f-]+\}, \d+, (?<pdb>[^\r\n]+)')
  if (-not $record.Success) {
    throw "$name has no PDB record; it was linked without /DEBUG."
  }
  $pdbName = $record.Groups["pdb"].Value.Trim()
  if ($pdbName -ne (Split-Path -Leaf $pdbName)) {
    throw "$name embeds a build directory in its PDB path; link it with /PDBALTPATH:%_PDB%."
  }
  $pdb = Join-Path (Split-Path -Parent $binary) $pdbName
  if (-not (Test-Path -LiteralPath $pdb -PathType Leaf)) {
    throw "The PDB of $name was not found: $pdbName"
  }
  # dumpbin prints the path only when the signatures match. Its messages are localized.
  if ((Invoke-SymbolDumpbin "/pdbpath" $binary) -notlike "*'$([WildcardPattern]::Escape($pdb))'*") {
    throw "$pdbName does not match $name."
  }
  return $pdb
}

function Export-ReleaseSymbol {
  param(
    [Parameter(Mandatory = $true)][string[]]$BinaryPath,
    [Parameter(Mandatory = $true)][string]$OutputPath
  )

  $pdbs = @($BinaryPath | ForEach-Object { Get-MatchedPdbPath -Path $_ })
  Compress-Archive -LiteralPath $pdbs -DestinationPath $OutputPath -CompressionLevel Optimal -Force
  foreach ($pdb in $pdbs) {
    Write-Host ("{0}: {1} bytes" -f (Split-Path -Leaf $pdb), (Get-Item -LiteralPath $pdb).Length)
  }
}

if ($MyInvocation.InvocationName -ne ".") {
  Export-ReleaseSymbol -BinaryPath $BinaryPath -OutputPath $OutputPath
}
