#requires -Version 7.0

Describe "Release symbol collection" {
  BeforeAll {
    . (Join-Path (Join-Path $PSScriptRoot "..") "collect-release-symbols.ps1")
  }

  BeforeEach {
    $script:directory = Join-Path $TestDrive ([Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $script:directory | Out-Null
    $script:binary = Join-Path $script:directory "tip.dll"
    $script:zip = Join-Path $script:directory "symbols.zip"
    "fixture" | Set-Content -LiteralPath $script:binary
    "fixture" | Set-Content -LiteralPath (Join-Path $script:directory "tip.pdb")
    # Spelling matches dumpbin /headers and /pdbpath. The messages around the path are localized.
    $script:headers = "    6A7B cv  21 0001 1  Format: RSDS, {0A1B2C3D-0000-1111-2222-333344445555}, 1, tip.pdb"
    $script:pdbPath = "  PDB file found at '$(Join-Path $script:directory "tip.pdb")'"
    Mock Invoke-SymbolDumpbin { $script:headers } -ParameterFilter { $Option -eq "/headers" }
    Mock Invoke-SymbolDumpbin { $script:pdbPath } -ParameterFilter { $Option -eq "/pdbpath" }
  }

  It "packs the PDB that matches the binary" {
    Export-ReleaseSymbol -BinaryPath $script:binary -OutputPath $script:zip
    $archive = [System.IO.Compression.ZipFile]::OpenRead($script:zip)
    try {
      $archive.Entries.FullName | Should -Be @("tip.pdb")
    } finally {
      $archive.Dispose()
    }
  }

  It "rejects a binary without a PDB record" {
    $script:headers = "no debug directory"
    { Export-ReleaseSymbol -BinaryPath $script:binary -OutputPath $script:zip } |
      Should -Throw "*without /DEBUG*"
  }

  It "rejects a PDB path that carries the build directory" {
    $script:headers = $script:headers.Replace(" tip.pdb", " D:\build\tip.pdb")
    { Export-ReleaseSymbol -BinaryPath $script:binary -OutputPath $script:zip } |
      Should -Throw "*PDBALTPATH*"
  }

  It "rejects a missing PDB" {
    Remove-Item -LiteralPath (Join-Path $script:directory "tip.pdb")
    { Export-ReleaseSymbol -BinaryPath $script:binary -OutputPath $script:zip } |
      Should -Throw "*was not found*"
  }

  It "rejects a PDB of another build" {
    $script:pdbPath = "File Type: DLL`n`n  Summary"
    { Export-ReleaseSymbol -BinaryPath $script:binary -OutputPath $script:zip } |
      Should -Throw "*does not match*"
    Test-Path -LiteralPath $script:zip | Should -BeFalse
  }
}
